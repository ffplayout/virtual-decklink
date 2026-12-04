#include "common.hpp"

#include <array>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace {

// Serves both frame generations: v14.2.1 hosts read the bytes from the frame,
// current hosts query IDeckLinkVideoBuffer.
class InputFrame final : public IDeckLinkVideoInputFrame_v14_2_1,
                         public IDeckLinkVideoInputFrame,
                         public IDeckLinkVideoBuffer {
public:
    InputFrame(int64_t index, int64_t hardware_ns, FrameRate rate)
        : rate_(rate), index_(index), hardware_ns_(hardware_ns), data_(new uint8_t[size_t{row_bytes} * height])
    {
        emu_test_video(data_.get());
    }

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (same_id(iid, unknown_id) || same_id(iid, IID_IDeckLinkVideoInputFrame))
            *out = static_cast<IDeckLinkVideoInputFrame*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoFrame)) *out = static_cast<IDeckLinkVideoFrame*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoBuffer)) *out = static_cast<IDeckLinkVideoBuffer*>(this);
        else if (same_id(iid, IID_IDeckLinkVideoInputFrame_v14_2_1))
            *out = static_cast<IDeckLinkVideoInputFrame_v14_2_1*>(this);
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
        *size = size_t{row_bytes} * height;
        return S_OK;
    }
    HRESULT StartAccess(BMDBufferAccessFlags) override { return S_OK; }
    HRESULT EndAccess(BMDBufferAccessFlags) override { return S_OK; }
    long GetWidth() override { return width; }
    long GetHeight() override { return height; }
    long GetRowBytes() override { return row_bytes; }
    BMDPixelFormat GetPixelFormat() override { return bmdFormat8BitYUV; }
    BMDFrameFlags GetFlags() override { return bmdFrameFlagDefault; }
    HRESULT GetBytes(void** out) override
    {
        if (!out) return E_POINTER;
        *out = data_.get();
        return S_OK;
    }
    HRESULT GetTimecode(BMDTimecodeFormat, IDeckLinkTimecode**) override { return E_NOTIMPL; }
    HRESULT GetAncillaryData(IDeckLinkVideoFrameAncillary**) override { return E_NOTIMPL; }
    HRESULT GetStreamTime(BMDTimeValue* time, BMDTimeValue* duration, BMDTimeScale scale) override
    {
        if (!time || !duration) return E_POINTER;
        if (scale <= 0) return E_INVALIDARG;
        *time = rate_.time(index_, scale);
        *duration = rate_.time(index_ + 1, scale) - *time;
        return S_OK;
    }
    HRESULT GetHardwareReferenceTimestamp(BMDTimeScale scale, BMDTimeValue* time,
                                          BMDTimeValue* duration) override
    {
        if (!time || !duration) return E_POINTER;
        if (scale <= 0) return E_INVALIDARG;
        *time = rescale(hardware_ns_, ns_per_second, scale);
        *duration = rate_.time(index_ + 1, scale) - rate_.time(index_, scale);
        return S_OK;
    }

private:
    ~InputFrame() = default;

    std::atomic<ULONG> refs_{1};
    FrameRate rate_;
    int64_t index_;
    int64_t hardware_ns_;
    std::unique_ptr<uint8_t[]> data_; // fully overwritten by emu_test_video
};

class AudioPacket final : public Com<IDeckLinkAudioInputPacket> {
public:
    AudioPacket(int64_t index, FrameRate rate)
        : first_(rate.time(index, sample_rate)),
          data_((rate.time(index + 1, sample_rate) - first_) * 2)
    {
        emu_test_audio(data_.data(), data_.size() / 2, first_);
    }
    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkAudioInputPacket);
    }
    long GetSampleFrameCount() override { return data_.size() / 2; }
    HRESULT GetBytes(void** out) override
    {
        if (!out) return E_POINTER;
        *out = data_.data();
        return S_OK;
    }
    HRESULT GetPacketTime(BMDTimeValue* time, BMDTimeScale scale) override
    {
        if (!time) return E_POINTER;
        if (scale <= 0) return E_INVALIDARG;
        *time = rescale(first_, sample_rate, scale);
        return S_OK;
    }

