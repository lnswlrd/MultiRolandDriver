#include "RolandUSBDevice.h"
#include "USBMIDIParser.h"
#include <CoreMIDI/MIDIDriver.h>
#include <CoreMIDI/MIDISetup.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOMessage.h>
#include <os/log.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <vector>
#include <mutex>

static os_log_t sLog = os_log_create("se.cutup.MultiRolandDriver", "driver");

// Custom CoreMIDI property keys stored in the persistent MIDI setup database.
// Used to match physical USB devices to their persistent MIDIDeviceRef entries.
#define kRolandLocationProperty     CFSTR("Roland-Loc")
#define kRolandVendorProductProperty CFSTR("Roland-VP")

// Factory UUID — must match Info.plist CFPlugInFactories key
#define kDriverFactoryUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0xE3, 0xE5, 0xB6, 0xC8, 0x2F, 0x4A, 0x4B, 0x1D, \
    0x9C, 0x7E, 0xA8, 0xD2, 0xF1, 0xB3, 0xC5, 0xE7)

// ---------- Forward declarations ----------
static HRESULT  DrvQueryInterface(void *self, REFIID iid, LPVOID *ppv);
static ULONG    DrvAddRef(void *self);
static ULONG    DrvRelease(void *self);
static OSStatus DrvFindDevices(MIDIDriverRef self, MIDIDeviceListRef devList);
static OSStatus DrvStart(MIDIDriverRef self, MIDIDeviceListRef devList);
static OSStatus DrvStop(MIDIDriverRef self);
static OSStatus DrvConfigure(MIDIDriverRef self, MIDIDeviceRef device);
static OSStatus DrvSend(MIDIDriverRef self, const MIDIPacketList *pktlist,
                         void *destConnRefCon, void *endptRefCon);
static OSStatus DrvEnableSource(MIDIDriverRef self, MIDIEndpointRef src, Boolean enabled);
static OSStatus DrvFlush(MIDIDriverRef self, MIDIEndpointRef dest,
                          void *destConnRefCon0, void *destConnRefCon1);
static OSStatus DrvMonitor(MIDIDriverRef self, MIDIEndpointRef dest,
                            const MIDIPacketList *pktlist);
static OSStatus DrvSendPackets(MIDIDriverRef self, const MIDIEventList *evtlist,
                                void *destRefCon1, void *destRefCon2);
static OSStatus DrvMonitorEvents(MIDIDriverRef self, MIDIEndpointRef dest,
                                  const MIDIEventList *evtlist);

// ---------- Vtable ----------
static MIDIDriverInterface sDriverVtable = {
    NULL,               // _reserved
    DrvQueryInterface,
    DrvAddRef,
    DrvRelease,
    DrvFindDevices,
    DrvStart,
    DrvStop,
    DrvConfigure,
    DrvSend,
    DrvEnableSource,
    DrvFlush,
    DrvMonitor,
    DrvSendPackets,
    DrvMonitorEvents
};

// ---------- Port mapping for outgoing MIDI routing ----------
struct PortMapping {
    RolandUSBDevice *device;
    uint8_t cable;
};

// ---------- Driver state ----------
struct MultiRolandDriverState {
    MIDIDriverInterface *vtable;    // Must be first field (COM layout)
    UInt32 refCount;
    int    mVersion;               // 1 = kMIDIDriverInterfaceID, 2 = kMIDIDriverInterface2ID
    CFUUIDRef factoryID;

    std::vector<RolandUSBDevice *> devices;
    std::vector<PortMapping> portMappings;
    std::mutex devicesMutex;

    // USB hotplug notification
    IONotificationPortRef notifyPort;
    io_iterator_t addedIter;
    CFRunLoopRef runLoop;

    MultiRolandDriverState()
        : vtable(&sDriverVtable)
        , refCount(1)
        , mVersion(1)
        , factoryID(nullptr)
        , notifyPort(nullptr)
        , addedIter(0)
        , runLoop(nullptr) {}

    ~MultiRolandDriverState() {
        for (auto *dev : devices)
            delete dev;
    }
};

static inline MultiRolandDriverState *GetState(void *self) {
    return reinterpret_cast<MultiRolandDriverState *>(self);
}

