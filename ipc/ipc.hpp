#pragma once

// Shared-memory protocol between the virtual DeckLink output (producer) and an
// optional viewer (consumer). The layout is fixed: one writer, one reader, no locks.
//
//   [Header][video slots: video_slots x (VideoSlot header + frame)][audio ring]
//
// Video is UYVY 8-bit. Audio is interleaved stereo signed 16-bit PCM. A frame
// number is the output slot, so frame / frame_rate is its position in seconds.
// The producer never blocks. It always advances the counters, but copies data
// only while a viewer has refreshed Header::consumer_heartbeat_ns within the
// last heartbeat_timeout_ns.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

namespace vdl::ipc {

constexpr uint64_t protocol_magic = 0x31435049'4b4c4456ULL; // "VDLKIPC1"
constexpr uint32_t protocol_version = 1;
constexpr uint32_t video_width = 1920;
constexpr uint32_t video_height = 1080;
constexpr uint32_t video_row_bytes = video_width * 2;
constexpr uint32_t video_frame_bytes = video_row_bytes * video_height;
constexpr uint32_t video_slots = 4;
constexpr uint32_t audio_rate = 48000;
constexpr uint32_t audio_channels = 2;
constexpr uint32_t audio_frame_bytes = audio_channels * sizeof(int16_t);
constexpr uint32_t audio_capacity = 1u << 16; // samples per channel, about 1.4 s
constexpr int64_t heartbeat_timeout_ns = 2'000'000'000;
constexpr const char* default_name = "/virtual-decklink";

struct alignas(64) Header {
    std::atomic<uint64_t> magic; // written last, after the rest of the header is valid
    uint32_t version;
    uint32_t header_size;
    uint32_t width, height, row_bytes, reserved;
    uint32_t sample_rate, channels, video_slots, audio_capacity;
    uint64_t video_offset, video_slot_stride, audio_offset, total_size;
    uint32_t producer_pid;
    int64_t created_ns;
    alignas(64) std::atomic<uint32_t> frame_rate;
    alignas(64) std::atomic<uint64_t> video_published; // newest frame number + 1, 0 if none
    alignas(64) std::atomic<uint64_t> audio_written;   // total samples per channel written
    alignas(64) std::atomic<int64_t> consumer_heartbeat_ns;
    alignas(64) std::atomic<uint32_t> closed; // 1 once the producer has shut down; reopen to follow a restart
};

// Seqlock: seq is odd while the producer writes the slot.
struct alignas(64) VideoSlot {
    std::atomic<uint64_t> seq;
    std::atomic<uint64_t> frame_plus_one; // 0 while the slot has never been written
};

static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int64_t>::is_always_lock_free &&
              std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(VideoSlot) == 64);

constexpr uint64_t video_slot_stride = sizeof(VideoSlot) + video_frame_bytes;
constexpr uint64_t video_offset = (sizeof(Header) + 63) / 64 * 64;
constexpr uint64_t audio_offset = video_offset + video_slots * video_slot_stride;
constexpr uint64_t total_size = audio_offset + uint64_t{audio_capacity} * audio_frame_bytes;

inline int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Returns the shared-memory name from DECKLINK_EMU_IPC, or an empty string when disabled.
inline std::string configured_name()
{
    const char* value = std::getenv("DECKLINK_EMU_IPC");
    if (!value) return default_name;
    const std::string name = value;
    if (name == "off" || name == "0" || name.empty()) return {};
    return name[0] == '/' ? name : "/" + name;
}

class Mapping {
public:
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping()
    {
        if (base_) munmap(base_, size_);
    }

protected:
    Mapping() = default;

    // Takes ownership of fd.
    bool map(int fd, size_t size)
    {
        void* base = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (base == MAP_FAILED) return false;
        base_ = static_cast<uint8_t*>(base);
        size_ = size;
        return true;
    }

    Header* header() const { return reinterpret_cast<Header*>(base_); }
    VideoSlot* slot(uint64_t frame) const
    {
        return reinterpret_cast<VideoSlot*>(base_ + video_offset + frame % video_slots * video_slot_stride);
    }
    uint8_t* slot_data(uint64_t frame) const { return reinterpret_cast<uint8_t*>(slot(frame)) + sizeof(VideoSlot); }
    uint8_t* audio() const { return base_ + audio_offset; }

