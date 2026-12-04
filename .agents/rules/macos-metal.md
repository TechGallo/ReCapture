---
trigger: glob
globs: "macos/**, platforms/macos/**"
---

# macOS Metal, AppKit & Core Audio Rules

1. **Zero-Copy Texture Path:** Capture into `IOSurface`-backed `CVPixelBuffer`s recycled from a `CVPixelBufferPool` and map them directly via `CVMetalTextureCacheCreateTextureFromImage` (with periodic `CVMetalTextureCacheFlush`). Avoid per-frame CPU `texture.replace(region:)` uploads.
2. **Bounded Presentation Queue:** Set `CAMetalLayer.maximumDrawableCount = 2` and `presentsWithTransaction = false` to eliminate extra frame buffering latency.
3. **CAMetalDisplayLink & ProMotion:** Use `CAMetalDisplayLink(metalLayer:)` attached to a dedicated render thread's `RunLoop` and consume the update's drawable directly inside the callback. Configure `preferredFrameRateRange` for Efficiency (60 Hz) and Min-Latency (120 Hz on ProMotion). **NEVER** use deprecated `CVDisplayLink` (obsolete since macOS 15.0) and do not render on the AppKit main thread.
4. **Mini-Monitor Windowing (`NSPanel`):** Implement floating Always-on-Top mini-monitor mode using an `NSPanel` backed by `CAMetalLayer` (`[.borderless, .nonactivatingPanel]`, `collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]`). **NEVER** use `AVPictureInPictureController` / `AVSampleBufferDisplayLayer` as the primary path (known macOS availability bugs and bypasses Metal shaders).
5. **Selectable Core Audio (AUHAL):** Use `kAudioUnitSubType_HALOutput` (`kAudioOutputUnitProperty_CurrentDevice`) instead of `kAudioUnitSubType_DefaultOutput` so users can route audio independently of the system default. Debounce `kAudioHardwarePropertyDevices` listeners by 150 ms on a serial queue and remove all listeners in `deinit`.
6. **Idiomatic Shortcuts & Power:** Use `⌃⌘F` as the standard macOS fullscreen shortcut (keeping `Ctrl+F` only as a transitional alias). Hold `ProcessInfo` idle-sleep assertions only while valid video frames are actively arriving.
