// In-process isochronous USB stream & inline YUY2/PCM demuxer for Elgato HD60 S.
// Derived from macos/vendor/hd60s-arm64 (Copyright (c) 2026 adam8113, MIT License).

#include "HD60SStream.h"
#include "hd60s_ids.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

namespace {

constexpr uint16_t kTargetMCU = 0x5066;
constexpr uint16_t kTargetVideo = 0x509c;

constexpr size_t kDefaultVideoWidth = 1920;
constexpr size_t kDefaultVideoHeight = 1080;
constexpr size_t kMinVideoWidth = 320;
constexpr size_t kMaxVideoWidth = 2048;
constexpr size_t kMinLineBytes = kMinVideoWidth * 2;
constexpr size_t kMaxLineBytes = kMaxVideoWidth * 2;
constexpr size_t kMinVideoHeight = 240;
constexpr size_t kMaxVideoHeight = 1200;
constexpr size_t kAudioChunkBytes = (48000 / 100) * 4; // 1920 B = 10 ms stereo s16le

constexpr int kMicroframesPerTransfer = 64;
constexpr int kTransfersInFlight = 8;
constexpr int kBulkTransfersInFlight = 8;
constexpr UInt32 kBulkTransferBytes = 262144; // 256 KiB = 16x SuperSpeed 16 KiB bursts
constexpr size_t kResidualCapacity = 32768;
constexpr int kMaxOpenAttempts = 5;
constexpr useconds_t kOpenRetryDelayUs = 50000;
constexpr int kLineMismatchThreshold = 3;
constexpr int kWidthProbeStreak = 8;
constexpr int kHeightConfirmStreak = 2;
constexpr int kMaxAudioBlocksPerLine = 8;

constexpr uint8_t kCscRgb[24] = {
    0x07, 0x06, 0x02, 0xf7, 0x7e, 0x65,
    0x79, 0xa0, 0x09, 0xfc, 0x7a, 0x96,
    0x7f, 0x5b, 0x01, 0x02, 0x07, 0x06,
    0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
};
constexpr uint8_t kCscYcbcr[24] = {
    0x0d, 0xc0, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0d, 0xf6, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x0d, 0xc0,
    0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
};
constexpr uint8_t kCscModeRgb = 0x40;
constexpr uint8_t kCscModeYcbcr = 0x62;

enum class ParseState {
    Sync,
    ProbeWidth,
    Mark,
    Video,
};

struct IsoTransfer {
    HD60SStreamSession* session = nullptr;
    uint8_t* buffer = nullptr;
    IOUSBLowLatencyIsocFrame* frames = nullptr;
};

struct BulkTransfer {
    HD60SStreamSession* session = nullptr;
    uint8_t* buffer = nullptr;
};

} // namespace

struct HD60SStreamSession {
    CVPixelBufferPoolRef pool = nullptr;
    size_t poolWidth = 0;
    size_t poolHeight = 0;
    HD60SStreamCallbacks callbacks{};
    HD60SStreamConfig config{};

    IOUSBDeviceInterface500** dev = nullptr;
    IOUSBInterfaceInterface500** iface = nullptr;
    UInt16 productId = 0;
    UInt8 usbSpeed = 0;
    UInt8 altInterface = 2;
    UInt8 pipe = 0;
    UInt32 reqSize = 0;
    UInt64 busFrame = 0;
    IOReturn lastControlResult = kIOReturnSuccess;

    IsoTransfer transfers[kTransfersInFlight]{};
    BulkTransfer bulkTransfers[kBulkTransfersInFlight]{};
    CFRunLoopSourceRef asyncSource = nullptr;
    CFRunLoopSourceRef stopSource = nullptr;

    std::mutex loopMutex;
    CFRunLoopRef loop = nullptr;

    std::atomic<bool> stopping{false};
    std::atomic<bool> deviceMissing{false};
    std::atomic<bool> pollActive{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> analogSupported{false};
    std::atomic<uint8_t> desiredAudioInput{HD60S_AUDIO_INPUT_HDMI};
    std::atomic<uint8_t> activeAudioInput{HD60S_AUDIO_INPUT_HDMI};
    std::atomic<bool> audioInputDirty{false};
    std::atomic<uint8_t> aviAspectCode{0}; // 0: square/auto, 1: 4:3, 2: 16:9
    std::atomic<uint64_t> transferCount{0};
    std::atomic<uint64_t> errorCount{0};
    std::atomic<uint64_t> lastValidFrameNs{0};
    std::atomic<int> inFlight{0};
    pthread_t hdmiThread{};
    bool hdmiThreadStarted = false;

    // Inline demuxer state (accessed solely on the USB CFRunLoop thread).
    ParseState state = ParseState::Sync;
    bool pendingBlank = false;
    int activeRun = 0;
    bool droppingFrame = false;
    CVPixelBufferRef currentPB = nullptr;
    bool pbLocked = false;
    uint8_t* pbBase = nullptr;
    size_t pbStride = 0;

    size_t currentWidth = kDefaultVideoWidth;
    size_t currentHeight = kDefaultVideoHeight;
    size_t currentLineBytes = kDefaultVideoWidth * 2;
    int lineMismatchCount = 0;
    size_t probeLineBytes = 0;
    int probeLineStreak = 0;
    bool awaitingHeightLock = false;
    size_t heightCand = 0;
    int heightCandStreak = 0;

    uint64_t fpsWindowStart = 0;
    int fpsWindowFrames = 0;
    double reportedFPS = 60.0;
    double fpsCand = 0.0;
    int fpsCandStreak = 0;

    uint8_t audioBuf[kAudioChunkBytes]{};
    size_t audioGot = 0;

    uint8_t residual[kResidualCapacity]{};
    size_t residualLen = 0;
};

namespace {

void emitStatus(HD60SStreamSession* s, const char* status) {
    if (s->callbacks.onStatus && status) {
        s->callbacks.onStatus(s->callbacks.context, status);
    }
}

HD60SUSBDiagnostics snapshotDiagnostics(const HD60SStreamSession* s) {
    HD60SUSBDiagnostics d{};
    d.connected = s->connected.load(std::memory_order_acquire);
    d.vendorId = d.connected ? VID : 0;
    d.productId = s->productId;
    d.generation = static_cast<uint8_t>(hd60sGeneration(s->productId));
    d.usbSpeed = s->usbSpeed;
    d.transportMode = static_cast<uint8_t>(s->config.transportMode);
    d.altInterface = s->altInterface;
    d.audioInput = s->activeAudioInput.load(std::memory_order_relaxed);
    d.analogSupported = s->analogSupported.load(std::memory_order_relaxed);
    d.transferCount = s->transferCount.load(std::memory_order_relaxed);
    d.errorCount = s->errorCount.load(std::memory_order_relaxed);
    return d;
}

void emitDiagnostics(HD60SStreamSession* s) {
    if (s->callbacks.onDiagnosticsChanged) {
        s->callbacks.onDiagnosticsChanged(s->callbacks.context, snapshotDiagnostics(s));
    }
}

bool isRuntimeControlAllowed(uint16_t productId,
                             uint8_t bReq,
                             uint16_t wValue,
                             uint16_t wIndex,
                             const uint8_t* data,
                             uint16_t len,
                             bool in) {
    // Hard-block Flash/EEPROM or firmware upload opcodes at the USB transport boundary.
    if (bReq != 0xC0 || wIndex != 0) return false;
    if (wValue == kTargetMCU) {
        if (in) return true;
        if (!data || len != 3) return false;
        const uint8_t op = data[0];
        if (op == 0x94) return true; // CS42L51 I2C write
        if (op == 0x95 || op == 0x9b || op == 0x9d) return data[1] == 0x01;
        return false;
    }
    if (wValue == kTargetVideo) {
        if (isHD60SGen2(productId) || in || !data || len != 2) return false;
        if (data[0] == 0x00 && data[1] > 2) return false; // MST3367 pages 0..2 only
        return true;
    }
    return false;
}

IOReturn ctlTransfer(HD60SStreamSession* s,
                     uint8_t bReq,
                     uint16_t wValue,
                     uint16_t wIndex,
                     void* buf,
                     uint16_t len,
                     bool in,
                     UInt32 timeoutMs = 250) {
    if (!isRuntimeControlAllowed(
            s->productId, bReq, wValue, wIndex, static_cast<const uint8_t*>(buf), len, in)) {
        s->lastControlResult = kIOReturnNotPermitted;
        return kIOReturnNotPermitted;
    }
    if (!s->dev) return kIOReturnNoDevice;
    IOUSBDevRequestTO q{};
    q.bmRequestType = USBmakebmRequestType(in ? kUSBIn : kUSBOut, kUSBVendor, kUSBDevice);
    q.bRequest = bReq;
    q.wValue = wValue;
    q.wIndex = wIndex;
    q.wLength = len;
    q.pData = buf;
    q.noDataTimeout = timeoutMs;
    q.completionTimeout = timeoutMs;
    IOReturn r = (*s->dev)->DeviceRequestTO(s->dev, &q);
    s->lastControlResult = r;
    if (r != kIOReturnSuccess) {
        (*s->dev)->USBDeviceAbortPipeZero(s->dev);
    }
    return r;
}

int codecRead(HD60SStreamSession* s, uint8_t reg) {
    uint8_t k[3] = {0x95, 0x01, reg};
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, k, 3, false) != kIOReturnSuccess) return -1;
    uint8_t v = 0;
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, &v, 1, true) != kIOReturnSuccess) return -1;
    return v;
}

