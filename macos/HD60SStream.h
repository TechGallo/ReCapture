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
} HD60SStreamResult;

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
} HD60SStreamCallbacks;

HD60SStreamSession * _Nullable hd60s_stream_create(HD60SStreamCallbacks callbacks);

HD60SStreamResult hd60s_stream_run(HD60SStreamSession * _Nonnull session);

void hd60s_stream_stop(HD60SStreamSession * _Nonnull session);

void hd60s_stream_destroy(HD60SStreamSession * _Nonnull session);

#ifdef HD60S_STREAM_TESTING
void hd60s_stream_feed_bytes_for_test(HD60SStreamSession * _Nonnull session,
                                      const uint8_t * _Nonnull data,
                                      size_t len);
#endif

#ifdef __cplusplus
}
#endif
