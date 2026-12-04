#include "common.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#endif

namespace {

// Serves both frame generations: v14.2.1 hosts read the bytes from the frame,
// current hosts query IDeckLinkVideoBuffer.
class MutableFrame final : public IDeckLinkMutableVideoFrame_v14_2_1,
                           public IDeckLinkMutableVideoFrame,
                           public IDeckLinkVideoBuffer {
public:
    MutableFrame(int stride, BMDPixelFormat format, BMDFrameFlags flags)
        : stride_(stride), format_(format), flags_(flags), data_(static_cast<size_t>(stride) * height) {}

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (same_id(iid, unknown_id) || same_id(iid, IID_IDeckLinkMutableVideoFrame))
            *out = static_cast<IDeckLinkMutableVideoFrame*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoFrame)) *out = static_cast<IDeckLinkVideoFrame*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoBuffer)) *out = static_cast<IDeckLinkVideoBuffer*>(this);
        else if (same_id(iid, IID_IDeckLinkMutableVideoFrame_v14_2_1))
            *out = static_cast<IDeckLinkMutableVideoFrame_v14_2_1*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoFrame_v14_2_1))
            *out = static_cast<IDeckLinkVideoFrame_v14_2_1*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG AddRef() override { return ++refs_; }
    ULONG Release() override
    {
        const auto count = --refs_;
        if (count == 0) delete this;
        return count;
    }
    HRESULT GetSize(uint64_t* size) override
    {
        if (!size) return E_POINTER;
        *size = data_.size();
        return S_OK;
    }
    HRESULT StartAccess(BMDBufferAccessFlags) override { return S_OK; }
    HRESULT EndAccess(BMDBufferAccessFlags) override { return S_OK; }
    HRESULT SetInterfaceProvider(REFIID, IUnknown*) override { return E_NOTIMPL; }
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
    ~MutableFrame() = default;

    std::atomic<ULONG> refs_{1};
    int stride_;
    BMDPixelFormat format_;
    BMDFrameFlags flags_;
    std::vector<uint8_t> data_;
};

using Frame = IDeckLinkVideoFrame_v14_2_1;

// Presents a frame implemented by a current-API host as a v14.2.1 frame. The
// bytes are copied once, because the host may unmap its buffer after EndAccess.
class HostFrame final : public Com<IDeckLinkVideoFrame_v14_2_1> {
public:
    explicit HostFrame(IDeckLinkVideoFrame* frame) : frame_(retain(frame)) {}

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        if (same_id(iid, IID_IDeckLinkVideoFrame_v14_2_1) || same_id(iid, unknown_id)) {
            *out = static_cast<IDeckLinkVideoFrame_v14_2_1*>(this);
            AddRef();
            return S_OK;
        }
        return frame_->QueryInterface(iid, out);
    }
    long GetWidth() override { return frame_->GetWidth(); }
    long GetHeight() override { return frame_->GetHeight(); }
    long GetRowBytes() override { return frame_->GetRowBytes(); }
    BMDPixelFormat GetPixelFormat() override { return frame_->GetPixelFormat(); }
    BMDFrameFlags GetFlags() override { return frame_->GetFlags(); }
    HRESULT GetTimecode(BMDTimecodeFormat format, IDeckLinkTimecode** out) override
    {
        return frame_->GetTimecode(format, out);
    }
    HRESULT GetAncillaryData(IDeckLinkVideoFrameAncillary** out) override { return frame_->GetAncillaryData(out); }
    HRESULT GetBytes(void** out) override
    {
        if (!out) return E_POINTER;
        if (data_.empty() && !copy_buffer() && !copy_pixel_buffer()) return E_FAIL;
        *out = data_.data();
        return S_OK;
    }