    uint8_t* base_ = nullptr;
    size_t size_ = 0;
};

class Writer : public Mapping {
public:
    // Returns null on failure, or when a live producer in another process already
    // owns the name. A stale object left by a dead process is replaced.
    static std::unique_ptr<Writer> create(const std::string& name)
    {
        if (name.empty()) return nullptr;
        const auto owner = producer_of(name);
        if (owner != 0 && owner != static_cast<uint32_t>(getpid()) && kill(static_cast<pid_t>(owner), 0) == 0)
            return nullptr;
        shm_unlink(name.c_str());
        const int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) return nullptr;
        std::unique_ptr<Writer> writer(new Writer(name));
        if (ftruncate(fd, static_cast<off_t>(total_size)) != 0) {
            close(fd);
            return nullptr;
        }
        if (!writer->map(fd, total_size)) return nullptr;
        auto* h = writer->header();
        h->version = protocol_version;
        h->header_size = sizeof(Header);
        h->width = video_width;
        h->height = video_height;
        h->row_bytes = video_row_bytes;
        h->sample_rate = audio_rate;
        h->channels = audio_channels;
        h->video_slots = video_slots;
        h->audio_capacity = audio_capacity;
        h->video_offset = video_offset;
        h->video_slot_stride = video_slot_stride;
        h->audio_offset = audio_offset;
        h->total_size = total_size;
        h->producer_pid = static_cast<uint32_t>(getpid());
        h->created_ns = now_ns();
        h->magic.store(protocol_magic, std::memory_order_release);
        return writer;
    }

    ~Writer()
    {
        header()->closed.store(1, std::memory_order_release);
        // Another producer may have replaced the object since; leave that one alone.
        if (!replaced()) shm_unlink(name_.c_str());
    }

    bool viewer_attached() const
    {
        const auto beat = header()->consumer_heartbeat_ns.load(std::memory_order_relaxed);
        return beat != 0 && now_ns() - beat < heartbeat_timeout_ns;
    }

    void set_frame_rate(uint32_t rate) { header()->frame_rate.store(rate, std::memory_order_relaxed); }

    void publish_video(uint64_t frame, const uint8_t* data, size_t stride)
    {
        auto* h = header();
        if (!viewer_attached()) {
            h->video_published.store(frame + 1, std::memory_order_release);
            return;
        }
        auto* s = slot(frame);
        const auto seq = s->seq.load(std::memory_order_relaxed);
        s->seq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        auto* dst = slot_data(frame);
        for (uint32_t y = 0; y < video_height; ++y)
            std::memcpy(dst + y * video_row_bytes, data + y * stride, video_row_bytes);
        s->frame_plus_one.store(frame + 1, std::memory_order_relaxed);
        s->seq.store(seq + 2, std::memory_order_release);
        h->video_published.store(frame + 1, std::memory_order_release);
    }

    // `first` is the absolute sample index; gaps are filled with silence.
    void publish_audio(uint64_t first, const uint8_t* pcm, size_t count)
    {
        auto* h = header();
        const auto end = first + count;
        if (viewer_attached()) {
            const auto written = h->audio_written.load(std::memory_order_relaxed);
            if (first > written) {
                for (auto i = first - std::min<uint64_t>(first - written, audio_capacity); i < first; ++i)
                    std::memset(audio_at(i), 0, audio_frame_bytes);
            }
            for (uint64_t i = count > audio_capacity ? count - audio_capacity : 0; i < count; ++i)
                std::memcpy(audio_at(first + i), pcm + i * audio_frame_bytes, audio_frame_bytes);
        }
        h->audio_written.store(end, std::memory_order_release);
    }