IOReturn codecWrite(HD60SStreamSession* s, uint8_t reg, uint8_t val) {
    if (s->stopping.load() || !s->pollActive.load()) return kIOReturnAborted;
    uint8_t k[3] = {0x94, reg, val};
    return ctlTransfer(s, 0xC0, kTargetMCU, 0, k, 3, false);
}

void applyCodecAudioInput(HD60SStreamSession* s, uint8_t targetInput) {
    const int chipId = codecRead(s, 0x01);
    if (chipId < 0 || (chipId & 0xF8) != 0xD8) {
        s->analogSupported.store(false, std::memory_order_relaxed);
        if (s->callbacks.onCodecAudit) {
            HD60SCodecAudit audit{};
            audit.chipId = chipId >= 0 ? static_cast<uint8_t>(chipId) : 0;
            audit.appliedInput = s->activeAudioInput.load(std::memory_order_relaxed);
            audit.verified = false;
            s->callbacks.onCodecAudit(s->callbacks.context, audit);
        }
        emitDiagnostics(s);
        return;
    }

    s->analogSupported.store(true, std::memory_order_relaxed);

    // Ensure CS42L51 signal processing engine & serial port routing are initialized (e.g. Gen 2).
    if (codecRead(s, 0x09) != 0x46) {
        codecWrite(s, 0x03, 0xA0);
        codecWrite(s, 0x09, 0x46);
        codecWrite(s, 0x18, 0x0F);
        codecWrite(s, 0x0A, 0x00);
        codecWrite(s, 0x0B, 0x00);
        codecWrite(s, 0x0C, 0x00);
        codecWrite(s, 0x0D, 0x00);
    }

    const bool analog = (targetInput == HD60S_AUDIO_INPUT_ANALOG_35MM);
    const uint8_t exp0E = analog ? 0x00 : 0x80; // ADCA mixer: 0 dB vs muted
    const uint8_t exp0F = analog ? 0x00 : 0x80; // ADCB mixer: 0 dB vs muted
    const uint8_t exp10 = analog ? 0x85 : 0x05; // PCMA mixer: muted vs +2.5 dB
    const uint8_t exp11 = analog ? 0x85 : 0x05; // PCMB mixer: muted vs +2.5 dB

    codecWrite(s, 0x0E, exp0E);
    codecWrite(s, 0x0F, exp0F);
    codecWrite(s, 0x10, exp10);
    codecWrite(s, 0x11, exp11);
    codecWrite(s, 0x04, 0x0E);
    codecWrite(s, 0x07, 0x00);

    const int r04 = codecRead(s, 0x04);
    const int r07 = codecRead(s, 0x07);
    const int r0E = codecRead(s, 0x0E);
    const int r0F = codecRead(s, 0x0F);
    const int r10 = codecRead(s, 0x10);
    const int r11 = codecRead(s, 0x11);
    const bool verified = (r04 == 0x0E && r07 == 0x00 &&
                           r0E == exp0E && r0F == exp0F &&
                           r10 == exp10 && r11 == exp11);

    s->activeAudioInput.store(analog ? HD60S_AUDIO_INPUT_ANALOG_35MM : HD60S_AUDIO_INPUT_HDMI,
                              std::memory_order_relaxed);

    if (s->callbacks.onCodecAudit) {
        HD60SCodecAudit audit{};
        audit.chipId = static_cast<uint8_t>(chipId);
        audit.reg04 = r04 >= 0 ? static_cast<uint8_t>(r04) : 0xFF;
        audit.reg07 = r07 >= 0 ? static_cast<uint8_t>(r07) : 0xFF;
        audit.reg0E = r0E >= 0 ? static_cast<uint8_t>(r0E) : 0xFF;
        audit.reg0F = r0F >= 0 ? static_cast<uint8_t>(r0F) : 0xFF;
        audit.reg10 = r10 >= 0 ? static_cast<uint8_t>(r10) : 0xFF;
        audit.reg11 = r11 >= 0 ? static_cast<uint8_t>(r11) : 0xFF;
        audit.appliedInput = s->activeAudioInput.load(std::memory_order_relaxed);
        audit.verified = verified;
        s->callbacks.onCodecAudit(s->callbacks.context, audit);
    }
    emitDiagnostics(s);
}

int mcuRead(HD60SStreamSession* s, uint8_t reg) {
    uint8_t k[3] = {0x9b, 0x01, reg};
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, k, 3, false) != kIOReturnSuccess) return -1;
    uint8_t v = 0;
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, &v, 1, true) != kIOReturnSuccess) return -1;
    return v;
}

IOReturn vidPage(HD60SStreamSession* s, uint8_t page) {
    uint8_t p[2] = {0x00, page};
    return ctlTransfer(s, 0xC0, kTargetVideo, 0, p, 2, false);
}

int vidRead(HD60SStreamSession* s, uint8_t page, uint8_t reg) {
    if (vidPage(s, page) != kIOReturnSuccess) return -1;
    uint8_t k[3] = {0x9d, 0x01, reg};
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, k, 3, false) != kIOReturnSuccess) return -1;
    uint8_t v = 0;
    if (ctlTransfer(s, 0xC0, kTargetMCU, 0, &v, 1, true) != kIOReturnSuccess) return -1;
    return v;
}

IOReturn vidWrite(HD60SStreamSession* s, uint8_t page, uint8_t reg, uint8_t val) {
    if (s->stopping.load() || !s->pollActive.load()) return kIOReturnAborted;
    if (vidPage(s, page) != kIOReturnSuccess) return kIOReturnError;
    uint8_t p[2] = {reg, val};
    return ctlTransfer(s, 0xC0, kTargetVideo, 0, p, 2, false);
}