static inline MultiRolandDriverState *GetState(MIDIDriverRef self) {
    return reinterpret_cast<MultiRolandDriverState *>(self);
}

// ---------- IUnknown ----------

static HRESULT DrvQueryInterface(void *self, REFIID iid, LPVOID *ppv)
{
    CFUUIDRef requestedUUID = CFUUIDCreateFromUUIDBytes(NULL, iid);
    auto *state = GetState(self);

    // Prefer v2 interface — MIDIServer will call Start with the current
    // persistent MIDISetup device list, and FindDevices is NOT called.
    if (CFEqual(requestedUUID, kMIDIDriverInterface2ID)) {
        CFRelease(requestedUUID);
        state->mVersion = 2;
        DrvAddRef(self);
        *ppv = self;
        return S_OK;
    }

    // Fall back to v1 — FindDevices will be called before Start.
    if (CFEqual(requestedUUID, IUnknownUUID) ||
        CFEqual(requestedUUID, kMIDIDriverInterfaceID)) {
        CFRelease(requestedUUID);
        state->mVersion = 1;
        DrvAddRef(self);
        *ppv = self;
        return S_OK;
    }

    CFRelease(requestedUUID);
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG DrvAddRef(void *self)
{
    auto *state = GetState(self);
    return ++state->refCount;
}

static ULONG DrvRelease(void *self)
{
    auto *state = GetState(self);
    UInt32 count = --state->refCount;
    if (count == 0) {
        CFPlugInRemoveInstanceForFactory(state->factoryID);
        CFRelease(state->factoryID);
        delete state;
    }
    return count;
}

// ---------- USB scanning ----------

static void ScanUSBDevices(MultiRolandDriverState *state, MIDIDriverRef driverRef)
{
    CFMutableDictionaryRef matchDict = IOServiceMatching("IOUSBHostDevice");
    if (!matchDict) return;

    io_iterator_t iter = 0;
    kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, matchDict, &iter);
    if (kr != kIOReturnSuccess) return;

    io_service_t usbService;
    while ((usbService = IOIteratorNext(iter)) != 0) {
        // Read vendor ID and filter for Roland
        CFNumberRef vidRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
            usbService, CFSTR("idVendor"), NULL, 0);
        if (vidRef) {
            SInt32 vid = 0;
            CFNumberGetValue(vidRef, kCFNumberSInt32Type, &vid);
            CFRelease(vidRef);
            if ((uint16_t)vid != kRolandVendorIDValue) {
                IOObjectRelease(usbService);
                continue;
            }
        } else {
            IOObjectRelease(usbService);
            continue;
        }

        CFNumberRef pidRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
            usbService, CFSTR("idProduct"), NULL, 0);

        if (pidRef) {
            SInt32 pid = 0;
            CFNumberGetValue(pidRef, kCFNumberSInt32Type, &pid);
            CFRelease(pidRef);

            const RolandDeviceInfo *info = FindRolandDevice((uint16_t)pid);
            if (info) {
                // Get location ID to identify duplicates
                UInt32 locID = 0;
                CFNumberRef locRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
                    usbService, CFSTR("locationID"), NULL, 0);
                if (locRef) {
                    CFNumberGetValue(locRef, kCFNumberSInt32Type, &locID);
                    CFRelease(locRef);
                }

                bool alreadyTracked = false;
                for (auto *dev : state->devices) {
                    if (dev->locationID == (uint64_t)locID) {
                        alreadyTracked = true;
                        break;
                    }
                }

                if (!alreadyTracked) {
                    auto *dev = new RolandUSBDevice(usbService, info);
                    dev->driverRef = driverRef;
                    dev->locationID = locID;
                    state->devices.push_back(dev);
                    os_log(sLog, "Found %{public}s (PID 0x%04X)",
                           info->name, info->productID);
                }
            }
        }

        IOObjectRelease(usbService);
    }

    IOObjectRelease(iter);
}

// ---------- Realtime thread priority ----------

