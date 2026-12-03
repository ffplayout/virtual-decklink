#include "common.hpp"

#include <DeckLinkAPIConfiguration_v10_11.h>
#include <DeckLinkAPIConfiguration_v15_3_1.h>

#include <chrono>
#include <ctime>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>

namespace {

constexpr char device_name[] = "Virtual DeckLink";
constexpr char device_handle[] = "virtual-decklink";

class Mode final : public Com<IDeckLinkDisplayMode> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override { return query(iid, out, IID_IDeckLinkDisplayMode); }
    explicit Mode(BMDDisplayMode mode) : mode_(mode) {}
    HRESULT GetName(DeckString* out) override
    {
        return string_value(mode_ == bmdModeHD1080p24 ? "1080p24" : "1080p25", out);
    }
    BMDDisplayMode GetDisplayMode() override { return mode_; }
    long GetWidth() override { return width; }
    long GetHeight() override { return height; }
    HRESULT GetFrameRate(BMDTimeValue* duration, BMDTimeScale* scale) override
    {
        if (!duration || !scale) return E_POINTER;
        *duration = 1;
        *scale = mode_ == bmdModeHD1080p24 ? 24 : fps;
        return S_OK;
    }
    BMDFieldDominance GetFieldDominance() override { return bmdProgressiveFrame; }
    BMDDisplayModeFlags GetFlags() override { return bmdDisplayModeColorspaceRec709; }

private:
    const BMDDisplayMode mode_;
};

class ModeIterator final : public Com<IDeckLinkDisplayModeIterator> {
public:
    explicit ModeIterator(bool output) : output_(output) {}
    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkDisplayModeIterator);
    }
    HRESULT Next(IDeckLinkDisplayMode** out) override
    {
        if (!out) return E_POINTER;
        const auto index = next_.fetch_add(1);
        *out = index == 0 ? new Mode(bmdModeHD1080p25)
                          : index == 1 && output_ ? new Mode(bmdModeHD1080p24) : nullptr;
        return *out ? S_OK : S_FALSE;
    }

private:
    std::atomic<unsigned> next_{0};
    const bool output_;
};

class Attributes final : public DeviceInterface<IDeckLinkProfileAttributes, IDeckLinkProfileAttributes_v15_3_1> {
public:
    using DeviceInterface::DeviceInterface;

    HRESULT GetFlag(BMDDeckLinkAttributeID id, bool* out) override
    {
        if (!out) return E_POINTER;
        if (id != BMDDeckLinkSupportsInputFormatDetection) return E_INVALIDARG;
        *out = false;
        return S_OK;
    }
    HRESULT GetInt(BMDDeckLinkAttributeID id, int64_t* out) override
    {
        if (!out) return E_POINTER;
        switch (id) {
        case BMDDeckLinkMaximumAudioChannels: *out = 16; break;
        case BMDDeckLinkVideoIOSupport: *out = bmdDeviceSupportsCapture | bmdDeviceSupportsPlayback; break;
        case BMDDeckLinkVideoInputConnections:
        case BMDDeckLinkVideoOutputConnections: *out = bmdVideoConnectionSDI; break;
        case BMDDeckLinkAudioInputConnections:
        case BMDDeckLinkAudioOutputConnections: *out = bmdAudioConnectionEmbedded; break;
        case BMDDeckLinkProfileID: *out = bmdProfileOneSubDeviceFullDuplex; break;
        case BMDDeckLinkDuplex: *out = bmdDuplexFull; break;
        default: return E_INVALIDARG;
        }
        return S_OK;
    }
    HRESULT GetString(BMDDeckLinkAttributeID id, DeckString* out) override
    {
        switch (id) {
        case BMDDeckLinkDisplayName: return string_value(device_name, out);
        case BMDDeckLinkDeviceHandle: return string_value(device_handle, out);
        default: return E_INVALIDARG;
        }
    }
    HRESULT GetFloat(BMDDeckLinkAttributeID, double*) override { return E_NOTIMPL; }
    HRESULT GetStringWithParam(BMDDeckLinkAttributeID, uint64_t, DeckString*) override { return E_NOTIMPL; }
};

