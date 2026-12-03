#include "media.hpp"
#include "../ipc/ipc.hpp"

#include <sys/wait.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

void require(bool ok, const char* message)
{
    if (ok) return;
    std::fprintf(stderr, "%s\n", message);
    std::abort();
}

size_t luma_at(int x, int y)
{
    return static_cast<size_t>(y) * row_bytes + x / 2 * 4 + 1 + x % 2 * 2;
}

void test_clock()
{
    const std::vector<uint8_t> pattern(static_cast<size_t>(row_bytes) * height);
    auto frame = pattern;
    emu_draw_clock(frame.data(), 12 * 3'600'000 + 34 * 60'000 + 56 * 1000 + 789);

    const auto padding_row = static_cast<size_t>(clock_top - 1) * row_bytes;
    int first = -1, last = -1;
    for (int pair = 0; pair < width / 2; ++pair) {
        if (frame[padding_row + pair * 4 + 1] == pattern[padding_row + pair * 4 + 1]) continue;
        if (first < 0) first = pair * 2;
        last = pair * 2 + 1;
    }
    require(first >= 0 && first + last + 1 == width, "clock box must be horizontally centered");
    require(frame[padding_row + first / 2 * 4 + 1] == luma_black, "clock background must be black");

    int white = 0;
    for (int y = clock_top; y < clock_top + clock_glyph_height * clock_scale; ++y)
        for (int x = 0; x < width; ++x) white += frame[luma_at(x, y)] == luma_white;
    require(white > 0, "clock digits must be white");
    require(std::equal(frame.begin(), frame.begin() + row_bytes, pattern.begin()), "clock must stay in the lower third");
}

void test_ipc()
{
    const std::string name = "/vdl-test-" + std::to_string(getpid());
    auto writer = vdl::ipc::Writer::create(name);
    require(writer != nullptr, "could not create shared memory");
    auto reader = vdl::ipc::Reader::open(name);
    require(reader != nullptr, "viewer could not attach");
    writer->set_frame_rate(25);
    require(reader->frame_rate() == 25, "frame rate must reach the viewer");

    std::vector<uint8_t> frame(vdl::ipc::video_frame_bytes, 0x5a), out(frame.size());
    uint64_t next = 0;
    writer->publish_video(0, frame.data(), vdl::ipc::video_row_bytes);
    require(!reader->read_video(out.data(), &next), "producer must not copy without a viewer");

    reader->heartbeat();
    for (uint64_t slot = 1; slot < 7; ++slot) {
        std::fill(frame.begin(), frame.end(), static_cast<uint8_t>(slot));
        writer->publish_video(slot, frame.data(), vdl::ipc::video_row_bytes);
    }
    require(reader->read_video(out.data(), &next) && next == 7 && out.front() == 6 && out.back() == 6,
            "viewer must read the newest frame");
    require(!reader->read_video(out.data(), &next), "a frame must be delivered once");

    std::vector<int16_t> pcm(2 * 100);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>(i);
    uint64_t position = reader->audio_written();
    writer->publish_audio(position + 10, reinterpret_cast<const uint8_t*>(pcm.data()), 100);
    std::vector<int16_t> samples(2 * 110);
    require(reader->read_audio(&position, samples.data(), 110) == 110 && position == 110, "audio sample count");
    require(samples[0] == 0 && samples[19] == 0 && samples[20] == 0 && samples[21] == 1 && samples[219] == 199,
            "audio gap must be silent and payload intact");

    require(!reader->producer_closed(), "a running producer must not be reported as closed");
    const auto child = fork();
    if (child == 0) _exit(vdl::ipc::Writer::create(name) == nullptr ? 0 : 1);
    int status = -1;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "a second process must not take over a live output");

    writer.reset();
    require(reader->producer_closed(), "viewer must see the producer close");
    require(vdl::ipc::Reader::open(name) == nullptr, "shared memory must be removed on close");

    auto first = vdl::ipc::Writer::create(name);
    auto second = vdl::ipc::Writer::create(name);
    first.reset();
    require(vdl::ipc::Reader::open(name) != nullptr, "closing a replaced writer must keep the new object");
    second.reset();
    require(vdl::ipc::Reader::open(name) == nullptr, "shared memory must be removed on close");
}

} // namespace

int main()
{
    test_clock();
    test_ipc();
    std::puts("Media and IPC tests passed");
}
