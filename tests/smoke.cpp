#include "common.hpp"
#include "../ipc/ipc.hpp"

#include <array>
#include <thread>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <string_view>
#include <vector>

namespace {

void require(bool ok, const char* message)
{
    if (ok) return;
    std::cerr << message << '\n';
    std::abort();
}

class Capture final : public Com<IDeckLinkInputCallback_v14_2_1> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkInputCallback_v14_2_1);
    }
    HRESULT VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode*,
                                    BMDDetectedVideoInputFormatFlags) override { return S_OK; }
    HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame_v14_2_1* frame,
                                   IDeckLinkAudioInputPacket* audio) override
    {
        require(frame && audio, "capture must receive video and audio");
        void* picture = nullptr;
        void* samples = nullptr;
        BMDTimeValue video_time, duration, audio_time;
        require(frame->GetWidth() == width && frame->GetHeight() == height &&
                frame->GetRowBytes() == row_bytes && frame->GetPixelFormat() == bmdFormat8BitYUV,
                "unexpected capture video format");
        require(frame->GetBytes(&picture) == S_OK && picture, "capture video buffer missing");
        auto* bytes = static_cast<const uint8_t*>(picture);
        require(bytes[1] == 180 && bytes[row_bytes - 1] == 16, "capture color bars missing");
        const auto* clock = bytes + (height * 2 / 3) * row_bytes;
        const std::string_view region(reinterpret_cast<const char*>(clock), 42 * row_bytes);
        const auto hash = std::hash<std::string_view>{}(region);
        require(audio->GetSampleFrameCount() == samples_per_frame &&
                audio->GetBytes(&samples) == S_OK && samples, "capture audio buffer missing");
        auto* pcm = static_cast<const int16_t*>(samples);
        require(pcm[24] == 8192 && pcm[25] == 8192 && pcm[96] == 0, "capture tone differs from 1 kHz stereo");
        require(frame->GetStreamTime(&video_time, &duration, sample_rate) == S_OK &&
                audio->GetPacketTime(&audio_time, sample_rate) == S_OK &&
                video_time == audio_time && duration == samples_per_frame, "capture A/V timestamps differ");

        std::lock_guard lock(mutex);
        require(video_time > last, "capture timestamps must increase");
        last = video_time;
        if (captured == 0) first_clock = hash;
        else if (hash != first_clock) clock_changed = true;
        ++captured;
        changed.notify_all();
        return S_OK;
    }

    std::mutex mutex;
    std::condition_variable changed;
    int captured = 0;
    size_t first_clock = 0;
    bool clock_changed = false;
    BMDTimeValue last = -1;
};

class Playout final : public Com<IDeckLinkVideoOutputCallback_v14_2_1> {
public:
    explicit Playout(IDeckLinkOutput_v14_2_1* output, BMDTimeValue first_time = 0,
                     int refill_count = 0)
        : output_(output), next_time_(first_time), refill_count_(refill_count) {}

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkVideoOutputCallback_v14_2_1);
    }
    HRESULT ScheduledFrameCompleted(IDeckLinkVideoFrame_v14_2_1* frame,
                                    BMDOutputFrameCompletionResult result) override
    {
        require(frame && result == bmdOutputFrameCompleted, "scheduled frame did not complete");
        BMDTimeValue timestamp = -1;
        require(output_->GetFrameCompletionReferenceTimestamp(frame, 1000000000, &timestamp) == S_OK
                && timestamp >= 0, "missing scheduled frame completion timestamp");
        if (refill_count_ > 0) {
            require(output_->ScheduleVideoFrame(frame, next_time_, 1, 24) == S_OK,
                    "could not refill playback from completion callback");
            ++next_time_;
            --refill_count_;
        }
        ++completed;
        return S_OK;
    }
    HRESULT ScheduledPlaybackHasStopped() override { ++stopped; return S_OK; }
    std::atomic<int> completed{0};
    std::atomic<int> stopped{0};

private:
    IDeckLinkOutput_v14_2_1* output_;
    BMDTimeValue next_time_;
    int refill_count_;
};