class Configuration final : public DeviceInterface<IDeckLinkConfiguration, IDeckLinkConfiguration_v10_11, IDeckLinkConfiguration_v15_3_1> {
public:
    using DeviceInterface::DeviceInterface;

    HRESULT GetInt(BMDDeckLinkConfigurationID id, int64_t* out) override
    {
        if (!out) return E_POINTER;
        switch (id) {
        case bmdDeckLinkConfigVideoInputConnection:
        case bmdDeckLinkConfigVideoOutputConnection: *out = bmdVideoConnectionSDI; break;
        case bmdDeckLinkConfigAudioInputConnection: *out = bmdAudioConnectionEmbedded; break;
        case bmdDeckLinkConfigSDIOutputLinkConfiguration: *out = output_link_.load(); break;
        default: return E_INVALIDARG;
        }
        return S_OK;
    }
    HRESULT SetInt(BMDDeckLinkConfigurationID id, int64_t value) override
    {
        if (id == bmdDeckLinkConfigSDIOutputLinkConfiguration) {
            if (value != bmdLinkConfigurationSingleLink && value != bmdLinkConfigurationDualLink)
                return E_INVALIDARG;
            output_link_ = value;
            return S_OK;
        }
        int64_t available;
        return GetInt(id, &available) == S_OK && value == available ? S_OK : E_INVALIDARG;
    }
    HRESULT SetFlag(BMDDeckLinkConfigurationID, bool) override { return E_NOTIMPL; }
    HRESULT GetFlag(BMDDeckLinkConfigurationID, bool*) override { return E_NOTIMPL; }
    HRESULT SetFloat(BMDDeckLinkConfigurationID, double) override { return E_NOTIMPL; }
    HRESULT GetFloat(BMDDeckLinkConfigurationID, double*) override { return E_NOTIMPL; }
    HRESULT SetString(BMDDeckLinkConfigurationID, DeckString) override { return E_NOTIMPL; }
    HRESULT GetString(BMDDeckLinkConfigurationID, DeckString*) override { return E_NOTIMPL; }
    HRESULT SetFlagWithParam(BMDDeckLinkConfigurationID, uint64_t, bool) override { return E_NOTIMPL; }
    HRESULT GetFlagWithParam(BMDDeckLinkConfigurationID, uint64_t, bool*) override { return E_NOTIMPL; }
    HRESULT SetIntWithParam(BMDDeckLinkConfigurationID, uint64_t, int64_t) override { return E_NOTIMPL; }
    HRESULT GetIntWithParam(BMDDeckLinkConfigurationID, uint64_t, int64_t*) override { return E_NOTIMPL; }
    HRESULT SetFloatWithParam(BMDDeckLinkConfigurationID, uint64_t, double) override { return E_NOTIMPL; }
    HRESULT GetFloatWithParam(BMDDeckLinkConfigurationID, uint64_t, double*) override { return E_NOTIMPL; }
    HRESULT SetStringWithParam(BMDDeckLinkConfigurationID, uint64_t, DeckString) override { return E_NOTIMPL; }
    HRESULT GetStringWithParam(BMDDeckLinkConfigurationID, uint64_t, DeckString*) override { return E_NOTIMPL; }
    HRESULT WriteConfigurationToPreferences() override { return E_NOTIMPL; }

private:
    std::atomic<int64_t> output_link_{bmdLinkConfigurationSingleLink};
};

class Status final : public DeviceInterface<IDeckLinkStatus, IDeckLinkStatus_v15_3_1> {
public:
    Status(IDeckLink* device, const VideoStatus& video) : DeviceInterface(device), video_(video) {}

    HRESULT GetFlag(BMDDeckLinkStatusID id, bool* out) override
    {
        if (!out) return E_POINTER;
        switch (id) {
        case bmdDeckLinkStatusVideoInputSignalLocked: *out = true; break;
        case bmdDeckLinkStatusReferenceSignalLocked: *out = false; break;
        default: return E_INVALIDARG;
        }
        return S_OK;
    }

