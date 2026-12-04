#pragma once

#include <windows.h>
#include <dshow.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

struct FrameSlot {
    std::vector<uint8_t> data;
    int width = 0;
    int height = 0;
    int stride = 0;
    int64_t receiveQpc = 0;
};

class LatestFrameMailbox {
public:
    LatestFrameMailbox() = default;
    ~LatestFrameMailbox() = default;

    LatestFrameMailbox(const LatestFrameMailbox&) = delete;
    LatestFrameMailbox& operator=(const LatestFrameMailbox&) = delete;

    void SetWakeEvent(HANDLE eventHandle);
    void SetRenderingActive(bool active);
    void ResetMetrics();

    void Publish(const uint8_t* src, size_t dataLen, int width, int height, int stride, int64_t receiveQpc);
    const FrameSlot* AcquireLatest();
    void ReleaseLatest();
    bool HasPendingFrame() const;

    uint64_t ReceivedFrames() const;
    uint64_t DroppedFrames() const;

private:
    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    FrameSlot slots_[3];
    int producerSlot_ = 0;
    int pendingSlot_ = -1;
    int readSlot_ = -1;
    HANDLE wakeEvent_ = nullptr;
    bool renderingActive_ = false;
    std::atomic<uint64_t> receivedFrames_{0};
    std::atomic<uint64_t> droppedFrames_{0};
};

Microsoft::WRL::ComPtr<IBaseFilter> CreateD3D11VideoSinkFilter(LatestFrameMailbox* mailbox);
