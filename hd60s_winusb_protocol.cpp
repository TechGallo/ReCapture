// Clean-room / MIT WinUSB protocol and inline BT.656 YUY2/PCM demuxer for Elgato HD60 S.
// Derived from macos/HD60SStream.cpp and macos/vendor/hd60s-arm64
// (Copyright (c) 2026 adam8113, MIT License).

#include "hd60s_winusb_protocol.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {

constexpr uint16_t kTargetMcu = 0x5066;
constexpr uint16_t kTargetVideo = 0x509C;
constexpr uint16_t kTargetTx = 0x5098;
constexpr uint16_t kTargetFx3Port = 0x004C;

constexpr size_t kDefaultVideoWidth = 1920;
constexpr size_t kDefaultVideoHeight = 1080;
constexpr size_t kMinVideoWidth = 320;
constexpr size_t kMaxVideoWidth = 2048;
constexpr size_t kMinLineBytes = kMinVideoWidth * 2;
constexpr size_t kMaxLineBytes = kMaxVideoWidth * 2;
constexpr size_t kMinVideoHeight = 240;
constexpr size_t kMaxVideoHeight = 1200;

constexpr int kLineMismatchThreshold = 3;
constexpr int kWidthProbeStreak = 8;
constexpr int kHeightConfirmStreak = 2;
constexpr int kMaxAudioBlocksPerLine = 8;

constexpr uint8_t kCscRgb[24] = {
    0x07, 0x06, 0x02, 0xF7, 0x7E, 0x65,
    0x79, 0xA0, 0x09, 0xFC, 0x7A, 0x96,
    0x7F, 0x5B, 0x01, 0x02, 0x07, 0x06,
    0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
};
constexpr uint8_t kCscYcbcr[24] = {
    0x0D, 0xC0, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0D, 0xF6, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x0D, 0xC0,
    0x20, 0x00, 0x00, 0x00, 0x20, 0x00,
};
constexpr uint8_t kCscModeRgb = 0x40;
constexpr uint8_t kCscModeYcbcr = 0x62;

bool IsStandardUsbRequest(uint8_t br) {
    switch (br) {
    case 0x00:
    case 0x01:
    case 0x03:
    case 0x06:
    case 0x09:
    case 0x0B:
    case 0x30:
    case 0x31:
        return true;
    default:
        return false;
    }
}

bool IsGen2Pid(uint16_t pid) {
    return pid == kHD60SPidGen2Rev4;
}

bool ParseHexUint(const char* ptr, size_t len, uint32_t& outVal) {
    if (!ptr || len == 0) {
        return false;
    }
    char buf[24]{};
    const size_t copyLen = (std::min)(len, sizeof(buf) - 1);
    std::memcpy(buf, ptr, copyLen);
    buf[copyLen] = '\0';
    char* end = nullptr;
    const unsigned long val = std::strtoul(buf, &end, 0);
    if (end == buf) {
        return false;
    }
    outVal = static_cast<uint32_t>(val);
    return true;
}

bool ParseDecimalInt(const char* ptr, size_t len, int& outVal) {
    if (!ptr || len == 0) {
        return false;
    }
    char buf[24]{};
    const size_t copyLen = (std::min)(len, sizeof(buf) - 1);
    std::memcpy(buf, ptr, copyLen);
    buf[copyLen] = '\0';
    char* end = nullptr;
    const long val = std::strtol(buf, &end, 10);
    if (end == buf) {
        return false;
    }
    outVal = static_cast<int>(val);
    return true;
}

int McuRead(uint16_t pid,
            IHD60SControlTransport& transport,
            HD60SControlPolicy policy,
            uint8_t reg,
            bool* outMissing = nullptr) {
    (void)pid;
    uint8_t k[3] = {0x9B, 0x01, reg};
    if (!transport.ControlTransfer(policy, 0xC0, kTargetMcu, 0, k, 3, false, 250, outMissing)) {
        return -1;
    }
    uint8_t v = 0;
    if (!transport.ControlTransfer(policy, 0xC0, kTargetMcu, 0, &v, 1, true, 250, outMissing)) {
        return -1;
    }
    return v;
}

bool McuWrite(IHD60SControlTransport& transport,
              HD60SControlPolicy policy,
              uint8_t reg,
              uint8_t val,
              bool* outMissing = nullptr) {
    uint8_t k[3] = {0x9A, reg, val};
    return transport.ControlTransfer(policy, 0xC0, kTargetMcu, 0, k, 3, false, 250, outMissing);
}

int CodecRead(IHD60SControlTransport& transport, uint8_t reg, bool* outMissing = nullptr) {
    uint8_t k[3] = {0x95, 0x01, reg};
    if (!transport.ControlTransfer(HD60SControlPolicy::Runtime, 0xC0, kTargetMcu, 0, k, 3, false, 250, outMissing)) {
        return -1;
    }
    uint8_t v = 0;
    if (!transport.ControlTransfer(HD60SControlPolicy::Runtime, 0xC0, kTargetMcu, 0, &v, 1, true, 250, outMissing)) {
        return -1;
    }
    return v;
}

bool CodecWrite(IHD60SControlTransport& transport, uint8_t reg, uint8_t val, bool* outMissing = nullptr) {
    if (transport.ShouldStop()) {
        return false;
    }
    uint8_t k[3] = {0x94, reg, val};
    return transport.ControlTransfer(HD60SControlPolicy::Runtime, 0xC0, kTargetMcu, 0, k, 3, false, 250, outMissing);
}

bool VidPage(IHD60SControlTransport& transport, HD60SControlPolicy policy, uint8_t page, bool* outMissing = nullptr) {
    uint8_t p[2] = {0x00, page};
    return transport.ControlTransfer(policy, 0xC0, kTargetVideo, 0, p, 2, false, 250, outMissing);
}