    HRESULT GetInt(BMDDeckLinkStatusID id, int64_t* out) override
    {
        if (!out) return E_POINTER;
        switch (id) {
        case bmdDeckLinkStatusBusy:
            *out = (video_.input_enabled ? static_cast<uint32_t>(bmdDeviceCaptureBusy) : 0u) |
                   (video_.output_mode != bmdModeUnknown ? static_cast<uint32_t>(bmdDevicePlaybackBusy) : 0u);
            break;
        case bmdDeckLinkStatusDetectedVideoInputMode: *out = bmdModeHD1080p25; break;
        case bmdDeckLinkStatusCurrentVideoInputMode:
            *out = video_.input_enabled ? bmdModeHD1080p25 : bmdModeUnknown;
            break;
        case bmdDeckLinkStatusCurrentVideoOutputMode:
            *out = video_.output_mode.load();
            break;
        case bmdDeckLinkStatusCurrentVideoInputPixelFormat:
            *out = video_.input_enabled ? bmdFormat8BitYUV : bmdFormatUnspecified;
            break;
        case bmdDeckLinkStatusLastVideoOutputPixelFormat:
            *out = video_.output_format.load();
            break;
        default: return E_INVALIDARG;
        }
        return S_OK;
    }

    HRESULT GetFloat(BMDDeckLinkStatusID, double*) override { return E_NOTIMPL; }
    HRESULT GetString(BMDDeckLinkStatusID, DeckString*) override { return E_NOTIMPL; }
    HRESULT GetBytes(BMDDeckLinkStatusID, void*, uint32_t*) override { return E_NOTIMPL; }
    HRESULT GetInterface(BMDDeckLinkStatusID, void**) override { return E_NOTIMPL; }
    HRESULT GetFlagWithParam(BMDDeckLinkStatusID, uint64_t, bool*) override { return E_NOTIMPL; }
    HRESULT GetIntWithParam(BMDDeckLinkStatusID, uint64_t, int64_t*) override { return E_NOTIMPL; }
    HRESULT GetFloatWithParam(BMDDeckLinkStatusID, uint64_t, double*) override { return E_NOTIMPL; }
    HRESULT GetStringWithParam(BMDDeckLinkStatusID, uint64_t, DeckString*) override { return E_NOTIMPL; }
    HRESULT GetBytesWithParam(BMDDeckLinkStatusID, uint64_t, void*, uint32_t*) override { return E_NOTIMPL; }

private:
    const VideoStatus& video_;
};

class Notification final : public DeviceInterface<IDeckLinkNotification, IDeckLinkNotification_v10_11, IDeckLinkNotification_v15_3_1> {
public:
    using DeviceInterface::DeviceInterface;

