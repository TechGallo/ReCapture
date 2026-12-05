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
#include <cstring>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

namespace {

constexpr uint16_t kTargetMCU = 0x5066;
constexpr uint16_t kTargetVideo = 0x509c;
constexpr UInt16 kPIDGen2 = 0x0076;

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

} // namespace

struct HD60SStreamSession {
    CVPixelBufferPoolRef pool = nullptr;
    size_t poolWidth = 0;
    size_t poolHeight = 0;
    HD60SStreamCallbacks callbacks{};

    IOUSBDeviceInterface500** dev = nullptr;
    IOUSBInterfaceInterface500** iface = nullptr;
    UInt16 productId = 0;
    UInt8 pipe = 0;
    UInt32 reqSize = 0;
    UInt64 busFrame = 0;
    IOReturn lastControlResult = kIOReturnSuccess;

    IsoTransfer transfers[kTransfersInFlight]{};
    CFRunLoopSourceRef asyncSource = nullptr;
    CFRunLoopSourceRef stopSource = nullptr;

    std::mutex loopMutex;
    CFRunLoopRef loop = nullptr;

    std::atomic<bool> stopping{false};
    std::atomic<bool> deviceMissing{false};
    std::atomic<bool> pollActive{false};
    std::atomic<uint8_t> aviAspectCode{0}; // 0: square/auto, 1: 4:3, 2: 16:9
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

IOReturn ctlTransfer(HD60SStreamSession* s,
                     uint8_t bReq,
                     uint16_t wValue,
                     uint16_t wIndex,
                     void* buf,
                     uint16_t len,
                     bool in,
                     UInt32 timeoutMs = 250) {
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
    int previous = -2;
    while (s->pollActive.load() && !s->stopping.load()) {
        const int avi = vidRead(s, 2, 0x48);
        if (isMissingResult(s->lastControlResult)) {
            s->deviceMissing.store(true);
            emitStatus(s, "missing");
            hd60s_stream_stop(s);
            break;
        }
        const int state = avi < 0 ? -1 : ((avi & 0x80) != 0 ? 1 : 0);
        if (state == 1) {
            const int pb2 = vidRead(s, 2, 0x49);
            if (pb2 >= 0) {
                s->aviAspectCode.store(static_cast<uint8_t>((pb2 >> 4) & 3), std::memory_order_relaxed);
            }
            // Safeguard: only re-sync video front-end CSC registers on Gen 1 (never Gen 2 PID 0x0076)
            // while active and never emit Flash/EEPROM writes.
            if (s->productId != kPIDGen2 && s->pollActive.load() && !s->stopping.load()) {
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
        if (state != previous) {
            emitStatus(s, state == 1 ? "locked" : (state == 0 ? "unlocked" : "unknown"));
            previous = state;
        }
        for (int i = 0; i < 10 && s->pollActive.load() && !s->stopping.load(); ++i) {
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

// ------------------------------------------------------------------ isoc IO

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

            for (int i = 0; i < kMicroframesPerTransfer; ++i) {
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
    return s;
}

HD60SStreamResult hd60s_stream_run(HD60SStreamSession* s) {
    if (!s) return HD60S_STREAM_ERROR;
    if (s->stopping.load()) return HD60S_STREAM_OK;

    HD60SStreamResult openRes = openDeviceExclusive(s);
    if (openRes != HD60S_STREAM_OK) {
        releaseDevice(s);
        return openRes;
    }

    if (mcuRead(s, 0x0e) < 0) {
        releaseDevice(s);
        return HD60S_STREAM_ERROR;
    }

    HD60SStreamResult ifaceRes = claimInterface0(s);
    if (ifaceRes != HD60S_STREAM_OK) {
        releaseDevice(s);
        return ifaceRes;
    }

    if ((*s->iface)->SetAlternateInterface(s->iface, 2) != kIOReturnSuccess) {
        releaseDevice(s);
        return HD60S_STREAM_ERROR;
    }

    UInt8 np = 0;
    (*s->iface)->GetNumEndpoints(s->iface, &np);
    UInt16 mps = 0;
    UInt16 bpi = 0;
    UInt8 dir = 0, num = 0, tt = 0, ival = 0, burst = 0, mult = 0;
    s->pipe = 0;
    for (UInt8 p = 1; p <= np; ++p) {
        if ((*s->iface)->GetPipePropertiesV2(
                s->iface, p, &dir, &num, &tt, &mps, &ival, &burst, &mult, &bpi) != kIOReturnSuccess) {
            continue;
        }
        if (dir == kUSBIn && tt == kUSBIsoc) {
            s->pipe = p;
            break;
        }
    }
    if (!s->pipe) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
        return HD60S_STREAM_ERROR;
    }
    s->reqSize = bpi ? bpi : mps;
    if (s->reqSize == 0) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
        return HD60S_STREAM_ERROR;
    }

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    if ((*s->iface)->CreateInterfaceAsyncEventSource(s->iface, &s->asyncSource) != kIOReturnSuccess ||
        !s->asyncSource) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
        releaseDevice(s);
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

    if (!allocFailed) {
        UInt64 cur = 0;
        AbsoluteTime at{};
        (*s->iface)->GetBusFrameNumber(s->iface, &cur, &at);
        s->busFrame = cur + 16;

        s->pollActive.store(true);
        if (pthread_create(&s->hdmiThread, nullptr, reportHDMIThread, s) == 0) {
            s->hdmiThreadStarted = true;
        }

        {
            std::lock_guard<std::mutex> lock(s->loopMutex);
            s->loop = rl;
        }

        if (!s->stopping.load()) {
            for (int i = 0; i < kTransfersInFlight; ++i) {
                submitTransfer(&s->transfers[i]);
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
        for (int i = 0; i < 10 && s->inFlight.load(std::memory_order_acquire) > 0; ++i) {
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

    if (s->iface && s->inFlight.load(std::memory_order_acquire) == 0) {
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

    abortCurrentFrame(s);
    if (s->iface) {
        (*s->iface)->SetAlternateInterface(s->iface, 0);
    }
    releaseDevice(s);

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
#endif