// Stands in for a viewer: attaches to the output's shared memory, which stays
// mapped after the output is disabled.
class Viewer {
public:
    Viewer() : reader_(vdl::ipc::Reader::open(vdl::ipc::configured_name()))
    {
        require(reader_ != nullptr, "viewer could not attach to the output");
        reader_->heartbeat();
    }
    uint64_t frames() const { return reader_->video_published(); }
    uint64_t samples() const { return reader_->audio_written(); }
    std::vector<uint8_t> last_frame()
    {
        std::vector<uint8_t> data(vdl::ipc::video_frame_bytes);
        uint64_t next = 0;
        require(reader_->read_video(data.data(), &next), "viewer could not read the newest frame");
        return data;
    }
    std::vector<int16_t> audio()
    {
        std::vector<int16_t> data(samples() * 2);
        uint64_t position = 0;
        require(reader_->read_audio(&position, data.data(), samples()) == samples(), "viewer could not read audio");
        return data;
    }

private:
    std::unique_ptr<vdl::ipc::Reader> reader_;
};

template<class T>
OwnedCom<T> interface(IDeckLink* device, REFIID iid)
{
    void* ptr = nullptr;
    require(device->QueryInterface(iid, &ptr) == S_OK && ptr, "SDK interface unavailable");
    return OwnedCom<T>(static_cast<T*>(ptr));
}

} // namespace

