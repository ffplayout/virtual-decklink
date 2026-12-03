#include "../ipc/ipc.hpp"
#include "../bridge/media.hpp"

#include <cstdio>
#include <thread>
#include <vector>

int main(int argc, char** argv)
{
    if (argc != 2 && !(argc == 3 && std::strcmp(argv[2], "--paused") == 0)) return 2;
    auto writer = vdl::ipc::Writer::create(argv[1]);
    if (!writer) { std::perror("Create test producer"); return 1; }
    writer->set_frame_rate(fps);
    if (argc == 3) {
        // Simulate a previous viewer leaving a valid last frame in the IPC.
        auto previous = vdl::ipc::Reader::open(argv[1]);
        if (!previous) return 1;
        previous->heartbeat();
        std::vector<uint8_t> video(row_bytes * height);
        emu_test_video(video.data());
        writer->publish_video(0, video.data(), row_bytes);
        previous.reset();
        std::puts("Paused producer ready");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(3));
        return 0;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!writer->viewer_attached()) {
        if (std::chrono::steady_clock::now() >= deadline) return 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::vector<uint8_t> video(row_bytes * height);
    std::vector<int16_t> audio(samples_per_frame * 2);
    emu_test_audio(audio.data());
    auto next = std::chrono::steady_clock::now();
    for (uint64_t frame = 0; frame < 25; ++frame) {
        emu_test_video(video.data());
        writer->publish_video(frame, video.data(), row_bytes);
        writer->publish_audio(frame * samples_per_frame, reinterpret_cast<const uint8_t*>(audio.data()), samples_per_frame);
        next += std::chrono::milliseconds(40);
        std::this_thread::sleep_until(next);
    }
    return 0;
}
