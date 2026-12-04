#include "media.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

constexpr uint8_t digits[10][clock_glyph_height] = {
    {0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110},
    {0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110},
    {0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111},
    {0b11110, 0b00001, 0b00001, 0b01110, 0b00001, 0b00001, 0b11110},
    {0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010},
    {0b11111, 0b10000, 0b10000, 0b11110, 0b00001, 0b00001, 0b11110},
    {0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110},
    {0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000},
    {0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110},
    {0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b11100},
};
constexpr int colon = 10;

size_t luma_offset(int x, int y)
{
    return static_cast<size_t>(y) * row_bytes + x / 2 * 4 + 1 + x % 2 * 2;
}

void fill_luma(uint8_t* frame, int x, int y, int size, uint8_t luma)
{
    for (int row = y; row < y + size; ++row)
        for (int column = x; column < x + size; ++column) frame[luma_offset(column, row)] = luma;
}

const std::vector<uint8_t>& test_pattern()
{
    static const auto pattern = [] {
        // BT.709 limited-range bars, packed as UYVY.
        constexpr uint8_t bars[8][4] = {
            {128, 180, 128, 180}, {44, 168, 136, 168}, {147, 145, 44, 145}, {63, 133, 52, 133},
            {193, 63, 204, 63},   {109, 51, 212, 51},  {212, 28, 120, 28},  {128, 16, 128, 16},
        };
        std::vector<uint8_t> frame(static_cast<size_t>(row_bytes) * height);
        for (int y = 0; y < height; ++y) {
            auto* row = frame.data() + static_cast<size_t>(y) * row_bytes;
            for (int bar = 0; bar < 8; ++bar)
                for (int pair = 0; pair < width / 8 / 2; ++pair)
                    std::memcpy(row + (bar * (width / 8 / 2) + pair) * 4, bars[bar], 4);
        }
        return frame;
    }();
    return pattern;
}

} // namespace

int64_t emu_clock_ns()
{
    static const auto epoch = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - epoch).count();
}

uint32_t emu_local_time_ms()
{
    const auto now = std::chrono::system_clock::now();
    const auto milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const auto seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm local{};
    localtime_r(&seconds, &local);
    return static_cast<uint32_t>((local.tm_hour * 60 * 60 + local.tm_min * 60 + local.tm_sec) * 1000 +
                                 milliseconds % 1000);
}

void emu_draw_clock(uint8_t* frame, uint32_t time_ms)
{
    const uint32_t hours = time_ms / 3'600'000, minutes = time_ms / 60'000 % 60, seconds = time_ms / 1000 % 60,
                   millis = time_ms % 1000;
    const int text[] = {
        int(hours / 10), int(hours % 10), colon, int(minutes / 10), int(minutes % 10), colon,
        int(seconds / 10), int(seconds % 10), colon, int(millis / 100), int(millis / 10 % 10), int(millis % 10),
    };
    constexpr int count = sizeof(text) / sizeof(text[0]);
    constexpr int cell = (clock_glyph_width + 1) * clock_scale;
    constexpr int text_width = count * cell - clock_scale;
    constexpr int x0 = (width - text_width) / 2;
    // UYVY pixel pairs share chroma, so the box must start and end on even pixels.
    constexpr int box_x0 = (x0 - clock_padding) & ~1;
    constexpr int box_x1 = (x0 + text_width + clock_padding + 1) & ~1;
    constexpr int box_y0 = clock_top - clock_padding;
    constexpr int box_y1 = clock_top + clock_glyph_height * clock_scale + clock_padding;

    constexpr uint8_t black[4] = {128, luma_black, 128, luma_black};
    for (int y = box_y0; y < box_y1; ++y)
        for (int x = box_x0; x < box_x1; x += 2)
            std::memcpy(frame + static_cast<size_t>(y) * row_bytes + x / 2 * 4, black, 4);

    for (int index = 0; index < count; ++index) {
        const int x = x0 + index * cell;
        if (text[index] == colon) {
            for (const int row : {1, clock_glyph_height - 2})
                fill_luma(frame, x + 2 * clock_scale, clock_top + row * clock_scale, clock_scale, luma_white);
            continue;
        }
        for (int row = 0; row < clock_glyph_height; ++row)
            for (int column = 0; column < clock_glyph_width; ++column)
                if (digits[text[index]][row] & (1 << (clock_glyph_width - 1 - column)))
                    fill_luma(frame, x + column * clock_scale, clock_top + row * clock_scale, clock_scale,
                              luma_white);
    }
}

void emu_test_video(uint8_t* dst)
{
    const auto& pattern = test_pattern();
    std::memcpy(dst, pattern.data(), pattern.size());
    emu_draw_clock(dst, emu_local_time_ms());
}

void emu_test_audio(int16_t* dst, size_t count, uint64_t first)
{
    // Absolute sample phase keeps fractional video-frame audio blocks continuous.
    for (size_t sample = 0; sample < count; ++sample) {
        const auto value = static_cast<int16_t>(std::lround(std::sin((first + sample) % 48 * 2.0 * M_PI / 48.0) * 8192.0));
        dst[sample * 2] = value;
        dst[sample * 2 + 1] = value;
    }
}

// Each v210 group stores six pixels as twelve 10-bit UYVY components in four
// little-endian words.
void emu_v210_to_uyvy(const uint8_t* src, size_t stride, uint8_t* dst)
{
    for (int y = 0; y < height; ++y) {
        const auto* input = src + static_cast<size_t>(y) * stride;
        auto* output = dst + static_cast<size_t>(y) * row_bytes;
        for (int word = 0; word < width / 6 * 4; ++word) {
            const uint32_t value = input[word * 4] | input[word * 4 + 1] << 8 | input[word * 4 + 2] << 16 |
                                   static_cast<uint32_t>(input[word * 4 + 3]) << 24;
            output[word * 3] = static_cast<uint8_t>(value >> 2);
            output[word * 3 + 1] = static_cast<uint8_t>(value >> 12);
            output[word * 3 + 2] = static_cast<uint8_t>(value >> 22);
        }
    }
}
