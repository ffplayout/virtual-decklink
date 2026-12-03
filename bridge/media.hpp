#pragma once

#include <cstddef>
#include <cstdint>

constexpr int width = 1920;
constexpr int height = 1080;
constexpr int row_bytes = width * 2;
constexpr int fps = 25;
constexpr int sample_rate = 48000;
constexpr int samples_per_frame = sample_rate / fps;
constexpr int sample_bytes = 4;
constexpr int64_t ns_per_second = 1000000000;
constexpr int64_t frame_ns = ns_per_second / fps;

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
// 1 kHz stereo sine, samples_per_frame samples.
void emu_test_audio(int16_t* dst);
// Keeps the eight most significant bits of each v210 component.
void emu_v210_to_uyvy(const uint8_t* src, size_t stride, uint8_t* dst);