static void SetRealtimePriority()
{
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    double nsToAbs = (double)timebase.denom / (double)timebase.numer;

    thread_time_constraint_policy_data_t policy;
    policy.period      = (uint32_t)(1000000 * nsToAbs);  // 1ms
    policy.computation = (uint32_t)(500000 * nsToAbs);   // 0.5ms
    policy.constraint  = (uint32_t)(1000000 * nsToAbs);  // 1ms
    policy.preemptible = true;

    thread_policy_set(mach_thread_self(),
                      THREAD_TIME_CONSTRAINT_POLICY,
                      (thread_policy_t)&policy,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);

    os_log(sLog, "Realtime thread priority set");
}

// ---------- Device removal callback ----------

static void DeviceRemoved(void *refCon, io_service_t /*service*/,
                           natural_t messageType, void * /*messageArgument*/)
{
    if (messageType != kIOMessageServiceIsTerminated) return;

    auto *dev = static_cast<RolandUSBDevice *>(refCon);
    os_log(sLog, "DeviceRemoved: %{public}s disconnected", dev->deviceInfo->name);

    dev->StopIO();
    dev->Close();
    dev->isOnline = false;

    // Mark offline so Audio MIDI Setup grays it out.
    // Use MIDISetupRemoveDevice only for hotplug-created devices (those added
    // via MIDISetupAddDevice). Devices from FindDevices stay in setup persistently.
    if (dev->midiDevice)
        MIDIObjectSetIntegerProperty(dev->midiDevice, kMIDIPropertyOffline, 1);

    if (dev->removalNotification) {
        IOObjectRelease(dev->removalNotification);
        dev->removalNotification = 0;
    }
}

static void RegisterRemovalNotification(MultiRolandDriverState *state, RolandUSBDevice *dev)
{
    if (!state->notifyPort) return;

    kern_return_t kr = IOServiceAddInterestNotification(
        state->notifyPort, dev->service,
        kIOGeneralInterest, DeviceRemoved, dev,
        &dev->removalNotification);

    if (kr != kIOReturnSuccess) {
        os_log_error(sLog, "RegisterRemovalNotification: failed for %{public}s (0x%x)",
                     dev->deviceInfo->name, kr);
    }
}

// Defined after DeviceAdded — forward-declared here so DeviceAdded can call them
static MIDIDeviceRef FindOrCreateMIDIDevice(MIDIDriverRef driverRef,
                                            RolandUSBDevice *dev,
                                            MultiRolandDriverState *state);
static void SetupPortMappings(MultiRolandDriverState *state, RolandUSBDevice *dev);

// ---------- Hotplug callback ----------