int VidRead(IHD60SControlTransport& transport,
            HD60SControlPolicy policy,
            uint8_t page,
            uint8_t reg,
            bool* outMissing = nullptr) {
    if (!VidPage(transport, policy, page, outMissing)) {
        return -1;
    }
    uint8_t k[3] = {0x9D, 0x01, reg};
    if (!transport.ControlTransfer(policy, 0xC0, kTargetMcu, 0, k, 3, false, 250, outMissing)) {
        return -1;
    }
    uint8_t v = 0;
    if (!transport.ControlTransfer(policy, 0xC0, kTargetMcu, 0, &v, 1, true, 250, outMissing)) {
        return -1;
    }
    return v;
}

bool VidWrite(IHD60SControlTransport& transport,
              HD60SControlPolicy policy,
              uint8_t page,
              uint8_t reg,
              uint8_t val,
              bool* outMissing = nullptr) {
    if (transport.ShouldStop()) {
        return false;
    }
    if (!VidPage(transport, policy, page, outMissing)) {
        return false;
    }
    uint8_t p[2] = {reg, val};
    return transport.ControlTransfer(policy, 0xC0, kTargetVideo, 0, p, 2, false, 250, outMissing);
}

int GpioRead(IHD60SControlTransport& transport, uint16_t sel, bool* outMissing = nullptr) {
    uint8_t v = 0;
    if (!transport.ControlTransfer(HD60SControlPolicy::Bringup, 0xC1, sel, 0, &v, 1, true, 250, outMissing)) {
        return -1;
    }
    return v;
}

bool RunMinimalFx3Wake(IHD60SControlTransport& transport) {
    struct Op {
        uint8_t bReq;
        uint16_t wValue;
    };
    constexpr Op kOps[] = {
        {0xC2, 0x0000},
        {0xC7, 0x0064},
        {0xC1, 0xC039},
        {0xC1, 0x4134},
    };
    for (const auto& op : kOps) {
        if (!transport.ControlTransfer(HD60SControlPolicy::Bringup, op.bReq, op.wValue, 0,
                                       nullptr, 0, false, 250, nullptr)) {
            return false;
        }
        transport.SleepMs(2);
    }
    return GpioRead(transport, 0x0039) >= 0;
}

void NormalizeTxOutput(uint16_t pid, IHD60SControlTransport& transport) {
    if (IsGen2Pid(pid)) {
        return;
    }
    if (McuRead(pid, transport, HD60SControlPolicy::Bringup, 0x0E) < 0) {
        return;
    }
    McuWrite(transport, HD60SControlPolicy::Bringup, 0x0F, 0x00);
    const int r04 = McuRead(pid, transport, HD60SControlPolicy::Bringup, 0x04);
    if (r04 == 0x3D) {
        McuWrite(transport, HD60SControlPolicy::Bringup, 0x04, 0x1D);
    }
    McuWrite(transport, HD60SControlPolicy::Bringup, 0xC1, 0x00);
    McuWrite(transport, HD60SControlPolicy::Bringup, 0xC6, 0x03);
    McuWrite(transport, HD60SControlPolicy::Bringup, 0x20, 0x00);
}

void SyncGen1CscFromAvi(uint16_t pid,
                        IHD60SControlTransport& transport,
                        HD60SControlPolicy policy,
                        int aviByte,
                        bool forceWrite) {
    if (IsGen2Pid(pid) || aviByte < 0 || (aviByte & 0x80) == 0) {
        return;
    }
    const int cs = (aviByte >> 5) & 3;
    if (cs != 0 && cs != 1 && cs != 2) {
        return;
    }
    const bool wantRgb = (cs == 0);
    const uint8_t wantMode = wantRgb ? kCscModeRgb : kCscModeYcbcr;
    if (!forceWrite) {
        const int curMode = VidRead(transport, policy, 0, 0x92);
        if (curMode < 0 || curMode == wantMode) {
            return;
        }
    }
    const int ab = VidRead(transport, policy, 0, 0xAB);
    if (ab < 0 || transport.ShouldStop()) {
        return;
    }
    VidWrite(transport, policy, 0, 0xAB, static_cast<uint8_t>(ab | 0x80));
    VidWrite(transport, policy, 0, 0x92, wantMode);
    const uint8_t* matrix = wantRgb ? kCscRgb : kCscYcbcr;
    for (int i = 0; i < 24 && !transport.ShouldStop(); ++i) {
        VidWrite(transport, policy, 0, static_cast<uint8_t>(0x93 + i), matrix[i]);
    }
    VidWrite(transport, policy, 0, 0xAB, static_cast<uint8_t>(ab & 0x7F));
}

inline bool IsActiveSav(uint8_t b) {
    return b == 0x80 || b == 0xC7;
}

inline bool IsBlankSav(uint8_t b) {
    return b == 0xAB || b == 0xEC;
}

inline int IsMark(const uint8_t* p, size_t avail) {
    if (avail < 4) {
        return -1;
    }
    if (p[0] != 0xFF || p[1] != 0x00) {
        return 0;
    }
    if (p[2] == 0x00 && (IsActiveSav(p[3]) || IsBlankSav(p[3]))) {
        return 1;
    }
    if (p[2] == 0xFF && p[3] == 0x02) {
        return 1;
    }
    return 0;
}

}  // namespace