private:
    size_t size() const { return static_cast<size_t>(frame_->GetRowBytes()) * frame_->GetHeight(); }

    bool copy_buffer()
    {
        void* buffer_ptr = nullptr;
        if (frame_->QueryInterface(IID_IDeckLinkVideoBuffer, &buffer_ptr) != S_OK || !buffer_ptr) return false;
        OwnedCom<IDeckLinkVideoBuffer> buffer(static_cast<IDeckLinkVideoBuffer*>(buffer_ptr));
        uint64_t available = 0;
        if (buffer->GetSize(&available) != S_OK || available < size()) return false;
        void* bytes = nullptr;
        if (buffer->StartAccess(bmdBufferAccessRead) != S_OK) return false;
        try {
            if (buffer->GetBytes(&bytes) == S_OK && bytes)
                data_.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size());
        } catch (const std::bad_alloc&) {
            buffer->EndAccess(bmdBufferAccessRead);
            return false;
        }
        buffer->EndAccess(bmdBufferAccessRead);
        return !data_.empty();
    }

    // macOS hosts may provide only a CVPixelBuffer.
    bool copy_pixel_buffer()
    {
#ifdef __APPLE__
        void* mac_ptr = nullptr;
        if (frame_->QueryInterface(IID_IDeckLinkMacVideoBuffer, &mac_ptr) != S_OK || !mac_ptr) return false;
        OwnedCom<IDeckLinkMacVideoBuffer> mac(static_cast<IDeckLinkMacVideoBuffer*>(mac_ptr));
        void* ref = nullptr;
        if (mac->CreateCVPixelBufferRef(&ref) != S_OK || !ref) return false;
        auto pixels = static_cast<CVPixelBufferRef>(ref);
        if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            const auto* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixels));
            const auto stride = CVPixelBufferGetBytesPerRow(pixels);
            const auto rows = static_cast<size_t>(frame_->GetHeight());
            const auto row = static_cast<size_t>(frame_->GetRowBytes());
            if (base && CVPixelBufferGetHeight(pixels) >= rows && stride >= row) {
                data_.resize(row * rows);
                for (size_t y = 0; y < rows; ++y) std::memcpy(data_.data() + y * row, base + y * stride, row);
            }
            CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
        }
        CVPixelBufferRelease(pixels);
        return !data_.empty();
#else
        return false;
#endif
    }

    std::shared_ptr<IDeckLinkVideoFrame> frame_;
    std::vector<uint8_t> data_;
};

OwnedCom<Frame> adopt(IDeckLinkVideoFrame* host)
{
    void* legacy = nullptr;
    if (host->QueryInterface(IID_IDeckLinkVideoFrame_v14_2_1, &legacy) == S_OK && legacy)
        return OwnedCom<Frame>(static_cast<Frame*>(legacy));
    return OwnedCom<Frame>(new HostFrame(host));
}

OwnedCom<IUnknown> identity(IUnknown* object)
{
    void* unknown = nullptr;
    if (!object || object->QueryInterface(unknown_id, &unknown) != S_OK) return nullptr;
    return OwnedCom<IUnknown>(static_cast<IUnknown*>(unknown));
}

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

// The output format is stereo PCM16, even when the host sends embedded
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
    const IUnknown* host = nullptr; // identity of the frame given to a current-API callback
};

thread_local FrameCompletion completing_frame;

// Lets a current-API callback receive completions from the v14.2.1 pipeline.
class CompletionAdapter final : public Com<IDeckLinkVideoOutputCallback_v14_2_1> {
public:
    explicit CompletionAdapter(IDeckLinkVideoOutputCallback* callback) : callback_(retain(callback)) {}

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkVideoOutputCallback_v14_2_1);
    }
    HRESULT ScheduledFrameCompleted(Frame* frame, BMDOutputFrameCompletionResult result) override
    {
        void* current = nullptr;
        if (frame->QueryInterface(IID_IDeckLinkVideoFrame, &current) != S_OK || !current) return E_FAIL;
        OwnedCom<IDeckLinkVideoFrame> host(static_cast<IDeckLinkVideoFrame*>(current));
        const auto id = identity(host.get());
        const auto saved = completing_frame.host;
        completing_frame.host = id.get();
        const auto reply = callback_->ScheduledFrameCompleted(host.get(), result);
        completing_frame.host = saved;
        return reply;
    }
    HRESULT ScheduledPlaybackHasStopped() override { return callback_->ScheduledPlaybackHasStopped(); }

private:
    std::shared_ptr<IDeckLinkVideoOutputCallback> callback_;
};