private:
    int64_t first_;
    std::vector<int16_t> data_;
};

class Input final : public DeviceInterface<IDeckLinkInput_v14_2_1, IDeckLinkInput_v10_11, IDeckLinkInput_v11_5_1,
                                           IDeckLinkInput> {
public:
    Input(IDeckLink* device, VideoStatus& status) : DeviceInterface(device), status_(status) {}
    ~Input() override { StopStreams(); }

    HRESULT DoesSupportVideoMode(BMDVideoConnection connection, BMDDisplayMode mode,
                                 BMDPixelFormat format, BMDVideoInputConversionMode conversion,
                                 BMDSupportedVideoModeFlags, BMDDisplayMode* actual, bool* supported) override
    {
        return supports_mode(connection, mode, conversion == bmdNoVideoInputConversion ? format : static_cast<BMDPixelFormat>(-1),
                             actual, supported);
    }
    HRESULT DoesSupportVideoMode(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags,
                                 BMDDisplayModeSupport_v10_11* result, IDeckLinkDisplayMode** actual) override
    {
        return supports_legacy_mode(mode, format, result, actual);
    }
    HRESULT GetDisplayMode(BMDDisplayMode mode, IDeckLinkDisplayMode** out) override
    {
        return get_mode(mode, out);
    }
    HRESULT GetDisplayModeIterator(IDeckLinkDisplayModeIterator** out) override
    {
        return mode_iterator(out);
    }
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback_v14_2_1*) override { return E_NOTIMPL; }
    HRESULT SetScreenPreviewCallback(IDeckLinkScreenPreviewCallback*) override { return E_NOTIMPL; }

    HRESULT EnableVideoInput(BMDDisplayMode mode, BMDPixelFormat format, BMDVideoInputFlags flags) override
    {
        if (!find_mode(mode) || format != bmdFormat8BitYUV || flags != bmdVideoInputFlagDefault)
            return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (worker_.joinable() || stopping_) return E_FAIL;
        if (status_.input_mode != mode) next_index_ = 0;
        rate_ = find_mode(mode)->rate;
        status_.input_mode = mode;
        video_ = true;
        status_.input_enabled = true;
        return S_OK;
    }
    // Frames are always emulator-owned, so an allocator provider is ignored.
    HRESULT EnableVideoInputWithAllocatorProvider(BMDDisplayMode mode, BMDPixelFormat format,
                                                  BMDVideoInputFlags flags,
                                                  IDeckLinkVideoBufferAllocatorProvider*) override
    {
        return EnableVideoInput(mode, format, flags);
    }
    HRESULT DisableVideoInput() override
    {
        std::lock_guard lock(mutex_);
        video_ = false;
        status_.input_enabled = false;
        return S_OK;
    }
    HRESULT GetAvailableVideoFrameCount(uint32_t* count) override { return empty_count(count); }
    // Frames are delivered directly by callback using emulator-owned buffers.
    HRESULT SetVideoInputFrameMemoryAllocator(IDeckLinkMemoryAllocator_v14_2_1*) override { return S_OK; }
    HRESULT EnableAudioInput(BMDAudioSampleRate rate, BMDAudioSampleType type, uint32_t channels) override
    {
        if (!audio_format(rate, type, channels)) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        audio_ = true;
        return S_OK;
    }
    HRESULT DisableAudioInput() override
    {
        std::lock_guard lock(mutex_);
        audio_ = false;
        return S_OK;
    }
    HRESULT GetAvailableAudioSampleFrameCount(uint32_t* count) override { return empty_count(count); }

    HRESULT StartStreams() override
    {
        std::lock_guard lock(mutex_);
        if (!callback_ || (!video_ && !audio_) || stopping_ || worker_.joinable()) return E_FAIL;
        stop_ = false;
        try {
            // A paused stream resumes at its next frame; stream time is not reset.
            worker_ = std::thread(&Input::run, this, emu_clock_ns() - rate_.deadline(next_index_), next_index_);
        } catch (const std::system_error&) {
            return E_FAIL;
        }
        return S_OK;
    }
    HRESULT StopStreams() override { return halt(true); }
    HRESULT PauseStreams() override { return halt(false); }
    HRESULT halt(bool reset)
    {
        std::unique_lock lock(mutex_);
        if (stopping_ || worker_.get_id() == std::this_thread::get_id()) return E_FAIL;
        if (reset) next_index_ = 0;
        if (!worker_.joinable()) return S_OK;
        stopping_ = true;
        stop_ = true;
        changed_.notify_all();
        lock.unlock();
        worker_.join();
        lock.lock();
        stopping_ = false;
        if (reset) next_index_ = 0;
        return S_OK;
    }
    HRESULT FlushStreams() override { return S_OK; }
    HRESULT SetCallback(IDeckLinkInputCallback_v14_2_1* callback) override
    {
        return set_callback(callback);
    }
    HRESULT SetCallback(IDeckLinkInputCallback* callback) override
    {
        return set_callback(callback);
    }
    HRESULT SetCallback(IDeckLinkInputCallback_v11_5_1* callback) override
    {
        return set_callback(callback);
    }
    HRESULT GetHardwareReferenceClock(BMDTimeScale scale, BMDTimeValue* time,
                                      BMDTimeValue* phase, BMDTimeValue* ticks) override
    {
        std::lock_guard lock(mutex_);
        return clock_time(scale, time, phase, ticks, rate_);
    }