bool IsHD60SControlTransferAllowed(uint16_t productId,
                                   HD60SControlPolicy policy,
                                   uint8_t bRequest,
                                   uint16_t wValue,
                                   uint16_t wIndex,
                                   const uint8_t* data,
                                   uint16_t len,
                                   bool isIn) {
    // Hard-block FX3 firmware / EEPROM upload opcode across every policy.
    if (bRequest == 0xA0) {
        return false;
    }

    // Hard-block I2C EEPROM writes across every policy.
    if (bRequest == 0xC0 && !isIn && wValue >= 0x50A0 && wValue <= 0x50AF) {
        return false;
    }

    // Gen 2 (IT6802E, PID 0x0076) must never access MST3367 (0x509C) or TX (0x5098).
    if (IsGen2Pid(productId) && (wValue == kTargetVideo || wValue == kTargetTx)) {
        return false;
    }

    if (policy == HD60SControlPolicy::Bringup) {
        switch (bRequest) {
        case 0xC0:
            if (!isIn) {
                if (wValue != kTargetMcu && wValue != kTargetVideo
                    && wValue != kTargetTx && wValue != kTargetFx3Port) {
                    return false;
                }
            }
            return true;
        case 0xC1:
        case 0xC2:
        case 0xC6:
        case 0xC7:
        case 0xEC:
            return true;
        default:
            return false;
        }
    }

    // Runtime policy (matches macos/HD60SStream.cpp::isRuntimeControlAllowed).
    if (bRequest != 0xC0 || wIndex != 0) {
        return false;
    }
    if (wValue == kTargetMcu) {
        if (isIn) {
            return true;
        }
        if (!data || len != 3) {
            return false;
        }
        const uint8_t op = data[0];
        if (op == 0x94) {
            return true;  // CS42L51 I2C write
        }
        if (op == 0x95 || op == 0x9B || op == 0x9D) {
            return data[1] == 0x01;
        }
        return false;
    }
    if (wValue == kTargetVideo) {
        if (IsGen2Pid(productId) || isIn || !data || len != 2) {
            return false;
        }
        if (data[0] == 0x00 && data[1] > 2) {
            return false;  // MST3367 pages 0..2 only
        }
        return true;
    }
    return false;
}

bool ParseColdInitReplayLine(const char* line, size_t lineLen, HD60SColdInitLine& outParsed) {
    outParsed = HD60SColdInitLine{};
    if (!line || lineLen == 0) {
        return false;
    }

    size_t pipes[5]{};
    int pipeCount = 0;
    for (size_t i = 0; i < lineLen && pipeCount < 5; ++i) {
        if (line[i] == '|') {
            pipes[pipeCount++] = i;
        }
    }
    if (pipeCount < 5) {
        return false;
    }

    const size_t dirLen = pipes[0];
    if (dirLen == 3 && std::memcmp(line, "RET", 3) == 0) {
        outParsed.isRet = true;
        return true;
    }
    if (dirLen == 2 && std::memcmp(line, "IN", 2) == 0) {
        outParsed.isIn = true;
    } else if (dirLen == 3 && std::memcmp(line, "OUT", 3) == 0) {
        outParsed.isIn = false;
    } else {
        return false;
    }

    uint32_t br = 0;
    uint32_t wv = 0;
    uint32_t wi = 0;
    int rawLen = 0;
    if (!ParseHexUint(line + pipes[0] + 1, pipes[1] - (pipes[0] + 1), br)
        || !ParseHexUint(line + pipes[1] + 1, pipes[2] - (pipes[1] + 1), wv)
        || !ParseHexUint(line + pipes[2] + 1, pipes[3] - (pipes[2] + 1), wi)
        || !ParseDecimalInt(line + pipes[3] + 1, pipes[4] - (pipes[3] + 1), rawLen)) {
        return false;
    }

    outParsed.bRequest = static_cast<uint8_t>(br & 0xFFu);
    outParsed.wValue = static_cast<uint16_t>(wv & 0xFFFFu);
    outParsed.wIndex = static_cast<uint16_t>(wi & 0xFFFFu);
    outParsed.isStandardUsbRequest = IsStandardUsbRequest(outParsed.bRequest);

    const int clampedLen = std::clamp(rawLen, 0, static_cast<int>(sizeof(outParsed.payload)));
    outParsed.length = static_cast<uint16_t>(clampedLen);

    if (!outParsed.isIn && !outParsed.isStandardUsbRequest && clampedLen > 0) {
        const char* p = line + pipes[4] + 1;
        const char* end = line + lineLen;
        for (int k = 0; k < clampedLen && p < end; ++k) {
            while (p < end && (*p == ' ' || *p == '\t')) {
                ++p;
            }
            if (p >= end || *p == '\r' || *p == '\n') {
                break;
            }
            char byteStr[4]{};
            size_t n = 0;
            while (p < end && n < 2 && *p != ' ' && *p != '\r' && *p != '\n') {
                byteStr[n++] = *p++;
            }
            if (n == 0) {
                break;
            }
            outParsed.payload[k] = static_cast<uint8_t>(std::strtoul(byteStr, nullptr, 16) & 0xFFu);
        }
    }
    return true;
}

