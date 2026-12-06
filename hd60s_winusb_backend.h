#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "capture_backend.h"

// NEVER include <winusb.h> in headers: mingw-w64's <winusbio.h> pulls <initguid.h>.
std::unique_ptr<ICaptureBackend> CreateWinUsbCaptureBackend();

bool LoadEmbeddedColdInitReplay(const char*& outData, size_t& outLen);