void releaseDevice(HD60SStreamSession* s) {
    if (s->iface) {
        (*s->iface)->USBInterfaceClose(s->iface);
        (*s->iface)->Release(s->iface);
        s->iface = nullptr;
    }
    if (s->dev) {
        (*s->dev)->USBDeviceClose(s->dev);
        (*s->dev)->Release(s->dev);
        s->dev = nullptr;
    }
    s->connected.store(false, std::memory_order_release);
}

bool isBusyResult(IOReturn r) {
    return r == kIOReturnExclusiveAccess || r == kIOReturnBusy;
}

bool isMissingResult(IOReturn r) {
    return r == kIOReturnNoDevice || r == kIOReturnNotAttached;
}

HD60SStreamResult openDeviceExclusive(HD60SStreamSession* s) {
    for (int attempt = 0; attempt < kMaxOpenAttempts && !s->stopping.load(); ++attempt) {
        io_iterator_t it = IO_OBJECT_NULL;
        kern_return_t krMatch = IOServiceGetMatchingServices(
            kIOMainPortDefault, IOServiceMatching(kIOUSBDeviceClassName), &it);
        if (krMatch != KERN_SUCCESS || it == IO_OBJECT_NULL) {
            usleep(kOpenRetryDelayUs);
            continue;
        }

        int seen = 0;
        int pluginFail = 0;
        IOReturn lastPlugin = kIOReturnSuccess;
        IOUSBDeviceInterface500** candidate = nullptr;

        io_service_t service = IO_OBJECT_NULL;
        while ((service = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            io_name_t name{};
            IORegistryEntryGetName(service, name);
            CFNumberRef vidN = (CFNumberRef)IORegistryEntryCreateCFProperty(
                service, CFSTR(kUSBVendorID), kCFAllocatorDefault, 0);
            CFNumberRef pidN = (CFNumberRef)IORegistryEntryCreateCFProperty(
                service, CFSTR(kUSBProductID), kCFAllocatorDefault, 0);
            int vv = 0;
            int pp = 0;
            if (vidN) {
                CFNumberGetValue(vidN, kCFNumberIntType, &vv);
                CFRelease(vidN);
            }
            if (pidN) {
                CFNumberGetValue(pidN, kCFNumberIntType, &pp);
                CFRelease(pidN);
            }
            bool ours = isHD60S((UInt16)vv, (UInt16)pp) ||
                        std::strstr(name, "HD60") != nullptr ||
                        std::strstr(name, "Game Capture") != nullptr;
            if (ours) seen++;

            IOCFPlugInInterface** plugin = nullptr;
            SInt32 score = 0;
            kern_return_t kr = IOCreatePlugInInterfaceForService(
                service, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score);
            if (kr == KERN_SUCCESS && plugin) {
                IOUSBDeviceInterface500** d = nullptr;
                (*plugin)->QueryInterface(
                    plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID500), (LPVOID*)&d);
                (*plugin)->Release(plugin);
                if (d) {
                    UInt16 v = 0;
                    UInt16 p = 0;
                    (*d)->GetDeviceVendor(d, &v);
                    (*d)->GetDeviceProduct(d, &p);
                    if (isHD60S(v, p)) {
                        s->productId = p;
                        candidate = d;
                        IOObjectRelease(service);
                        break;
                    }
                    (*d)->Release(d);
                }
            } else if (ours) {
                pluginFail++;
                lastPlugin = (IOReturn)kr;
            }
            IOObjectRelease(service);
        }
        IOObjectRelease(it);

        if (!candidate) {
            if (attempt + 1 < kMaxOpenAttempts && !s->stopping.load()) {
                usleep(kOpenRetryDelayUs);
                continue;
            }
            if (seen && pluginFail && isBusyResult(lastPlugin)) {
                emitStatus(s, "busy");
                return HD60S_STREAM_BUSY;
            }
            emitStatus(s, "missing");
            return HD60S_STREAM_MISSING;
        }

        IOReturn openRes = (*candidate)->USBDeviceOpen(candidate);
        if (openRes == kIOReturnSuccess) {
            s->dev = candidate;
            UInt8 cfg = 0;
            (*s->dev)->GetConfiguration(s->dev, &cfg);
            if (cfg != 1) {
                (*s->dev)->SetConfiguration(s->dev, 1);
            }
            UInt8 speed = 0;
            (*s->dev)->GetDeviceSpeed(s->dev, &speed);
            s->usbSpeed = speed;
            s->connected.store(true, std::memory_order_release);
            emitDiagnostics(s);
            if (!isHD60SSuperSpeed(speed)) {
                emitStatus(s, "usb2");
                return HD60S_STREAM_USB2_LIMITED;
            }
            return HD60S_STREAM_OK;
        }

        (*candidate)->Release(candidate);
        if (isBusyResult(openRes)) {
            if (attempt + 1 < kMaxOpenAttempts && !s->stopping.load()) {
                usleep(kOpenRetryDelayUs);
                continue;
            }
            emitStatus(s, "busy");
            return HD60S_STREAM_BUSY;
        }
        if (isMissingResult(openRes)) {
            emitStatus(s, "missing");
            return HD60S_STREAM_MISSING;
        }
        return HD60S_STREAM_ERROR;
    }

    return HD60S_STREAM_ERROR;
}

HD60SStreamResult claimInterface0(HD60SStreamSession* s) {
    if (!s->dev) return HD60S_STREAM_MISSING;

    for (int attempt = 0; attempt < kMaxOpenAttempts && !s->stopping.load(); ++attempt) {
        IOUSBFindInterfaceRequest rq = {
            kIOUSBFindInterfaceDontCare,
            kIOUSBFindInterfaceDontCare,
            kIOUSBFindInterfaceDontCare,
            kIOUSBFindInterfaceDontCare,
        };
        io_iterator_t ii = IO_OBJECT_NULL;
        if ((*s->dev)->CreateInterfaceIterator(s->dev, &rq, &ii) != kIOReturnSuccess ||
            ii == IO_OBJECT_NULL) {
            if (attempt + 1 < kMaxOpenAttempts && !s->stopping.load()) {
                usleep(kOpenRetryDelayUs);
                continue;
            }
            return HD60S_STREAM_ERROR;
        }

        IOUSBInterfaceInterface500** found = nullptr;
        io_service_t is = IO_OBJECT_NULL;
        while ((is = IOIteratorNext(ii)) != IO_OBJECT_NULL) {
            IOCFPlugInInterface** plugin = nullptr;
            SInt32 score = 0;
            IOUSBInterfaceInterface500** f = nullptr;
            if (IOCreatePlugInInterfaceForService(
                    is, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score) ==
                    KERN_SUCCESS &&
                plugin) {
                (*plugin)->QueryInterface(
                    plugin, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID500), (LPVOID*)&f);
                (*plugin)->Release(plugin);
            }
            IOObjectRelease(is);
            if (!f) continue;
            UInt8 num = 0xff;
            (*f)->GetInterfaceNumber(f, &num);
            if (num == 0) {
                found = f;
                break;
            }
            (*f)->Release(f);
        }
        IOObjectRelease(ii);

        if (!found) {
            if (attempt + 1 < kMaxOpenAttempts && !s->stopping.load()) {
                usleep(kOpenRetryDelayUs);
                continue;
            }
            return HD60S_STREAM_ERROR;
        }

        IOReturn r = (*found)->USBInterfaceOpen(found);
        if (r == kIOReturnSuccess) {
            s->iface = found;
            return HD60S_STREAM_OK;
        }

        (*found)->Release(found);
        if (isBusyResult(r)) {
            if (attempt + 1 < kMaxOpenAttempts && !s->stopping.load()) {
                usleep(kOpenRetryDelayUs);
                continue;
            }
            emitStatus(s, "busy");
            return HD60S_STREAM_BUSY;
        }
        if (isMissingResult(r)) {
            emitStatus(s, "missing");
            return HD60S_STREAM_MISSING;
        }
        return HD60S_STREAM_ERROR;
    }

    return HD60S_STREAM_ERROR;
}

