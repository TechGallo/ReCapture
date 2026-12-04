# ReCapture — Project Invariants & Context

ReCapture is a native, low-latency, **zero-bloat** and **zero-copy** GPU HDMI viewer targeting 1080p60+ capture and dual-platform parity across **macOS (Apple Silicon / Metal / Core Audio)** and **Windows 11 (`llvm-mingw` / D3D11 / DXGI / WASAPI)**.

## Non-Negotiable Invariants

1. **Zero-Bloat Core:** Keep the primary viewer lightweight, instant-start, and free of background overhead. Do **not** turn ReCapture into a heavy OBS-style continuous recorder or broadcaster.
2. **Strict Isolation of Advanced Features:** Rama 2 capabilities (RAM instant replay, GPU OCR, Mini-KVM, local WebRTC cast, optional Pro SDK plugins) must live in isolated modules, disabled by default (`0%` CPU, `0 MB` extra buffers when inactive), and must never add latency to the hot frame path.
3. **Zero-Copy GPU Frame Path:** Preserve native GPU handles (`CVPixelBuffer` / `IOSurface` → `CVMetalTextureCache` on macOS; `ID3D11Texture2D` on Windows) end-to-end. Eliminate CPU↔GPU copies, staging uploads, and software YUV→RGB conversions.
4. **Dual-Platform Parity:** Every user-facing feature in Rama 1+ (mini-monitor windowing, floating controls, audio device selection, aspect lock, energy management, telemetry) must maintain architectural parity across macOS and Windows 11.
5. **Metric-Driven Discipline:** Follow `plan_Actualizacion.md` strictly one subfase at a time, using `ESTADO_ACTUALIZACION.md` as the live blackboard. Validate every change with reproducible metrics (`--probe`, `--monitor`, OSLog, PresentMon) and zero regressions against `baseline-v1.0.2`.

## Reference Documents

- Master engineering blueprint: `plan_Actualizacion.md`
- Live phase tracker & baseline metrics: `ESTADO_ACTUALIZACION.md`
- Historical v1.0.x test log: `PLAN.md`
