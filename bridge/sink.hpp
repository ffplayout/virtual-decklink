#pragma once

#include <cstddef>
#include <cstdint>

// Receives the frames and audio the host plays out and publishes them over
// shared memory while a viewer is attached (see ipc/ipc.hpp). Without a viewer
// the data is only counted, so the emulator runs standalone.
struct Sink;

// Never fails; a missing shared-memory object is reported once and ignored.
Sink* emu_sink_open();
// Frame rate of the output mode, forwarded to viewers.
void emu_sink_set_rate(Sink*, uint32_t numerator, uint32_t denominator = 1);
// `slot` is the frame number and `first` the first sample index; both are
// absolute positions on the output timeline. Repeats and overlaps are dropped.
void emu_sink_video(Sink*, uint64_t slot, const uint8_t*, size_t stride);
void emu_sink_audio(Sink*, uint64_t first, const uint8_t*, size_t count);
void emu_sink_close(Sink*);