static void DeviceAdded(void *refCon, io_iterator_t iterator)
{
    auto *state = reinterpret_cast<MultiRolandDriverState *>(refCon);

    io_service_t usbService;
    while ((usbService = IOIteratorNext(iterator)) != 0) {
        // Filter for Roland vendor ID
        CFNumberRef vidRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
            usbService, CFSTR("idVendor"), NULL, 0);
        if (vidRef) {
            SInt32 vid = 0;
            CFNumberGetValue(vidRef, kCFNumberSInt32Type, &vid);
            CFRelease(vidRef);
            if ((uint16_t)vid != kRolandVendorIDValue) {
                IOObjectRelease(usbService);
                continue;
            }
        } else {
            IOObjectRelease(usbService);
            continue;
        }

        CFNumberRef pidRef = (CFNumberRef)IORegistryEntryCreateCFProperty(
            usbService, CFSTR("idProduct"), NULL, 0);

        if (pidRef) {
            SInt32 pid = 0;
            CFNumberGetValue(pidRef, kCFNumberSInt32Type, &pid);
            CFRelease(pidRef);

            const RolandDeviceInfo *info = FindRolandDevice((uint16_t)pid);
            if (info) {
                // Read location ID
                UInt32 locID = 0;
                CFNumberRef locRef2 = (CFNumberRef)IORegistryEntryCreateCFProperty(
                    usbService, CFSTR("locationID"), NULL, 0);
                if (locRef2) {
                    CFNumberGetValue(locRef2, kCFNumberSInt32Type, &locID);
                    CFRelease(locRef2);
                }

                // Wait for USB interfaces to settle after hotplug.
                usleep(500000); // 500ms

                std::lock_guard<std::mutex> lock(state->devicesMutex);
                MIDIDriverRef driverRef = (MIDIDriverRef)state;

                // Skip if this locationID is already tracked and online
                // (happens when the drain in DrvStart sees a device that
                // FindDevices + DrvStart already opened).
                bool alreadyOnline = false;
                for (auto *dev : state->devices) {
                    if (dev->isOnline && dev->locationID == (uint64_t)locID) {
                        alreadyOnline = true;
                        break;
                    }
                }
                if (alreadyOnline) {
                    IOObjectRelease(usbService);
                    continue;
                }

                // Check if we already have an offline device with same locationID
                // (device was disconnected and reconnected).
                RolandUSBDevice *existingDev = nullptr;
                for (auto *dev : state->devices) {
                    if (dev->isOnline || dev->deviceInfo->productID != info->productID)
                        continue;
                    if (!existingDev || dev->locationID == (uint64_t)locID)
                        existingDev = dev;
                }

                if (existingDev) {
                    // Reconnect existing offline device
                    existingDev->UpdateService(usbService);
                    existingDev->locationID = locID;
                    if (existingDev->midiDevice)
                        MIDIObjectSetIntegerProperty(existingDev->midiDevice,
                                                     kRolandLocationProperty, (SInt32)locID);
                    if (existingDev->Open()) {
                        CFRunLoopRef rl = state->runLoop ? state->runLoop
                                                         : CFRunLoopGetCurrent();
                        existingDev->StartIO(rl);
                        existingDev->isOnline = true;
                        RegisterRemovalNotification(state, existingDev);

                        if (existingDev->midiDevice)
                            MIDIObjectSetIntegerProperty(existingDev->midiDevice,
                                                         kMIDIPropertyOffline, 0);

                        os_log(sLog, "Hotplug: reconnected %{public}s", info->name);
                    } else {
                        os_log_error(sLog, "Hotplug: failed to reopen %{public}s", info->name);
                    }
                } else {
                    // Brand-new device — find or create persistent MIDIDevice.
                    auto *dev = new RolandUSBDevice(usbService, info);
                    dev->driverRef = driverRef;
                    dev->locationID = locID;

                    dev->midiDevice = FindOrCreateMIDIDevice(driverRef, dev, state);
                    SetupPortMappings(state, dev);

                    if (dev->Open()) {
                        CFRunLoopRef rl = state->runLoop ? state->runLoop
                                                         : CFRunLoopGetCurrent();
                        dev->StartIO(rl);
                        dev->isOnline = true;
                        MIDIObjectSetIntegerProperty(dev->midiDevice,
                                                     kMIDIPropertyOffline, 0);
                        RegisterRemovalNotification(state, dev);
                        os_log(sLog, "Hotplug: added %{public}s (%u port(s))",
                               info->name, info->numPorts);
                    } else {
                        MIDIObjectSetIntegerProperty(dev->midiDevice,
                                                     kMIDIPropertyOffline, 1);
                    }
                    state->devices.push_back(dev);
                }
            }
        }

        IOObjectRelease(usbService);
    }
}

// ---------- Persistent device lookup / creation ----------

static UInt32 VendorProductOf(const RolandUSBDevice *dev)
{
    return ((UInt32)kRolandVendorIDValue << 16) | dev->deviceInfo->productID;
}

static bool IsBound(const MultiRolandDriverState *state, MIDIDeviceRef candidate)
{
    for (auto *dev : state->devices) {
        if (dev->midiDevice == candidate)
            return true;
    }
    return false;
}

enum class Match {
    ModelAndLocation,   // same model on the same USB port
    Model,              // same model, moved to another port
    LegacyLocation      // entry without a stored model, same port and port count
};

