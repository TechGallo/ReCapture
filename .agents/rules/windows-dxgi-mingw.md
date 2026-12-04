---
trigger: glob
globs: "main.cpp, build.ps1, ReCapture.rc, resource.h, windows/**, platforms/windows/**"
---

# Windows 11 DXGI, Win32 & LLVM-MinGW Rules

1. **LLVM-MinGW & ABI Isolation:** Maintain strict build compatibility with `llvm-mingw` (UCRT x64/ARM64). **NEVER** mix C++ ABI (`libc++` vs MSVC STL, mangling, exceptions, allocators) across module boundaries between `llvm-mingw` and MSVC; dynamic plugin boundaries must be pure `extern "C"` or standard COM only.
2. **DXGI 1.3+ Flip Model (Latency = 1):** Create swap chains exclusively with `DXGI_SWAP_EFFECT_FLIP_DISCARD` and `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (passing the exact same flags to every `ResizeBuffers` call). Query `IDXGISwapChain2`, call `SetMaximumFrameLatency(1)`, and block on `WaitForSingleObjectEx(waitHandle, 1000, TRUE)` before rendering every frame (including the first). Certify `Hardware Independent Flip` / `Hardware Composed: Independent Flip` in Intel PresentMon.
3. **HiDPI (`PerMonitorV2`) & Aspect Lock:** Embed a `PerMonitorV2` DPI-awareness manifest. Handle `WM_DPICHANGED`, `WM_GETDPISCALEDSIZE` (mandatory when aspect-ratio locking is active), and aspect-ratio enforcement in `WM_SIZING` using `AdjustWindowRectExForDpi`.
4. **Native Windows 11 Visuals & DirectComposition:** Set `DwmSetWindowAttribute` (`DWMWA_WINDOW_CORNER_PREFERENCE`: `DWMWCP_ROUND` in windowed/borderless modes, `DWMWCP_DONOTROUND` in fullscreen). Render the floating control bar via `DirectComposition` + Direct2D/DirectWrite on D3D11, and **fully hide/disable** the overlay visual after 3 s of pointer inactivity so DWM promotes the video plane to Independent Flip.
5. **Low-Latency Selectable Audio (WASAPI):** Enumerate endpoints with `IMMDeviceEnumerator` + `IMMNotificationClient` and open output via `IAudioClient3::GetSharedModeEnginePeriod` / `InitializeSharedAudioStream` (with silent fallback to default shared period on `AUDCLNT_E_INVALID_DEVICE_PERIOD`). Drive audio from the Real-Time Work Queue API (`avrt`) with 10 ms volume/mute gain ramping.
6. **D3D11 Multithread Protection:** Always call `ID3D10Multithread::SetMultithreadProtected(TRUE)` on the D3D11 device before sharing it with Media Foundation (`IMFDXGIDeviceManager`).