void* reportHDMIThread(void* arg) {
    auto* s = static_cast<HD60SStreamSession*>(arg);
    const bool isGen2 = isHD60SGen2(s->productId);
    s->audioInputDirty.store(false, std::memory_order_relaxed);
    applyCodecAudioInput(s, s->desiredAudioInput.load(std::memory_order_acquire));

    int previous = -2;
    uint64_t lastReportedErrors = s->errorCount.load(std::memory_order_relaxed);
    while (s->pollActive.load() && !s->stopping.load()) {
        int state = -1;
        if (isGen2) {
            UInt8 spd = 0;
            const IOReturn sr = s->dev ? (*s->dev)->GetDeviceSpeed(s->dev, &spd) : kIOReturnNoDevice;
            if (isMissingResult(sr)) {
                s->deviceMissing.store(true);
                emitStatus(s, "missing");
                hd60s_stream_stop(s);
                break;
            }
            const uint64_t lastNs = s->lastValidFrameNs.load(std::memory_order_acquire);
            const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            state = (lastNs != 0 && nowNs >= lastNs && (nowNs - lastNs) < 750000000ULL) ? 1 : 0;
        } else {
            const int avi = vidRead(s, 2, 0x48);
            if (isMissingResult(s->lastControlResult)) {
                s->deviceMissing.store(true);
                emitStatus(s, "missing");
                hd60s_stream_stop(s);
                break;
            }
            state = avi < 0 ? -1 : ((avi & 0x80) != 0 ? 1 : 0);
            if (state == 1) {
                const int pb2 = vidRead(s, 2, 0x49);
                if (pb2 >= 0) {
                    s->aviAspectCode.store(static_cast<uint8_t>((pb2 >> 4) & 3), std::memory_order_relaxed);
                }
                // Safeguard: only re-sync video front-end CSC registers on Gen 1 (never Gen 2 PID 0x0076)
                // while active and never emit Flash/EEPROM writes.
                if (s->pollActive.load() && !s->stopping.load()) {
                    const int cs = (avi >> 5) & 3;
                    if (cs == 0 || cs == 1 || cs == 2) {
                        const bool wantRgb = (cs == 0);
                        const uint8_t wantMode = wantRgb ? kCscModeRgb : kCscModeYcbcr;
                        const int curMode = vidRead(s, 0, 0x92);
                        if (curMode >= 0 && curMode != wantMode && s->pollActive.load() && !s->stopping.load()) {
                            const int ab = vidRead(s, 0, 0xab);
                            if (ab >= 0 && s->pollActive.load() && !s->stopping.load()) {
                                vidWrite(s, 0, 0xab, static_cast<uint8_t>(ab | 0x80));
                                vidWrite(s, 0, 0x92, wantMode);
                                const uint8_t* m = wantRgb ? kCscRgb : kCscYcbcr;
                                for (int i = 0; i < 24 && s->pollActive.load() && !s->stopping.load(); ++i) {
                                    vidWrite(s, 0, static_cast<uint8_t>(0x93 + i), m[i]);
                                }
                                vidWrite(s, 0, 0xab, static_cast<uint8_t>(ab & 0x7f));
                            }
                        }
                    }
                }
            } else {
                s->aviAspectCode.store(0, std::memory_order_relaxed);
            }
        }

        if (state != previous) {
            emitStatus(s, state == 1 ? "locked" : (state == 0 ? "unlocked" : "unknown"));
            previous = state;
        }

        const uint64_t currentErrors = s->errorCount.load(std::memory_order_relaxed);
        if (currentErrors != lastReportedErrors) {
            lastReportedErrors = currentErrors;
            emitDiagnostics(s);
        }

        for (int i = 0; i < 10 && s->pollActive.load() && !s->stopping.load(); ++i) {
            if (s->audioInputDirty.exchange(false, std::memory_order_acq_rel)) {
                applyCodecAudioInput(s, s->desiredAudioInput.load(std::memory_order_acquire));
            }
            usleep(50000);
        }
    }
    return nullptr;
}

// ------------------------------------------------------------------ demuxer

CVPixelBufferPoolRef createPixelBufferPool(size_t width, size_t height) {
    int minBuffers = 5;
    int pixelFormat = kCVPixelFormatType_422YpCbCr8_yuvs;
    int w = static_cast<int>(width);
    int h = static_cast<int>(height);
    int align = 64;

    CFNumberRef minBufNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &minBuffers);
    const void* poolKeys[] = {kCVPixelBufferPoolMinimumBufferCountKey};
    const void* poolVals[] = {minBufNum};
    CFDictionaryRef poolAttrs = CFDictionaryCreate(
        kCFAllocatorDefault, poolKeys, poolVals, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFNumberRef fmtNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pixelFormat);
    CFNumberRef wNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &w);
    CFNumberRef hNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &h);
    CFNumberRef alignNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &align);
    CFDictionaryRef emptyDict = CFDictionaryCreate(
        kCFAllocatorDefault, nullptr, nullptr, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    const void* pbKeys[] = {
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
        kCVPixelBufferBytesPerRowAlignmentKey,
        kCVPixelBufferMetalCompatibilityKey,
        kCVPixelBufferIOSurfacePropertiesKey,
    };
    const void* pbVals[] = {
        fmtNum,
        wNum,
        hNum,
        alignNum,
        kCFBooleanTrue,
        emptyDict,
    };
    CFDictionaryRef pbAttrs = CFDictionaryCreate(
        kCFAllocatorDefault, pbKeys, pbVals, 6,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CVPixelBufferPoolRef created = nullptr;
    CVReturn status = CVPixelBufferPoolCreate(kCFAllocatorDefault, poolAttrs, pbAttrs, &created);

    CFRelease(pbAttrs);
    CFRelease(emptyDict);
    CFRelease(alignNum);
    CFRelease(hNum);
    CFRelease(wNum);
    CFRelease(fmtNum);
    CFRelease(poolAttrs);
    CFRelease(minBufNum);

    if (status != kCVReturnSuccess) {
        if (created) CFRelease(created);
        return nullptr;
    }
    return created;
}

void resolveAspectRatio(const HD60SStreamSession* s, uint32_t* outW, uint32_t* outH) {
    const uint8_t code = s->aviAspectCode.load(std::memory_order_relaxed);
    if (code == 1) {
        *outW = 4;
        *outH = 3;
    } else if (code == 2) {
        *outW = 16;
        *outH = 9;
    } else {
        *outW = static_cast<uint32_t>(s->currentWidth);
        *outH = static_cast<uint32_t>(s->currentHeight);
    }
}

void notifyFormatChanged(HD60SStreamSession* s, bool resolutionChanged) {
    if (!s->callbacks.onVideoFormatChanged) return;
    HD60SVideoFormat fmt{};
    fmt.width = static_cast<uint32_t>(s->currentWidth);
    fmt.height = static_cast<uint32_t>(s->currentHeight);
    fmt.nominalFPS = s->reportedFPS;
    resolveAspectRatio(s, &fmt.aspectWidth, &fmt.aspectHeight);
    fmt.resolutionChanged = resolutionChanged;
    s->callbacks.onVideoFormatChanged(s->callbacks.context, fmt);
}

void abortCurrentFrame(HD60SStreamSession* s) {
    if (s->currentPB) {
        if (s->pbLocked) {
            CVPixelBufferUnlockBaseAddress(s->currentPB, 0);
            s->pbLocked = false;
        }
        CVPixelBufferRelease(s->currentPB);
        s->currentPB = nullptr;
    }
    s->pbBase = nullptr;
    s->pbStride = 0;
    s->activeRun = 0;
    s->droppingFrame = false;
}

bool reconfigurePoolAndNotify(HD60SStreamSession* s, bool resolutionChanged) {
    if (resolutionChanged) {
        abortCurrentFrame(s);
        if (s->pool) {
            CVPixelBufferPoolFlush(s->pool, kCVPixelBufferPoolFlushExcessBuffers);
            CVPixelBufferPoolRelease(s->pool);
            s->pool = nullptr;
        }
        s->poolWidth = 0;
        s->poolHeight = 0;
        s->pool = createPixelBufferPool(s->currentWidth, s->currentHeight);
        if (!s->pool) return false;
        s->poolWidth = s->currentWidth;
        s->poolHeight = s->currentHeight;
    }
    notifyFormatChanged(s, resolutionChanged);
    return true;
}

double quantizeHDMIFrameRate(double rawFPS) {
    static constexpr double kStandardRates[] = {24.0, 25.0, 30.0, 48.0, 50.0, 60.0};
    for (double target : kStandardRates) {
        if (std::abs(rawFPS - target) <= target * 0.015) {
            return target;
        }
    }
    return std::max(15.0, std::min(120.0, std::round(rawFPS)));
}

void updateFrameRateEstimate(HD60SStreamSession* s) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (s->fpsWindowStart == 0) {
        s->fpsWindowStart = now;
        s->fpsWindowFrames = 0;
        return;
    }
    s->fpsWindowFrames++;
    if (s->fpsWindowFrames < 16) return;

    const double elapsedSec = static_cast<double>(now - s->fpsWindowStart) / 1e9;
    s->fpsWindowStart = now;
    s->fpsWindowFrames = 0;
    if (elapsedSec <= 0.05) return;

    const double quantized = quantizeHDMIFrameRate(16.0 / elapsedSec);
    if (std::abs(quantized - s->reportedFPS) > 0.5) {
        if (std::abs(quantized - s->fpsCand) < 0.5) {
            s->fpsCandStreak++;
        } else {
            s->fpsCand = quantized;
            s->fpsCandStreak = 1;
        }
        if (s->fpsCandStreak >= 2) {
            s->reportedFPS = quantized;
            s->fpsCand = 0.0;
            s->fpsCandStreak = 0;
            notifyFormatChanged(s, false);
        }
    } else {
        s->fpsCand = 0.0;
        s->fpsCandStreak = 0;
    }
}

