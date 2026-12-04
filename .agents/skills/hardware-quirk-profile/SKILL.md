---
name: hardware-quirk-profile
description: >-
  Guides the documentation, validation, and safe addition of capture hardware profiles
  in device_profiles.json without breaking or colliding with existing capture cards.
---

# Hardware Quirk Profile Procedure

Use this procedure whenever adding or updating a capture device entry in `device_profiles.json` (introduced in Subfase 4.2 and populated in Subfase 5.3).

## 1. Gather Verified Hardware Identifiers

Collect exact identifiers from real hardware logs (`IOKit` / `CoreMediaIO` on macOS, `SetupAPI` / `Media Foundation` / `DirectShow` on Windows) or verified community datasheets:

- `vid` and `pid` (hexadecimal, e.g., `0x0FD9`, `0x0076`, or `0x345F`/`0x2130`).
- `bcdDevice_range` (optional firmware revision range when quirks are firmware-dependent).
- `nameRegex` (only as fallback when generic USB bridges share VID/PID).
- Expected USB bus speed (`USB2_480M`, `USB3_5G`, `USB3_10G`, `PCIe`).

## 2. Specify Deterministic Profile Fields

Define only verified quirks—never guess untested values:

1. **UVC Format Priority:** Ordered list (e.g., `["P010", "YUY2", "NV12", "BGRA8", "MJPEG"]`), noting bus bandwidth ceilings (e.g., `4K60 NV12` vs `4K50 YUY2` on 10 Gbps; `MJPEG 720p60` on USB 2.0).
2. **Color Matrix & Range Default:** Explicit default (`BT709_Limited`, `BT2020_Limited`, or `FCC_Full` for classic MacroSilicon MS2130 firmware).
3. **Audio DSP & UAC Pairing Policy:**
   - UAC pairing strategy (`locationID` on macOS; USB parent instance path on Windows) to prevent audio cross-wiring with identical dongles.
   - Known audio quirks (e.g., MS2109 stereo patch `swap_lr + align_1_sample`, LPCM-only warning on MS2130).
4. **Transport & Recovery Quirks:**
   - Endpoint reset on stream close / sleep prevention (MS2130 green/pink lockup).
   - Automatic stream renegotiation on resolution-change timeout (AVerMedia GC553).
   - Fallback backend preference (e.g., `dshow_windows` when `mf_windows` shows periodic jitter or requires `IKsPropertySet`).
   - Optional user-facing warning (e.g., USB 2.0 link downgrade, recommended firmware version).

## 3. Collision & Regression Validation

1. Verify `(vid, pid, bcdDevice_range, nameRegex)` does not shadow or alter matching for existing profiles (`HD60 S`, `HD60 S+`, `HD60 X`, `4K S`, `4K X`, `MS2109`, `MS2130`).
2. Validate JSON schema and run synthetic profile lookup tests (`CTest` once `core/` exists).
3. Test physical hot-plug, mode switch, and audio routing with the target device (or document explicitly in `ESTADO_ACTUALIZACION.md` if verified only by datasheet pending hardware).
