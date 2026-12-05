#pragma once

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HD60SStreamSession HD60SStreamSession;

typedef enum HD60SStreamResult {
    HD60S_STREAM_OK = 0,
    HD60S_STREAM_MISSING = 1,
    HD60S_STREAM_BUSY = 2,
    HD60S_STREAM_ERROR = 3,
    HD60S_STREAM_USB2_LIMITED = 4,
} HD60SStreamResult;

typedef enum HD60STransportMode {
    HD60S_TRANSPORT_ISOC = 0,
    HD60S_TRANSPORT_BULK = 1,
} HD60STransportMode;

typedef enum HD60SAudioInput {
    HD60S_AUDIO_INPUT_HDMI = 0,
    HD60S_AUDIO_INPUT_ANALOG_35MM = 1,
} HD60SAudioInput;

typedef struct HD60SStreamConfig {
    HD60STransportMode transportMode;
    HD60SAudioInput audioInput;
} HD60SStreamConfig;

typedef struct HD60SUSBDiagnostics {
    bool connected;
    uint16_t vendorId;
    uint16_t productId;
    uint8_t generation;      // 1 = Gen 1 MST3367, 2 = Gen 2 IT6802E
    uint8_t usbSpeed;        // IOKit: 0=Low, 1=Full, 2=High (USB 2.0), 3=SuperSpeed, 4=SuperSpeed+
    uint8_t transportMode;   // HD60STransportMode
    uint8_t altInterface;    // 2 (Isoc) or 4 (Bulk)
    uint8_t audioInput;      // HD60SAudioInput active
    bool analogSupported;    // true after verifying CS42L51 Chip_ID (0x01 == 0xD8|rev)
    uint64_t transferCount;
    uint64_t errorCount;
} HD60SUSBDiagnostics;

typedef struct HD60SCodecAudit {
    uint8_t chipId;
    uint8_t reg04;
    uint8_t reg07;
    uint8_t reg0E;
    uint8_t reg0F;
    uint8_t reg10;
    uint8_t reg11;
    uint8_t appliedInput;
    bool verified;
} HD60SCodecAudit;

typedef struct HD60SVideoFormat {
    uint32_t width;
    uint32_t height;
    double nominalFPS;
    uint32_t aspectWidth;
    uint32_t aspectHeight;
    bool resolutionChanged;
} HD60SVideoFormat;

typedef struct HD60SStreamCallbacks {
    void * _Nullable context;
    // Follows Core Foundation "Get" semantics: the callee must retain pixelBuffer
    // if it outlives the callback invocation.
    void (* _Nullable onVideoFrame)(void * _Nullable context, CVPixelBufferRef _Nonnull pixelBuffer);
    void (* _Nullable onAudioPCM)(void * _Nullable context, const uint8_t * _Nonnull bytes, size_t byteCount);
    void (* _Nullable onStatus)(void * _Nullable context, const char * _Nonnull status);
    void (* _Nullable onVideoFormatChanged)(void * _Nullable context, HD60SVideoFormat format);
    void (* _Nullable onDiagnosticsChanged)(void * _Nullable context, HD60SUSBDiagnostics diagnostics);
    void (* _Nullable onCodecAudit)(void * _Nullable context, HD60SCodecAudit audit);
} HD60SStreamCallbacks;

HD60SStreamSession * _Nullable hd60s_stream_create(HD60SStreamCallbacks callbacks);

HD60SStreamSession * _Nullable hd60s_stream_create_with_config(HD60SStreamCallbacks callbacks,
                                                               HD60SStreamConfig config);

HD60SStreamResult hd60s_stream_run(HD60SStreamSession * _Nonnull session);

void hd60s_stream_stop(HD60SStreamSession * _Nonnull session);

void hd60s_stream_destroy(HD60SStreamSession * _Nonnull session);

void hd60s_stream_set_audio_input(HD60SStreamSession * _Nonnull session, HD60SAudioInput input);

bool hd60s_stream_get_diagnostics(const HD60SStreamSession * _Nonnull session,
                                  HD60SUSBDiagnostics * _Nonnull outDiag);

#ifdef HD60S_STREAM_TESTING
void hd60s_stream_feed_bytes_for_test(HD60SStreamSession * _Nonnull session,
                                      const uint8_t * _Nonnull data,
                                      size_t len);
bool hd60s_stream_ctl_allowed_for_test(uint16_t productId,
                                       uint8_t bReq,
                                       uint16_t wValue,
                                       uint16_t wIndex,
                                       const uint8_t * _Nullable data,
                                       uint16_t len,
                                       bool in);
#endif

#ifdef __cplusplus
}
#endif