inline bool isActiveSav(uint8_t b) {
    return b == 0x80 || b == 0xc7;
}

inline bool isBlankSav(uint8_t b) {
    return b == 0xab || b == 0xec;
}

inline int isMark(const uint8_t* p, size_t avail) {
    if (avail < 4) return -1;
    if (p[0] != 0xff || p[1] != 0x00) return 0;
    if (p[2] == 0x00 && (isActiveSav(p[3]) || isBlankSav(p[3]))) return 1;
    if (p[2] == 0xff && p[3] == 0x02) return 1;
    return 0;
}

void putAudio(HD60SStreamSession* s, const uint8_t* p) {
    std::memcpy(s->audioBuf + s->audioGot, p, 8);
    s->audioGot += 8;
    if (s->audioGot == kAudioChunkBytes) {
        if (s->callbacks.onAudioPCM) {
            s->callbacks.onAudioPCM(s->callbacks.context, s->audioBuf, kAudioChunkBytes);
        }
        s->audioGot = 0;
    }
}

// Validates a complete marker: ff 00 [ff 02 <8B audio> ff 00]* 00 {80|ab}.
// Returns 1 if valid (setting outEnd and outBlanking), -1 if truncated, 0 if invalid.
int validateFullMarker(const uint8_t* buf,
                       size_t pos,
                       size_t have,
                       size_t* outEnd,
                       bool* outBlanking,
                       bool emitAudio,
                       HD60SStreamSession* s) {
    if (have - pos < 4) return -1;
    if (buf[pos] != 0xff || buf[pos + 1] != 0x00) return 0;
    size_t r = pos + 2;
    int audioBlocks = 0;
    while (true) {
        if (have - r < 2) return -1;
        if (buf[r] != 0xff || buf[r + 1] != 0x02) break;
        if (++audioBlocks > kMaxAudioBlocksPerLine) return 0;
        if (have - r < 12) return -1;
        if (buf[r + 10] != 0xff || buf[r + 11] != 0x00) return 0;
        r += 12;
    }
    if (have - r < 2) return -1;
    if (buf[r] != 0x00 || (!isActiveSav(buf[r + 1]) && !isBlankSav(buf[r + 1]))) return 0;
    if (emitAudio && s) {
        for (size_t a = pos + 2; a < r; a += 12) {
            putAudio(s, buf + a + 2);
        }
    }
    if (outBlanking) *outBlanking = isBlankSav(buf[r + 1]);
    if (outEnd) *outEnd = r + 2;
    return 1;
}

void beginFrame(HD60SStreamSession* s) {
    abortCurrentFrame(s);
    if (!s->pool || s->poolWidth != s->currentWidth || s->poolHeight != s->currentHeight) {
        s->droppingFrame = true;
        return;
    }
    CVPixelBufferRef pb = nullptr;
    CVReturn rc = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, s->pool, &pb);
    if (rc != kCVReturnSuccess || !pb) {
        s->droppingFrame = true;
        return;
    }
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        s->droppingFrame = true;
        return;
    }
    auto* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    if (!base || stride < s->currentLineBytes) {
        CVPixelBufferUnlockBaseAddress(pb, 0);
        CVPixelBufferRelease(pb);
        s->droppingFrame = true;
        return;
    }
    s->currentPB = pb;
    s->pbLocked = true;
    s->pbBase = base;
    s->pbStride = stride;
    s->droppingFrame = false;
}

