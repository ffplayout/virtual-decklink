#include "common.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace {

class MutableFrame final : public Com<IDeckLinkMutableVideoFrame_v14_2_1> {
public:
    MutableFrame(int stride, BMDPixelFormat format, BMDFrameFlags flags)
        : stride_(stride), format_(format), flags_(flags), data_(static_cast<size_t>(stride) * height) {}

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        if (out && same_id(iid, IID_IDeckLinkVideoFrame_v14_2_1)) {
            *out = static_cast<IDeckLinkVideoFrame_v14_2_1*>(this);
            AddRef();
            return S_OK;
        }
        return query(iid, out, IID_IDeckLinkMutableVideoFrame_v14_2_1);
    }
    long GetWidth() override { return width; }
    long GetHeight() override { return height; }
    long GetRowBytes() override { return stride_; }
    BMDPixelFormat GetPixelFormat() override { return format_; }
    BMDFrameFlags GetFlags() override { return flags_; }
    HRESULT GetBytes(void** out) override
    {
        if (!out) return E_POINTER;
        *out = data_.data();
        return S_OK;
    }
    HRESULT SetFlags(BMDFrameFlags flags) override { flags_ = flags; return S_OK; }
    HRESULT GetTimecode(BMDTimecodeFormat, IDeckLinkTimecode**) override { return E_NOTIMPL; }
    HRESULT SetTimecode(BMDTimecodeFormat, IDeckLinkTimecode*) override { return E_NOTIMPL; }
    HRESULT SetTimecodeFromComponents(BMDTimecodeFormat, uint8_t, uint8_t, uint8_t, uint8_t,
                                      BMDTimecodeFlags) override { return E_NOTIMPL; }
    HRESULT SetTimecodeUserBits(BMDTimecodeFormat, BMDTimecodeUserBits) override { return E_NOTIMPL; }
    HRESULT GetAncillaryData(IDeckLinkVideoFrameAncillary**) override { return E_NOTIMPL; }
    HRESULT SetAncillaryData(IDeckLinkVideoFrameAncillary*) override { return E_NOTIMPL; }

private:
    int stride_;
    BMDPixelFormat format_;
    BMDFrameFlags flags_;
    std::vector<uint8_t> data_;
};

using Frame = IDeckLinkVideoFrame_v14_2_1;

bool valid_frame_format(BMDPixelFormat format, long stride)
{
    constexpr auto v210_row_bytes = ((width + 47) / 48) * 128;
    switch (format) {
    case bmdFormat8BitYUV: return stride >= row_bytes && stride <= row_bytes * 4;
    case bmdFormat10BitYUV: return stride >= v210_row_bytes && stride <= row_bytes * 4;
    default: return false;
    }
}

bool valid_frame(Frame* frame)
{
    return frame && frame->GetWidth() == width && frame->GetHeight() == height &&
           valid_frame_format(frame->GetPixelFormat(), frame->GetRowBytes());
}

// The recording format is stereo PCM16, even when the host sends embedded
// multichannel audio or 32-bit samples.
std::vector<uint8_t> stereo_pcm(const void* buffer, uint32_t count,
                                uint32_t channels, BMDAudioSampleType type)
{
    const auto* src = static_cast<const uint8_t*>(buffer);
    if (channels == 2 && type == bmdAudioSampleType16bitInteger)
        return {src, src + static_cast<size_t>(count) * sample_bytes};

    const auto bytes_per_channel = type == bmdAudioSampleType32bitInteger ? 4u : 2u;
    const auto stride = channels * bytes_per_channel;
    std::vector<uint8_t> pcm(static_cast<size_t>(count) * sample_bytes);
    for (size_t sample = 0; sample < count; ++sample) {
        for (size_t channel = 0; channel < 2; ++channel) {
            const auto* component = src + sample * stride + channel * bytes_per_channel;
            auto* dst = pcm.data() + sample * sample_bytes + channel * 2;
            std::memcpy(dst, component + bytes_per_channel - 2, 2);
        }
    }
    return pcm;
}