class Output final : public DeviceInterface<IDeckLinkOutput_v14_2_1, IDeckLinkOutput_v10_11, IDeckLinkOutput_v11_4,
                                            IDeckLinkOutput> {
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
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback*) override { return E_NOTIMPL; }

    HRESULT EnableVideoOutput(BMDDisplayMode mode, BMDVideoOutputFlags flags) override
    {
        constexpr auto metadata_flags = bmdVideoOutputVANC | bmdVideoOutputVITC | bmdVideoOutputRP188;
        if (!find_mode(mode) || (flags & ~metadata_flags)) {
            std::fprintf(stderr, "Virtual DeckLink: unsupported output mode %08x or flags %08x\n", mode, flags);
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        if (sink_ || stopping_) return E_FAIL;
        failed_ = false;
        sink_ = emu_sink_open();
        if (!sink_) return E_FAIL;
        rate_ = find_mode(mode)->rate;
        emu_sink_set_rate(sink_, rate_.numerator, rate_.denominator);
        status_.output_mode = mode;
        trace_ = std::getenv("VIRTUAL_DECKLINK_TRACE") != nullptr;
        return S_OK;
    }

    HRESULT DisableVideoOutput() override
    {
        std::unique_lock lock(mutex_);
        if (stopping_ || worker_.get_id() == std::this_thread::get_id()) return E_FAIL;
        if (!sink_) return S_OK;
        halt(lock, -1, -1);
        emu_sink_close(sink_);
        sink_ = nullptr;
        status_.output_mode = bmdModeUnknown;
        status_.output_format = bmdFormatUnspecified;
        next_recorded_frame_ = 0;
        next_recorded_sample_ = 0;
        sink_shift_ = 0;
        playback_base_ns_ = 0;
        playback_base_sample_ = 0;
        return failed_ ? E_FAIL : S_OK;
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
    HRESULT CreateVideoFrame(int32_t w, int32_t h, int32_t stride, BMDPixelFormat format,
                             BMDFrameFlags flags, IDeckLinkMutableVideoFrame** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (w != width || h != height || !valid_frame_format(format, stride)) return E_INVALIDARG;
        *out = new MutableFrame(stride, format, flags);
        return S_OK;
    }
    // Frames always use emulator-owned buffers.
    HRESULT CreateVideoFrameWithBuffer(int32_t, int32_t, int32_t, BMDPixelFormat, BMDFrameFlags,
                                       IDeckLinkVideoBuffer*, IDeckLinkMutableVideoFrame**) override
    {
        return E_NOTIMPL;
    }
    HRESULT RowBytesForPixelFormat(BMDPixelFormat format, int32_t w, int32_t* out) override
    {
        if (!out) return E_POINTER;
        if (w != width) return E_INVALIDARG;
        switch (format) {
        case bmdFormat8BitYUV: *out = row_bytes; return S_OK;
        case bmdFormat10BitYUV: *out = ((width + 47) / 48) * 128; return S_OK;
        default: return E_INVALIDARG;
        }
    }
    HRESULT CreateAncillaryData(BMDPixelFormat, IDeckLinkVideoFrameAncillary**) override { return E_NOTIMPL; }

    HRESULT DisplayVideoFrameSync(IDeckLinkVideoFrame* frame) override
    {
        if (!frame) return E_INVALIDARG;
        const auto adapted = adopt(frame);
        return DisplayVideoFrameSync(adapted.get());
    }
    HRESULT ScheduleVideoFrame(IDeckLinkVideoFrame* frame, BMDTimeValue time,
                               BMDTimeValue duration, BMDTimeScale scale) override
    {
        if (!frame) return E_INVALIDARG;
        const auto adapted = adopt(frame);
        return ScheduleVideoFrame(adapted.get(), time, duration, scale);
    }
    HRESULT SetScheduledFrameCompletionCallback(IDeckLinkVideoOutputCallback* callback) override
    {
        if (!callback) return SetScheduledFrameCompletionCallback(static_cast<IDeckLinkVideoOutputCallback_v14_2_1*>(nullptr));
        const OwnedCom<IDeckLinkVideoOutputCallback_v14_2_1> adapter(new CompletionAdapter(callback));
        return SetScheduledFrameCompletionCallback(adapter.get());
    }

    HRESULT DisplayVideoFrameSync(Frame* frame) override
    {
        if (!valid_frame(frame)) {
            if (frame) std::fprintf(stderr, "Virtual DeckLink: synchronous frame rejected: %ldx%ld stride=%ld format=%08x\n",
                                    frame->GetWidth(), frame->GetHeight(), frame->GetRowBytes(), frame->GetPixelFormat());
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        if (!sink_ || stopping_ || failed_) return E_FAIL;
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
        if (!sink_ || stopping_ || failed_ || video_count_ >= 120) return E_FAIL;
        const auto period = rate_.time(1);
        const auto supplied_period = rescale(duration, scale, ns_per_second);
        if (duration <= 0 || supplied_period < period - 1 || supplied_period > period + 1) return E_INVALIDARG;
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
        if (!audio_enabled_ || !sink_ || stopping_ || failed_) return E_FAIL;
        if (discard_audio_) {
            if (written) *written = count;
            return S_OK;
        }
        const auto pcm = stereo_pcm(buffer, count, audio_channels_, audio_type_);
        std::lock_guard sink_lock(sink_mutex_);
        emu_sink_audio(sink_, next_recorded_sample_, reinterpret_cast<const uint8_t*>(pcm.data()), count);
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
        if (!audio_enabled_ || !sink_ || stopping_ || failed_ ||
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
        if (!sink_ || running_ || stopping_ || failed_) return E_FAIL;
        {
            std::lock_guard sink_lock(sink_mutex_);
            // Each scheduled playback has a fresh stream clock, while the IPC
            // timeline continues for as long as video output remains enabled.
            const auto video_end = static_cast<__int128>(rate_.time(next_recorded_frame_));
            const auto audio_end = static_cast<__int128>(next_recorded_sample_) * ns_per_second / sample_rate;
            playback_base_ns_ = bounded_time(std::max(video_end, audio_end));
            playback_base_sample_ = std::max<uint64_t>(rate_.time(next_recorded_frame_, sample_rate), next_recorded_sample_);
            sink_shift_ = 0;
        }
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
                packet.key() = packet_deadline(item.source_time, rate_.time(1), video_clock_);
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
        if (!sink_) return E_FAIL;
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
        const auto tail = time == 0 ? 0 : std::min(rate_.time(1), std::numeric_limits<int64_t>::max() - requested);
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
        if (!sink_) return E_FAIL;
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
    HRESULT GetFrameCompletionReferenceTimestamp(IDeckLinkVideoFrame* frame, BMDTimeScale scale,
                                                  BMDTimeValue* time) override
    {
        if (!frame || !time) return E_POINTER;
        const auto id = identity(frame);
        const auto& completion = completing_frame;
        if (completion.output != this || !completion.host || completion.host != id.get()) return E_FAIL;
        if (scale <= 0) return E_INVALIDARG;
        *time = rescale(completion.time, ns_per_second, scale);
        return S_OK;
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
                std::lock_guard sink_lock(sink_mutex_);
                const auto video_end = static_cast<__int128>(rate_.time(next_recorded_frame_));
                const auto audio_end = static_cast<__int128>(next_recorded_sample_) * ns_per_second / sample_rate;
                const auto file_end = std::max(video_end, audio_end) - playback_base_ns_;
                sink_shift_ = std::max(sink_shift_,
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
        std::lock_guard lock(sink_mutex_);
        const auto position = std::max<__int128>(0, static_cast<__int128>(relative) - sink_shift_) + playback_base_ns_;
        const auto slot = static_cast<uint64_t>(
            (position * rate_.numerator + int64_t{rate_.denominator} * ns_per_second / 2) / (int64_t{rate_.denominator} * ns_per_second));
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
        emu_sink_video(sink_, next, bytes, stride);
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
        // On an output error, unblock applications waiting on completion callbacks.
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
        std::lock_guard lock(sink_mutex_);
        const auto start = audio_sample_at(relative - sink_shift_);
        auto count = item.audio.size() / sample_bytes;
        if (audio_end >= 0) {
            const auto remaining = std::max<int64_t>(0, audio_sample_at(audio_end - origin_ - sink_shift_) - start);
            count = std::min(count, static_cast<size_t>(remaining));
        }
        const auto skip = start < 0 ? std::min<size_t>(static_cast<size_t>(-start), count) : 0;
        if (skip == count) return true;
        const auto first = playback_base_sample_ +
                           static_cast<uint64_t>(std::max<int64_t>(start, 0));
        emu_sink_audio(sink_, first, item.audio.data() + skip * sample_bytes, count - skip);
        next_recorded_sample_ = std::max(next_recorded_sample_, first + count - skip);
        return true;
    }

    VideoStatus& status_;
    std::mutex mutex_;
    std::mutex sink_mutex_;
    std::condition_variable changed_;
    std::thread worker_;
    std::multimap<int64_t, Scheduled> queue_;
    std::shared_ptr<IDeckLinkVideoOutputCallback_v14_2_1> callback_;
    Sink* sink_ = nullptr;
    std::vector<uint8_t> converted_frame_;
    FrameRate rate_;
    int64_t epoch_ = 0;
    int64_t origin_ = 0;
    PacketClock video_clock_;
    PacketClock audio_clock_;
    __int128 shared_offset_ = 0;
    bool has_shared_offset_ = false;
    int64_t cutoff_ = -1;
    int64_t audio_cutoff_ = -1;
    int64_t sink_shift_ = 0;
    int64_t playback_base_ns_ = 0;
    uint64_t playback_base_sample_ = 0;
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

IDeckLinkOutput* current_output(IDeckLinkOutput_v14_2_1* object)
{
    return static_cast<Output*>(object);
}