void finishFrameOnBlanking(HD60SStreamSession* s) {
    if (s->activeRun <= 0) return;
    const size_t observed = static_cast<size_t>(s->activeRun);
    s->activeRun = 0;

    const bool validHeight = observed >= kMinVideoHeight && observed <= kMaxVideoHeight && (observed & 1) == 0;
    if (validHeight) {
        if (observed == s->heightCand) {
            s->heightCandStreak++;
        } else {
            s->heightCand = observed;
            s->heightCandStreak = 1;
        }
        if ((s->awaitingHeightLock || observed != s->currentHeight) &&
            s->heightCandStreak >= kHeightConfirmStreak) {
            s->currentHeight = observed;
            s->awaitingHeightLock = false;
            s->heightCand = 0;
            s->heightCandStreak = 0;
            s->audioGot = 0;
            s->fpsWindowStart = 0;
            s->fpsWindowFrames = 0;
            s->fpsCand = 0.0;
            s->fpsCandStreak = 0;
            reconfigurePoolAndNotify(s, true);
            abortCurrentFrame(s);
            return;
        }
    } else {
        s->heightCand = 0;
        s->heightCandStreak = 0;
    }

    if (s->awaitingHeightLock || observed > s->poolHeight || observed + 16 < s->poolHeight) {
        abortCurrentFrame(s);
        return;
    }

    if (!s->droppingFrame && s->currentPB && s->pbLocked) {
        if (observed < s->poolHeight) {
            for (size_t y = observed; y < s->poolHeight; ++y) {
                uint8_t* row = s->pbBase + y * s->pbStride;
                for (size_t x = 0; x < s->currentLineBytes; x += 2) {
                    row[x] = 0x10;
                    row[x + 1] = 0x80;
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(s->currentPB, 0);
        s->pbLocked = false;
        s->pbBase = nullptr;
        s->pbStride = 0;

        updateFrameRateEstimate(s);
        s->lastValidFrameNs.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), std::memory_order_release);
        if (s->callbacks.onVideoFrame) {
            s->callbacks.onVideoFrame(s->callbacks.context, s->currentPB);
        }
        CVPixelBufferRelease(s->currentPB);
        s->currentPB = nullptr;
    } else {
        abortCurrentFrame(s);
    }
    s->droppingFrame = false;
}

void putLine(HD60SStreamSession* s, const uint8_t* linePtr, bool blanking) {
    if (blanking) {
        finishFrameOnBlanking(s);
        return;
    }
    if (s->activeRun == 0 && !s->awaitingHeightLock) {
        beginFrame(s);
    }
    if (!s->awaitingHeightLock && !s->droppingFrame && s->pbBase &&
        static_cast<size_t>(s->activeRun) < s->poolHeight) {
        std::memcpy(s->pbBase + static_cast<size_t>(s->activeRun) * s->pbStride,
                    linePtr, s->currentLineBytes);
    }
    s->activeRun++;
    if (static_cast<size_t>(s->activeRun) > kMaxVideoHeight) {
        abortCurrentFrame(s);
    }
}

size_t parseBuffer(HD60SStreamSession* s, const uint8_t* buf, size_t have) {
    size_t p = 0;
    for (;;) {
        if (s->state == ParseState::Sync) {
            while (p + 4 <= have && isMark(buf + p, have - p) != 1) {
                p += 2;
            }
            if (p + 4 > have) break;
            s->state = ParseState::Mark;
        }
        if (s->state == ParseState::ProbeWidth) {
            while (p + 4 <= have && isMark(buf + p, have - p) != 1) {
                p += 2;
            }
            if (p + 4 > have) break;
            size_t lineStart = 0;
            bool dummyBlank = false;
            const int mr = validateFullMarker(buf, p, have, &lineStart, &dummyBlank, false, nullptr);
            if (mr < 0) break;
            if (mr == 0) {
                p += 2;
                s->probeLineBytes = 0;
                s->probeLineStreak = 0;
                continue;
            }
            if (have - lineStart < kMaxLineBytes + 128) break;

            bool matched = false;
            if (s->probeLineBytes != 0) {
                size_t nextStart = 0;
                const int nr = validateFullMarker(
                    buf, lineStart + s->probeLineBytes, have, &nextStart, &dummyBlank, false, nullptr);
                if (nr < 0) break;
                if (nr == 1) {
                    s->probeLineStreak++;
                    p = lineStart + s->probeLineBytes;
                    matched = true;
                } else {
                    s->probeLineBytes = 0;
                    s->probeLineStreak = 0;
                    p += 2;
                    continue;
                }
            } else {
                for (size_t d = kMinLineBytes; d <= kMaxLineBytes; d += 4) {
                    size_t nextStart = 0;
                    if (validateFullMarker(buf, lineStart + d, have, &nextStart, &dummyBlank, false, nullptr) == 1) {
                        s->probeLineBytes = d;
                        s->probeLineStreak = 1;
                        p = lineStart + d;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    p += 2;
                    continue;
                }
            }

            if (matched && s->probeLineStreak >= kWidthProbeStreak) {
                const size_t newWidth = s->probeLineBytes / 2;
                s->lineMismatchCount = 0;
                s->probeLineBytes = 0;
                s->probeLineStreak = 0;
                if (newWidth != s->currentWidth) {
                    abortCurrentFrame(s);
                    s->audioGot = 0;
                    s->currentWidth = newWidth;
                    s->currentLineBytes = newWidth * 2;
                    s->awaitingHeightLock = true;
                    s->heightCand = 0;
                    s->heightCandStreak = 0;
                    s->fpsWindowStart = 0;
                    s->fpsWindowFrames = 0;
                    s->fpsCand = 0.0;
                    s->fpsCandStreak = 0;
                }
                s->state = ParseState::Mark;
            }
            continue;
        }
        if (s->state == ParseState::Mark) {
            size_t nextPos = 0;
            bool blank = false;
            const int mr = validateFullMarker(buf, p, have, &nextPos, &blank, true, s);
            if (mr < 0) break;
            if (mr == 0) {
                p += 2;
                s->state = ParseState::Sync;
                continue;
            }
            s->pendingBlank = blank;
            p = nextPos;
            s->state = ParseState::Video;
        }
        if (s->state == ParseState::Video) {
            if (have - p < s->currentLineBytes + 4) break;
            if (isMark(buf + p + s->currentLineBytes, have - p - s->currentLineBytes) != 1) {
                p += 2;
                s->lineMismatchCount++;
                if (s->lineMismatchCount >= kLineMismatchThreshold) {
                    s->state = ParseState::ProbeWidth;
                    s->probeLineBytes = 0;
                    s->probeLineStreak = 0;
                } else {
                    s->state = ParseState::Sync;
                }
                continue;
            }
            s->lineMismatchCount = 0;
            putLine(s, buf + p, s->pendingBlank);
            p += s->currentLineBytes;
            s->state = ParseState::Mark;
        }
    }
    return p;
}

void processChunk(HD60SStreamSession* s, const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    size_t offset = 0;
    while (offset < len) {
        if (s->residualLen == 0) {
            const size_t consumed = parseBuffer(s, data + offset, len - offset);
            const size_t remain = (len - offset) - consumed;
            if (remain > 0) {
                if (remain <= kResidualCapacity) {
                    std::memcpy(s->residual, data + offset + consumed, remain);
                    s->residualLen = remain;
                } else {
                    s->residualLen = 0;
                    s->state = ParseState::Sync;
                }
            }
            break;
        }

        const size_t oldRes = s->residualLen;
        const size_t take = std::min(len - offset, kResidualCapacity - oldRes);
        if (take == 0) {
            s->residualLen = 0;
            s->state = ParseState::Sync;
            continue;
        }
        std::memcpy(s->residual + oldRes, data + offset, take);
        const size_t total = oldRes + take;
        const size_t consumed = parseBuffer(s, s->residual, total);
        if (consumed == 0 && total == kResidualCapacity) {
            s->residualLen = 0;
            s->state = ParseState::Sync;
            offset += take;
            continue;
        }
        if (consumed >= oldRes) {
            offset += consumed - oldRes;
            s->residualLen = 0;
        } else {
            const size_t remain = total - consumed;
            std::memmove(s->residual, s->residual + consumed, remain);
            s->residualLen = remain;
            offset += take;
        }
    }
}

// ------------------------------------------------------------------ isoc & bulk IO

void submitTransfer(IsoTransfer* x) {
    HD60SStreamSession* s = x->session;
    if (s->stopping.load() || !s->iface) return;
    for (int i = 0; i < kMicroframesPerTransfer; ++i) {
        x->frames[i].frActCount = 0;
        x->frames[i].frReqCount = static_cast<UInt16>(s->reqSize);
        x->frames[i].frStatus = 0;
    }
    UInt64 now = 0;
    AbsoluteTime at{};
    if ((*s->iface)->GetBusFrameNumber(s->iface, &now, &at) == kIOReturnSuccess) {
        const UInt64 floorFrame = now + 8;
        if (s->busFrame < floorFrame) s->busFrame = floorFrame;
    }
    const UInt64 frameStart = s->busFrame;
    s->busFrame += kMicroframesPerTransfer / 8;

    s->inFlight.fetch_add(1, std::memory_order_acq_rel);
    IOReturn r = (*s->iface)->LowLatencyReadIsochPipeAsync(
        s->iface, s->pipe, x->buffer, frameStart, kMicroframesPerTransfer, 1, x->frames,
        [](void* rc, IOReturn res, void*) {
            auto* xfer = static_cast<IsoTransfer*>(rc);
            HD60SStreamSession* sess = xfer->session;
            sess->inFlight.fetch_sub(1, std::memory_order_acq_rel);

            if (isMissingResult(res)) {
                sess->deviceMissing.store(true);
                emitStatus(sess, "missing");
                sess->stopping.store(true);
                if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
                return;
            }

            if (sess->stopping.load() || res == kIOReturnAborted) {
                if (sess->inFlight.load(std::memory_order_acquire) == 0) {
                    if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
                }
                return;
            }

            sess->transferCount.fetch_add(1, std::memory_order_relaxed);
            if (res != kIOReturnSuccess && res != kIOReturnUnderrun) {
                sess->errorCount.fetch_add(1, std::memory_order_relaxed);
            }

            for (int i = 0; i < kMicroframesPerTransfer; ++i) {
                const IOReturn fst = xfer->frames[i].frStatus;
                if (fst != kIOReturnSuccess && fst != kIOReturnUnderrun && fst != kIOReturnAborted) {
                    sess->errorCount.fetch_add(1, std::memory_order_relaxed);
                }
                const UInt32 n = xfer->frames[i].frActCount;
                if (n > 0) {
                    processChunk(sess, xfer->buffer + static_cast<size_t>(i) * sess->reqSize, n);
                }
            }
            submitTransfer(xfer);
        },
        x);

    if (r != kIOReturnSuccess) {
        s->inFlight.fetch_sub(1, std::memory_order_acq_rel);
        if (isMissingResult(r)) {
            s->deviceMissing.store(true);
            emitStatus(s, "missing");
        } else if (r != kIOReturnAborted) {
            s->errorCount.fetch_add(1, std::memory_order_relaxed);
        }
        s->stopping.store(true);
        if (s->inFlight.load(std::memory_order_acquire) == 0) {
            if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
        }
    }
}

void submitBulkTransfer(BulkTransfer* x) {
    HD60SStreamSession* s = x->session;
    if (s->stopping.load() || !s->iface) return;
    s->inFlight.fetch_add(1, std::memory_order_acq_rel);
    IOReturn r = (*s->iface)->ReadPipeAsync(
        s->iface, s->pipe, x->buffer, kBulkTransferBytes,
        [](void* rc, IOReturn res, void* arg0) {
            auto* xfer = static_cast<BulkTransfer*>(rc);
            HD60SStreamSession* sess = xfer->session;
            sess->inFlight.fetch_sub(1, std::memory_order_acq_rel);

            if (isMissingResult(res)) {
                sess->deviceMissing.store(true);
                emitStatus(sess, "missing");
                sess->stopping.store(true);
                if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
                return;
            }

            if (sess->stopping.load() || res == kIOReturnAborted) {
                if (sess->inFlight.load(std::memory_order_acquire) == 0) {
                    if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
                }
                return;
            }

            sess->transferCount.fetch_add(1, std::memory_order_relaxed);
            if (res == kIOReturnSuccess) {
                const size_t n = static_cast<size_t>(reinterpret_cast<uintptr_t>(arg0));
                if (n > 0 && n <= kBulkTransferBytes) {
                    processChunk(sess, xfer->buffer, n);
                }
            } else if (res == kIOUSBTransactionTimeout) {
                // Idle bus timeouts without HDMI signal are not USB transport errors.
            } else if (res == kIOUSBPipeStalled) {
                sess->errorCount.fetch_add(1, std::memory_order_relaxed);
                if (sess->iface && sess->pipe) {
                    (*sess->iface)->ClearPipeStallBothEnds(sess->iface, sess->pipe);
                }
            } else {
                sess->errorCount.fetch_add(1, std::memory_order_relaxed);
            }
            submitBulkTransfer(xfer);
        },
        x);

    if (r != kIOReturnSuccess) {
        s->inFlight.fetch_sub(1, std::memory_order_acq_rel);
        if (isMissingResult(r)) {
            s->deviceMissing.store(true);
            emitStatus(s, "missing");
        } else if (r != kIOReturnAborted) {
            s->errorCount.fetch_add(1, std::memory_order_relaxed);
        }
        s->stopping.store(true);
        if (s->inFlight.load(std::memory_order_acquire) == 0) {
            if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
        }
    }
}

void performStopOnUSBThread(void* info) {
    auto* s = static_cast<HD60SStreamSession*>(info);
    if (s->iface && s->pipe) {
        (*s->iface)->AbortPipe(s->iface, s->pipe);
    }
    if (s->inFlight.load(std::memory_order_acquire) == 0) {
        if (CFRunLoopRef rl = CFRunLoopGetCurrent()) CFRunLoopStop(rl);
    }
}

} // namespace

HD60SStreamSession* hd60s_stream_create(HD60SStreamCallbacks callbacks) {
    HD60SStreamConfig defaultConfig{};
    defaultConfig.transportMode = HD60S_TRANSPORT_ISOC;
    defaultConfig.audioInput = HD60S_AUDIO_INPUT_HDMI;
    return hd60s_stream_create_with_config(callbacks, defaultConfig);
}

HD60SStreamSession* hd60s_stream_create_with_config(HD60SStreamCallbacks callbacks,
                                                    HD60SStreamConfig config) {
    CVPixelBufferPoolRef initialPool = createPixelBufferPool(kDefaultVideoWidth, kDefaultVideoHeight);
    if (!initialPool) return nullptr;
    auto* s = new (std::nothrow) HD60SStreamSession();
    if (!s) {
        CVPixelBufferPoolRelease(initialPool);
        return nullptr;
    }
    s->pool = initialPool;
    s->poolWidth = kDefaultVideoWidth;
    s->poolHeight = kDefaultVideoHeight;
    s->callbacks = callbacks;
    s->config = config;
    s->altInterface = (config.transportMode == HD60S_TRANSPORT_BULK) ? 4 : 2;
    s->desiredAudioInput.store(static_cast<uint8_t>(config.audioInput), std::memory_order_relaxed);
    s->activeAudioInput.store(static_cast<uint8_t>(config.audioInput), std::memory_order_relaxed);
    return s;
}

void hd60s_stream_set_audio_input(HD60SStreamSession* s, HD60SAudioInput input) {
    if (!s) return;
    s->desiredAudioInput.store(static_cast<uint8_t>(input), std::memory_order_release);
    s->audioInputDirty.store(true, std::memory_order_release);
}

bool hd60s_stream_get_diagnostics(const HD60SStreamSession* s, HD60SUSBDiagnostics* outDiag) {
    if (!s || !outDiag) return false;
    *outDiag = snapshotDiagnostics(s);
    return true;
}

HD60SStreamResult hd60s_stream_run(HD60SStreamSession* s) {
    if (!s) return HD60S_STREAM_ERROR;
    if (s->stopping.load()) return HD60S_STREAM_OK;

    HD60SStreamResult openRes = openDeviceExclusive(s);
    if (openRes != HD60S_STREAM_OK) {
        releaseDevice(s);
        emitDiagnostics(s);
        return openRes;
    }

    const bool isGen2 = isHD60SGen2(s->productId);
    if (!isGen2 && mcuRead(s, 0x0e) < 0) {
        releaseDevice(s);
        emitDiagnostics(s);
        return HD60S_STREAM_ERROR;
    }

    HD60SStreamResult ifaceRes = claimInterface0(s);
    if (ifaceRes != HD60S_STREAM_OK) {
        releaseDevice(s);
        emitDiagnostics(s);
        return ifaceRes;
    }

    const bool useBulk = (s->config.transportMode == HD60S_TRANSPORT_BULK);
    s->altInterface = useBulk ? 4 : 2;
    if ((*s->iface)->SetAlternateInterface(s->iface, s->altInterface) != kIOReturnSuccess) {
        releaseDevice(s);
        emitDiagnostics(s);
        return HD60S_STREAM_ERROR;
    }

    UInt8 np = 0;
    (*s->iface)->GetNumEndpoints(s->iface, &np);
    UInt16 mps = 0;
    UInt16 bpi = 0;
    UInt8 dir = 0, num = 0, tt = 0, ival = 0, burst = 0, mult = 0;
    s->pipe = 0;
    const UInt8 wantTransferType = useBulk ? kUSBBulk : kUSBIsoc;
    for (UInt8 p = 1; p <= np; ++p) {
        if ((*s->iface)->GetPipePropertiesV2(
                s->iface, p, &dir, &num, &tt, &mps, &ival, &burst, &mult, &bpi) != kIOReturnSuccess) {
            continue;
        }
        if (dir == kUSBIn && tt == wantTransferType) {
            s->pipe = p;
            break;
        }
    }
    if (!s->pipe) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
        emitDiagnostics(s);
        return HD60S_STREAM_ERROR;
    }
    s->reqSize = useBulk ? kBulkTransferBytes : (bpi ? bpi : mps);
    if (s->reqSize == 0) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
        emitDiagnostics(s);
        return HD60S_STREAM_ERROR;
    }
    emitDiagnostics(s);

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    if ((*s->iface)->CreateInterfaceAsyncEventSource(s->iface, &s->asyncSource) != kIOReturnSuccess ||
        !s->asyncSource) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
        emitDiagnostics(s);
        return HD60S_STREAM_ERROR;
    }
    CFRunLoopAddSource(rl, s->asyncSource, kCFRunLoopDefaultMode);

    CFRunLoopSourceContext stopCtx{};
    stopCtx.version = 0;
    stopCtx.info = s;
    stopCtx.perform = performStopOnUSBThread;
    s->stopSource = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &stopCtx);
    if (s->stopSource) {
        CFRunLoopAddSource(rl, s->stopSource, kCFRunLoopCommonModes);
    }

    bool allocFailed = false;
    if (useBulk) {
        for (int i = 0; i < kBulkTransfersInFlight; ++i) {
            s->bulkTransfers[i].session = s;
            s->bulkTransfers[i].buffer = static_cast<uint8_t*>(std::malloc(kBulkTransferBytes));
            if (!s->bulkTransfers[i].buffer) {
                allocFailed = true;
                break;
            }
        }
    } else {
        for (int i = 0; i < kTransfersInFlight; ++i) {
            s->transfers[i].session = s;
            (*s->iface)->LowLatencyCreateBuffer(
                s->iface, reinterpret_cast<void**>(&s->transfers[i].buffer),
                static_cast<IOByteCount>(kMicroframesPerTransfer) * s->reqSize,
                kUSBLowLatencyReadBuffer);
            (*s->iface)->LowLatencyCreateBuffer(
                s->iface, reinterpret_cast<void**>(&s->transfers[i].frames),
                kMicroframesPerTransfer * sizeof(IOUSBLowLatencyIsocFrame),
                kUSBLowLatencyFrameListBuffer);
            if (!s->transfers[i].buffer || !s->transfers[i].frames) {
                allocFailed = true;
                break;
            }
        }
    }

    if (!allocFailed) {
        if (!useBulk) {
            UInt64 cur = 0;
            AbsoluteTime at{};
            (*s->iface)->GetBusFrameNumber(s->iface, &cur, &at);
            s->busFrame = cur + 16;
        }

        s->pollActive.store(true);
        if (pthread_create(&s->hdmiThread, nullptr, reportHDMIThread, s) == 0) {
            s->hdmiThreadStarted = true;
        }

        {
            std::lock_guard<std::mutex> lock(s->loopMutex);
            s->loop = rl;
        }

        if (!s->stopping.load()) {
            if (useBulk) {
                for (int i = 0; i < kBulkTransfersInFlight; ++i) {
                    submitBulkTransfer(&s->bulkTransfers[i]);
                }
            } else {
                for (int i = 0; i < kTransfersInFlight; ++i) {
                    submitTransfer(&s->transfers[i]);
                }
            }
            if (!s->stopping.load() || s->inFlight.load(std::memory_order_acquire) > 0) {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1e9, false);
            }
        }

        {
            std::lock_guard<std::mutex> lock(s->loopMutex);
            s->loop = nullptr;
        }
    }

    s->stopping.store(true);
    s->pollActive.store(false);
    if (s->hdmiThreadStarted) {
        pthread_join(s->hdmiThread, nullptr);
        s->hdmiThreadStarted = false;
    }

    if (s->iface && s->pipe && s->inFlight.load(std::memory_order_acquire) > 0) {
        (*s->iface)->AbortPipe(s->iface, s->pipe);
        for (int i = 0; i < 20 && s->inFlight.load(std::memory_order_acquire) > 0; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        }
    }

    if (s->stopSource) {
        CFRunLoopRemoveSource(rl, s->stopSource, kCFRunLoopCommonModes);
        CFRelease(s->stopSource);
        s->stopSource = nullptr;
    }
    if (s->asyncSource) {
        CFRunLoopRemoveSource(rl, s->asyncSource, kCFRunLoopDefaultMode);
        CFRelease(s->asyncSource);
        s->asyncSource = nullptr;
    }

    if (s->inFlight.load(std::memory_order_acquire) == 0) {
        if (useBulk) {
            for (int i = 0; i < kBulkTransfersInFlight; ++i) {
                std::free(s->bulkTransfers[i].buffer);
                s->bulkTransfers[i].buffer = nullptr;
            }
        } else if (s->iface) {
            for (int i = 0; i < kTransfersInFlight; ++i) {
                if (s->transfers[i].buffer) {
                    (*s->iface)->LowLatencyDestroyBuffer(s->iface, s->transfers[i].buffer);
                    s->transfers[i].buffer = nullptr;
                }
                if (s->transfers[i].frames) {
                    (*s->iface)->LowLatencyDestroyBuffer(s->iface, s->transfers[i].frames);
                    s->transfers[i].frames = nullptr;
                }
            }
        }
    }

    abortCurrentFrame(s);
    if (s->iface) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
    }
    releaseDevice(s);
    emitDiagnostics(s);

    if (allocFailed) return HD60S_STREAM_ERROR;
    if (s->deviceMissing.load()) return HD60S_STREAM_MISSING;
    return HD60S_STREAM_OK;
}

