#pragma once

#include <DeckLinkAPI.h>
#include <DeckLinkAPIVersion.h>
#include <DeckLinkAPI_v14_2_1.h>
#include <DeckLinkAPI_v15_3_1.h>
#include <DeckLinkAPIVideoInput_v10_11.h>
#include <DeckLinkAPIVideoInput_v11_5_1.h>
#include <DeckLinkAPIVideoOutput_v10_11.h>
#include <DeckLinkAPIVideoOutput_v11_4.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#include "media.hpp"
#include "sink.hpp"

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
                          BMDTimeValue* phase, BMDTimeValue* ticks, FrameRate rate = {})
{
    if (!time || !phase || !ticks) return E_POINTER;
    if (scale <= 0) return E_INVALIDARG;
    const auto now = emu_clock_ns();
    *time = rescale(now, ns_per_second, scale);
    *phase = rescale(now - rate.deadline(rate.frame_at(now)), ns_per_second, scale);
    *ticks = rate.time(1, scale);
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
    std::atomic<BMDDisplayMode> input_mode{bmdModeHD1080p25};
    std::atomic<BMDDisplayMode> output_mode{bmdModeUnknown};
    std::atomic<BMDPixelFormat> output_format{bmdFormatUnspecified};
};

struct VideoMode { BMDDisplayMode mode; FrameRate rate; const char* name; };
inline constexpr VideoMode video_modes[] = {
    {bmdModeHD1080p25, {25, 1}, "1080p25"},
    {bmdModeHD1080p24, {24, 1}, "1080p24"},
    {bmdModeHD1080p2398, {24000, 1001}, "1080p23.976"},
    {bmdModeHD1080p2997, {30000, 1001}, "1080p29.97"},
    {bmdModeHD1080p30, {30, 1}, "1080p30"},
    {bmdModeHD1080p50, {50, 1}, "1080p50"},
    {bmdModeHD1080p5994, {60000, 1001}, "1080p59.94"},
    {bmdModeHD1080p6000, {60, 1}, "1080p60"},
};
inline const VideoMode* find_mode(BMDDisplayMode mode)
{
    for (const auto& candidate : video_modes) if (candidate.mode == mode) return &candidate;
    return nullptr;
}

IDeckLinkInput_v14_2_1* make_input(IDeckLink*, VideoStatus&);
IDeckLinkOutput_v14_2_1* make_output(IDeckLink*, VideoStatus&);
void destroy_input(IDeckLinkInput_v14_2_1*);
void destroy_output(IDeckLinkOutput_v14_2_1*);

IDeckLinkInput_v10_11* legacy_input(IDeckLinkInput_v14_2_1*);
IDeckLinkInput_v11_5_1* input_v11_5_1(IDeckLinkInput_v14_2_1*);
IDeckLinkInput* current_input(IDeckLinkInput_v14_2_1*);
IDeckLinkOutput_v10_11* legacy_output(IDeckLinkOutput_v14_2_1*);
IDeckLinkOutput_v11_4* output_v11_4(IDeckLinkOutput_v14_2_1*);
IDeckLinkOutput* current_output(IDeckLinkOutput_v14_2_1*);