// Returns a stored MIDIDevice for this USB device that no other device is using.
static MIDIDeviceRef FindStoredDevice(MIDIDeviceListRef list, const RolandUSBDevice *dev,
                                      const MultiRolandDriverState *state, Match match)
{
    ItemCount n = MIDIDeviceListGetNumberOfDevices(list);
    for (ItemCount i = 0; i < n; i++) {
        MIDIDeviceRef candidate = MIDIDeviceListGetDevice(list, i);
        if (IsBound(state, candidate))
            continue;

        SInt32 storedVP = 0, storedLoc = 0;
        bool hasVP  = MIDIObjectGetIntegerProperty(candidate,
                          kRolandVendorProductProperty, &storedVP) == noErr;
        bool hasLoc = MIDIObjectGetIntegerProperty(candidate,
                          kRolandLocationProperty, &storedLoc) == noErr;
        bool sameModel = hasVP && (UInt32)storedVP == VendorProductOf(dev);
        bool sameLoc   = hasLoc && (UInt32)storedLoc == (UInt32)dev->locationID;

        if ((match == Match::ModelAndLocation && sameModel && sameLoc)
            || (match == Match::Model && sameModel)
            || (match == Match::LegacyLocation && !hasVP && sameLoc
                && MIDIDeviceGetNumberOfEntities(candidate) == dev->deviceInfo->numPorts))
            return candidate;
    }
    return 0;
}

// Find the stored MIDIDevice for this physical device in CoreMIDI's persistent
// setup database, or create and register a new one.
//
// Entities (ports) are only created on first registration; subsequent uses
// re-read them from the persistent MIDIDevice. This is what makes AMS show
// port triangles correctly for multi-port devices.
static MIDIDeviceRef FindOrCreateMIDIDevice(MIDIDriverRef driverRef,
                                             RolandUSBDevice *dev,
                                             MultiRolandDriverState *state)
{
    UInt32 vendorProduct = VendorProductOf(dev);

    MIDIDeviceRef result = 0;
    MIDIDeviceListRef persistentList = MIDIGetDriverDeviceList(driverRef);
    if (persistentList) {
        os_log(sLog, "FindOrCreate: persistent list has %lu device(s) for %{public}s",
               (unsigned long)MIDIDeviceListGetNumberOfDevices(persistentList),
               dev->deviceInfo->name);

        for (Match match : { Match::ModelAndLocation, Match::Model, Match::LegacyLocation }) {
            result = FindStoredDevice(persistentList, dev, state, match);
            if (result) break;
        }

        MIDIDeviceListDispose(persistentList);
    } else {
        os_log(sLog, "FindOrCreate: MIDIGetDriverDeviceList returned NULL for %{public}s",
               dev->deviceInfo->name);
    }

    if (!result) {
        // Never seen before — create device + entities and store permanently.
        CFStringRef devName = CFStringCreateWithCString(
            NULL, dev->deviceInfo->name, kCFStringEncodingUTF8);
        OSStatus cErr = MIDIDeviceCreate(driverRef, devName, CFSTR("Roland"), devName, &result);
        os_log(sLog, "FindOrCreate: MIDIDeviceCreate err=%d ref=%lu",
               (int)cErr, (unsigned long)result);
        for (uint8_t p = 0; p < dev->deviceInfo->numPorts; p++) {
            MIDIEntityRef ent = 0;
            CFStringRef portName = CFStringCreateWithCString(
                NULL, dev->deviceInfo->ports[p].name, kCFStringEncodingUTF8);
            OSStatus eErr = MIDIDeviceAddEntity(result, portName, false, 1, 1, &ent);
            os_log(sLog, "FindOrCreate:   AddEntity[%u] err=%d ent=%lu",
                   p, (int)eErr, (unsigned long)ent);
            CFRelease(portName);
        }
        // Add to global MIDI setup so AMS and all CoreMIDI clients can see the device.
        OSStatus aErr = MIDISetupAddDevice(result);
        os_log(sLog, "FindOrCreate: MIDISetupAddDevice err=%d", (int)aErr);
        CFRelease(devName);
        os_log(sLog, "FindOrCreate: new MIDIDevice for %{public}s",
               dev->deviceInfo->name);
    } else {
        ItemCount nEnt = MIDIDeviceGetNumberOfEntities(result);
        os_log(sLog, "FindOrCreate: reusing ref=%lu numEntities=%lu for %{public}s",
               (unsigned long)result, (unsigned long)nEnt, dev->deviceInfo->name);
    }

    // Persist current locationID and VID/PID for next-session matching.
    MIDIObjectSetIntegerProperty(result, kRolandLocationProperty,
                                 (SInt32)dev->locationID);
    MIDIObjectSetIntegerProperty(result, kRolandVendorProductProperty,
                                 (SInt32)vendorProduct);
    return result;
}