private:
    using FrameCallback = std::function<void(InputFrame*, AudioPacket*)>;

    template<class Callback>
    HRESULT set_callback(Callback* callback)
    {
        std::shared_ptr<FrameCallback> replacement;
        if (callback) {
            try {
                replacement = std::make_shared<FrameCallback>(
                    [callback = retain(callback)](InputFrame* frame, AudioPacket* audio) {
                        callback->VideoInputFrameArrived(frame, audio);
                    });
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
        }
        std::lock_guard lock(mutex_);
        callback_.swap(replacement);
        return S_OK;
    }

    static HRESULT empty_count(uint32_t* count)
    {
        if (!count) return E_POINTER;
        *count = 0;
        return S_OK;
    }

    void run(int64_t epoch, int64_t index)
    {
        std::unique_lock lock(mutex_);
        while (!stop_) {
            const auto deadline = epoch + rate_.deadline(index);
            const auto wait = deadline - emu_clock_ns();
            if (wait > 0) {
                changed_.wait_for(lock, std::chrono::nanoseconds(wait));
                continue;
            }

            // If the consumer stalls, keep elapsed stream time aligned with the clock.
            index = rate_.frame_at(emu_clock_ns() - epoch);
            {
                auto callback = callback_;
                const auto video = video_;
                const auto audio = audio_;
                lock.unlock();
                if (callback && (video || audio)) {
                    try {
                        OwnedCom<InputFrame> frame(video ? new InputFrame(index, epoch + rate_.deadline(index), rate_) : nullptr);
                        OwnedCom<AudioPacket> packet(audio ? new AudioPacket(index, rate_) : nullptr);
                        (*callback)(frame.get(), packet.get());
                    } catch (const std::bad_alloc&) {
                        // Skip this frame; the next tick tries again.
                    }
                }
            }
            lock.lock();
            ++index;
            next_index_ = index;
        }
    }

    VideoStatus& status_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread worker_;
    std::shared_ptr<FrameCallback> callback_;
    bool video_ = false;
    bool audio_ = false;
    bool stop_ = false;
    bool stopping_ = false;
    int64_t next_index_ = 0;
    FrameRate rate_;
};

} // namespace

IDeckLinkInput_v14_2_1* make_input(IDeckLink* device, VideoStatus& status) { return new Input(device, status); }
void destroy_input(IDeckLinkInput_v14_2_1* object) { delete static_cast<Input*>(object); }

IDeckLinkInput_v10_11* legacy_input(IDeckLinkInput_v14_2_1* object)
{
    return static_cast<Input*>(object);
}

IDeckLinkInput_v11_5_1* input_v11_5_1(IDeckLinkInput_v14_2_1* object)
{
    return static_cast<Input*>(object);
}

IDeckLinkInput* current_input(IDeckLinkInput_v14_2_1* object)
{
    return static_cast<Input*>(object);
}