void hd60s_stream_stop(HD60SStreamSession* s) {
    if (!s) return;
    s->stopping.store(true);
    s->pollActive.store(false);
    std::lock_guard<std::mutex> lock(s->loopMutex);
    if (s->loop) {
        if (s->stopSource) CFRunLoopSourceSignal(s->stopSource);
        CFRunLoopWakeUp(s->loop);
    }
}

void hd60s_stream_destroy(HD60SStreamSession* s) {
    if (!s) return;
    abortCurrentFrame(s);
    if (s->pool) {
        CVPixelBufferPoolFlush(s->pool, kCVPixelBufferPoolFlushExcessBuffers);
        CVPixelBufferPoolRelease(s->pool);
        s->pool = nullptr;
    }
    delete s;
}

#ifdef HD60S_STREAM_TESTING
void hd60s_stream_feed_bytes_for_test(HD60SStreamSession* s, const uint8_t* data, size_t len) {
    if (!s) return;
    processChunk(s, data, len);
}

bool hd60s_stream_ctl_allowed_for_test(uint16_t productId,
                                       uint8_t bReq,
                                       uint16_t wValue,
                                       uint16_t wIndex,
                                       const uint8_t* data,
                                       uint16_t len,
                                       bool in) {
    return isRuntimeControlAllowed(productId, bReq, wValue, wIndex, data, len, in);
}
#endif
