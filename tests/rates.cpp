#include "common.hpp"
#include "../ipc/ipc.hpp"

#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {
void require(bool ok, const char* message)
{
    if (!ok) { std::fprintf(stderr, "%s\n", message); std::abort(); }
}
template<class T> OwnedCom<T> query(IDeckLink* device, REFIID iid)
{
    void* out = nullptr;
    require(device->QueryInterface(iid, &out) == S_OK && out, "missing interface");
    return OwnedCom<T>(static_cast<T*>(out));
}
class Capture final : public Com<IDeckLinkInputCallback_v14_2_1> {
public:
    explicit Capture(FrameRate rate) : rate_(rate) {}
    HRESULT QueryInterface(REFIID iid, void** out) override { return query(iid, out, IID_IDeckLinkInputCallback_v14_2_1); }
    HRESULT VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode*, BMDDetectedVideoInputFormatFlags) override { return S_OK; }
    HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame_v14_2_1* video, IDeckLinkAudioInputPacket* audio) override
    {
        require(video && audio, "missing capture A/V");
        BMDTimeValue time = -1, duration = -1, sample = -1;
        require(video->GetStreamTime(&time, &duration, rate_.numerator) == S_OK &&
                duration == rate_.denominator && time % duration == 0, "capture must use exact rational timestamps");
        const auto index = time / duration;
        const auto first = rate_.time(index, sample_rate);
        const auto count = rate_.time(index + 1, sample_rate) - first;
        require(audio->GetPacketTime(&sample, sample_rate) == S_OK && sample == first &&
                audio->GetSampleFrameCount() == count, "fractional capture audio count/time mismatch");
        void* bytes = nullptr;
        require(audio->GetBytes(&bytes) == S_OK && bytes, "missing audio bytes");
        std::vector<int16_t> expected(count * 2);
        emu_test_audio(expected.data(), count, first);
        require(std::memcmp(expected.data(), bytes, expected.size() * sizeof(int16_t)) == 0,
                "tone must retain absolute sample phase across fractional video frames");
        std::lock_guard lock(mutex);
        require(index > last, "capture frame index must advance");
        last = index;
        ++frames;
        changed.notify_all();
        return S_OK;
    }
    std::mutex mutex;
    std::condition_variable changed;
    int frames = 0;
    int64_t last = -1;
private:
    FrameRate rate_;
};
}

int main()
{
    const auto name = "/vdl-rates-" + std::to_string(getpid());
    setenv("DECKLINK_EMU_IPC", name.c_str(), 1);
    OwnedCom<IDeckLinkIterator> iterator(CreateDeckLinkIteratorInstance());
    IDeckLink* raw = nullptr;
    require(iterator && iterator->Next(&raw) == S_OK, "device unavailable");
    OwnedCom<IDeckLink> device(raw);
    auto input = query<IDeckLinkInput_v14_2_1>(device.get(), IID_IDeckLinkInput_v14_2_1);
    auto output = query<IDeckLinkOutput_v14_2_1>(device.get(), IID_IDeckLinkOutput_v14_2_1);
    auto status = query<IDeckLinkStatus>(device.get(), IID_IDeckLinkStatus);
    for (const auto& mode : video_modes) {
        for (bool is_output : {false, true}) {
            IDeckLinkDisplayModeIterator* modes = nullptr;
            require((is_output ? output->GetDisplayModeIterator(&modes) : input->GetDisplayModeIterator(&modes)) == S_OK,
                    "mode enumeration unavailable");
            OwnedCom<IDeckLinkDisplayModeIterator> owned(modes);
            bool found = false;
            IDeckLinkDisplayMode* item = nullptr;
            while (modes->Next(&item) == S_OK) {
                OwnedCom<IDeckLinkDisplayMode> value(item);
                if (value->GetDisplayMode() != mode.mode) continue;
                BMDTimeValue duration = 0; BMDTimeScale scale = 0;
                require(value->GetFrameRate(&duration, &scale) == S_OK && duration == mode.rate.denominator &&
                        scale == mode.rate.numerator, "advertised mode rate incorrect");
                found = true;
            }
            require(found, "mode missing from iterator");
        }
        bool supported = false;
        require(input->DoesSupportVideoMode(bmdVideoConnectionSDI, mode.mode, bmdFormat8BitYUV,
                    bmdNoVideoInputConversion, bmdSupportedVideoModeDefault, nullptr, &supported) == S_OK && supported,
                "input mode not supported");
        require(input->EnableVideoInput(mode.mode, bmdFormat8BitYUV, bmdVideoInputFlagDefault) == S_OK &&
                input->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2) == S_OK,
                "input mode enable failed");
        int64_t selected = 0;
        require(status->GetInt(bmdDeckLinkStatusCurrentVideoInputMode, &selected) == S_OK && selected == mode.mode,
                "status must reflect selected input mode");
        OwnedCom<Capture> capture(new Capture(mode.rate));
        require(input->SetCallback(capture.get()) == S_OK && input->StartStreams() == S_OK, "capture failed");
        {
            std::unique_lock lock(capture->mutex);
            require(capture->changed.wait_for(lock, std::chrono::seconds(3), [&] { return capture->frames >= 6; }), "capture timed out");
        }
        require(input->StopStreams() == S_OK && input->SetCallback(nullptr) == S_OK && input->DisableVideoInput() == S_OK,
                "capture shutdown failed");

        require(output->EnableVideoOutput(mode.mode, bmdVideoOutputFlagDefault) == S_OK &&
                output->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType16bitInteger, 2,
                                          bmdAudioOutputStreamTimestamped) == S_OK, "output mode enable failed");
        auto viewer = vdl::ipc::Reader::open(name);
        require(viewer && viewer->frame_rate() == mode.rate.numerator &&
                viewer->frame_rate_denominator() == mode.rate.denominator, "IPC lost rational rate");
        viewer->heartbeat();
        IDeckLinkMutableVideoFrame_v14_2_1* created = nullptr;
        require(output->CreateVideoFrame(width, height, row_bytes, bmdFormat8BitYUV, bmdFrameFlagDefault, &created) == S_OK,
                "frame allocation failed");
        OwnedCom<IDeckLinkMutableVideoFrame_v14_2_1> frame(created);
        void* pixels = nullptr; frame->GetBytes(&pixels); emu_test_video(static_cast<uint8_t*>(pixels));
        constexpr int count = 3; // deliberately not an exact fractional audio cycle
        for (int round = 0; round < 2; ++round) {
            const auto samples = mode.rate.time(count, sample_rate);
            std::vector<int16_t> pcm(samples * 2, round ? 4321 : 1234);
            for (int i = 0; i < count; ++i)
                require(output->ScheduleVideoFrame(frame.get(), int64_t{i} * mode.rate.denominator,
                            mode.rate.denominator, mode.rate.numerator) == S_OK, "rational frame schedule rejected");
            require(output->ScheduleAudioSamples(pcm.data(), samples, 0, sample_rate, nullptr) == S_OK &&
                    output->StartScheduledPlayback(0, mode.rate.numerator, 1.0) == S_OK &&
                    output->StopScheduledPlayback((count - 1) * mode.rate.denominator, nullptr, mode.rate.numerator) == S_OK,
                    "rational playback failed");
            require(viewer->video_published() == uint64_t(round + 1) * count &&
                    viewer->audio_written() == uint64_t(round + 1) * samples, "playback/restart A/V count mismatch");
        }
        require(output->DisableVideoOutput() == S_OK && output->DisableAudioOutput() == S_OK, "output shutdown failed");
        std::printf("%s capture/playout/restart passed\n", mode.name);
    }
}
