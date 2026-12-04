#include "media.hpp"
#include "../ipc/ipc.hpp"

#include <sys/wait.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <thread>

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
    require(reader->frame_rate_denominator() == 1, "integer rate denominator must be one");
    writer->set_frame_rate(30000, 1001);
    require(reader->frame_rate() == 30000 && reader->frame_rate_denominator() == 1001,
            "fractional IPC rate must remain exact");
    writer->set_frame_rate(25);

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

    std::vector<int16_t> ring(vdl::ipc::audio_capacity * 2, 1234);
    writer->publish_audio(110, reinterpret_cast<const uint8_t*>(ring.data()), vdl::ipc::audio_capacity);
    position = reader->audio_written();
    std::this_thread::sleep_for(std::chrono::milliseconds(2050));
    writer->publish_audio(position, reinterpret_cast<const uint8_t*>(ring.data()), vdl::ipc::audio_capacity);
    reader->heartbeat();
    require(reader->read_audio(&position, samples.data(), 1) == 0,
            "reattached viewer must skip audio that was never copied");
    writer->publish_audio(position, reinterpret_cast<const uint8_t*>(pcm.data()), 100);
    require(reader->read_audio(&position, samples.data(), 100) == 100 && samples[1] == 1,
            "reattached viewer must receive fresh audio");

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
    require(first != nullptr, "first writer must acquire the name");
    require(vdl::ipc::Writer::create(name) == nullptr,
            "a second writer in the same process must not replace a live output");
    first.reset();
    auto second = vdl::ipc::Writer::create(name);
    require(second != nullptr, "name must be reusable after close");
    second.reset();
    require(vdl::ipc::Reader::open(name) == nullptr, "shared memory must be removed on close");

}

void test_concurrent_audio()
{
    using namespace vdl::ipc;
    const auto name = "/vdl-audio-race-" + std::to_string(getpid());
    auto writer = Writer::create(name);
    auto reader = Reader::open(name);
    require(writer && reader, "could not open concurrent audio test");
    reader->heartbeat();
    std::vector<int16_t> pcm(audio_capacity * 2);
    for (uint64_t i = 0; i < audio_capacity; ++i) pcm[2 * i] = pcm[2 * i + 1] = i % 30000;
    writer->publish_audio(0, reinterpret_cast<const uint8_t*>(pcm.data()), audio_capacity);
    const auto child = fork();
    require(child >= 0, "could not fork audio producer");
    if (child == 0) {
        for (uint64_t batch = 1; batch < 200; ++batch) {
            const auto first = batch * audio_capacity;
            for (uint64_t i = 0; i < audio_capacity; ++i)
                pcm[2 * i] = pcm[2 * i + 1] = (first + i) % 30000;
            writer->publish_audio(first, reinterpret_cast<const uint8_t*>(pcm.data()), audio_capacity);
        }
        _exit(0);
    }
    uint64_t position = 0, delivered = 0;
    std::vector<int16_t> samples(4096 * 2);
    bool corrupt = false, exited = false;
    int status = -1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!exited || position < reader->audio_written()) && std::chrono::steady_clock::now() < deadline) {
        reader->heartbeat();
        const auto count = reader->read_audio(&position, samples.data(), samples.size() / 2);
        for (uint64_t i = 0; i < count; ++i) {
            const auto expected = static_cast<int16_t>((position - count + i) % 30000);
            corrupt |= samples[2 * i] != expected || samples[2 * i + 1] != expected;
        }
        delivered += count;
        if (!exited) exited = waitpid(child, &status, WNOHANG) == child;
    }
    if (!exited) { kill(child, SIGKILL); waitpid(child, &status, 0); }
    require(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0, "concurrent audio producer timed out");
    require(delivered > 0 && !corrupt, "audio reader must reject samples overwritten during a read");
}

} // namespace

int main()
{
    for (const FrameRate rate : {FrameRate{24, 1}, {25, 1}, {24000, 1001}, {30000, 1001}, {60000, 1001}}) {
        int64_t total = 0;
        for (int64_t frame = 0; frame < rate.numerator; ++frame) {
            const auto count = rate.time(frame + 1, sample_rate) - rate.time(frame, sample_rate);
            require(count >= rate.time(1, sample_rate) && count <= rate.time(1, sample_rate) + 1,
                    "fractional audio blocks must use floor/ceil sample counts");
            total += count;
            require(rate.frame_at(rate.deadline(frame)) == frame, "deadline must map to exact frame index");
        }
        require(total == int64_t{sample_rate} * rate.denominator, "audio must not accumulate rounding drift");
        require(rate.time(100000, std::numeric_limits<int64_t>::max()) == std::numeric_limits<int64_t>::max(),
                "large SDK scales must saturate instead of overflowing");
    }
    test_clock();
    test_ipc();
    test_concurrent_audio();
    std::puts("Media and IPC tests passed");
}
