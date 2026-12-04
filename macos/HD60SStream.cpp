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
#include <cstdint>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

namespace {

constexpr uint16_t kTargetMCU = 0x5066;
constexpr uint16_t kTargetVideo = 0x509c;

constexpr size_t kVideoWidth = 1920;
constexpr size_t kVideoHeight = 1080;
constexpr size_t kVideoLineBytes = kVideoWidth * 2;
constexpr size_t kAudioChunkBytes = (48000 / 100) * 4; // 1920 B = 10 ms stereo s16le

constexpr int kMicroframesPerTransfer = 64;
constexpr int kTransfersInFlight = 8;
constexpr size_t kResidualCapacity = 16384;
constexpr int kMaxOpenAttempts = 5;
constexpr useconds_t kOpenRetryDelayUs = 50000;

enum class ParseState {
    Sync,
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
    HD60SStreamCallbacks callbacks{};

    IOUSBDeviceInterface500** dev = nullptr;
    IOUSBInterfaceInterface500** iface = nullptr;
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

inline int isMark(const uint8_t* p, size_t avail) {
    if (avail < 4) return -1;
    if (p[0] != 0xff || p[1] != 0x00) return 0;
    if (p[2] == 0x00 && (p[3] == 0x80 || p[3] == 0xab)) return 1;
    if (p[2] == 0xff && p[3] == 0x02) return 1;
    return 0;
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

void beginFrame(HD60SStreamSession* s) {
    abortCurrentFrame(s);
    if (!s->pool) {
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
    if (!base || stride < kVideoLineBytes) {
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

void emitFrame(HD60SStreamSession* s) {
    if (s->activeRun <= 0) return;
    if (!s->droppingFrame && s->currentPB && s->pbLocked) {
        if (static_cast<size_t>(s->activeRun) < kVideoHeight) {
            for (size_t y = static_cast<size_t>(s->activeRun); y < kVideoHeight; ++y) {
                uint8_t* row = s->pbBase + y * s->pbStride;
                for (size_t x = 0; x < kVideoLineBytes; x += 2) {
                    row[x] = 0x10;
                    row[x + 1] = 0x80;
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(s->currentPB, 0);
        s->pbLocked = false;
        s->pbBase = nullptr;
        s->pbStride = 0;

        if (s->callbacks.onVideoFrame) {
            s->callbacks.onVideoFrame(s->callbacks.context, s->currentPB);
        }
        CVPixelBufferRelease(s->currentPB);
        s->currentPB = nullptr;
    } else {
        abortCurrentFrame(s);
    }
    s->activeRun = 0;
    s->droppingFrame = false;
}

void putLine(HD60SStreamSession* s, const uint8_t* linePtr, bool blanking) {
    if (blanking) {
        emitFrame(s);
        return;
    }
    if (s->activeRun == 0) {
        beginFrame(s);
    }
    if (!s->droppingFrame && s->pbBase && static_cast<size_t>(s->activeRun) < kVideoHeight) {
        std::memcpy(s->pbBase + static_cast<size_t>(s->activeRun) * s->pbStride,
                    linePtr, kVideoLineBytes);
    }
    s->activeRun++;
    if (static_cast<size_t>(s->activeRun) == kVideoHeight) {
        emitFrame(s);
    }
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
        if (s->state == ParseState::Mark) {
            if (have - p < 4) break;
            size_t r = p + 2; // ff 00
            int bad = 0;
            while (true) {
                if (have - r < 2) {
                    bad = -1;
                    break;
                }
                if (buf[r] != 0xff || buf[r + 1] != 0x02) break;
                if (have - r < 12) {
                    bad = -1;
                    break;
                }
                if (buf[r + 10] != 0xff || buf[r + 11] != 0x00) {
                    bad = 1;
                    break;
                }
                r += 12;
            }
            if (bad < 0) break;
            if (bad > 0) {
                p += 2;
                s->state = ParseState::Sync;
                continue;
            }
            if (have - r < 2) break;
            if (buf[r] != 0x00 || (buf[r + 1] != 0x80 && buf[r + 1] != 0xab)) {
                p += 2;
                s->state = ParseState::Sync;
                continue;
            }
            for (size_t a = p + 2; a < r; a += 12) {
                putAudio(s, buf + a + 2);
            }
            s->pendingBlank = (buf[r + 1] == 0xab);
            p = r + 2;
            s->state = ParseState::Video;
        }
        if (s->state == ParseState::Video) {
            if (have - p < kVideoLineBytes + 4) break;
            if (isMark(buf + p + kVideoLineBytes, have - p - kVideoLineBytes) != 1) {
                p += 2;
                s->state = ParseState::Sync;
                continue;
            }
            putLine(s, buf + p, s->pendingBlank);
            p += kVideoLineBytes;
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

HD60SStreamSession* hd60s_stream_create(CVPixelBufferPoolRef pool, HD60SStreamCallbacks callbacks) {
    if (!pool) return nullptr;
    auto* s = new (std::nothrow) HD60SStreamSession();
    if (!s) return nullptr;
    s->pool = CVPixelBufferPoolRetain(pool);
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
        CVPixelBufferPoolRelease(s->pool);
        s->pool = nullptr;
    }
    delete s;
}
