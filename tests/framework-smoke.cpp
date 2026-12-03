#include "common.hpp"

#include <condition_variable>
#include <iostream>
#include <mutex>

namespace {

template<class T>
bool supports_1080p25(IDeckLink* device, REFIID iid, uint32_t flags)
{
    void* pointer = nullptr;
    if (device->QueryInterface(iid, &pointer) != S_OK || !pointer) return false;
    OwnedCom<T> io(static_cast<T*>(pointer));
    BMDDisplayModeSupport_v10_11 support = bmdDisplayModeNotSupported_v10_11;
    return io->DoesSupportVideoMode(bmdModeHD1080p25, bmdFormat8BitYUV, flags, &support, nullptr) == S_OK
        && support == bmdDisplayModeSupported_v10_11;
}

bool supports_resolve_output(IDeckLink* device)
{
    void* pointer = nullptr;
    if (device->QueryInterface(IID_IDeckLinkOutput_v11_4, &pointer) != S_OK || !pointer) return false;
    OwnedCom<IDeckLinkOutput_v11_4> output(static_cast<IDeckLinkOutput_v11_4*>(pointer));
    bool supported = false;
    if (output->DoesSupportVideoMode(bmdVideoConnectionSDI, bmdModeHD1080p25, bmdFormat8BitYUV,
                                    bmdSupportedVideoModeDefault, nullptr, &supported) != S_OK || !supported)
        return false;
    if (device->QueryInterface(IID_IDeckLinkNotification_v10_11, &pointer) != S_OK || !pointer) return false;
    OwnedCom<IDeckLinkNotification_v10_11> notifications(static_cast<IDeckLinkNotification_v10_11*>(pointer));
    return true;
}

bool has_profile_attributes_v15_3_1(IDeckLink* device)
{
    void* pointer = nullptr;
    if (device->QueryInterface(IID_IDeckLinkProfileAttributes_v15_3_1, &pointer) != S_OK || !pointer)
        return false;
    OwnedCom<IDeckLinkProfileAttributes_v15_3_1> attributes(
        static_cast<IDeckLinkProfileAttributes_v15_3_1*>(pointer));
    int64_t video = 0;
    int64_t audio = 0;
    return attributes->GetInt(BMDDeckLinkVideoInputConnections, &video) == S_OK
        && video == bmdVideoConnectionSDI
        && attributes->GetInt(BMDDeckLinkAudioOutputConnections, &audio) == S_OK
        && audio == bmdAudioConnectionEmbedded;
}

class Notification final : public Com<IDeckLinkDeviceNotificationCallback> {
public:
    HRESULT QueryInterface(REFIID iid, void** out) override
    {
        return query(iid, out, IID_IDeckLinkDeviceNotificationCallback);
    }

    HRESULT DeckLinkDeviceArrived(IDeckLink* device) override
    {
        CFStringRef name = nullptr;
        const auto status = device->GetDisplayName(&name);
        const bool valid = status == S_OK && name && CFEqual(name, CFSTR("Virtual DeckLink"));
        if (name) CFRelease(name);

        std::lock_guard lock(mutex);
        arrived = valid && supports_resolve_output(device) && has_profile_attributes_v15_3_1(device)
            && supports_1080p25<IDeckLinkInput_v10_11>(device, IID_IDeckLinkInput_v10_11, bmdVideoInputFlagDefault)
            && supports_1080p25<IDeckLinkOutput_v10_11>(device, IID_IDeckLinkOutput_v10_11, bmdVideoOutputFlagDefault);
        changed.notify_one();
        return S_OK;
    }

    HRESULT DeckLinkDeviceRemoved(IDeckLink*) override { return S_OK; }

    std::mutex mutex;
    std::condition_variable changed;
    bool arrived = false;
};

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return 1;

    const auto* path = reinterpret_cast<const UInt8*>(argv[1]);
    const auto url = CFURLCreateFromFileSystemRepresentation(nullptr, path, std::strlen(argv[1]), true);
    if (!url) return 1;
    const auto bundle = CFBundleCreate(nullptr, url);
    CFRelease(url);
    if (!bundle) return 1;

    const auto create_iterator = reinterpret_cast<IDeckLinkIterator* (*)()>(
        CFBundleGetFunctionPointerForName(bundle, CFSTR("CreateDeckLinkIteratorInstance_0004")));
    const auto create_discovery = reinterpret_cast<IDeckLinkDiscovery* (*)()>(
        CFBundleGetFunctionPointerForName(bundle, CFSTR("CreateDeckLinkDiscoveryInstance_0003")));
    if (!create_iterator || !create_discovery) {
        std::cerr << "DeckLink factory symbols missing\n";
        CFRelease(bundle);
        return 1;
    }

    bool detected = false;
    {
        OwnedCom<IDeckLinkIterator> iterator(create_iterator());
        IDeckLink* device = nullptr;
        if (iterator && iterator->Next(&device) == S_OK && device) {
            OwnedCom<IDeckLink> enumerated(device);
            OwnedCom<IDeckLinkDiscovery> discovery(create_discovery());
            OwnedCom<Notification> notification(new Notification);
            if (discovery && discovery->InstallDeviceNotifications(notification.get()) == S_OK) {
                {
                    std::unique_lock lock(notification->mutex);
                    detected = notification->changed.wait_for(lock, std::chrono::seconds(2),
                        [&] { return notification->arrived; });
                }
                detected = discovery->UninstallDeviceNotifications() == S_OK && detected;
            }
        }
    }
    CFRelease(bundle);
    if (detected) std::cout << "DeckLink framework loading and device discovery passed\n";
    else std::cerr << "DeckLink device discovery failed\n";
    return detected ? 0 : 1;
}