int main()
{
    const auto ipc_name = "/vdl-smoke-" + std::to_string(getpid());
    require(setenv("DECKLINK_EMU_IPC", ipc_name.c_str(), 1) == 0, "could not set shared memory name");
    OwnedCom<IDeckLinkIterator> iterator(CreateDeckLinkIteratorInstance());
    require(bool(iterator), "could not create device iterator");
    IDeckLink* raw = nullptr;
    require(iterator->Next(&raw) == S_OK && raw, "virtual device missing");
    OwnedCom<IDeckLink> device(raw);
    require(iterator->Next(&raw) == S_FALSE && !raw, "expected exactly one device");
    const auto input = interface<IDeckLinkInput_v14_2_1>(device.get(), IID_IDeckLinkInput_v14_2_1);
    const auto output = interface<IDeckLinkOutput_v14_2_1>(device.get(), IID_IDeckLinkOutput_v14_2_1);
    const auto status = interface<IDeckLinkStatus_v15_3_1>(device.get(), IID_IDeckLinkStatus_v15_3_1);
    int64_t busy = -1;
    require(status->GetInt(bmdDeckLinkStatusBusy, &busy) == S_OK && busy == 0, "new device must be idle");
    OwnedCom<Capture> capture(new Capture);
    OwnedCom<Playout> playout(new Playout(output.get()));

    require(input->SetCallback(capture.get()) == S_OK &&
            input->EnableVideoInput(bmdModeHD1080p25, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK &&
            input->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2) == S_OK &&
            input->StartStreams() == S_OK, "could not start capture");
    require(output->EnableVideoOutput(bmdModeHD1080p25, bmdVideoOutputFlagDefault) == S_OK &&
            output->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2,
                                      bmdAudioOutputStreamTimestamped) == S_OK &&
            output->SetScheduledFrameCompletionCallback(playout.get()) == S_OK, "could not enable playout");
    Viewer viewer;

    require(status->GetInt(bmdDeckLinkStatusBusy, &busy) == S_OK &&
            busy == (bmdDeviceCaptureBusy | bmdDevicePlaybackBusy), "device must report both active directions");
    IDeckLinkMutableVideoFrame_v14_2_1* raw_frame = nullptr;
    constexpr int stride = row_bytes + 32;
    require(output->CreateVideoFrame(width, height, stride, bmdFormat8BitYUV,
                                     bmdFrameFlagDefault, &raw_frame) == S_OK, "could not allocate playout frame");
    OwnedCom<IDeckLinkMutableVideoFrame_v14_2_1> frame(raw_frame);
    void* pixels = nullptr;
    require(frame->GetBytes(&pixels) == S_OK && pixels, "could not access playout frame");
    std::memset(pixels, 0x5a, stride * height);
    std::array<int16_t, samples_per_frame * 2> pcm{};
    pcm.fill(1234);
    for (const int slot : {0, 2}) {
        require(output->ScheduleVideoFrame(frame.get(), slot, 1, fps) == S_OK, "could not schedule frame");
        constexpr auto half = samples_per_frame / 2;
        for (const int offset : {0, half}) {
            uint32_t written = 0;
            require(output->ScheduleAudioSamples(pcm.data() + 2 * offset, half,
                                                 slot * samples_per_frame + offset,
                                                 sample_rate, &written) == S_OK && written == half,
                    "could not schedule audio");
        }
    }
    require(output->StartScheduledPlayback(0, fps, 1.0) == S_OK &&
            output->StopScheduledPlayback(2, nullptr, fps) == S_OK &&
            output->DisableVideoOutput() == S_OK, "could not record scheduled output");
    require(playout->completed == 2 && playout->stopped == 1, "incorrect output callback counts");

    {
        std::unique_lock lock(capture->mutex);
        require(capture->changed.wait_for(lock, std::chrono::seconds(2),
                                         [&] { return capture->captured >= 3; }),
                "timed out waiting for capture during playout");
    }
    require(input->StopStreams() == S_OK && input->SetCallback(nullptr) == S_OK, "could not stop capture");
    require(capture->clock_changed, "capture clock must update between frames");

    require(viewer.frames() == 3 && viewer.samples() == 3 * samples_per_frame,
            "incorrect published frame and sample counts");
    require(viewer.last_frame()[0] == 0x5a, "incorrect published video");
    const auto played = viewer.audio();
    require(played[0] == 1234 && played[2 * samples_per_frame] == 0 && played[4 * samples_per_frame] == 1234,
            "incorrect published audio or gap fill");
    require(output->SetScheduledFrameCompletionCallback(nullptr) == S_OK &&
            output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputVANC) == S_OK,
            "could not enable 1080p24 playout");
    Viewer v210_viewer;
    require(output->DisableAudioOutput() == S_OK &&
            output->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, 16,
                                      bmdAudioOutputStreamContinuousDontResample) == S_OK,
            "could not enable continuous multichannel audio");
    constexpr int v210_stride = 5120;
    raw_frame = nullptr;
    require(output->CreateVideoFrame(width, height, v210_stride, bmdFormat10BitYUV,
                                     bmdFrameFlagDefault, &raw_frame) == S_OK,
            "could not allocate v210 frame");
    frame.reset(raw_frame);
    require(frame->GetBytes(&pixels) == S_OK && pixels, "could not access v210 frame");
    // The first three 10-bit components represent U, Y and V.
    constexpr auto packed = (16u << 2) | (32u << 12) | (48u << 22);
    const auto packed_bytes = std::array<uint8_t, 4>{
        static_cast<uint8_t>(packed), static_cast<uint8_t>(packed >> 8),
        static_cast<uint8_t>(packed >> 16), static_cast<uint8_t>(packed >> 24)
    };
    std::memcpy(pixels, packed_bytes.data(), packed_bytes.size());
    std::array<int32_t, 16> multichannel{};
    multichannel[0] = 1234 << 16;
    multichannel[1] = -2345 * 65536;
    uint32_t accepted = 0;
    require(output->ScheduleAudioSamples(multichannel.data(), 1, 0, 0, &accepted) == S_OK &&
            accepted == 1, "could not schedule continuous multichannel audio");
    require(output->ScheduleVideoFrame(frame.get(), 5, 1, 24) == S_OK &&
            output->StartScheduledPlayback(5, 24, 1.0) == S_OK &&
            output->StopScheduledPlayback(6, nullptr, 24) == S_OK &&
            output->DisableVideoOutput() == S_OK, "could not record 1080p24 v210 frame");
    const auto converted = v210_viewer.last_frame();
    require(v210_viewer.frames() == 1 && converted[0] == 16 && converted[1] == 32 && converted[2] == 48,
            "incorrect v210-to-UYVY conversion");
    const auto stereo = v210_viewer.audio();
    require(stereo.size() == 2 && stereo[0] == 1234 && stereo[1] == -2345, "incorrect stereo PCM conversion");

    require(output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputFlagDefault) == S_OK &&
            output->DisableAudioOutput() == S_OK &&
            output->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2,
                                      bmdAudioOutputStreamTimestamped) == S_OK,
            "could not enable clock regression output");
    Viewer clock_viewer;
    constexpr int64_t resolve_video_time = 13195233548831;
    constexpr int64_t distant_audio_time = 4294967296000;
    require(output->ScheduleVideoFrame(frame.get(), resolve_video_time, 1, 24) == S_OK &&
            output->ScheduleAudioSamples(pcm.data(), samples_per_frame, distant_audio_time,
                                         sample_rate, nullptr) == S_OK &&
            output->ScheduleVideoFrame(frame.get(), resolve_video_time + 1, 1, 24) == S_OK &&
            output->ScheduleAudioSamples(pcm.data(), samples_per_frame, distant_audio_time + 2000,
                                         sample_rate, nullptr) == S_OK &&
            output->StartScheduledPlayback(0, 24, 1.0) == S_OK &&
            output->StopScheduledPlayback(2, nullptr, 24) == S_OK &&
            output->DisableVideoOutput() == S_OK, "could not play frames on differing clock origins");
    const auto clock_audio = clock_viewer.audio();
    require(clock_viewer.frames() == 2 && clock_audio.size() == 2 * (2000 + samples_per_frame) &&
            clock_audio[0] == 1234 && clock_audio[2 * 2000] == 1234,
            "out-of-range timestamps must preserve video and audio cadence");

    require(output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputFlagDefault) == S_OK &&
            output->StartScheduledPlayback(0, 24, 1.0) == S_OK, "could not start idle regression playback");
    Viewer idle_viewer;
    std::this_thread::sleep_for(std::chrono::milliseconds(170));
    require(output->ScheduleVideoFrame(frame.get(), resolve_video_time, 1, 24) == S_OK &&
            output->ScheduleVideoFrame(frame.get(), resolve_video_time + 1, 1, 24) == S_OK &&
            output->StopScheduledPlayback(10, nullptr, 24) == S_OK &&
            output->DisableVideoOutput() == S_OK, "could not play frames after idle");
    require(idle_viewer.frames() == 2,
            "starting after idle must not write leading black frames");

    require(setenv("VIRTUAL_DECKLINK_VIDEO_ONLY", "1", 1) == 0 &&
            output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputFlagDefault) == S_OK &&
            output->DisableAudioOutput() == S_OK &&
            output->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2,
                                      bmdAudioOutputStreamTimestamped) == S_OK,
            "could not configure video-only diagnosis");
    Viewer video_only_viewer;
    accepted = 0;
    require(output->ScheduleAudioSamples(pcm.data(), samples_per_frame, 0, sample_rate, &accepted) == S_OK &&
            accepted == samples_per_frame &&
            output->WriteAudioSamplesSync(pcm.data(), samples_per_frame, nullptr) == S_OK &&
            output->ScheduleVideoFrame(frame.get(), 0, 1, 24) == S_OK &&
            output->StartScheduledPlayback(0, 24, 1.0) == S_OK &&
            output->StopScheduledPlayback(1, nullptr, 24) == S_OK &&
            output->DisableVideoOutput() == S_OK && unsetenv("VIRTUAL_DECKLINK_VIDEO_ONLY") == 0,
            "video-only output did not accept both audio paths");
    require(video_only_viewer.frames() == 1 && video_only_viewer.samples() == 0,
            "video-only diagnosis must record video without audio");

    constexpr int initial_frames = 8;
    constexpr int total_frames = 24;
    const auto resolve_output = interface<IDeckLinkOutput_v11_4>(device.get(), IID_IDeckLinkOutput_v11_4);
    OwnedCom<Playout> refilling(new Playout(output.get(), resolve_video_time + initial_frames,
                                            total_frames - initial_frames));
    require(resolve_output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputFlagDefault) == S_OK &&
            resolve_output->SetScheduledFrameCompletionCallback(refilling.get()) == S_OK,
            "could not configure completion-driven playback");
    Viewer refill_viewer;
    for (int i = 0; i < initial_frames; ++i) {
        require(resolve_output->ScheduleVideoFrame(frame.get(), resolve_video_time + i, 1, 24) == S_OK,
                "could not schedule initial video frames");
    }
    require(resolve_output->StartScheduledPlayback(0, 24, 1.0) == S_OK,
            "could not start completion-driven playback");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (refilling->completed < total_frames && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(refilling->completed == total_frames &&
            resolve_output->StopScheduledPlayback(0, nullptr, 0) == S_OK &&
            resolve_output->DisableVideoOutput() == S_OK &&
            resolve_output->SetScheduledFrameCompletionCallback(nullptr) == S_OK,
            "completion-driven playback stalled");
    require(refilling->stopped == 1 &&
            refill_viewer.frames() == total_frames,
            "completion-driven playback must record every refilled frame");

    require(output->EnableVideoOutput(bmdModeHD1080p24, bmdVideoOutputFlagDefault) == S_OK &&
            output->ScheduleVideoFrame(frame.get(), 600, 1, 24) == S_OK &&
            output->StartScheduledPlayback(0, 24, 1.0) == S_OK, "could not start distant-frame playback");
    const auto stop_start = std::chrono::steady_clock::now();
    require(output->StopScheduledPlayback(600, nullptr, 24) == E_INVALIDARG &&
            std::chrono::steady_clock::now() - stop_start < std::chrono::seconds(1) &&
            output->DisableVideoOutput() == S_OK, "distant stop must not block");

    std::cout << "Full-duplex DeckLink SDK smoke test passed\n";
}