bool ReplayColdInitBuffer(uint16_t productId,
                          IHD60SControlTransport& transport,
                          const char* textData,
                          size_t textLen,
                          int maxVendorOps,
                          HD60SReplayStats& outStats) {
    outStats = HD60SReplayStats{};
    if (!textData || textLen == 0) {
        return false;
    }

    size_t pos = 0;
    while (pos < textLen && (maxVendorOps <= 0 || outStats.executedOps < maxVendorOps)) {
        if (transport.ShouldStop()) {
            return false;
        }
        size_t lineEnd = pos;
        while (lineEnd < textLen && textData[lineEnd] != '\n') {
            ++lineEnd;
        }
        size_t trimmedLen = lineEnd - pos;
        if (trimmedLen > 0 && textData[pos + trimmedLen - 1] == '\r') {
            --trimmedLen;
        }

        HD60SColdInitLine parsed{};
        if (ParseColdInitReplayLine(textData + pos, trimmedLen, parsed) && !parsed.isRet) {
            if (parsed.isStandardUsbRequest) {
                ++outStats.skippedStandardOps;
            } else if (!IsHD60SControlTransferAllowed(productId,
                                                      HD60SControlPolicy::Bringup,
                                                      parsed.bRequest,
                                                      parsed.wValue,
                                                      parsed.wIndex,
                                                      parsed.length > 0 ? parsed.payload : nullptr,
                                                      parsed.length,
                                                      parsed.isIn)) {
                ++outStats.blockedOps;
            } else {
                uint8_t* bufPtr = parsed.length > 0 ? parsed.payload : nullptr;
                bool missing = false;
                const bool ok = transport.ControlTransfer(HD60SControlPolicy::Bringup,
                                                          parsed.bRequest,
                                                          parsed.wValue,
                                                          parsed.wIndex,
                                                          bufPtr,
                                                          parsed.length,
                                                          parsed.isIn,
                                                          120,
                                                          &missing);
                if (!ok) {
                    ++outStats.failedOps;
                    if (missing) {
                        return false;
                    }
                }
                if (parsed.isIn) {
                    ++outStats.inOps;
                } else {
                    ++outStats.outOps;
                }
                ++outStats.executedOps;
            }
        }

        pos = (lineEnd < textLen) ? (lineEnd + 1) : textLen;
    }
    return true;
}

bool ExecuteHD60SGen1Bringup(uint16_t productId,
                             IHD60SControlTransport& transport,
                             const char* coldInitData,
                             size_t coldInitLen,
                             int maxVendorOps,
                             HD60SReplayStats* outStats) {
    if (IsGen2Pid(productId)) {
        return false;
    }

    HD60SReplayStats localStats{};
    const bool mcuReady = McuRead(productId, transport, HD60SControlPolicy::Bringup, 0x0E) >= 0;
    const bool feReady = mcuReady
        && (VidRead(transport, HD60SControlPolicy::Bringup, 0, 0x07) == 0xA5);

    if (!mcuReady || !feReady) {
        if (!ReplayColdInitBuffer(productId, transport, coldInitData, coldInitLen, maxVendorOps, localStats)) {
            if (outStats) {
                *outStats = localStats;
            }
            return false;
        }
    }

    NormalizeTxOutput(productId, transport);

    int avi = -1;
    for (int attempt = 0; attempt < 8 && !transport.ShouldStop(); ++attempt) {
        const int a = VidRead(transport, HD60SControlPolicy::Bringup, 2, 0x48);
        transport.SleepMs(20);
        const int b = VidRead(transport, HD60SControlPolicy::Bringup, 2, 0x48);
        if (a >= 0 && a == b && (a & 0x80) != 0) {
            avi = a;
            break;
        }
        transport.SleepMs(80);
    }
    if (avi >= 0) {
        SyncGen1CscFromAvi(productId, transport, HD60SControlPolicy::Bringup, avi, true);
    }

    if (outStats) {
        *outStats = localStats;
    }
    return McuRead(productId, transport, HD60SControlPolicy::Runtime, 0x0E) >= 0;
}

bool ExecuteHD60SGen2Wake(uint16_t productId, IHD60SControlTransport& transport) {
    if (!IsGen2Pid(productId)) {
        return false;
    }
    const int g39 = GpioRead(transport, 0x0039);
    if (g39 <= 0) {
        return RunMinimalFx3Wake(transport);
    }
    return true;
}

bool PollGen1HdmiState(uint16_t productId,
                       IHD60SControlTransport& transport,
                       bool& outLocked,
                       uint8_t& outAspectCode,
                       bool& outDeviceMissing) {
    outLocked = false;
    outAspectCode = 0;
    outDeviceMissing = false;
    if (IsGen2Pid(productId)) {
        return false;
    }

    bool missing = false;
    const int avi = VidRead(transport, HD60SControlPolicy::Runtime, 2, 0x48, &missing);
    if (missing) {
        outDeviceMissing = true;
        return false;
    }
    if (avi < 0) {
        return false;
    }

    outLocked = (avi & 0x80) != 0;
    if (outLocked && !transport.ShouldStop()) {
        const int pb2 = VidRead(transport, HD60SControlPolicy::Runtime, 2, 0x49, &missing);
        if (missing) {
            outDeviceMissing = true;
            return false;
        }
        if (pb2 >= 0) {
            outAspectCode = static_cast<uint8_t>((pb2 >> 4) & 0x03);
        }
        SyncGen1CscFromAvi(productId, transport, HD60SControlPolicy::Runtime, avi, false);
    }
    return true;
}