    HRESULT Subscribe(BMDNotifications topic, IDeckLinkNotificationCallback* callback) override
    {
        if (!callback) return E_INVALIDARG;
        try {
            auto subscription = retain(callback);
            std::lock_guard lock(mutex_);
            subscriptions_.try_emplace({topic, callback}, std::move(subscription));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT Unsubscribe(BMDNotifications topic, IDeckLinkNotificationCallback* callback) override
    {
        decltype(subscriptions_)::node_type subscription;
        {
            std::lock_guard lock(mutex_);
            subscription = subscriptions_.extract({topic, callback});
        }
        return subscription.empty() ? S_FALSE : S_OK;
    }

private:
    std::mutex mutex_;
    std::map<std::pair<BMDNotifications, IDeckLinkNotificationCallback*>,
             std::shared_ptr<IDeckLinkNotificationCallback>> subscriptions_;
};

class Device final : public Com<IDeckLink> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        if (same_id(iid, IID_IDeckLinkInput_v10_11)) *out = legacy_input(input_.get());
        else if (same_id(iid, IID_IDeckLinkOutput_v10_11)) *out = legacy_output(output_.get());
        else if (same_id(iid, IID_IDeckLinkOutput_v11_4)) *out = output_v11_4(output_.get());
        else if (same_id(iid, IID_IDeckLinkInput_v14_2_1)) *out = input_.get();
        else if (same_id(iid, IID_IDeckLinkOutput_v14_2_1)) *out = output_.get();
        else if (same_id(iid, IID_IDeckLinkConfiguration_v10_11)) *out = static_cast<IDeckLinkConfiguration_v10_11*>(&config_);
        else if (same_id(iid, IID_IDeckLinkConfiguration_v15_3_1)) *out = static_cast<IDeckLinkConfiguration_v15_3_1*>(&config_);
        else if (same_id(iid, IID_IDeckLinkConfiguration)) *out = static_cast<IDeckLinkConfiguration*>(&config_);
        else if (same_id(iid, IID_IDeckLinkProfileAttributes_v15_3_1))
            *out = static_cast<IDeckLinkProfileAttributes_v15_3_1*>(&attributes_);
        else if (same_id(iid, IID_IDeckLinkProfileAttributes)) *out = static_cast<IDeckLinkProfileAttributes*>(&attributes_);
        else if (same_id(iid, IID_IDeckLinkNotification)) *out = static_cast<IDeckLinkNotification*>(&notification_);
        else if (same_id(iid, IID_IDeckLinkNotification_v15_3_1)) *out = static_cast<IDeckLinkNotification_v15_3_1*>(&notification_);
        else if (same_id(iid, IID_IDeckLinkNotification_v10_11)) *out = static_cast<IDeckLinkNotification_v10_11*>(&notification_);
        else if (same_id(iid, IID_IDeckLinkStatus)) *out = static_cast<IDeckLinkStatus*>(&status_);
        else if (same_id(iid, IID_IDeckLinkStatus_v15_3_1)) *out = static_cast<IDeckLinkStatus_v15_3_1*>(&status_);
        else return query(iid, out, IID_IDeckLink);
        AddRef();
        return S_OK;
    }

    HRESULT GetModelName(DeckString* out) override { return string_value(device_name, out); }
    HRESULT GetDisplayName(DeckString* out) override { return string_value(device_name, out); }

private:
    Configuration config_{this};
    Attributes attributes_{this};
    Notification notification_{this};
    VideoStatus video_;
    Status status_{this, video_};
    std::unique_ptr<IDeckLinkInput_v14_2_1, decltype(&destroy_input)> input_{make_input(this, video_), destroy_input};
    std::unique_ptr<IDeckLinkOutput_v14_2_1, decltype(&destroy_output)> output_{make_output(this, video_), destroy_output};
};

class Iterator final : public Com<IDeckLinkIterator> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override { return query(iid, out, IID_IDeckLinkIterator); }
    HRESULT Next(IDeckLink** out) override
    {
        if (!out) return E_POINTER;
        *out = consumed_.exchange(true) ? nullptr : new Device;
        return *out ? S_OK : S_FALSE;
    }

private:
    std::atomic<bool> consumed_{false};
};

class Discovery final : public Com<IDeckLinkDiscovery> {
public:
    ~Discovery() override { UninstallDeviceNotifications(); }

    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkDiscovery);
    }

    HRESULT InstallDeviceNotifications(IDeckLinkDeviceNotificationCallback* callback) override
    {
        if (!callback) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        if (worker_.joinable() || uninstalling_) return E_FAIL;
        try {
            OwnedCom<Device> device(new Device);
            worker_ = std::thread([callback = retain(callback), device = std::move(device)] {
                callback->DeckLinkDeviceArrived(device.get());
            });
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::system_error&) {
            return E_FAIL;
        }
        return S_OK;
    }

    HRESULT UninstallDeviceNotifications() override
    {
        std::unique_lock lock(mutex_);
        if (uninstalling_) return E_FAIL;
        if (!worker_.joinable()) return S_OK;
        if (worker_.get_id() == std::this_thread::get_id()) {
            worker_.detach();
            return S_OK;
        }
        uninstalling_ = true;
        auto worker = std::move(worker_);
        lock.unlock();
        worker.join();
        lock.lock();
        uninstalling_ = false;
        return S_OK;
    }

