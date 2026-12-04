---
trigger: model_decision
description: >-
  Apply when creating, modifying, or reviewing GPU shaders, YCbCr-to-RGB color matrices,
  HDR/EDR/scRGB output, ITU-R BT.2390 tone-mapping, scaling, deinterlacing, video scopes,
  or SpeexDSP audio dynamic rate control.
---

# GPU Shaders, Color Science, HDR & Audio DSP Rules

1. **Offline Slang Pipeline:** Author core shaders in **Slang** and compile them **offline during the build** to `.metallib` (macOS) and `.dxil`/`.cso` (Windows) — no large runtime shader compiler blobs in the binary. Target `< 1.5 ms` total GPU frame time at 4K60.
2. **Exact `float32` YCbCr → RGB Matrices:** Perform all color math in `float32`. Support BT.601, BT.709, BT.2020, and **FCC Full** (`Kr=0.30, Kg=0.59, Kb=0.11`, default quirk for MacroSilicon MS2130). For **P010** (10-bit MSB-aligned in 16-bit `R16Unorm`/`R16G16Unorm`), apply the exact scale `65535 / (876 * 64) = 1.168932` with the standard 8-bit offset vector.
3. **ITU-R BT.2390 EETF & Monotonicity Guard:** Execute BT.2390 EETF strictly in `float32` (never `half`/`mediump` on `pow()`). Guard against division by zero when `KS >= 1.0` and clamp/saturate monotonically for pixels exceeding declared mastering peak luminance so specular highlights never invert into dark spots. Verify via readback of a 0–120% PQ ramp.
4. **Native HDR Output:**
   - **macOS:** Enable `wantsExtendedDynamicRangeContent = true` with `rgba16Float` and `extendedLinearITUR_2020`, adapting peak output to `NSScreen` EDR headroom.
   - **Windows 11:** On HDR monitors (`IDXGIOutput6::GetDesc1`), present **scRGB FP16** (`DXGI_FORMAT_R16G16B16A16_FLOAT` + `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`) rather than `R10G10B10A2_UNORM` PQ (avoids quantization banding); do **not** call `IDXGISwapChain4::SetHDRMetaData` manually.
5. **Drift-Free Audio DSP (SpeexDSP):** Use a lock-free SPSC ring buffer (30–40 ms total, 15–20 ms target equilibrium) driven by a bounded PI dynamic rate controller (`±0.2%` to `±0.5%` max deviation) over **SpeexDSP** (`speex_resampler_set_rate_frac`, quality 3–5).