bool ApplyCS42L51AudioInput(uint16_t productId,
                            IHD60SControlTransport& transport,
                            HD60SAudioInput desiredInput,
                            HD60SCodecAudit& outAudit) {
    (void)productId;
    outAudit = HD60SCodecAudit{};

    const int chipId = CodecRead(transport, 0x01);
    outAudit.chipId = chipId >= 0 ? static_cast<uint8_t>(chipId) : 0;
    if (chipId < 0 || (chipId & 0xF8) != 0xD8) {
        outAudit.analogSupported = false;
        outAudit.verified = false;
        return false;
    }
    outAudit.analogSupported = true;

    // Ensure CS42L51 signal processing engine & serial port routing are initialized (e.g. Gen 2).
    if (CodecRead(transport, 0x09) != 0x46) {
        CodecWrite(transport, 0x03, 0xA0);
        CodecWrite(transport, 0x09, 0x46);
        CodecWrite(transport, 0x18, 0x0F);
        CodecWrite(transport, 0x0A, 0x00);
        CodecWrite(transport, 0x0B, 0x00);
        CodecWrite(transport, 0x0C, 0x00);
        CodecWrite(transport, 0x0D, 0x00);
    }

    const bool analog = (desiredInput == HD60SAudioInput::Analog35mm);
    const uint8_t exp0E = analog ? 0x00 : 0x80;  // ADCA mixer: 0 dB vs muted
    const uint8_t exp0F = analog ? 0x00 : 0x80;  // ADCB mixer: 0 dB vs muted
    const uint8_t exp10 = analog ? 0x85 : 0x05;  // PCMA mixer: muted vs +2.5 dB
    const uint8_t exp11 = analog ? 0x85 : 0x05;  // PCMB mixer: muted vs +2.5 dB

    CodecWrite(transport, 0x0E, exp0E);
    CodecWrite(transport, 0x0F, exp0F);
    CodecWrite(transport, 0x10, exp10);
    CodecWrite(transport, 0x11, exp11);
    CodecWrite(transport, 0x04, 0x0E);
    CodecWrite(transport, 0x07, 0x00);

    const int r04 = CodecRead(transport, 0x04);
    const int r07 = CodecRead(transport, 0x07);
    const int r0E = CodecRead(transport, 0x0E);
    const int r0F = CodecRead(transport, 0x0F);
    const int r10 = CodecRead(transport, 0x10);
    const int r11 = CodecRead(transport, 0x11);

    outAudit.reg04 = r04 >= 0 ? static_cast<uint8_t>(r04) : 0xFF;
    outAudit.reg07 = r07 >= 0 ? static_cast<uint8_t>(r07) : 0xFF;
    outAudit.reg0E = r0E >= 0 ? static_cast<uint8_t>(r0E) : 0xFF;
    outAudit.reg0F = r0F >= 0 ? static_cast<uint8_t>(r0F) : 0xFF;
    outAudit.reg10 = r10 >= 0 ? static_cast<uint8_t>(r10) : 0xFF;
    outAudit.reg11 = r11 >= 0 ? static_cast<uint8_t>(r11) : 0xFF;
    outAudit.appliedInput = analog ? HD60SAudioInput::Analog35mm : HD60SAudioInput::Hdmi;
    outAudit.verified = (r04 == 0x0E && r07 == 0x00
                         && r0E == exp0E && r0F == exp0F
                         && r10 == exp10 && r11 == exp11);
    return outAudit.verified;
}

// ------------------------------------------------------------------ adaptive PCM sample rate estimator

void HD60SAudioRateEstimator::Reset() {
    currentRateHz_ = 48000;
    rateLocked_ = false;
    windowStartSec_ = 0.0;
    windowFrames_ = 0;
    candidateRateHz_ = 0;
    candidateStreak_ = 0;
}

uint32_t HD60SAudioRateEstimator::QuantizeSampleRate(double rawRateHz) {
    static constexpr uint32_t kStandardRates[] = {
        8000, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 96000,
    };
    uint32_t bestRate = 0;
    double bestDelta = 1e12;
    for (uint32_t target : kStandardRates) {
        const double dTarget = static_cast<double>(target);
        const double delta = std::abs(rawRateHz - dTarget);
        if (delta <= dTarget * 0.05 && delta < bestDelta) {
            bestDelta = delta;
            bestRate = target;
        }
    }
    if (bestRate != 0) {
        return bestRate;
    }
    return static_cast<uint32_t>(std::clamp(std::llround(rawRateHz), 8000LL, 96000LL));
}

uint32_t HD60SAudioRateEstimator::ObserveFrames(size_t frames, double nowSeconds) {
    if (frames == 0 || nowSeconds <= 0.0) {
        return currentRateHz_;
    }
    if (windowStartSec_ <= 0.0) {
        windowStartSec_ = nowSeconds;
        windowFrames_ = 0;
        return currentRateHz_;
    }
    windowFrames_ += frames;
    const double elapsed = nowSeconds - windowStartSec_;
    if (elapsed <= 0.0) {
        return currentRateHz_;
    }

    if (!rateLocked_ && windowFrames_ >= 2400 && elapsed >= 0.045) {
        const uint32_t quantized = QuantizeSampleRate(static_cast<double>(windowFrames_) / elapsed);
        rateLocked_ = true;
        windowStartSec_ = nowSeconds;
        windowFrames_ = 0;
        candidateRateHz_ = 0;
        candidateStreak_ = 0;
        if (std::abs(static_cast<int64_t>(quantized) - static_cast<int64_t>(currentRateHz_)) > 100) {
            currentRateHz_ = quantized;
        }
    } else if (rateLocked_ && elapsed >= 0.50) {
        const uint32_t quantized = QuantizeSampleRate(static_cast<double>(windowFrames_) / elapsed);
        windowStartSec_ = nowSeconds;
        windowFrames_ = 0;
        const double curD = static_cast<double>(currentRateHz_);
        if (std::abs(static_cast<double>(quantized) - curD) > curD * 0.03) {
            const double tol = (std::max)(100.0, static_cast<double>(quantized) * 0.03);
            if (candidateRateHz_ != 0
                && std::abs(static_cast<double>(quantized) - static_cast<double>(candidateRateHz_)) <= tol) {
                ++candidateStreak_;
            } else {
                candidateRateHz_ = quantized;
                candidateStreak_ = 1;
            }
            if (candidateStreak_ >= 2) {
                currentRateHz_ = quantized;
                candidateRateHz_ = 0;
                candidateStreak_ = 0;
            }
        } else {
            candidateRateHz_ = 0;
            candidateStreak_ = 0;
        }
    }
    return currentRateHz_;
}