struct Scheduled {
    OwnedCom<Frame> frame;
    std::vector<uint8_t> audio;
    __int128 source_time;
};

constexpr int64_t playback_window = 5 * ns_per_second;

struct PacketClock {
    __int128 offset = 0;
    int64_t next = 0;
    bool rebased = false;
};

// The SDK exposes the completion timestamp during the completion callback.
struct FrameCompletion {
    const void* output = nullptr;
    Frame* frame = nullptr;
    int64_t time = 0;
};

thread_local FrameCompletion completing_frame;

class Output final : public DeviceInterface<IDeckLinkOutput_v14_2_1, IDeckLinkOutput_v10_11, IDeckLinkOutput_v11_4> {
public:
    Output(IDeckLink* device, VideoStatus& status) : DeviceInterface(device), status_(status) {}
    ~Output() override { DisableVideoOutput(); }

    HRESULT DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode,
                                 BMDPixelFormat format, BMDVideoOutputConversionMode conversion,
                                 BMDSupportedVideoModeFlags, BMDDisplayMode* actual, bool* supported) override
    {
        return supports_mode(connection, mode, conversion == bmdNoVideoOutputConversion ? format : static_cast<BMDPixelFormat>(-1),
                             actual, supported, true);
    }
    HRESULT DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode,
                                 BMDPixelFormat format, BMDSupportedVideoModeFlags,
                                 BMDDisplayMode* actual, bool* supported) override
    {
        return supports_mode(connection, mode, format, actual, supported, true);
    }
    HRESULT DoesSupportVideoMode(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoOutputFlags,
                                 BMDDisplayModeSupport_v10_11* result, IDeckLinkDisplayMode** actual) override
    {
        return supports_legacy_mode(mode, format, result, actual, true);
    }
    HRESULT GetDisplayMode(BMDDisplayMode mode, IDeckLinkDisplayMode** out) override
    {
        return get_mode(mode, out);
    }
    HRESULT GetDisplayModeIterator(IDeckLinkDisplayModeIterator** out) override
    {
        return mode_iterator(out, true);
    }
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback_v14_2_1*) override { return E_NOTIMPL; }

    HRESULT EnableVideoOutput(BMDDisplayMode mode, BMDVideoOutputFlags flags) override
    {
        constexpr auto metadata_flags = bmdVideoOutputVANC | bmdVideoOutputVITC | bmdVideoOutputRP188;
        if ((mode != bmdModeHD1080p25 && mode != bmdModeHD1080p24) || (flags & ~metadata_flags)) {
            std::fprintf(stderr, "Virtual DeckLink: unsupported output mode %08x or flags %08x\n", mode, flags);
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        if (recording_ || stopping_) return E_FAIL;
        failed_ = false;
        recording_ = emu_recording_open();
        if (!recording_) return E_FAIL;
        rate_ = mode == bmdModeHD1080p24 ? 24 : fps;
        status_.output_mode = mode;
        trace_ = std::getenv("VIRTUAL_DECKLINK_TRACE") != nullptr;
        return S_OK;
    }

    HRESULT DisableVideoOutput() override
    {
        std::unique_lock lock(mutex_);
        if (stopping_ || worker_.get_id() == std::this_thread::get_id()) return E_FAIL;
        if (!recording_) return S_OK;
        halt(lock, -1, -1);
        const auto ok = emu_recording_close(recording_);
        recording_ = nullptr;
        status_.output_mode = bmdModeUnknown;
        status_.output_format = bmdFormatUnspecified;
        next_recorded_frame_ = 0;
        next_recorded_sample_ = 0;
        recording_shift_ = 0;
        return ok && !failed_ ? S_OK : E_FAIL;
    }

    HRESULT SetVideoOutputFrameMemoryAllocator(IDeckLinkMemoryAllocator_v14_2_1* allocator) override
    {
        return allocator ? E_NOTIMPL : S_OK;
    }
    HRESULT CreateVideoFrame(int32_t w, int32_t h, int32_t stride, BMDPixelFormat format,
                             BMDFrameFlags flags, IDeckLinkMutableVideoFrame_v14_2_1** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (w != width || h != height || !valid_frame_format(format, stride)) return E_INVALIDARG;
        *out = new MutableFrame(stride, format, flags);
        return S_OK;
    }
    HRESULT CreateAncillaryData(BMDPixelFormat, IDeckLinkVideoFrameAncillary**) override { return E_NOTIMPL; }

    HRESULT DisplayVideoFrameSync(Frame* frame) override
    {
        if (!valid_frame(frame)) {
            if (frame) std::fprintf(stderr, "Virtual DeckLink: synchronous frame rejected: %ldx%ld stride=%ld format=%08x\n",
                                    frame->GetWidth(), frame->GetHeight(), frame->GetRowBytes(), frame->GetPixelFormat());
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        if (!recording_ || stopping_ || failed_) return E_FAIL;
        failed_ = !write_frame(frame);
        return failed_ ? E_FAIL : S_OK;
    }

    HRESULT ScheduleVideoFrame(Frame* frame, BMDTimeValue time,
                               BMDTimeValue duration, BMDTimeScale scale) override
    {
        if (!valid_frame(frame) || scale <= 0 || time < 0) return E_INVALIDARG;
        const auto source = static_cast<__int128>(time) * ns_per_second / scale;
        frame->AddRef();
        OwnedCom<Frame> owned(frame);
        std::lock_guard lock(mutex_);
        if (!recording_ || stopping_ || failed_ || video_count_ >= 120) return E_FAIL;
        const auto period = ns_per_second / rate_;
        if (rescale(duration, scale, ns_per_second) != period) return E_INVALIDARG;
        const auto at = running_ ? packet_deadline(source, period, video_clock_)
                                 : rescale(time, scale, ns_per_second);
        queue_.emplace(at, Scheduled{std::move(owned), {}, source});
        ++video_count_;
        changed_.notify_all();
        return S_OK;
    }

    HRESULT SetScheduledFrameCompletionCallback(IDeckLinkVideoOutputCallback_v14_2_1* callback) override
    {
        auto replacement = retain(callback);
        std::lock_guard lock(mutex_);
        callback_.swap(replacement);
        if (std::getenv("VIRTUAL_DECKLINK_TRACE"))
            std::fprintf(stderr, "Virtual DeckLink video completion callback: %s\n",
                         callback ? "registered" : "cleared");
        return S_OK;
    }
    HRESULT GetBufferedVideoFrameCount(uint32_t* count) override
    {
        if (!count) return E_POINTER;
        std::lock_guard lock(mutex_);
        *count = video_count_;
        return S_OK;
    }

    HRESULT EnableAudioOutput(BMDAudioSampleRate rate, BMDAudioSampleType type, uint32_t channels,
                              BMDAudioOutputStreamType stream_type) override
    {
        if (rate != bmdAudioSampleRate48kHz ||
            (type != bmdAudioSampleType16bitInteger && type != bmdAudioSampleType32bitInteger) ||
            (channels != 2 && channels != 8 && channels != 16) ||
            (stream_type != bmdAudioOutputStreamTimestamped && stream_type != bmdAudioOutputStreamContinuous &&
             stream_type != bmdAudioOutputStreamContinuousDontResample)) {
            std::fprintf(stderr, "Virtual DeckLink: unsupported audio output rate=%u bits=%u channels=%u stream=%u\n",
                         rate, type, channels, stream_type);
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        if (audio_enabled_ && audio_count_ != 0) return E_FAIL;
        discard_audio_ = std::getenv("VIRTUAL_DECKLINK_VIDEO_ONLY") != nullptr;
        if (discard_audio_)
            std::fprintf(stderr, "Virtual DeckLink video-only test: acknowledging and discarding audio writes\n");
        audio_channels_ = channels;
        audio_type_ = type;
        audio_stream_ = stream_type;
        next_continuous_sample_ = 0;
        audio_enabled_ = true;
        return S_OK;
    }
    HRESULT DisableAudioOutput() override
    {
        std::lock_guard lock(mutex_);
        audio_enabled_ = false;
        flush_audio();
        return S_OK;
    }

    HRESULT WriteAudioSamplesSync(void* buffer, uint32_t count, uint32_t* written) override
    {
        if (written) *written = 0;
        if (!count) return S_OK;
        if (!buffer) return E_POINTER;
        if (count > 5 * sample_rate) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (!audio_enabled_ || !recording_ || stopping_ || failed_) return E_FAIL;
        if (discard_audio_) {
            if (written) *written = count;
            return S_OK;
        }
        const auto pcm = stereo_pcm(buffer, count, audio_channels_, audio_type_);
        std::lock_guard recording_lock(recording_mutex_);
        failed_ = !emu_record_audio(recording_, next_recorded_sample_, pcm.data(), count);
        if (failed_) return E_FAIL;
        next_recorded_sample_ += count;
        if (written) *written = count;
        return S_OK;
    }
    HRESULT BeginAudioPreroll() override
    {
        std::lock_guard lock(mutex_);
        return audio_enabled_ && !running_ ? S_OK : E_FAIL;
    }
    HRESULT EndAudioPreroll() override { return BeginAudioPreroll(); }

    HRESULT ScheduleAudioSamples(void* buffer, uint32_t count, BMDTimeValue time,
                                 BMDTimeScale scale, uint32_t* written) override
    {
        if (written) *written = 0;
        if (!count) return S_OK;
        if (!buffer) return E_POINTER;
        if (count > 5 * sample_rate) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (!audio_enabled_ || !recording_ || stopping_ || failed_ ||
            audio_count_ + count > 5 * sample_rate)
            return E_FAIL;
        const auto continuous = audio_stream_ != bmdAudioOutputStreamTimestamped;
        if (!continuous && (scale <= 0 || time < 0)) return E_INVALIDARG;
        if (discard_audio_) {
            if (written) *written = count;
            return S_OK;
        }
        const auto sample_time = std::max(next_continuous_sample_, running_ ? audio_sample_at(stream_now() - origin_) : int64_t{0});
        const auto source = continuous
            ? static_cast<__int128>(sample_time) * ns_per_second / sample_rate
            : static_cast<__int128>(time) * ns_per_second / scale;
        auto at = rescale(continuous ? sample_time : time,
                          continuous ? sample_rate : scale, ns_per_second);
        if (running_) {
            if (continuous) {
                at = bounded_time(static_cast<__int128>(origin_) + at);
            } else {
                at = packet_deadline(source, rescale(count, sample_rate, ns_per_second), audio_clock_);
            }
        }
        queue_.emplace(at, Scheduled{nullptr, stereo_pcm(buffer, count, audio_channels_, audio_type_), source});
        if (continuous) next_continuous_sample_ = sample_time + count;
        audio_count_ += count;
        if (written) *written = count;
        changed_.notify_all();
        return S_OK;
    }
    HRESULT GetBufferedAudioSampleFrameCount(uint32_t* count) override
    {
        if (!count) return E_POINTER;
        std::lock_guard lock(mutex_);
        *count = audio_count_;
        return S_OK;
    }
    HRESULT FlushBufferedAudioSamples() override
    {
        std::lock_guard lock(mutex_);
        flush_audio();
        return S_OK;
    }
    HRESULT SetAudioCallback(IDeckLinkAudioOutputCallback* callback) override
    {
        if (std::getenv("VIRTUAL_DECKLINK_TRACE"))
            std::fprintf(stderr, "Virtual DeckLink audio pull callback: %s (unsupported)\n",
                         callback ? "requested" : "cleared");
        return E_NOTIMPL;
    }

    HRESULT StartScheduledPlayback(BMDTimeValue time, BMDTimeScale scale, double speed) override
    {
        if (time < 0 || scale <= 0 || speed != 1.0) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (!recording_ || running_ || stopping_ || failed_) return E_FAIL;
        origin_ = rescale(time, scale, ns_per_second);
        if (trace_) {
            std::fprintf(stderr, "Virtual DeckLink playback start: origin=%lld ns, queued video=%u, audio=%u\n",
                         static_cast<long long>(origin_), video_count_, audio_count_);
        }
        epoch_ = emu_clock_ns();
        traced_stream_queries_ = 0;
        traced_clock_queries_ = 0;
        traced_completion_queries_ = 0;
        video_clock_ = {};
        audio_clock_ = {};
        has_shared_offset_ = false;
        std::multimap<int64_t, Scheduled> preroll;
        while (!queue_.empty()) {
            auto packet = queue_.extract(queue_.begin());
            auto& item = packet.mapped();
            if (item.frame) {
                packet.key() = packet_deadline(item.source_time, ns_per_second / rate_, video_clock_);
            } else if (audio_stream_ == bmdAudioOutputStreamTimestamped) {
                const auto duration = rescale(item.audio.size() / sample_bytes, sample_rate, ns_per_second);
                packet.key() = packet_deadline(item.source_time, duration, audio_clock_);
            } else {
                packet.key() = bounded_time(static_cast<__int128>(origin_) + item.source_time);
            }
            preroll.insert(std::move(packet));
        }
        queue_.swap(preroll);
        cutoff_ = -1;
        running_ = true;
        try {
            worker_ = std::thread(&Output::run, this);
        } catch (const std::system_error&) {
            running_ = false;
            return E_FAIL;
        }
        return S_OK;
    }

    HRESULT StopScheduledPlayback(BMDTimeValue time, BMDTimeValue* actual, BMDTimeScale scale) override
    {
        if (time < 0 || scale < 0 || (time != 0 && scale == 0)) return E_INVALIDARG;
        std::unique_lock lock(mutex_);
        if (stopping_ || worker_.get_id() == std::this_thread::get_id()) return E_FAIL;
        if (!recording_) return E_FAIL;
        const auto now = stream_now();
        const auto requested = time == 0 ? now : rescale(time, scale, ns_per_second);
        if (running_ && requested - now > playback_window) {
            std::fprintf(stderr, "Virtual DeckLink: stop time is more than five seconds ahead; flushing playback\n");
            if (actual) *actual = rescale(now, ns_per_second, scale);
            halt(lock, -1, -1);
            return E_INVALIDARG;
        }
        if (actual) *actual = rescale(requested, ns_per_second, scale);
        // FFmpeg stops at the last frame's start time. Preserve its corresponding
        // audio even when the audio packets have a different cadence.
        const auto tail = time == 0 ? 0 : std::min(ns_per_second / rate_, std::numeric_limits<int64_t>::max() - requested);
        halt(lock, requested, requested + tail);
        return failed_ ? E_FAIL : S_OK;
    }

    HRESULT IsScheduledPlaybackRunning(bool* active) override
    {
        if (!active) return E_POINTER;
        std::lock_guard lock(mutex_);
        *active = running_;
        return S_OK;
    }

    HRESULT GetScheduledStreamTime(BMDTimeScale scale, BMDTimeValue* time, double* speed) override
    {
        if (!time || !speed) return E_POINTER;
        if (scale <= 0) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (!recording_) return E_FAIL;
        *time = running_ ? rescale(stream_now(), ns_per_second, scale) : 0;
        *speed = running_ ? 1.0 : 0.0;
        if (trace_ && traced_stream_queries_++ < 16)
            std::fprintf(stderr, "Virtual DeckLink stream time: scale=%lld time=%lld active=%d\n",
                         static_cast<long long>(scale), static_cast<long long>(*time), running_);
        return S_OK;
    }
    HRESULT GetReferenceStatus(BMDReferenceStatus* status) override
    {
        if (!status) return E_POINTER;
        *status = bmdReferenceNotSupportedByHardware;
        return S_OK;
    }
    HRESULT GetHardwareReferenceClock(BMDTimeScale scale, BMDTimeValue* time,
                                      BMDTimeValue* phase, BMDTimeValue* ticks) override
    {
        std::lock_guard lock(mutex_);
        const auto result = clock_time(scale, time, phase, ticks, rate_);
        if (trace_ && traced_clock_queries_++ < 16)
            std::fprintf(stderr, "Virtual DeckLink reference clock: scale=%lld time=%lld phase=%lld ticks=%lld result=%08x\n",
                         static_cast<long long>(scale), static_cast<long long>(result == S_OK ? *time : 0),
                         static_cast<long long>(result == S_OK ? *phase : 0),
                         static_cast<long long>(result == S_OK ? *ticks : 0), static_cast<unsigned>(result));
        return result;
    }
    HRESULT GetFrameCompletionReferenceTimestamp(Frame* frame, BMDTimeScale scale,
                                                  BMDTimeValue* time) override
    {
        if (!frame || !time) return E_POINTER;
        if (scale <= 0) return E_INVALIDARG;
        const auto& completion = completing_frame;
        const auto result = completion.output == this && completion.frame == frame ? S_OK : E_FAIL;
        if (result == S_OK) *time = rescale(completion.time, ns_per_second, scale);
        if (trace_ && traced_completion_queries_++ < 16)
            std::fprintf(stderr, "Virtual DeckLink completion time: scale=%lld time=%lld result=%08x\n",
                         static_cast<long long>(scale), static_cast<long long>(result == S_OK ? *time : 0),
                         static_cast<unsigned>(result));
        return result;
    }

private:
    static int64_t bounded_time(__int128 time)
    {
        return static_cast<int64_t>(std::min<__int128>(time, std::numeric_limits<int64_t>::max()));
    }

    int64_t packet_deadline(__int128 source, int64_t duration, PacketClock& clock)
    {
        const auto now = stream_now();
        const auto latest = bounded_time(static_cast<__int128>(now) + playback_window);
        auto mapped = source + clock.offset;
        if (mapped > latest || (clock.rebased && mapped < origin_)) {
            const auto ideal = std::min(latest, std::max(now, clock.next));
            const auto shared = source + shared_offset_;
            if (has_shared_offset_ && shared >= origin_ && shared <= latest) {
                clock.offset = shared_offset_;
                mapped = shared;
            } else {
                clock.offset = ideal - source;
                mapped = ideal;
                if (!has_shared_offset_) {
                    shared_offset_ = clock.offset;
                    has_shared_offset_ = true;
                }
            }
            if (!clock.rebased && !video_clock_.rebased && !audio_clock_.rebased) {
                // Keep the playout deadline on the live clock. The file should
                // resume after its last recorded sample, without idle padding.
                std::lock_guard recording_lock(recording_mutex_);
                const auto video_end = static_cast<__int128>(next_recorded_frame_) * ns_per_second / rate_;
                const auto audio_end = static_cast<__int128>(next_recorded_sample_) * ns_per_second / sample_rate;
                const auto file_end = std::max(video_end, audio_end);
                recording_shift_ = std::max(recording_shift_,
                    static_cast<int64_t>(std::max<__int128>(0, mapped - origin_ - file_end)));
            }
            if (trace_ && !clock.rebased)
                std::fprintf(stderr, "Virtual DeckLink: aligned an out-of-range timestamp with the playback clock\n");
            clock.rebased = true;
        }
        const auto at = static_cast<int64_t>(mapped);
        clock.next = std::max(clock.next, bounded_time(mapped + duration));
        return at;
    }

    bool write_frame(Frame* frame, int64_t relative = -1)
    {
        std::lock_guard lock(recording_mutex_);
        const auto position = std::max<int64_t>(0, relative - recording_shift_);
        const auto slot = static_cast<uint64_t>(
            (static_cast<__int128>(position) * rate_ + ns_per_second / 2) / ns_per_second);
        const auto next = std::max(slot, next_recorded_frame_);
        void* data = nullptr;
        if (frame->GetBytes(&data) != S_OK || !data) return false;
        const auto* bytes = static_cast<const uint8_t*>(data);
        auto stride = frame->GetRowBytes();
        const auto format = frame->GetPixelFormat();
        if (format == bmdFormat10BitYUV) {
            converted_frame_.resize(row_bytes * height);
            emu_v210_to_uyvy(bytes, stride, converted_frame_.data());
            bytes = converted_frame_.data();
            stride = row_bytes;
        }
        status_.output_format = format;
        if (!emu_record_video(recording_, next, bytes, stride)) return false;
        next_recorded_frame_ = next + 1;
        return true;
    }

    void flush_audio()
    {
        for (auto item = queue_.begin(); item != queue_.end();) {
            if (item->second.frame) ++item;
            else item = queue_.erase(item);
        }
        audio_count_ = 0;
        next_continuous_sample_ = 0;
        changed_.notify_all();
    }

    int64_t stream_now() const
    {
        const auto elapsed = emu_clock_ns() - epoch_;
        return origin_ + std::min(elapsed, std::numeric_limits<int64_t>::max() - origin_);
    }

    void halt(std::unique_lock<std::mutex>& lock, int64_t cutoff, int64_t audio_cutoff)
    {
        stopping_ = true;
        cutoff_ = cutoff;
        audio_cutoff_ = audio_cutoff;
        changed_.notify_all();
        const auto was_running = worker_.joinable();
        lock.unlock();
        if (was_running) worker_.join();
        lock.lock();
        running_ = false;

        auto pending = std::move(queue_);
        queue_.clear();
        video_count_ = 0;
        audio_count_ = 0;
        next_continuous_sample_ = 0;
        auto callback = callback_;
        lock.unlock();
        for (auto& entry : pending) {
            if (callback && entry.second.frame)
                callback->ScheduledFrameCompleted(entry.second.frame.get(), bmdOutputFrameFlushed);
        }
        if (callback && was_running) callback->ScheduledPlaybackHasStopped();
        pending.clear();
        callback.reset();
        lock.lock();
        stopping_ = false;
    }

    void run()
    {
        std::unique_lock lock(mutex_);
        bool logged_future_frame = false;
        unsigned traced_packets = 0;
        while (!failed_) {
            if (queue_.empty()) {
                if (stopping_) break;
                changed_.wait(lock);
                continue;
            }

            auto next = queue_.begin();
            if (stopping_) {
                // A video frame past the stop time can precede audio that still
                // belongs to the last frame being recorded.
                while (next != queue_.end() && next->second.frame && next->first > cutoff_)
                    ++next;
                if (cutoff_ < 0 || next == queue_.end() ||
                    (!next->second.frame && next->first >= audio_cutoff_))
                    break;
            }
            const auto time = next->first;
            const auto wait = time - stream_now();
            if (wait > 0) {
                if (trace_ && !logged_future_frame && wait > ns_per_second) {
                    std::fprintf(stderr, "Virtual DeckLink: next packet %lld ns ahead of playback clock\n",
                                 static_cast<long long>(wait));
                    logged_future_frame = true;
                }
                changed_.wait_for(lock, std::chrono::nanoseconds(std::min(wait, ns_per_second)));
                continue;
            }

            {
                auto item = std::move(next->second);
                queue_.erase(next);
                const auto audio_end = stopping_ ? audio_cutoff_ : -1;
                auto callback = callback_;
                if (item.frame) --video_count_;
                else audio_count_ -= item.audio.size() / sample_bytes;

                lock.unlock();
                const bool ok = play(time, item, audio_end);
                if (trace_ && traced_packets++ < 12)
                    std::fprintf(stderr, "Virtual DeckLink consumed %s: position=%lld ns, write=%d, video callback=%d\n",
                                 item.frame ? "video" : "audio", static_cast<long long>(time - origin_),
                                 ok, bool(item.frame && callback));
                if (callback && item.frame) {
                    const auto status = !ok || time < origin_ ? bmdOutputFrameDropped : bmdOutputFrameCompleted;
                    if (status == bmdOutputFrameCompleted)
                        completing_frame = {this, item.frame.get(), emu_clock_ns()};
                    const auto reply = callback->ScheduledFrameCompleted(item.frame.get(), status);
                    if (trace_ && traced_packets <= 16)
                        std::fprintf(stderr, "Virtual DeckLink completion callback: frame=%08x host=%08x\n",
                                     static_cast<unsigned>(status), static_cast<unsigned>(reply));
                    completing_frame = {};
                }
                item.frame.reset();
                callback.reset();
                lock.lock();
                failed_ |= !ok;
            }
        }
        // On a recording error, unblock applications waiting on completion callbacks.
        if (failed_ && !stopping_) {
            auto pending = std::move(queue_);
            queue_.clear();
            video_count_ = 0;
            audio_count_ = 0;
            auto callback = callback_;
            lock.unlock();
            if (callback) {
                for (auto& entry : pending) {
                    if (entry.second.frame)
                        callback->ScheduledFrameCompleted(entry.second.frame.get(), bmdOutputFrameFlushed);
                }
            }
        }
    }

    static int64_t audio_sample_at(int64_t relative)
    {
        const auto rounded = static_cast<__int128>(relative) * sample_rate +
                             (relative < 0 ? -1 : 1) * ns_per_second / 2;
        return static_cast<int64_t>(rounded / ns_per_second);
    }

    bool play(int64_t time, const Scheduled& item, int64_t audio_end)
    {
        const auto relative = time - origin_;
        if (item.frame) {
            if (relative < 0) return true;
            return write_frame(item.frame.get(), relative);
        }
        std::lock_guard lock(recording_mutex_);
        const auto start = audio_sample_at(relative - recording_shift_);
        auto count = item.audio.size() / sample_bytes;
        if (audio_end >= 0) {
            const auto remaining = std::max<int64_t>(0, audio_sample_at(audio_end - origin_ - recording_shift_) - start);
            count = std::min(count, static_cast<size_t>(remaining));
        }
        const auto skip = start < 0 ? std::min<size_t>(static_cast<size_t>(-start), count) : 0;
        if (skip == count) return true;
        const auto first = static_cast<uint64_t>(std::max<int64_t>(start, 0));
        if (!emu_record_audio(recording_, first, item.audio.data() + skip * sample_bytes, count - skip))
            return false;
        next_recorded_sample_ = std::max(next_recorded_sample_, first + count - skip);
        return true;
    }

    VideoStatus& status_;
    std::mutex mutex_;
    std::mutex recording_mutex_;
    std::condition_variable changed_;
    std::thread worker_;
    std::multimap<int64_t, Scheduled> queue_;
    std::shared_ptr<IDeckLinkVideoOutputCallback_v14_2_1> callback_;
    Recording* recording_ = nullptr;
    std::vector<uint8_t> converted_frame_;
    int rate_ = fps;
    int64_t epoch_ = 0;
    int64_t origin_ = 0;
    PacketClock video_clock_;
    PacketClock audio_clock_;
    __int128 shared_offset_ = 0;
    bool has_shared_offset_ = false;
    int64_t cutoff_ = -1;
    int64_t audio_cutoff_ = -1;
    int64_t recording_shift_ = 0;
    uint64_t next_recorded_frame_ = 0;
    uint64_t next_recorded_sample_ = 0;
    uint32_t video_count_ = 0;
    uint32_t audio_count_ = 0;
    int64_t next_continuous_sample_ = 0;
    uint32_t audio_channels_ = 2;
    BMDAudioSampleType audio_type_ = bmdAudioSampleType16bitInteger;
    BMDAudioOutputStreamType audio_stream_ = bmdAudioOutputStreamTimestamped;
    std::atomic<bool> trace_{false};
    unsigned traced_stream_queries_ = 0;
    unsigned traced_clock_queries_ = 0;
    std::atomic<unsigned> traced_completion_queries_{0};
    bool discard_audio_ = false;
    bool audio_enabled_ = false;
    bool running_ = false;
    bool stopping_ = false;
    bool failed_ = false;
};

} // namespace

IDeckLinkOutput_v14_2_1* make_output(IDeckLink* device, VideoStatus& status) { return new Output(device, status); }
void destroy_output(IDeckLinkOutput_v14_2_1* object) { delete static_cast<Output*>(object); }

IDeckLinkOutput_v10_11* legacy_output(IDeckLinkOutput_v14_2_1* object)
{
    return static_cast<Output*>(object);
}

IDeckLinkOutput_v11_4* output_v11_4(IDeckLinkOutput_v14_2_1* object)
{
    return static_cast<Output*>(object);
}
