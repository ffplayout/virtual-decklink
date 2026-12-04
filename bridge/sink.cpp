#include "sink.hpp"

#include "../ipc/ipc.hpp"
#include "media.hpp"

#include <cstdio>
#include <memory>

struct Sink {
    std::unique_ptr<vdl::ipc::Writer> ipc;
    uint64_t next_video = 0;
    uint64_t next_sample = 0;
};

Sink* emu_sink_open()
{
    auto sink = std::make_unique<Sink>();
    const auto name = vdl::ipc::configured_name();
    if (!name.empty()) {
        sink->ipc = vdl::ipc::Writer::create(name);
        if (!sink->ipc) std::fprintf(stderr, "Virtual DeckLink: could not create shared memory %s\n", name.c_str());
    }
    return sink.release();
}

void emu_sink_set_rate(Sink* sink, uint32_t numerator, uint32_t denominator)
{
    if (sink->ipc) sink->ipc->set_frame_rate(numerator, denominator);
}

void emu_sink_video(Sink* sink, uint64_t slot, const uint8_t* data, size_t stride)
{
    if (slot < sink->next_video) return;
    sink->next_video = slot + 1;
    if (sink->ipc) sink->ipc->publish_video(slot, data, stride);
}

void emu_sink_audio(Sink* sink, uint64_t first, const uint8_t* data, size_t count)
{
    const auto end = first + count;
    if (end <= sink->next_sample) return;
    const auto overlap = sink->next_sample > first ? sink->next_sample - first : 0;
    sink->next_sample = end;
    if (sink->ipc) sink->ipc->publish_audio(first + overlap, data + overlap * sample_bytes, count - overlap);
}

void emu_sink_close(Sink* sink)
{
    delete sink;
}
