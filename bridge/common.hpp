#pragma once

#include <DeckLinkAPI.h>
#include <DeckLinkAPIVersion.h>
#include <DeckLinkAPI_v14_2_1.h>
#include <DeckLinkAPI_v15_3_1.h>
#include <DeckLinkAPIVideoInput_v10_11.h>
#include <DeckLinkAPIVideoOutput_v10_11.h>
#include <DeckLinkAPIVideoOutput_v11_4.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

constexpr int width = 1920;
constexpr int height = 1080;
constexpr int row_bytes = width * 2;
constexpr int fps = 25;
constexpr int sample_rate = 48000;
constexpr int samples_per_frame = sample_rate / fps;
constexpr int sample_bytes = 4;
constexpr int64_t ns_per_second = 1000000000;
constexpr int64_t frame_ns = ns_per_second / fps;

struct Recording;
extern "C" {
int64_t emu_clock_ns();
uint32_t emu_local_time_ms();
void emu_test_video(uint8_t* dst);
void emu_test_audio(int16_t* dst);
void emu_v210_to_uyvy(const uint8_t* src, size_t stride, uint8_t* dst);
Recording* emu_recording_open();
bool emu_record_video(Recording*, uint64_t slot, const uint8_t*, size_t stride);
bool emu_record_audio(Recording*, uint64_t first, const uint8_t*, size_t count);
bool emu_recording_close(Recording*);
}

#ifdef __APPLE__
using DeckString = CFStringRef;
inline const auto unknown_id = CFUUIDGetUUIDBytes(IUnknownUUID);
#else
using DeckString = const char*;
inline const auto unknown_id = IID_IUnknown;
#endif

inline HRESULT string_value(const char* value, DeckString* out)
{
    if (!out) return E_POINTER;
#ifdef __APPLE__
    *out = CFStringCreateWithCString(kCFAllocatorDefault, value, kCFStringEncodingUTF8);
#else
    *out = strdup(value);
#endif
    return *out ? S_OK : E_OUTOFMEMORY;
}

inline bool same_id(REFIID a, REFIID b)
{
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

template<class T>
class Com : public T {
public:
    ULONG AddRef() override { return ++refs_; }
    ULONG Release() override
    {
        const auto count = --refs_;
        if (count == 0) delete this;
        return count;
    }

protected:
    virtual ~Com() = default;

    HRESULT query(REFIID iid, void** out, REFIID own_id)
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (same_id(iid, unknown_id)) *out = static_cast<IUnknown*>(this);
        else if (same_id(iid, own_id)) *out = static_cast<T*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }

private:
    std::atomic<ULONG> refs_{1};
};

template<class T>
struct ReleaseCom {
    void operator()(T* object) const { if (object) object->Release(); }
};

template<class T>
using OwnedCom = std::unique_ptr<T, ReleaseCom<T>>;

template<class T>
std::shared_ptr<T> retain(T* object)
{
    if (!object) return {};
    object->AddRef();
    return {object, ReleaseCom<T>{}};
}

inline int64_t rescale(int64_t value, int64_t from, int64_t to)
{
    const auto scaled = static_cast<__int128>(value) * to / from;
    if (scaled > std::numeric_limits<int64_t>::max()) return std::numeric_limits<int64_t>::max();
    if (scaled < std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
    return static_cast<int64_t>(scaled);
}

inline HRESULT clock_time(BMDTimeScale scale, BMDTimeValue* time,
                          BMDTimeValue* phase, BMDTimeValue* ticks, int rate = fps)
{
    if (!time || !phase || !ticks) return E_POINTER;
    if (scale <= 0) return E_INVALIDARG;
    const auto now = emu_clock_ns();
    *time = rescale(now, ns_per_second, scale);
    *phase = rescale(now % (ns_per_second / rate), ns_per_second, scale);
    *ticks = scale / rate;
    return S_OK;
}

inline bool audio_format(BMDAudioSampleRate rate, BMDAudioSampleType type, uint32_t channels)
{
    return rate == bmdAudioSampleRate48kHz && type == bmdAudioSampleType16bitInteger && channels == 2;
}

HRESULT get_mode(BMDDisplayMode mode, IDeckLinkDisplayMode** out);
HRESULT mode_iterator(IDeckLinkDisplayModeIterator** out, bool output = false);
HRESULT supports_mode(BMDVideoConnection, BMDDisplayMode, BMDPixelFormat,
                      BMDDisplayMode*, bool*, bool output = false);

inline HRESULT supports_legacy_mode(BMDDisplayMode mode, BMDPixelFormat format,
                                    BMDDisplayModeSupport_v10_11* result, IDeckLinkDisplayMode** actual,
                                    bool output = false)
{
    if (!result) return E_POINTER;
    bool supported;
    const auto status = supports_mode(bmdVideoConnectionUnspecified, mode, format, nullptr, &supported, output);
    if (status != S_OK) return status;
    *result = supported ? bmdDisplayModeSupported_v10_11 : bmdDisplayModeNotSupported_v10_11;
    if (!actual) return S_OK;
    *actual = nullptr;
    return supported ? get_mode(mode, actual) : S_OK;
}

template<class T, class... OtherInterfaces>
class DeviceInterface : public T, public OtherInterfaces... {
public:
    explicit DeviceInterface(IDeckLink* device) : device_(device) {}
    HRESULT QueryInterface(REFIID iid, void** out) override { return device_->QueryInterface(iid, out); }
    ULONG AddRef() override { return device_->AddRef(); }
    ULONG Release() override { return device_->Release(); }

private:
    IDeckLink* device_;
};

struct VideoStatus {
    std::atomic<bool> input_enabled{false};
    std::atomic<BMDDisplayMode> output_mode{bmdModeUnknown};
    std::atomic<BMDPixelFormat> output_format{bmdFormatUnspecified};
};

IDeckLinkInput_v14_2_1* make_input(IDeckLink*, VideoStatus&);
IDeckLinkOutput_v14_2_1* make_output(IDeckLink*, VideoStatus&);
void destroy_input(IDeckLinkInput_v14_2_1*);
void destroy_output(IDeckLinkOutput_v14_2_1*);

IDeckLinkInput_v10_11* legacy_input(IDeckLinkInput_v14_2_1*);
IDeckLinkOutput_v10_11* legacy_output(IDeckLinkOutput_v14_2_1*);
IDeckLinkOutput_v11_4* output_v11_4(IDeckLinkOutput_v14_2_1*);
