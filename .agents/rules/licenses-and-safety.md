---
trigger: always_on
---

# Licenses, IP & Hardware Safety

1. **Permissive Core Compatibility (MIT / Apache-2.0):** Keep ReCapture's core compatible with permissive licensing. Preserve the MIT license and attribution of `macos/vendor/hd60s-arm64` (Copyright 2026 adam8113).
2. **No Copyleft Contamination:** **NEVER** copy GPL-2.0, GPL-3.0, or AGPL-3.0 source code (`dougg3/hd60s-linux-driver`, `Openterface`, `Zadig`/`libwdi`) into the ReCapture core. Protocol extensions (e.g., HD60 S Gen 2, CH9329 HID) must be implemented clean-room from public hardware specs or register maps.
3. **No Proprietary Firmware Redistribution:** **NEVER** commit or bundle proprietary firmware blobs in the repository or installers. Devices requiring RAM firmware upload must extract it locally from a user-downloaded official installer, verified by SHA-256.
4. **Flash/EEPROM Write Protection:** Hard-block any Flash or EEPROM write opcodes at the USB/PCIe transport layer to prevent bricking capture hardware. (Advanced EDID tools must stay strictly isolated in a separate CLI with double checksum verification.)
5. **Dynamic-Only Loading for EULA SDKs:**
   - Load **Blackmagic DeckLink 12+** and **Magewell MWCapture** exclusively via `dlopen` / `LoadLibraryW` in isolated plugins; check `BMDDeckLinkAPIVersion` at runtime before requesting newer COM interfaces.
   - Load **NDI 6** exclusively via `NDI_RUNTIME_DIR_V6` / `NDI_RUNTIME_DIR_V5`; never redistribute NDI Tools or place NDI DLLs in `PATH`. Display the mandatory Vizrt trademark notice (`"NDI® is a registered trademark of Vizrt NDI AB"`) and a link to `ndi.video` next to NDI selectors, in docs, and in About.