private:
    // Pid of the producer that owns the named object, or 0 if there is none.
    static uint32_t producer_of(const std::string& name)
    {
        const int fd = shm_open(name.c_str(), O_RDONLY, 0);
        if (fd < 0) return 0;
        struct stat info {};
        uint32_t pid = 0;
        if (fstat(fd, &info) == 0 && static_cast<uint64_t>(info.st_size) >= total_size) {
            void* base = mmap(nullptr, sizeof(Header), PROT_READ, MAP_SHARED, fd, 0);
            if (base != MAP_FAILED) {
                const auto* h = static_cast<const Header*>(base);
                if (h->magic.load(std::memory_order_acquire) == protocol_magic) pid = h->producer_pid;
                munmap(base, sizeof(Header));
            }
        }
        close(fd);
        return pid;
    }
    // True if the name now refers to a different object than the one mapped here.
    bool replaced() const
    {
        const int fd = shm_open(name_.c_str(), O_RDONLY, 0);
        if (fd < 0) return true;
        void* base = mmap(nullptr, sizeof(Header), PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (base == MAP_FAILED) return true;
        const auto* h = static_cast<const Header*>(base);
        const bool other = h->created_ns != header()->created_ns;
        munmap(base, sizeof(Header));
        return other;
    }
    explicit Writer(std::string name) : name_(std::move(name)) {}
    uint8_t* audio_at(uint64_t sample) const { return audio() + sample % audio_capacity * audio_frame_bytes; }
    std::string name_;
};

class Reader : public Mapping {
public:
    static std::unique_ptr<Reader> open(const std::string& name)
    {
        const int fd = shm_open(name.c_str(), O_RDWR, 0);
        if (fd < 0) return nullptr;
        struct stat info {};
        if (fstat(fd, &info) != 0 || static_cast<uint64_t>(info.st_size) < total_size) {
            close(fd);
            return nullptr;
        }
        std::unique_ptr<Reader> reader(new Reader);
        if (!reader->map(fd, total_size)) return nullptr;
        const auto* h = reader->header();
        if (h->magic.load(std::memory_order_acquire) != protocol_magic || h->version != protocol_version ||
            h->total_size != total_size)
            return nullptr;
        return reader;
    }

    uint32_t frame_rate() const { return header()->frame_rate.load(std::memory_order_relaxed); }
    uint64_t video_published() const { return header()->video_published.load(std::memory_order_acquire); }
    uint32_t producer_pid() const { return header()->producer_pid; }
    // True once the producer has shut down. Reopen the name to follow a restart.
    bool producer_closed() const { return header()->closed.load(std::memory_order_acquire) != 0; }
    uint64_t audio_written() const { return header()->audio_written.load(std::memory_order_acquire); }

    // Call at least every second so the producer keeps copying frames.
    void heartbeat() { header()->consumer_heartbeat_ns.store(now_ns(), std::memory_order_relaxed); }

    // Copies the newest frame whose number is >= *next into dst (video_frame_bytes).
    bool read_video(uint8_t* dst, uint64_t* next)
    {
        const auto published = header()->video_published.load(std::memory_order_acquire);
        if (published == 0 || published - 1 < *next) return false;
        const auto frame = published - 1;
        auto* s = slot(frame);
        const auto before = s->seq.load(std::memory_order_acquire);
        if ((before & 1) || s->frame_plus_one.load(std::memory_order_relaxed) != frame + 1) return false;
        std::memcpy(dst, slot_data(frame), video_frame_bytes);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s->seq.load(std::memory_order_relaxed) != before) return false;
        *next = frame + 1;
        return true;
    }

    // Copies up to max_samples from *position and advances it; skips ahead after an overrun.
    size_t read_audio(uint64_t* position, int16_t* dst, size_t max_samples)
    {
        const auto written = audio_written();
        if (written > *position + audio_capacity) *position = written - audio_capacity / 2;
        const auto count = std::min<uint64_t>(written - std::min(written, *position), max_samples);
        for (uint64_t i = 0; i < count; ++i)
            std::memcpy(dst + i * audio_channels, audio() + (*position + i) % audio_capacity * audio_frame_bytes,
                        audio_frame_bytes);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (audio_written() > *position + audio_capacity) return 0;
        *position += count;
        return count;
    }

private:
    Reader() = default;
};

} // namespace vdl::ipc