private:
    std::mutex mutex_;
    std::thread worker_;
    bool uninstalling_ = false;
};

class ApiInformation final : public Com<IDeckLinkAPIInformation> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override { return query(iid, out, IID_IDeckLinkAPIInformation); }
    HRESULT GetInt(BMDDeckLinkAPIInformationID id, int64_t* out) override
    {
        if (!out) return E_POINTER;
        if (id != BMDDeckLinkAPIVersion) return E_INVALIDARG;
        *out = BLACKMAGIC_DECKLINK_API_VERSION;
        return S_OK;
    }
    HRESULT GetFlag(BMDDeckLinkAPIInformationID, bool*) override { return E_NOTIMPL; }
    HRESULT GetFloat(BMDDeckLinkAPIInformationID, double*) override { return E_NOTIMPL; }
    HRESULT GetString(BMDDeckLinkAPIInformationID id, DeckString* out) override
    {
        return id == BMDDeckLinkAPIVersion ? string_value(BLACKMAGIC_DECKLINK_API_VERSION_STRING, out) : E_INVALIDARG;
    }
};

} // namespace

extern "C" uint32_t emu_local_time_ms()
{
    const auto now = std::chrono::system_clock::now();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  now.time_since_epoch())
                                  .count();
    const auto seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm local{};
    localtime_r(&seconds, &local);
    return static_cast<uint32_t>((local.tm_hour * 60 * 60 + local.tm_min * 60 + local.tm_sec) * 1000 +
                                 milliseconds % 1000);
}

HRESULT get_mode(BMDDisplayMode mode, IDeckLinkDisplayMode** out)
{
    if (!out) return E_POINTER;
    *out = mode == bmdModeHD1080p25 || mode == bmdModeHD1080p24 ? new Mode(mode) : nullptr;
    return *out ? S_OK : E_INVALIDARG;
}

HRESULT mode_iterator(IDeckLinkDisplayModeIterator** out, bool output)
{
    if (!out) return E_POINTER;
    *out = new ModeIterator(output);
    return S_OK;
}

HRESULT supports_mode(BMDVideoConnection connection, BMDDisplayMode mode, BMDPixelFormat format,
                      BMDDisplayMode* actual, bool* supported, bool output)
{
    if (!supported) return E_POINTER;
    *supported = (connection == bmdVideoConnectionUnspecified || connection == bmdVideoConnectionSDI)
                 && (mode == bmdModeHD1080p25 || (output && mode == bmdModeHD1080p24))
                 && (format == bmdFormat8BitYUV || format == bmdFormatUnspecified ||
                     (output && format == bmdFormat10BitYUV));
    if (actual) *actual = *supported ? mode : static_cast<BMDDisplayMode>(bmdModeUnknown);
    return S_OK;
}

extern "C" __attribute__((visibility("default"))) IDeckLinkIterator* CreateDeckLinkIteratorInstance()
{
    try { return new Iterator; }
    catch (const std::bad_alloc&) { return nullptr; }
}

extern "C" __attribute__((visibility("default"))) IDeckLinkAPIInformation* CreateDeckLinkAPIInformationInstance()
{
    return new (std::nothrow) ApiInformation;
}

extern "C" __attribute__((visibility("default"))) IDeckLinkIterator* CreateDeckLinkIteratorInstance_0004()
{
    return CreateDeckLinkIteratorInstance();
}

extern "C" __attribute__((visibility("default"))) IDeckLinkAPIInformation* CreateDeckLinkAPIInformationInstance_0001()
{
    return CreateDeckLinkAPIInformationInstance();
}

extern "C" __attribute__((visibility("default"))) IDeckLinkDiscovery* CreateDeckLinkDiscoveryInstance()
{
    return new (std::nothrow) Discovery;
}

extern "C" __attribute__((visibility("default"))) IDeckLinkDiscovery* CreateDeckLinkDiscoveryInstance_0003()
{
    return CreateDeckLinkDiscoveryInstance();
}
