// The HD60 S ships under three product IDs for the same board, so matching on
// any single one of them misses two thirds of the cards in the wild.
#pragma once
#include <CoreFoundation/CoreFoundation.h>

#define VID 0x0FD9

static const UInt16 kPIDGen1Rev1 = 0x004f;
static const UInt16 kPIDGen1Rev2 = 0x005e;
static const UInt16 kPIDGen1Rev3 = 0x0074;
static const UInt16 kPIDGen2     = 0x0076;
static const UInt16 kPIDs[] = { kPIDGen1Rev1, kPIDGen1Rev2, kPIDGen1Rev3, kPIDGen2 };

static inline bool isHD60S(UInt16 v, UInt16 p) {
    if (v != VID) return false;
    for (unsigned i = 0; i < sizeof kPIDs / sizeof *kPIDs; i++)
        if (p == kPIDs[i]) return true;
    return false;
}

static inline bool isHD60SGen2(UInt16 p) {
    return p == kPIDGen2;
}

static inline unsigned hd60sGeneration(UInt16 p) {
    if (p == kPIDGen2) return 2;
    if (isHD60S(VID, p)) return 1;
    return 0;
}

static inline const char* hd60sRxChipName(UInt16 p) {
    return isHD60SGen2(p) ? "IT6802E" : "MST3367";
}

static inline const char* hd60sGenerationLabel(UInt16 p) {
    if (p == kPIDGen2) return "Gen 2 IT6802E";
    if (isHD60S(VID, p)) return "Gen 1 MST3367";
    return "Desconocida";
}

static inline bool isHD60SSuperSpeed(UInt8 speed) {
    return speed >= 3;
}

static inline const char* hd60sSpeedLabel(UInt8 speed) {
    switch (speed) {
        case 0: return "Low Speed (USB 1.0)";
        case 1: return "Full Speed (USB 1.1)";
        case 2: return "High Speed (USB 2.0)";
        case 3: return "SuperSpeed (USB 3.0)";
        case 4: return "SuperSpeed+ (USB 3.1/3.2)";
        default: return "Desconocida";
    }
}