// Attach entity/endpoint refs to a RolandUSBDevice from its MIDIDeviceRef,
// and rebuild portMappings entries.
static void SetupPortMappings(MultiRolandDriverState *state, RolandUSBDevice *dev)
{
    ItemCount numEntities = MIDIDeviceGetNumberOfEntities(dev->midiDevice);
    os_log(sLog, "SetupPortMappings: %{public}s midiDevice=%lu numEntities=%lu expected=%u",
           dev->deviceInfo->name, (unsigned long)dev->midiDevice,
           (unsigned long)numEntities, dev->deviceInfo->numPorts);
    for (ItemCount p = 0;
         p < numEntities && p < (ItemCount)dev->deviceInfo->numPorts; p++)
    {
        MIDIEntityRef ent = MIDIDeviceGetEntity(dev->midiDevice, p);
        dev->midiEntities[p] = ent;
        ItemCount nSrc  = MIDIEntityGetNumberOfSources(ent);
        ItemCount nDest = MIDIEntityGetNumberOfDestinations(ent);
        dev->midiSources[p] = nSrc  > 0 ? MIDIEntityGetSource(ent, 0)      : 0;
        dev->midiDests[p]   = nDest > 0 ? MIDIEntityGetDestination(ent, 0) : 0;
        size_t globalIdx = state->portMappings.size();
        state->portMappings.push_back({dev, dev->deviceInfo->ports[p].cable});
        if (dev->midiDests[p])
            MIDIEndpointSetRefCons(dev->midiDests[p],
                                   (void *)(uintptr_t)(globalIdx + 1), NULL);
        os_log(sLog,
               "SetupPortMappings:   [%lu] ent=%lu nSrc=%lu nDest=%lu src=%lu dst=%lu",
               (unsigned long)p, (unsigned long)ent,
               (unsigned long)nSrc, (unsigned long)nDest,
               (unsigned long)dev->midiSources[p],
               (unsigned long)dev->midiDests[p]);
    }
}

// ---------- MIDIDriverInterface ----------

static OSStatus DrvFindDevices(MIDIDriverRef self, MIDIDeviceListRef devList)
{
    auto *state = GetState(self);

    // For v2 drivers MIDIServer does NOT call FindDevices at all; this
    // stub is only here in case MIDIServer falls back to v1 negotiation.
    os_log(sLog, "FindDevices called (mVersion=%d)", state->mVersion);

    if (state->mVersion == 2) {
        // v2: FindDevices is a no-op — Start receives the persistent device
        // list directly from CoreMIDI's MIDISetup database.
        return noErr;
    }

    // v1 fallback: scan USB, create devices, populate devList.
    ScanUSBDevices(state, self);

    for (auto *dev : state->devices) {
        if (!dev->midiDevice)
            dev->midiDevice = FindOrCreateMIDIDevice(self, dev, state);
        else
            os_log(sLog, "FindDevices(v1): reusing cached ref=%lu for %{public}s",
                   (unsigned long)dev->midiDevice, dev->deviceInfo->name);
        MIDIDeviceListAddDevice(devList, dev->midiDevice);
        os_log(sLog, "FindDevices(v1): added %{public}s to devList", dev->deviceInfo->name);
    }
    os_log(sLog, "FindDevices(v1): %zu device(s)", state->devices.size());
    return noErr;
}