// ------------------------------------------------------------------ inline BT.656 demuxer

HD60SStreamDemuxer::HD60SStreamDemuxer() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    qpcFreq_ = freq.QuadPart > 0 ? freq.QuadPart : 10000000;
    frameBuf_.resize(kDefaultVideoWidth * kDefaultVideoHeight * 2);
}

void HD60SStreamDemuxer::SetCallbacks(VideoFrameCallback onVideo,
                                      AudioPcmCallback onAudio,
                                      FormatChangedCallback onFormat,
                                      ClockNowCallback nowQpc) {
    onVideo_ = std::move(onVideo);
    onAudio_ = std::move(onAudio);
    onFormat_ = std::move(onFormat);
    nowQpc_ = std::move(nowQpc);
}

void HD60SStreamDemuxer::Reset() {
    state_ = ParseState::Sync;
    pendingBlank_ = false;
    activeRun_ = 0;
    droppingFrame_ = false;
    writingFrame_ = false;

    currentWidth_ = kDefaultVideoWidth;
    currentHeight_ = kDefaultVideoHeight;
    currentLineBytes_ = kDefaultVideoWidth * 2;
    allocWidth_ = kDefaultVideoWidth;
    allocHeight_ = kDefaultVideoHeight;
    if (frameBuf_.size() < kDefaultVideoWidth * kDefaultVideoHeight * 2) {
        frameBuf_.resize(kDefaultVideoWidth * kDefaultVideoHeight * 2);
    }

    lineMismatchCount_ = 0;
    probeLineBytes_ = 0;
    probeLineStreak_ = 0;
    awaitingHeightLock_ = false;
    heightCand_ = 0;
    heightCandStreak_ = 0;
    aviAspectCode_ = 0;

    fpsWindowStartQpc_ = 0;
    fpsWindowFrames_ = 0;
    reportedFps_ = 60.0;
    fpsCand_ = 0.0;
    fpsCandStreak_ = 0;
    lastValidFrameQpc_ = 0;

    audioGot_ = 0;
    firstAudioChunk_ = true;
    audioRateEstimator_.Reset();
    residualLen_ = 0;
}

void HD60SStreamDemuxer::SetAviAspectCode(uint8_t code) {
    aviAspectCode_ = static_cast<uint8_t>(code & 0x03);
}

