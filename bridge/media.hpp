#pragma once

#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <limits>

constexpr int width = 1920;
constexpr int height = 1080;
constexpr int row_bytes = width * 2;
constexpr int fps = 25;
constexpr int sample_rate = 48000;
constexpr int samples_per_frame = sample_rate / fps;
constexpr int sample_bytes = 4;
constexpr int64_t ns_per_second = 1000000000;
constexpr int64_t frame_ns = ns_per_second / fps;

struct FrameRate {
    uint32_t numerator = 25;
    uint32_t denominator = 1;

    int64_t time(int64_t frame, int64_t scale = ns_per_second) const
    {
        const auto units = static_cast<__int128>(frame) * denominator;
        // Check before multiplying by an arbitrary SDK time scale.
        if (units > static_cast<__int128>(std::numeric_limits<int64_t>::max()) * numerator / scale)
            return std::numeric_limits<int64_t>::max();
        if (units < static_cast<__int128>(std::numeric_limits<int64_t>::min()) * numerator / scale)
            return std::numeric_limits<int64_t>::min();
        return static_cast<int64_t>(units * scale / numerator);
    }
    int64_t deadline(int64_t frame) const
    {
        const auto value = (static_cast<__int128>(frame) * denominator * ns_per_second + numerator - 1) / numerator;
        return static_cast<int64_t>(std::min<__int128>(value, std::numeric_limits<int64_t>::max()));
    }
    int64_t frame_at(int64_t ns) const
    {
        return static_cast<int64_t>(static_cast<__int128>(ns) * numerator / (int64_t{denominator} * ns_per_second));
    }
};

constexpr int clock_scale = 6;
constexpr int clock_glyph_width = 5;
constexpr int clock_glyph_height = 7;
constexpr int clock_padding = 12;
constexpr int clock_top = height * 2 / 3;
constexpr uint8_t luma_black = 16;
constexpr uint8_t luma_white = 235;

int64_t emu_clock_ns();
uint32_t emu_local_time_ms();
// Fills dst (row_bytes * height, UYVY) with color bars and the current local time.
void emu_test_video(uint8_t* dst);
// Draws HH:MM:SS:mmm in white on black, centered in the lower third.
void emu_draw_clock(uint8_t* frame, uint32_t time_ms);
// 1 kHz stereo sine: count sample frames starting at absolute sample index first.
void emu_test_audio(int16_t* dst, size_t count = samples_per_frame, uint64_t first = 0);
// Keeps the eight most significant bits of each v210 component.
void emu_v210_to_uyvy(const uint8_t* src, size_t stride, uint8_t* dst);