static OSStatus DrvStart(MIDIDriverRef self, MIDIDeviceListRef devList)
{
    auto *state = GetState(self);
    state->runLoop = CFRunLoopGetCurrent();
    SetRealtimePriority();

    os_log(sLog, "Start: mVersion=%d", state->mVersion);

    // For v2 drivers, devList contains all devices in the persistent MIDISetup
    // database that are owned by this driver.  We match each against a physically
    // present USB device (by locationID property) and mark it online or offline.
    //
    // For v1 drivers, devList is what FindDevices populated; we just iterate it.
    //
    // In both cases the algorithm is the same; the difference is who filled devList.

    // Drop device objects left over from an earlier Start/Stop cycle (already
    // closed by DrvStop), so the scan reflects what is connected now.
    if (state->mVersion == 2) {
        for (auto *dev : state->devices)
            delete dev;
        state->devices.clear();
    }

    ScanUSBDevices(state, self);  // populate state->devices from USB

    // Mark every persistent device offline initially, and clear its routing so
    // that a switched-off device can never point at another one.
    ItemCount numPersistent = MIDIDeviceListGetNumberOfDevices(devList);
    os_log(sLog, "Start: devList has %lu entry(s)", (unsigned long)numPersistent);
    for (ItemCount i = 0; i < numPersistent; i++) {
        MIDIDeviceRef stored = MIDIDeviceListGetDevice(devList, i);
        MIDIObjectSetIntegerProperty(stored, kMIDIPropertyOffline, 1);
        for (ItemCount e = 0; e < MIDIDeviceGetNumberOfEntities(stored); e++) {
            MIDIEntityRef ent = MIDIDeviceGetEntity(stored, e);
            for (ItemCount d = 0; d < MIDIEntityGetNumberOfDestinations(ent); d++)
                MIDIEndpointSetRefCons(MIDIEntityGetDestination(ent, d), NULL, NULL);
        }
    }

    state->portMappings.clear();

    // Must exist before any device is opened: without it no removal notification
    // is registered, and a power-cycled device is never reopened.
    state->notifyPort = IONotificationPortCreate(kIOMainPortDefault);
    if (state->notifyPort) {
        CFRunLoopAddSource(state->runLoop,
                           IONotificationPortGetRunLoopSource(state->notifyPort),
                           kCFRunLoopDefaultMode);
    }

    // Claim exact matches for all devices first, so that a device that has moved
    // to another port cannot take the entry belonging to one that has not.
    for (auto *dev : state->devices)
        dev->midiDevice = FindStoredDevice(devList, dev, state, Match::ModelAndLocation);

    for (auto *dev : state->devices) {
        if (dev->midiDevice) {
            os_log(sLog, "Start: matched persistent ref=%lu for %{public}s",
                   (unsigned long)dev->midiDevice, dev->deviceInfo->name);
        } else {
            dev->midiDevice = FindOrCreateMIDIDevice(self, dev, state);
        }
        MIDIObjectSetIntegerProperty(dev->midiDevice, kRolandLocationProperty,
                                     (SInt32)dev->locationID);

        SetupPortMappings(state, dev);

        if (dev->Open()) {
            dev->StartIO(state->runLoop);
            dev->isOnline = true;
            MIDIObjectSetIntegerProperty(dev->midiDevice, kMIDIPropertyOffline, 0);
            RegisterRemovalNotification(state, dev);
            os_log(sLog, "Start: opened %{public}s", dev->deviceInfo->name);
        } else {
            dev->isOnline = false;
            MIDIObjectSetIntegerProperty(dev->midiDevice, kMIDIPropertyOffline, 1);
            os_log(sLog, "Start: %{public}s not ready", dev->deviceInfo->name);
        }
    }

    // Stored devices that are switched off are kept. Only remove entries without a
    // stored model, and surplus entries for a model that is connected.
    for (ItemCount i = 0; i < numPersistent; i++) {
        MIDIDeviceRef stored = MIDIDeviceListGetDevice(devList, i);
        if (IsBound(state, stored))
            continue;

        SInt32 storedVP = 0;
        bool remove = MIDIObjectGetIntegerProperty(stored,
                          kRolandVendorProductProperty, &storedVP) != noErr;
        for (auto *dev : state->devices) {
            if (!remove && (UInt32)storedVP == VendorProductOf(dev))
                remove = true;
        }
        if (remove) {
            OSStatus err = MIDISetupRemoveDevice(stored);
            os_log(sLog, "Start: removed orphan persistent entry [%lu] err=%d",
                   (unsigned long)i, (int)err);
        }
    }

    // Register for USB hotplug notifications.
    if (state->notifyPort) {
        CFMutableDictionaryRef matchDict = IOServiceMatching("IOUSBHostDevice");
        if (matchDict) {
            IOServiceAddMatchingNotification(
                state->notifyPort, kIOFirstMatchNotification,
                matchDict, DeviceAdded, state, &state->addedIter);
            io_service_t svc;
            while ((svc = IOIteratorNext(state->addedIter)) != 0)
                IOObjectRelease(svc);
        }
    }

    os_log(sLog, "Started (%zu device(s), %zu port(s))",
           state->devices.size(), state->portMappings.size());
    return noErr;
}