int64_t HD60SStreamDemuxer::QueryNowQpc() const {
    if (nowQpc_) {
        return nowQpc_();
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

double HD60SStreamDemuxer::QpcToSeconds(int64_t qpc) const {
    return qpcFreq_ > 0 ? (static_cast<double>(qpc) / static_cast<double>(qpcFreq_)) : 0.0;
}

void HD60SStreamDemuxer::ResolveAspectRatio(int& outNum, int& outDen) const {
    if (aviAspectCode_ == 1) {
        outNum = 4;
        outDen = 3;
    } else if (aviAspectCode_ == 2) {
        outNum = 16;
        outDen = 9;
    } else {
        outNum = static_cast<int>(currentWidth_);
        outDen = static_cast<int>(currentHeight_);
    }
}

void HD60SStreamDemuxer::NotifyFormatChanged(bool resolutionChanged) {
    if (!onFormat_) {
        return;
    }
    int aspectNum = 0;
    int aspectDen = 0;
    ResolveAspectRatio(aspectNum, aspectDen);
    onFormat_(static_cast<int>(currentWidth_),
              static_cast<int>(currentHeight_),
              reportedFps_,
              aspectNum,
              aspectDen,
              resolutionChanged);
}

double HD60SStreamDemuxer::QuantizeHdmiFrameRate(double rawFps) {
    static constexpr double kStandardRates[] = {24.0, 25.0, 30.0, 48.0, 50.0, 60.0};
    for (double target : kStandardRates) {
        if (std::abs(rawFps - target) <= target * 0.015) {
            return target;
        }
    }
    return (std::max)(15.0, (std::min)(120.0, std::round(rawFps)));
}

void HD60SStreamDemuxer::UpdateFrameRateEstimate(int64_t nowQpc) {
    if (fpsWindowStartQpc_ == 0) {
        fpsWindowStartQpc_ = nowQpc;
        fpsWindowFrames_ = 0;
        return;
    }
    ++fpsWindowFrames_;
    if (fpsWindowFrames_ < 16) {
        return;
    }

    const double elapsedSec = QpcToSeconds(nowQpc - fpsWindowStartQpc_);
    fpsWindowStartQpc_ = nowQpc;
    fpsWindowFrames_ = 0;
    if (elapsedSec <= 0.05) {
        return;
    }

    const double quantized = QuantizeHdmiFrameRate(16.0 / elapsedSec);
    if (std::abs(quantized - reportedFps_) > 0.5) {
        if (std::abs(quantized - fpsCand_) < 0.5) {
            ++fpsCandStreak_;
        } else {
            fpsCand_ = quantized;
            fpsCandStreak_ = 1;
        }
        if (fpsCandStreak_ >= 2) {
            reportedFps_ = quantized;
            fpsCand_ = 0.0;
            fpsCandStreak_ = 0;
            NotifyFormatChanged(false);
        }
    } else {
        fpsCand_ = 0.0;
        fpsCandStreak_ = 0;
    }
}

void HD60SStreamDemuxer::AbortCurrentFrame() {
    writingFrame_ = false;
    activeRun_ = 0;
    droppingFrame_ = false;
}

void HD60SStreamDemuxer::BeginFrame() {
    AbortCurrentFrame();
    if (allocWidth_ != currentWidth_ || allocHeight_ != currentHeight_) {
        droppingFrame_ = true;
        return;
    }
    const size_t neededBytes = currentLineBytes_ * currentHeight_;
    if (frameBuf_.size() < neededBytes) {
        frameBuf_.resize(neededBytes);
    }
    writingFrame_ = true;
    droppingFrame_ = false;
}

void HD60SStreamDemuxer::FinishFrameOnBlanking() {
    if (activeRun_ <= 0) {
        return;
    }
    const size_t observed = static_cast<size_t>(activeRun_);
    activeRun_ = 0;

    const bool validHeight = observed >= kMinVideoHeight && observed <= kMaxVideoHeight && (observed & 1) == 0;
    if (validHeight) {
        if (observed == heightCand_) {
            ++heightCandStreak_;
        } else {
            heightCand_ = observed;
            heightCandStreak_ = 1;
        }
        if ((awaitingHeightLock_ || observed != currentHeight_)
            && heightCandStreak_ >= kHeightConfirmStreak) {
            currentHeight_ = observed;
            awaitingHeightLock_ = false;
            heightCand_ = 0;
            heightCandStreak_ = 0;
            audioGot_ = 0;
            firstAudioChunk_ = true;
            fpsWindowStartQpc_ = 0;
            fpsWindowFrames_ = 0;
            fpsCand_ = 0.0;
            fpsCandStreak_ = 0;

            allocWidth_ = currentWidth_;
            allocHeight_ = currentHeight_;
            frameBuf_.resize(currentLineBytes_ * currentHeight_);
            NotifyFormatChanged(true);
            AbortCurrentFrame();
            return;
        }
    } else {
        heightCand_ = 0;
        heightCandStreak_ = 0;
    }

    if (awaitingHeightLock_ || observed > allocHeight_ || observed + 16 < allocHeight_) {
        AbortCurrentFrame();
        return;
    }

    if (!droppingFrame_ && writingFrame_) {
        if (observed < allocHeight_) {
            for (size_t y = observed; y < allocHeight_; ++y) {
                uint8_t* row = frameBuf_.data() + y * currentLineBytes_;
                for (size_t x = 0; x + 1 < currentLineBytes_; x += 2) {
                    row[x] = 0x10;
                    row[x + 1] = 0x80;
                }
            }
        }
        writingFrame_ = false;

        const int64_t nowQpc = QueryNowQpc();
        UpdateFrameRateEstimate(nowQpc);
        lastValidFrameQpc_ = nowQpc;
        if (onVideo_) {
            int aspectNum = 0;
            int aspectDen = 0;
            ResolveAspectRatio(aspectNum, aspectDen);
            const int64_t frameTime100ns = reportedFps_ > 0.0
                ? static_cast<int64_t>(std::llround(10000000.0 / reportedFps_))
                : 166667;
            onVideo_(frameBuf_.data(),
                     currentLineBytes_ * allocHeight_,
                     static_cast<int>(allocWidth_),
                     static_cast<int>(allocHeight_),
                     static_cast<int>(currentLineBytes_),
                     aspectNum,
                     aspectDen,
                     frameTime100ns,
                     nowQpc);
        }
    } else {
        AbortCurrentFrame();
    }
    droppingFrame_ = false;
}

void HD60SStreamDemuxer::PutLine(const uint8_t* linePtr, bool blanking) {
    if (blanking) {
        FinishFrameOnBlanking();
        return;
    }
    if (activeRun_ == 0 && !awaitingHeightLock_) {
        BeginFrame();
    }
    if (!awaitingHeightLock_ && !droppingFrame_ && writingFrame_
        && static_cast<size_t>(activeRun_) < allocHeight_) {
        std::memcpy(frameBuf_.data() + static_cast<size_t>(activeRun_) * currentLineBytes_,
                    linePtr,
                    currentLineBytes_);
    }
    ++activeRun_;
    if (static_cast<size_t>(activeRun_) > kMaxVideoHeight) {
        AbortCurrentFrame();
    }
}

void HD60SStreamDemuxer::PutAudio(const uint8_t* eightBytes) {
    std::memcpy(audioBuf_ + audioGot_, eightBytes, 8);
    audioGot_ += 8;
    if (audioGot_ == kAudioChunkBytes) {
        const double nowSec = QpcToSeconds(QueryNowQpc());
        const uint32_t sampleRateHz = audioRateEstimator_.ObserveFrames(kAudioChunkBytes / 4u, nowSec);
        if (onAudio_) {
            onAudio_(audioBuf_, kAudioChunkBytes, sampleRateHz, firstAudioChunk_);
        }
        firstAudioChunk_ = false;
        audioGot_ = 0;
    }
}

int HD60SStreamDemuxer::ValidateFullMarker(const uint8_t* buf,
                                           size_t pos,
                                           size_t have,
                                           size_t* outEnd,
                                           bool* outBlanking,
                                           bool emitAudio) {
    if (have - pos < 4) {
        return -1;
    }
    if (buf[pos] != 0xFF || buf[pos + 1] != 0x00) {
        return 0;
    }
    size_t r = pos + 2;
    int audioBlocks = 0;
    while (true) {
        if (have - r < 2) {
            return -1;
        }
        if (buf[r] != 0xFF || buf[r + 1] != 0x02) {
            break;
        }
        if (++audioBlocks > kMaxAudioBlocksPerLine) {
            return 0;
        }
        if (have - r < 12) {
            return -1;
        }
        if (buf[r + 10] != 0xFF || buf[r + 11] != 0x00) {
            return 0;
        }
        r += 12;
    }
    if (have - r < 2) {
        return -1;
    }
    if (buf[r] != 0x00 || (!IsActiveSav(buf[r + 1]) && !IsBlankSav(buf[r + 1]))) {
        return 0;
    }
    if (emitAudio) {
        for (size_t a = pos + 2; a < r; a += 12) {
            PutAudio(buf + a + 2);
        }
    }
    if (outBlanking) {
        *outBlanking = IsBlankSav(buf[r + 1]);
    }
    if (outEnd) {
        *outEnd = r + 2;
    }
    return 1;
}

size_t HD60SStreamDemuxer::ParseBuffer(const uint8_t* buf, size_t have) {
    size_t p = 0;
    for (;;) {
        if (state_ == ParseState::Sync) {
            while (p + 4 <= have && IsMark(buf + p, have - p) != 1) {
                p += 2;
            }
            if (p + 4 > have) {
                break;
            }
            state_ = ParseState::Mark;
        }
        if (state_ == ParseState::ProbeWidth) {
            while (p + 4 <= have && IsMark(buf + p, have - p) != 1) {
                p += 2;
            }
            if (p + 4 > have) {
                break;
            }
            size_t lineStart = 0;
            bool dummyBlank = false;
            const int mr = ValidateFullMarker(buf, p, have, &lineStart, &dummyBlank, false);
            if (mr < 0) {
                break;
            }
            if (mr == 0) {
                p += 2;
                probeLineBytes_ = 0;
                probeLineStreak_ = 0;
                continue;
            }
            if (have - lineStart < kMaxLineBytes + 128) {
                break;
            }

            bool matched = false;
            if (probeLineBytes_ != 0) {
                size_t nextStart = 0;
                const int nr = ValidateFullMarker(
                    buf, lineStart + probeLineBytes_, have, &nextStart, &dummyBlank, false);
                if (nr < 0) {
                    break;
                }
                if (nr == 1) {
                    ++probeLineStreak_;
                    p = lineStart + probeLineBytes_;
                    matched = true;
                } else {
                    probeLineBytes_ = 0;
                    probeLineStreak_ = 0;
                    p += 2;
                    continue;
                }
            } else {
                for (size_t d = kMinLineBytes; d <= kMaxLineBytes; d += 4) {
                    size_t nextStart = 0;
                    if (ValidateFullMarker(buf, lineStart + d, have, &nextStart, &dummyBlank, false) == 1) {
                        probeLineBytes_ = d;
                        probeLineStreak_ = 1;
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

            if (matched && probeLineStreak_ >= kWidthProbeStreak) {
                const size_t newWidth = probeLineBytes_ / 2;
                lineMismatchCount_ = 0;
                probeLineBytes_ = 0;
                probeLineStreak_ = 0;
                if (newWidth != currentWidth_) {
                    AbortCurrentFrame();
                    audioGot_ = 0;
                    firstAudioChunk_ = true;
                    currentWidth_ = newWidth;
                    currentLineBytes_ = newWidth * 2;
                    awaitingHeightLock_ = true;
                    heightCand_ = 0;
                    heightCandStreak_ = 0;
                    fpsWindowStartQpc_ = 0;
                    fpsWindowFrames_ = 0;
                    fpsCand_ = 0.0;
                    fpsCandStreak_ = 0;
                }
                state_ = ParseState::Mark;
            }
            continue;
        }
        if (state_ == ParseState::Mark) {
            size_t nextPos = 0;
            bool blank = false;
            const int mr = ValidateFullMarker(buf, p, have, &nextPos, &blank, true);
            if (mr < 0) {
                break;
            }
            if (mr == 0) {
                p += 2;
                state_ = ParseState::Sync;
                continue;
            }
            pendingBlank_ = blank;
            p = nextPos;
            state_ = ParseState::Video;
        }
        if (state_ == ParseState::Video) {
            if (have - p < currentLineBytes_ + 4) {
                break;
            }
            if (IsMark(buf + p + currentLineBytes_, have - p - currentLineBytes_) != 1) {
                p += 2;
                ++lineMismatchCount_;
                if (lineMismatchCount_ >= kLineMismatchThreshold) {
                    state_ = ParseState::ProbeWidth;
                    probeLineBytes_ = 0;
                    probeLineStreak_ = 0;
                } else {
                    state_ = ParseState::Sync;
                }
                continue;
            }
            lineMismatchCount_ = 0;
            PutLine(buf + p, pendingBlank_);
            p += currentLineBytes_;
            state_ = ParseState::Mark;
        }
    }
    return p;
}

void HD60SStreamDemuxer::ProcessBytes(const uint8_t* data, size_t len) {
    if (!data || len == 0) {
        return;
    }
    size_t offset = 0;
    while (offset < len) {
        if (residualLen_ == 0) {
            const size_t consumed = ParseBuffer(data + offset, len - offset);
            const size_t remain = (len - offset) - consumed;
            if (remain > 0) {
                if (remain <= kResidualCapacity) {
                    std::memcpy(residual_, data + offset + consumed, remain);
                    residualLen_ = remain;
                } else {
                    residualLen_ = 0;
                    state_ = ParseState::Sync;
                }
            }
            break;
        }

        const size_t oldRes = residualLen_;
        const size_t take = (std::min)(len - offset, kResidualCapacity - oldRes);
        if (take == 0) {
            residualLen_ = 0;
            state_ = ParseState::Sync;
            continue;
        }
        std::memcpy(residual_ + oldRes, data + offset, take);
        const size_t total = oldRes + take;
        const size_t consumed = ParseBuffer(residual_, total);
        if (consumed == 0 && total == kResidualCapacity) {
            residualLen_ = 0;
            state_ = ParseState::Sync;
            offset += take;
            continue;
        }
        if (consumed >= oldRes) {
            offset += consumed - oldRes;
            residualLen_ = 0;
        } else {
            const size_t remain = total - consumed;
            std::memmove(residual_, residual_ + consumed, remain);
            residualLen_ = remain;
            offset += take;
        }
    }
}