static OSStatus DrvStop(MIDIDriverRef self)
{
    auto *state = GetState(self);

    if (state->addedIter) {
        IOObjectRelease(state->addedIter);
        state->addedIter = 0;
    }

    if (state->notifyPort) {
        IONotificationPortDestroy(state->notifyPort);
        state->notifyPort = nullptr;
    }

    for (auto *dev : state->devices) {
        if (dev->removalNotification) {
            IOObjectRelease(dev->removalNotification);
            dev->removalNotification = 0;
        }
        dev->StopIO();
        dev->Close();
        dev->isOnline = false;
    }

    os_log(sLog, "Stopped");
    return noErr;
}

static OSStatus DrvConfigure(MIDIDriverRef /*self*/, MIDIDeviceRef /*device*/)
{
    return noErr;
}

static OSStatus DrvSend(MIDIDriverRef self, const MIDIPacketList *pktlist,
                         void *destConnRefCon, void * /*endptRefCon*/)
{
    auto *state = GetState(self);

    // MIDIEndpointSetRefCons ref1 is delivered as destConnRefCon (3rd param).
    // endptRefCon (4th param) is always 0 and must not be used for port lookup.
    size_t idx = (size_t)(uintptr_t)destConnRefCon;

    const MIDIPacket *pkt = &pktlist->packet[0];
    for (UInt32 i = 0; i < pktlist->numPackets; i++) {
        if (pkt->length > 0) {
            // Destinations without a route (switched-off devices) are dropped
            if (idx > 0 && idx <= state->portMappings.size()) {
                auto &pm = state->portMappings[idx - 1];
                pm.device->SendMIDI(pm.cable, pkt->data, pkt->length);
            }
        }
        pkt = MIDIPacketNext(pkt);
    }

    return noErr;
}

static OSStatus DrvEnableSource(MIDIDriverRef /*self*/, MIDIEndpointRef /*src*/,
                                 Boolean /*enabled*/)
{
    return noErr;
}

static OSStatus DrvFlush(MIDIDriverRef /*self*/, MIDIEndpointRef /*dest*/,
                          void * /*destConnRefCon0*/, void * /*destConnRefCon1*/)
{
    return noErr;
}

static OSStatus DrvMonitor(MIDIDriverRef /*self*/, MIDIEndpointRef /*dest*/,
                            const MIDIPacketList * /*pktlist*/)
{
    return noErr;
}

static OSStatus DrvSendPackets(MIDIDriverRef /*self*/,
                                const MIDIEventList * /*evtlist*/,
                                void * /*destRefCon1*/, void * /*destRefCon2*/)
{
    // MIDI 2.0 UMP sending — not implemented (MIDI 1.0 devices)
    return noErr;
}

static OSStatus DrvMonitorEvents(MIDIDriverRef /*self*/, MIDIEndpointRef /*dest*/,
                                  const MIDIEventList * /*evtlist*/)
{
    return noErr;
}

// ---------- CFPlugIn factory ----------

extern "C" __attribute__((visibility("default")))
void *MultiRolandDriverCreate(CFAllocatorRef /*alloc*/, CFUUIDRef typeUUID)
{
    if (!CFEqual(typeUUID, kMIDIDriverTypeID))
        return NULL;

    auto *state = new MultiRolandDriverState();
    state->factoryID = (CFUUIDRef)CFRetain(kDriverFactoryUUID);

    CFPlugInAddInstanceForFactory(state->factoryID);

    os_log(sLog, "MultiRolandDriver v1.6.0 loaded");
    return state;
}
