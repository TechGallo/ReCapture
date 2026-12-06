#include <windows.h>
#include <dbt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

#include "audio_output_contract.h"
#include "capture_backend.h"
#include "d3d11_renderer.h"
#include "dshow_sink.h"
#include "hd60s_device.h"
#include "hd60s_winusb_backend.h"
#include "overlay_layout.h"
#include "resource.h"
#include "viewer_prefs.h"
#include "wasapi_audio.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT graphMessage = WM_APP + 1;
constexpr UINT frameActivityMessage = WM_APP + 2;
constexpr UINT formatChangedMessage = WM_APP + 3;
constexpr UINT trayIconMessage = WM_APP + 4;
constexpr UINT audioStateChangedMessage = WM_APP + 5;
constexpr UINT backendStateMessage = WM_APP + 6;

constexpr UINT_PTR probeTimer = 1;
constexpr UINT_PTR captureTimer = 2;
constexpr UINT_PTR powerReleaseTimer = 3;
constexpr UINT_PTR uiHideTimer = 4;
constexpr UINT_PTR hudTimer = 5;
constexpr UINT_PTR hotplugReconnectTimer = 6;

constexpr UINT signalPollMs = 500;
constexpr UINT retryMs = 3000;
constexpr UINT hotplugDebounceMs = 150;
constexpr UINT uiAutoHideMs = 3000;
constexpr UINT hudRefreshMs = 1000;
constexpr UINT powerReleaseDelayMs = 10000;
constexpr uint64_t frameFreshnessWindowMs = 2500;
constexpr ULONGLONG frameStallTimeoutMs = 2000;

constexpr int kClickThroughHotkeyId = 1;
constexpr UINT kTrayIconId = 1001;

constexpr GUID kGuidDevInterfaceUsbDevice{
    0xa5dcbf10, 0x6530, 0x11d2, {0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed}};
constexpr GUID kGuidKsCategoryCapture{
    0x65e8773d, 0x8f56, 0x11d0, {0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96}};

enum ContextMenuId : UINT {
    kMenuMiniMonitor = 1001,
    kMenuFullscreen = 1002,
    kMenuHud = 1003,
    kMenuToggleBar = 1004,
    kMenuClickThrough = 1005,
    kMenuAllowTearing = 1006,
    kMenuInfo = 1007,
    kMenuMute = 1008,
    kMenuAudioExclusive = 1009,
    kMenuAudioInputHdmi = 1010,
    kMenuAudioInputAnalog = 1011,
    kMenuBackendAuto = 1012,
    kMenuBackendDirectShow = 1013,
    kMenuBackendWinUsb = 1014,
    kMenuWinUsbTransportIsoc = 1015,
    kMenuWinUsbTransportBulk = 1016,
    kMenuWinUsbGuide = 1017,
    kMenuAspectBase = 1100,   // + AspectRatioMode
    kMenuOpacityBase = 1200,  // + 40, 55, 70, 85, 100
    kMenuAudioDeviceBase = 1300,
};

struct CaptureError {
    const wchar_t* operation;
    HRESULT code;
};

void Check(HRESULT result, const wchar_t* operation) {
    if (FAILED(result)) {
        throw CaptureError{operation, result};
    }
}

template<class T>
ComPtr<T> Create(REFCLSID classId, const wchar_t* operation) {
    ComPtr<T> object;
    Check(CoCreateInstance(classId, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&object)), operation);
    return object;
}

ComPtr<IBaseFilter> FindSource(REFCLSID category, const wchar_t* name, std::wstring* outDevicePath = nullptr) {
    if (outDevicePath) {
        outDevicePath->clear();
    }
    auto devices = Create<ICreateDevEnum>(CLSID_SystemDeviceEnum, L"Enumerar dispositivos");
    ComPtr<IEnumMoniker> sources;
    const HRESULT result = devices->CreateClassEnumerator(category, &sources, 0);
    Check(result, L"Enumerar fuentes DirectShow");
    if (result == S_OK) {
        ComPtr<IMoniker> source;
        while (sources->Next(1, source.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
            ComPtr<IPropertyBag> properties;
            if (FAILED(source->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&properties)))) {
                continue;
            }

            VARIANT friendlyName;
            VariantInit(&friendlyName);
            const bool matches = SUCCEEDED(properties->Read(L"FriendlyName", &friendlyName, nullptr))
                && friendlyName.vt == VT_BSTR && wcscmp(friendlyName.bstrVal, name) == 0;
            VariantClear(&friendlyName);
            if (matches) {
                if (outDevicePath) {
                    VARIANT devPath;
                    VariantInit(&devPath);
                    if (SUCCEEDED(properties->Read(L"DevicePath", &devPath, nullptr))
                        && devPath.vt == VT_BSTR && devPath.bstrVal) {
                        *outDevicePath = devPath.bstrVal;
                    }
                    VariantClear(&devPath);
                }
                ComPtr<IBaseFilter> filter;
                Check(source->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter)), name);
                return filter;
            }
        }
    }
    return {};
}

bool IsSourcePresent(REFCLSID category, const wchar_t* name) {
    ComPtr<ICreateDevEnum> devices;
    if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices)))) {
        return false;
    }
    ComPtr<IEnumMoniker> sources;
    const HRESULT result = devices->CreateClassEnumerator(category, &sources, 0);
    if (result != S_OK || !sources) {
        return false;
    }
    ComPtr<IMoniker> source;
    while (sources->Next(1, source.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
        ComPtr<IPropertyBag> properties;
        if (FAILED(source->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&properties)))) {
            continue;
        }
        VARIANT friendlyName;
        VariantInit(&friendlyName);
        const bool matches = SUCCEEDED(properties->Read(L"FriendlyName", &friendlyName, nullptr))
            && friendlyName.vt == VT_BSTR && wcscmp(friendlyName.bstrVal, name) == 0;
        VariantClear(&friendlyName);
        if (matches) {
            return true;
        }
    }
    return false;
}

struct MediaType {
    AM_MEDIA_TYPE value{};

    ~MediaType() {
        CoTaskMemFree(value.pbFormat);
        if (value.pUnk) {
            value.pUnk->Release();
        }
    }
};

struct VideoFormat {
    LONG width;
    LONG height;
    REFERENCE_TIME frameTime;
    bool progressive;
};

VideoFormat ReadVideoFormat(const AM_MEDIA_TYPE& media) {
    if (media.formattype == FORMAT_VideoInfo && media.cbFormat >= sizeof(VIDEOINFOHEADER)) {
        const auto& info = *reinterpret_cast<const VIDEOINFOHEADER*>(media.pbFormat);
        return {info.bmiHeader.biWidth, info.bmiHeader.biHeight, info.AvgTimePerFrame, true};
    }
    if (media.formattype == FORMAT_VideoInfo2 && media.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        const auto& info = *reinterpret_cast<const VIDEOINFOHEADER2*>(media.pbFormat);
        return {info.bmiHeader.biWidth, info.bmiHeader.biHeight, info.AvgTimePerFrame,
                !(info.dwInterlaceFlags & AMINTERLACE_IsInterlaced)};
    }
    return {};
}

void Prefer1080p60(IPin* pin) {
    ComPtr<IAMStreamConfig> config;
    Check(pin->QueryInterface(IID_PPV_ARGS(&config)), L"Consultar formatos de vídeo");
    int count = 0;
    int capabilitySize = 0;
    Check(config->GetNumberOfCapabilities(&count, &capabilitySize), L"Consultar capacidades de vídeo");
    if (capabilitySize != sizeof(VIDEO_STREAM_CONFIG_CAPS)) {
        std::puts("Formato de capacidades desconocido. Se usara el modo predeterminado.");
        return;
    }

    constexpr REFERENCE_TIME frameTime = 166667;
    for (int index = 0; index < count; ++index) {
        AM_MEDIA_TYPE* offered = nullptr;
        VIDEO_STREAM_CONFIG_CAPS caps{};
        if (FAILED(config->GetStreamCaps(index, &offered, reinterpret_cast<BYTE*>(&caps))) || !offered) {
            continue;
        }
        MediaType media{*offered};
        CoTaskMemFree(offered);
        const auto format = ReadVideoFormat(media.value);
        if (media.value.subtype != MEDIASUBTYPE_YUY2 || format.width != 1920
            || (format.height != 1080 && format.height != -1080) || !format.progressive
            || (caps.MinFrameInterval > 0 && caps.MinFrameInterval > frameTime + 1)
            || (caps.MaxFrameInterval > 0 && caps.MaxFrameInterval < frameTime - 1)) {
            continue;
        }

        if (media.value.formattype == FORMAT_VideoInfo) {
            reinterpret_cast<VIDEOINFOHEADER*>(media.value.pbFormat)->AvgTimePerFrame = frameTime;
        } else {
            reinterpret_cast<VIDEOINFOHEADER2*>(media.value.pbFormat)->AvgTimePerFrame = frameTime;
        }
        if (SUCCEEDED(config->SetFormat(&media.value))) {
            return;
        }
    }
    std::puts("No se pudo seleccionar YUY2 1080p60. Se usara el modo predeterminado.");
}

struct PowerStateController {
    DWORD ownerThreadId = GetCurrentThreadId();
    bool assertionActive = false;
    bool releaseTimerArmed = false;
    uint64_t acquireCount = 0;
    uint64_t releaseCount = 0;

    ~PowerStateController() {
        if (assertionActive && GetCurrentThreadId() == ownerThreadId) {
            SetThreadExecutionState(ES_CONTINUOUS);
            assertionActive = false;
        }
    }

    void Acquire(HWND window, const wchar_t* reason) {
        if (GetCurrentThreadId() != ownerThreadId) {
            return;
        }
        if (releaseTimerArmed && window && IsWindow(window)) {
            KillTimer(window, powerReleaseTimer);
            releaseTimerArmed = false;
        }
        if (!assertionActive) {
            const EXECUTION_STATE prev =
                SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
            if (prev != 0) {
                assertionActive = true;
                ++acquireCount;
                std::fwprintf(stderr, L"Energia: bloqueo de suspension activado (%ls)\n", reason);
            }
        }
    }

    void ReleaseImmediately(HWND window, const wchar_t* reason) {
        if (GetCurrentThreadId() != ownerThreadId) {
            return;
        }
        if (releaseTimerArmed && window && IsWindow(window)) {
            KillTimer(window, powerReleaseTimer);
            releaseTimerArmed = false;
        }
        if (assertionActive) {
            SetThreadExecutionState(ES_CONTINUOUS);
            assertionActive = false;
            ++releaseCount;
            std::fwprintf(stderr, L"Energia: bloqueo de suspension liberado (%ls)\n", reason);
        }
    }

    void ScheduleRelease(HWND window, const wchar_t* reason) {
        if (GetCurrentThreadId() != ownerThreadId || !assertionActive || releaseTimerArmed
            || !window || !IsWindow(window)) {
            return;
        }
        if (SetTimer(window, powerReleaseTimer, powerReleaseDelayMs, nullptr)) {
            releaseTimerArmed = true;
            std::fwprintf(stderr, L"Energia: liberacion programada en 10 s (%ls)\n", reason);
        }
    }

    void OnReleaseTimerFired(HWND window, bool stillEligible) {
        if (GetCurrentThreadId() != ownerThreadId) {
            return;
        }
        if (window && IsWindow(window)) {
            KillTimer(window, powerReleaseTimer);
        }
        releaseTimerArmed = false;
        if (!stillEligible) {
            ReleaseImmediately(window, L"10 s sin reproduccion activa");
        }
    }

    void Shutdown(HWND window) {
        ReleaseImmediately(window, L"cierre de la aplicacion");
    }
};

class DirectShowCaptureBackend final : public ICaptureBackend {
public:
    CaptureStartResult Start(const CaptureStartOptions& opts,
                               LatestFrameMailbox& mailbox,
                               D3D11Renderer& renderer,
                               WasapiAudioEngine& audioController) override {
        CaptureStartResult res{};
        try {
            std::wstring videoDevicePath;
            auto video = FindSource(CLSID_VideoInputDeviceCategory, L"Game Capture HD60 S", &videoDevicePath);
            if (!video) {
                throw CaptureError{L"Game Capture HD60 S", HRESULT_FROM_WIN32(ERROR_NOT_FOUND)};
            }
            usbDiagnostics = QueryHD60SUsbDiagnostics(videoDevicePath);
            audioInputController.Attach(video.Get());
            usbDiagnostics.analogAudioSupported = audioInputController.IsSupported();
            usbDiagnostics.analogAudioVerified = audioInputController.IsVerified();
            usbDiagnostics.activeAudioInput = audioInputController.CurrentInput();
            if (opts.applyPersistedAudioInput && audioInputController.IsSupported()
                && audioInputController.CurrentInput() != opts.desiredAudioInput) {
                if (audioInputController.SetInput(opts.desiredAudioInput)) {
                    usbDiagnostics.activeAudioInput = audioInputController.CurrentInput();
                    usbDiagnostics.analogAudioVerified = audioInputController.IsVerified();
                }
            }
            if (usbDiagnostics.connected) {
                std::printf("USB HD60 S: VID=0x%04X PID=0x%04X (%ls), velocidad=%ls, entrada=%ls (IKsPropertySet=%d)\n",
                            usbDiagnostics.vendorId,
                            usbDiagnostics.productId,
                            HD60SGenerationLabel(usbDiagnostics.generation),
                            HD60SUsbSpeedLabel(usbDiagnostics.usbSpeed),
                            HD60SAudioInputLabel(usbDiagnostics.activeAudioInput),
                            usbDiagnostics.analogAudioSupported ? 1 : 0);
                if (usbDiagnostics.IsSpeedBelowSuperSpeed()) {
                    std::fwprintf(stderr,
                                  L"ALERTA USB: HD60 S negoció %ls (se requiere USB 3.0 SuperSpeed).\n",
                                  HD60SUsbSpeedLabel(usbDiagnostics.usbSpeed));
                }
            }
            auto audio = FindSource(CLSID_AudioInputDeviceCategory, L"Game Capture HD60 S Audio");
            if (!audio) {
                throw CaptureError{L"Game Capture HD60 S Audio", VFW_E_NOT_FOUND};
            }
            video->QueryInterface(IID_IAMAnalogVideoDecoder, reinterpret_cast<void**>(signalDecoder.GetAddressOf()));
            graph = Create<IGraphBuilder>(CLSID_FilterGraph, L"Crear grafo DirectShow");
            auto builder = Create<ICaptureGraphBuilder2>(CLSID_CaptureGraphBuilder2, L"Crear grafo de captura");
            Check(builder->SetFiltergraph(graph.Get()), L"Configurar grafo de captura");
            Check(graph->AddFilter(video.Get(), L"HD60 S - video"), L"Abrir vídeo de HD60 S");
            Check(graph->AddFilter(audio.Get(), L"HD60 S - audio"), L"Abrir audio de HD60 S");

            videoSink = CreateD3D11VideoSinkFilter(&mailbox);
            if (!videoSink) {
                Check(E_OUTOFMEMORY, L"Crear renderizador D3D11");
            }
            Check(graph->AddFilter(videoSink.Get(), L"D3D11 Video Sink"), L"Añadir renderizador de vídeo");

            ComPtr<IPin> videoPin;
            Check(builder->FindPin(video.Get(), PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE,
                                   &MEDIATYPE_Video, TRUE, 0, &videoPin), L"Encontrar salida de vídeo");
            Prefer1080p60(videoPin.Get());
            if (opts.previewVideo) {
                const HRESULT result = builder->RenderStream(&PIN_CATEGORY_PREVIEW, &MEDIATYPE_Video,
                                                              video.Get(), nullptr, videoSink.Get());
                Check(result, L"Conectar vista previa al renderizador");
                std::puts(result == VFW_S_NOPREVIEWPIN ? "Video: vista previa (Smart Tee)."
                                                     : "Video: salida de vista previa del controlador.");
            } else {
                Check(builder->RenderStream(nullptr, nullptr, videoPin.Get(), nullptr, videoSink.Get()),
                      L"Conectar vídeo al renderizador");
                std::puts("Video: salida de captura directa.");
            }

            audioSink = CreatePcmAudioSinkFilter(audioController.RingBuffer());
            if (!audioSink) {
                Check(E_OUTOFMEMORY, L"Crear sumidero PCM de audio");
            }
            Check(graph->AddFilter(audioSink.Get(), L"WASAPI PCM Audio Sink"), L"Añadir sumidero de audio");
            ComPtr<IPin> audioPin;
            Check(builder->FindPin(audio.Get(), PINDIR_OUTPUT, nullptr, &MEDIATYPE_Audio, TRUE, 0, &audioPin),
                  L"Encontrar salida de audio");
            Check(builder->RenderStream(nullptr, nullptr, audioPin.Get(), nullptr, audioSink.Get()),
                  L"Conectar audio al sumidero WASAPI");

            MediaType connectedVideo;
            ComPtr<IPin> rendererInput;
            Check(builder->FindPin(videoSink.Get(), PINDIR_INPUT, nullptr, nullptr, FALSE, 0,
                                   &rendererInput), L"Encontrar entrada del renderizador");
            Check(rendererInput->ConnectionMediaType(&connectedVideo.value), L"Leer formato real de vídeo");
            const auto format = ReadVideoFormat(connectedVideo.value);
            const double fps = format.frameTime > 0 ? 10000000.0 / format.frameTime : 0.0;
            std::printf("Video: %ldx%ld, %.2f fps, formato 0x%08lX\n",
                        format.width, format.height, fps, connectedVideo.value.subtype.Data1);
            MediaType connectedAudio;
            Check(audioPin->ConnectionMediaType(&connectedAudio.value), L"Leer formato real de audio");
            if (connectedAudio.value.formattype == FORMAT_WaveFormatEx
                && connectedAudio.value.cbFormat >= sizeof(PCMWAVEFORMAT)) {
                const auto& wave = *reinterpret_cast<const WAVEFORMATEX*>(connectedAudio.value.pbFormat);
                std::printf("Audio: %lu Hz, %u canales, %u bits\n",
                            wave.nSamplesPerSec, wave.nChannels, wave.wBitsPerSample);
            }

            // The HD60 S sends fixed 10 ms PCM blocks with jitter in their timestamps.
            // Deliver live PCM samples as they arrive to our non-blocking ring buffer + WASAPI clock.
            ComPtr<IMediaFilter> graphFilter;
            Check(graph.As(&graphFilter), L"Consultar reloj del grafo");
            Check(graphFilter->SetSyncSource(nullptr), L"Desactivar el reloj de presentación");

            Check(graph.As(&control), L"Consultar control de reproducción");
            Check(graph->QueryInterface(IID_IMediaEventEx, reinterpret_cast<void**>(events.GetAddressOf())),
                  L"Consultar eventos de captura");
            Check(events->SetNotifyWindow(reinterpret_cast<OAHWND>(opts.window), opts.graphMessage, 0),
                  L"Activar eventos de captura");
            mailbox.ResetMetrics();
            renderer.ResetMetrics();
            audioController.ResetTelemetry();
            Check(control->Run(), L"Iniciar reproducción");
            std::puts("Reproduccion iniciada.");
            res.started = true;
            return res;
        } catch (const CaptureError& error) {
            Stop(audioController);
            res.started = false;
            res.errorCode = error.code;
            res.operation = error.operation ? error.operation : L"Error de captura";
            switch (error.code) {
            case HRESULT_FROM_WIN32(ERROR_NOT_FOUND):
            case HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED):
            case HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST):
            case HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE):
                res.failureState = CaptureSignalState::Missing;
                break;
            case HRESULT_FROM_WIN32(ERROR_BUSY):
            case HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE):
            case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
                res.failureState = CaptureSignalState::Busy;
                break;
            default:
                res.failureState = CaptureSignalState::Failed;
                break;
            }
            return res;
        }
    }

    void Stop(WasapiAudioEngine& audioController) override {
        audioController.SetPlaybackActive(false);
        if (events) {
            events->SetNotifyWindow(0, 0, 0);
        }
        if (control) {
            control->Stop();
        }
        audioInputController.Detach();
        usbDiagnostics.analogAudioSupported = false;
        usbDiagnostics.analogAudioVerified = false;
        audioSink.Reset();
        signalDecoder.Reset();
        videoSink.Reset();
        events.Reset();
        control.Reset();
        graph.Reset();
    }

    bool IsRunning() const override {
        return control != nullptr;
    }

    CapturePollResult PollSignal(const LatestFrameMailbox& mailbox,
                                 uint64_t& lastObservedFrames,
                                 ULONGLONG& lastFrameTick,
                                 CaptureSignalState currentState) override {
        CapturePollResult out{};
        const ULONGLONG now = GetTickCount64();
        const uint64_t currentReceived = mailbox.ReceivedFrames();
        if (currentReceived != lastObservedFrames) {
            lastObservedFrames = currentReceived;
            lastFrameTick = now;
        }
        const bool framesStalled = (now - lastFrameTick) >= frameStallTimeoutMs;

        LONG locked = 0;
        const HRESULT result = signalDecoder
            ? signalDecoder->get_HorizontalLocked(&locked) : E_NOINTERFACE;
        if (result == S_OK) {
            if (!locked) {
                out.nextState = CaptureSignalState::NoSignal;
            } else if (framesStalled) {
                if (!IsDevicePresent()) {
                    out.shouldDisconnect = true;
                    out.disconnectReason = CaptureSignalState::Missing;
                } else {
                    out.nextState = CaptureSignalState::NoSignal;
                }
            } else {
                out.nextState = CaptureSignalState::Playing;
            }
        } else if (result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
                   || result == HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED)
                   || result == HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST)
                   || result == HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE)) {
            out.shouldDisconnect = true;
            out.disconnectReason = CaptureSignalState::Missing;
        } else if (!IsDevicePresent()) {
            out.shouldDisconnect = true;
            out.disconnectReason = CaptureSignalState::Missing;
        } else if (framesStalled) {
            out.nextState = CaptureSignalState::NoSignal;
        } else if (currentState != CaptureSignalState::NoSignal || result == E_NOINTERFACE) {
            out.nextState = CaptureSignalState::Playing;
        } else {
            out.nextState = currentState;
        }
        return out;
    }

    bool HandleBackendMessage(UINT message, CaptureSignalState& outDisconnectReason) override {
        if (message != graphMessage) {
            return false;
        }
        long code = 0;
        LONG_PTR first = 0;
        LONG_PTR second = 0;
        bool deviceLost = false;
        bool failed = false;
        HRESULT failure = E_FAIL;
        while (events && events->GetEvent(&code, &first, &second, 0) == S_OK) {
            if (code == EC_DEVICE_LOST) {
                deviceLost = true;
            } else if (code == EC_ERRORABORT || code == EC_ERROR_STILLPLAYING) {
                failed = true;
                failure = static_cast<HRESULT>(first);
            } else if (code == EC_VIDEO_SIZE_CHANGED) {
                std::fwprintf(stderr,
                              L"Evento DirectShow EC_VIDEO_SIZE_CHANGED: %ux%u\n",
                              static_cast<unsigned>(LOWORD(first)),
                              static_cast<unsigned>(HIWORD(first)));
            }
            events->FreeEventParams(code, first, second);
        }
        if (deviceLost || failed) {
            if (deviceLost) {
                outDisconnectReason = CaptureSignalState::Missing;
            } else {
                switch (failure) {
                case HRESULT_FROM_WIN32(ERROR_NOT_FOUND):
                case HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED):
                case HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST):
                case HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE):
                    outDisconnectReason = CaptureSignalState::Missing;
                    break;
                case HRESULT_FROM_WIN32(ERROR_BUSY):
                case HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE):
                case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
                    outDisconnectReason = CaptureSignalState::Busy;
                    break;
                default:
                    outDisconnectReason = CaptureSignalState::Failed;
                    break;
                }
            }
            return true;
        }
        return false;
    }

    bool IsDevicePresent() const override {
        return IsSourcePresent(CLSID_VideoInputDeviceCategory, L"Game Capture HD60 S");
    }

    bool SetAudioInput(HD60SAudioInput mode) override {
        if (!audioInputController.SetInput(mode)) {
            return false;
        }
        usbDiagnostics.activeAudioInput = audioInputController.CurrentInput();
        usbDiagnostics.analogAudioVerified = audioInputController.IsVerified();
        return true;
    }

    void RefreshUsbDiagnostics(const std::wstring& devicePath) override {
        const bool keepSupported = audioInputController.IsSupported();
        const bool keepVerified = audioInputController.IsVerified();
        const HD60SAudioInput keepInput = audioInputController.CurrentInput();
        usbDiagnostics = QueryHD60SUsbDiagnostics(devicePath);
        if (usbDiagnostics.connected && keepSupported) {
            usbDiagnostics.analogAudioSupported = true;
            usbDiagnostics.analogAudioVerified = keepVerified;
            usbDiagnostics.activeAudioInput = keepInput;
        }
    }

    HD60SUsbDiagnostics GetUsbDiagnostics() const override {
        return usbDiagnostics;
    }

    bool IsWinUsbBackend() const override {
        return false;
    }

    const wchar_t* BackendName() const override {
        return L"DirectShow (CY3014.X64)";
    }

private:
    ComPtr<IGraphBuilder> graph;
    ComPtr<IMediaControl> control;
    ComPtr<IMediaEventEx> events;
    ComPtr<IBaseFilter> videoSink;
    ComPtr<IBaseFilter> audioSink;
    ComPtr<IAMAnalogVideoDecoder> signalDecoder;
    HD60SUsbDiagnostics usbDiagnostics{};
    HD60SAudioInputController audioInputController;
};

using ViewerState = CaptureSignalState;

const wchar_t* StatusText(ViewerState state) {
    switch (state) {
    case ViewerState::Connecting: return L"Conectando…";
    case ViewerState::Playing: return L"";
    case ViewerState::NoSignal: return L"Sin señal";
    case ViewerState::Missing: return L"Capturadora no encontrada";
    case ViewerState::Busy: return L"Capturadora ocupada";
    case ViewerState::Usb2Limited: return L"Enlace USB 2.0 detectado — conecta la HD60 S a un puerto/cable USB 3.0 SuperSpeed";
    case ViewerState::WinUsbDriverRequired: return L"Controlador WinUSB no instalado (VID 0x0FD9)";
    case ViewerState::Failed: return L"No se puede iniciar la captura";
    }
    return L"";
}

bool ReportProbeSummary(const ICaptureBackend& capture,
                        const LatestFrameMailbox& mailbox,
                        const D3D11Renderer& renderer,
                        const WasapiAudioEngine& audioController,
                        const PowerStateController& power,
                        const wchar_t* linkStateLabel,
                        uint64_t drawn) {
    const auto audio = audioController.GetTelemetry();
    const auto audioStatus = audioController.GetStatus();
    std::printf("Interrupciones de audio: %llu.\n", static_cast<unsigned long long>(audio.underrunBreaks));
    std::printf("Silencio insertado (ms): %llu.\n", static_cast<unsigned long long>(audio.silenceInsertedMs));
    std::printf("Discontinuidades de audio: %llu.\n", static_cast<unsigned long long>(audio.inputDiscontinuities));
    std::printf("Duracion del ultimo bloque de audio (ms): %u.\n", audio.lastBlockDurationMs);
    std::printf("Modo de ajuste del reloj: %u.\n", audio.clockAdjustMode);
    std::printf("Frecuencia del ajuste (Hz): %u.\n", audio.effectiveRateHz);
    std::printf("Ocupacion del bufer (%%): %u.\n", audio.bufferFullnessPercent);
    if (audioStatus.initialized) {
        const double periodMs = audioStatus.sampleRate > 0
            ? (1000.0 * static_cast<double>(audioStatus.enginePeriodFrames)
               / static_cast<double>(audioStatus.sampleRate))
            : 0.0;
        const char* modeStr = audioStatus.exclusiveActive
            ? "Exclusivo"
            : (audioStatus.usingLowLatencyShared ? "IAudioClient3" : "Compartido");
        const char* queueStr = audioStatus.usingRtwq ? "Real-Time Work Queue" : "MMCSS Pro Audio";
        std::printf("Motor de audio WASAPI: %ls (%s, periodo %u muestras / %.2f ms, bufer %u muestras, %u Hz %u ch %u bits, cola %s).\n",
                    audioStatus.deviceName.c_str(),
                    modeStr,
                    audioStatus.enginePeriodFrames,
                    periodMs,
                    audioStatus.bufferFrames,
                    audioStatus.sampleRate,
                    audioStatus.channels,
                    audioStatus.validBitsPerSample,
                    queueStr);
    }
    const auto stats = renderer.GetStats();
    const uint64_t received = mailbox.ReceivedFrames();
    const uint64_t dropped = mailbox.DroppedFrames();
    std::printf("Fotogramas recibidos: %llu.\n", static_cast<unsigned long long>(received));
    std::printf("Fotogramas presentados: %llu.\n", static_cast<unsigned long long>(drawn));
    std::printf("Descartados en el renderizador: %llu.\n", static_cast<unsigned long long>(dropped));
    if (stats.avgLatencyMs > 0.0 || stats.maxLatencyMs > 0.0) {
        std::printf("Latencia recepcion a presentacion (ms): media %.2f, maximo %.2f.\n",
                    stats.avgLatencyMs, stats.maxLatencyMs);
    }
    std::printf("Presentacion DXGI: FlipDiscard (%s), MaxFrameLatency=1, BufferCount=%u, AllowTearing=%d (soportado=%d).\n",
                stats.usingCompositionSwapChain ? "DirectComposition" : "Hwnd",
                stats.bufferCount,
                stats.tearingActive ? 1 : 0,
                stats.tearingSupported ? 1 : 0);
    std::printf("Resolucion activa renderizador: %dx%d (cambios de formato=%llu, reasignaciones textura GPU=%llu).\n",
                stats.currentWidth,
                stats.currentHeight,
                static_cast<unsigned long long>(mailbox.FormatChanges()),
                static_cast<unsigned long long>(stats.textureReallocations));
    std::printf("Estado de energia (SetThreadExecutionState): %s (activaciones=%llu, liberaciones=%llu).\n",
                power.assertionActive ? "activo" : "liberado",
                static_cast<unsigned long long>(power.acquireCount),
                static_cast<unsigned long long>(power.releaseCount));
    const auto usbDiagnostics = capture.GetUsbDiagnostics();
    if (usbDiagnostics.connected) {
        std::printf("Diagnostico USB HD60 S: VID=0x%04X, PID=0x%04X (%ls), velocidad=%ls, puerto=%u, controlador=%ls.\n",
                    usbDiagnostics.vendorId,
                    usbDiagnostics.productId,
                    HD60SGenerationLabel(usbDiagnostics.generation),
                    HD60SUsbSpeedLabel(usbDiagnostics.usbSpeed),
                    usbDiagnostics.portNumber,
                    usbDiagnostics.driverVersion.empty() ? L"CY3014.X64" : usbDiagnostics.driverVersion.c_str());
        if (usbDiagnostics.IsSpeedBelowSuperSpeed()) {
            std::puts("ALERTA USB: enlace USB 2.0 detectado (se requiere USB 3.0 SuperSpeed).");
        }
    } else {
        std::puts("Diagnostico USB HD60 S: capturadora no detectada en el bus USB.");
    }
    std::printf("Entrada de audio HD60 S: %ls (%s soportado=%d, verificado=%d).\n",
                HD60SAudioInputLabel(usbDiagnostics.activeAudioInput),
                capture.IsWinUsbBackend() ? "CS42L51" : "IKsPropertySet",
                usbDiagnostics.analogAudioSupported ? 1 : 0,
                usbDiagnostics.analogAudioVerified ? 1 : 0);
    std::printf("Estado del enlace HD60 S: %ls.\n", linkStateLabel ? linkStateLabel : L"Desconocido");
    std::printf("Backend de captura: %ls (servicio=%ls).\n",
                capture.BackendName(),
                usbDiagnostics.driverService.empty() ? L"desconocido" : usbDiagnostics.driverService.c_str());
    if (capture.IsWinUsbBackend()) {
        std::printf("Transporte WinUSB: alt=%u, transferencias=%llu, errores=%llu.\n",
                    usbDiagnostics.winUsbAltInterface,
                    static_cast<unsigned long long>(usbDiagnostics.usbTransferCount),
                    static_cast<unsigned long long>(usbDiagnostics.usbErrorCount));
    }
    return drawn > 0;
}

void ApplyDwmAttributes(HWND hwnd, bool fullscreen) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    const BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
    const DWM_WINDOW_CORNER_PREFERENCE pref = fullscreen ? DWMWCP_DONOTROUND : DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
}

struct Probe {
    UINT durationMs{};
    bool keepWindow = false;
    ULONGLONG started{};
    ULONGLONG previousTick{};
    uint64_t previousDrawn = 0;
    bool hasPreviousDrawn = false;
    double worstRate = 0;
    bool hasRate = false;

    void Tick(HWND window,
              ICaptureBackend& capture,
              WasapiAudioEngine& audioController,
              const LatestFrameMailbox& mailbox,
              const D3D11Renderer& renderer,
              const PowerStateController& power,
              const wchar_t* linkStateLabel) {
        const auto now = GetTickCount64();
        const uint64_t drawn = renderer.PresentedFrames();
        if (hasPreviousDrawn && drawn >= previousDrawn && now > previousTick) {
            const double rate = 1000.0 * static_cast<double>(drawn - previousDrawn) / static_cast<double>(now - previousTick);
            if (!hasRate || rate < worstRate) {
                worstRate = rate;
                hasRate = true;
            }
        }
        previousTick = now;
        previousDrawn = drawn;
        hasPreviousDrawn = true;
        if (now - started < durationMs - 30) {
            return;
        }
        std::printf("Duracion medida: %.2f s.\n", (now - started) / 1000.0);
        if (hasRate) {
            std::printf("Peor intervalo de aproximadamente 1 s: %.1f fps.\n", worstRate);
        }
        const bool rendered = ReportProbeSummary(
            capture, mailbox, renderer, audioController, power, linkStateLabel, drawn);
        std::fflush(stdout);
        KillTimer(window, probeTimer);
        durationMs = 0;
        if (keepWindow) {
            if (!capture.IsRunning()) {
                SetTimer(window, captureTimer, retryMs, nullptr);
            }
            return;
        }
        KillTimer(window, captureTimer);
        capture.Stop(audioController);
        PostQuitMessage(rendered ? 0 : 1);
    }
};

struct App {
    LatestFrameMailbox mailbox;
    D3D11Renderer renderer;
    WasapiAudioEngine audioController;
    std::unique_ptr<ICaptureBackend> capture;
    PowerStateController power;
    ViewerPreferences prefs{};
    ViewerState state = ViewerState::Connecting;
    WINDOWPLACEMENT windowedPlacement{};
    Probe probe;
    bool previewVideo = true;
    bool persistPreferences = true;
    bool hasCliBackendOverride = false;
    CaptureBackendPreference cliBackendOverride = CaptureBackendPreference::Auto;
    bool cliBulkOverride = false;
    bool connecting = false;
    bool isFullscreen = false;
    bool miniMonitorActive = false;
    bool clickThroughActive = false;
    bool trayIconAdded = false;
    bool clickThroughHotkeyRegistered = false;
    bool windowMinimized = false;
    bool windowHidden = false;
    UINT currentDpi = 96;

    bool barVisible = false;
    bool cursorHidden = false;
    bool mouseTracking = false;
    bool menuTracking = false;
    bool draggingSlider = false;
    bool dragPending = false;
    POINT dragStartPt{};
    POINT lastMousePt{-1, -1};
    OverlayControlId hoveredControl = OverlayControlId::None;
    OverlayControlId pressedControl = OverlayControlId::None;

    uint32_t clientWidth = 0;
    uint32_t clientHeight = 0;
    uint64_t hudLastFrames = 0;
    ULONGLONG hudLastTickMs = 0;
    double hudMeasuredFps = 0.0;

    uint64_t lastObservedReceivedFrames = 0;
    ULONGLONG lastFrameActivityTick = 0;
    HDEVNOTIFY usbNotifyHandle = nullptr;
    HDEVNOTIFY captureNotifyHandle = nullptr;

    CaptureBackendPreference EffectiveBackendPreference() const {
        return hasCliBackendOverride ? cliBackendOverride : prefs.captureBackendPreference;
    }

    bool EffectiveWinUsbBulk() const {
        return cliBulkOverride || prefs.winUsbBulkTransport;
    }

    std::unique_ptr<ICaptureBackend> CreateSelectedBackend() const {
        if (ResolveUseWinUsbBackend(EffectiveBackendPreference(), IsArm64CompileTarget())) {
            return CreateWinUsbCaptureBackend();
        }
        return std::make_unique<DirectShowCaptureBackend>();
    }

    double CurrentLockedAspectRatio() const {
        const auto fmt = mailbox.CurrentFormat();
        return ResolveAspectRatio(prefs.aspectRatioMode, fmt.aspectNum, fmt.aspectDen, fmt.width, fmt.height);
    }

    std::wstring BuildStatusMessage(ViewerState s) const {
        if (s == ViewerState::Playing) {
            return {};
        }
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        if (s == ViewerState::WinUsbDriverRequired) {
            const std::wstring currentDrv = diag.driverService.empty()
                ? L"no detectado"
                : diag.driverService;
            return L"Modo WinUSB activo — controlador WinUSB no instalado (actual: " + currentDrv
                + L")\nClic derecho → «Backend HD60 S (avanzado)» para guía de Zadig o volver a CY3014.X64";
        }
        std::wstring text = StatusText(s);
        if (s != ViewerState::Usb2Limited && diag.IsSpeedBelowSuperSpeed()) {
            text += L"\n⚠ Enlace USB 2.0 detectado — conecta la HD60 S a un puerto/cable USB 3.0 SuperSpeed";
        }
        return text;
    }

    const wchar_t* LinkStateLabel() const {
        switch (state) {
        case ViewerState::Playing: return L"Señal activa";
        case ViewerState::NoSignal: return L"Sin señal HDMI";
        case ViewerState::Connecting: return L"Conectando";
        case ViewerState::Missing: return L"Capturadora no encontrada";
        case ViewerState::Busy: return L"Capturadora ocupada";
        case ViewerState::Usb2Limited: return L"Enlace USB 2.0 (requiere USB 3.0)";
        case ViewerState::WinUsbDriverRequired: return L"Requiere controlador WinUSB";
        case ViewerState::Failed: return L"Error de captura";
        }
        return L"Desconocido";
    }

    void RefreshUsbDiagnostics(HWND window, const std::wstring& devicePath = L"") {
        if (capture) {
            capture->RefreshUsbDiagnostics(devicePath);
        }
        if (window && IsWindow(window)) {
            renderer.SetStatusText(BuildStatusMessage(state).c_str());
            PushOverlaySnapshot(window);
        }
    }

    std::wstring BuildHudText() const {
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        if (state != ViewerState::Playing) {
            std::wstring text = StatusText(state);
            if (state != ViewerState::Usb2Limited && diag.IsSpeedBelowSuperSpeed()) {
                text += L" · ⚠ USB 2.0 (requiere USB 3.0)";
            }
            return text;
        }
        const auto stats = renderer.GetStats();
        const auto fmt = mailbox.CurrentFormat();
        const int w = stats.currentWidth > 0 ? stats.currentWidth : fmt.width;
        const int h = stats.currentHeight > 0 ? stats.currentHeight : fmt.height;
        double fps = hudMeasuredFps;
        if (fps <= 0.1 && fmt.frameTime > 0) {
            fps = 10000000.0 / static_cast<double>(fmt.frameTime);
        }
        wchar_t buf[320]{};
        const wchar_t* modeTag = stats.tearingActive ? L"VRR" : (stats.usingCompositionSwapChain ? L"Flip·DComp" : L"Flip");
        const wchar_t* backendTag = (capture && capture->IsWinUsbBackend())
            ? (diag.winUsbBulkActive ? L" · WinUSB·Bulk" : L" · WinUSB·Isoc")
            : L"";
        const wchar_t* speedWarn = diag.IsSpeedBelowSuperSpeed() ? L" · ⚠ USB 2.0" : L"";
        if (stats.avgLatencyMs > 0.0) {
            std::swprintf(buf, 320, L"%dx%d · %.1f fps · %.1f ms (máx %.1f) · desc %llu · %ls%ls%ls",
                          w, h, fps, stats.avgLatencyMs, stats.maxLatencyMs,
                          static_cast<unsigned long long>(mailbox.DroppedFrames()),
                          modeTag, backendTag, speedWarn);
        } else {
            std::swprintf(buf, 320, L"%dx%d · %.1f fps · desc %llu · %ls%ls%ls",
                          w, h, fps,
                          static_cast<unsigned long long>(mailbox.DroppedFrames()),
                          modeTag, backendTag, speedWarn);
        }
        return buf;
    }

    void PushOverlaySnapshot(HWND) {
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        OverlaySnapshot snap{};
        snap.barVisible = barVisible && !clickThroughActive;
        snap.hudVisible = prefs.hudVisible && !clickThroughActive;
        snap.dpi = currentDpi;
        snap.volume = prefs.volume;
        snap.muted = prefs.muted;
        snap.audioAvailable = true;
        snap.audioDeviceLabel = audioController.ActiveDeviceName();
        snap.hd60sAudioInputAvailable = diag.analogAudioSupported;
        snap.hd60sAnalogAudioActive = (diag.activeAudioInput == HD60SAudioInput::Analog35mm);
        snap.usbSpeedWarning = !clickThroughActive && diag.IsSpeedBelowSuperSpeed();
        if (snap.usbSpeedWarning) {
            snap.usbWarningText = L"⚠ Enlace USB 2.0 detectado — conecta la HD60 S a un puerto/cable USB 3.0 SuperSpeed";
        }
        snap.miniMonitorActive = miniMonitorActive;
        snap.fullscreenActive = isFullscreen;
        snap.hoveredControl = hoveredControl;
        snap.pressedControl = pressedControl;
        if (snap.hudVisible) {
            snap.hudText = BuildHudText();
        }
        renderer.SetOverlaySnapshot(snap);
    }

    void SyncAudioState() {
        audioController.SetVolumeAndMute(prefs.volume, prefs.muted);
    }

    void SaveCurrentWindowRect(HWND window) {
        if (!persistPreferences || !IsWindow(window) || isFullscreen || IsIconic(window) || IsZoomed(window)) {
            return;
        }
        RECT wr{};
        if (!GetWindowRect(window, &wr)) {
            return;
        }
        if ((wr.right - wr.left) < 100 || (wr.bottom - wr.top) < 100) {
            return;
        }
        if (miniMonitorActive) {
            prefs.miniMonitorRect = wr;
            prefs.hasMiniMonitorRect = true;
        } else {
            prefs.standardWindowRect = wr;
            prefs.hasStandardWindowRect = true;
        }
    }

    void PersistPreferencesNow(HWND window) {
        if (!persistPreferences) {
            return;
        }
        if (window) {
            SaveCurrentWindowRect(window);
        }
        prefs.miniMonitorEnabled = miniMonitorActive;
        SaveViewerPreferences(prefs);
    }

    void ArmUiHideTimer(HWND window) {
        if (!window || !IsWindow(window) || clickThroughActive) {
            return;
        }
        SetTimer(window, uiHideTimer, uiAutoHideMs, nullptr);
    }

    void ShowBarAndCursor(HWND window) {
        if (clickThroughActive) {
            return;
        }
        const bool wasHidden = (!barVisible || cursorHidden);
        barVisible = true;
        cursorHidden = false;
        ArmUiHideTimer(window);
        if (wasHidden) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            PushOverlaySnapshot(window);
        }
    }

    void HideBarAndCursor(HWND window) {
        KillTimer(window, uiHideTimer);
        if (!barVisible && cursorHidden) {
            return;
        }
        barVisible = false;
        hoveredControl = OverlayControlId::None;
        pressedControl = OverlayControlId::None;
        cursorHidden = true;
        if (window && IsWindow(window)) {
            POINT pt{};
            RECT cr{};
            if (GetCursorPos(&pt) && ScreenToClient(window, &pt) && GetClientRect(window, &cr)
                && PtInRect(&cr, pt)) {
                SetCursor(nullptr);
            }
        }
        PushOverlaySnapshot(window);
    }

    void UpdateHudTimerState(HWND window) {
        if (!window || !IsWindow(window)) {
            return;
        }
        if (prefs.hudVisible && !clickThroughActive) {
            hudLastFrames = renderer.PresentedFrames();
            hudLastTickMs = GetTickCount64();
            SetTimer(window, hudTimer, hudRefreshMs, nullptr);
        } else {
            KillTimer(window, hudTimer);
            hudMeasuredFps = 0.0;
        }
    }

    bool IsPowerEligible(HWND window) const {
        const bool visible = IsWindow(window) && IsWindowVisible(window)
            && !windowHidden && !windowMinimized && !IsIconic(window);
        return visible && state == ViewerState::Playing
            && renderer.HasRecentPresentedFrame(frameFreshnessWindowMs);
    }

    void EvaluatePowerState(HWND window, const wchar_t* context) {
        const bool visible = IsWindow(window) && IsWindowVisible(window)
            && !windowHidden && !windowMinimized && !IsIconic(window);
        if (!visible) {
            power.ReleaseImmediately(
                window,
                (windowMinimized || IsIconic(window)) ? L"ventana minimizada" : L"ventana oculta");
            renderer.RearmFrameActivityNotification();
            return;
        }
        if (state == ViewerState::Playing && renderer.HasRecentPresentedFrame(frameFreshnessWindowMs)) {
            power.Acquire(window, context);
            return;
        }
        renderer.RearmFrameActivityNotification();
        if (power.assertionActive) {
            const wchar_t* reason = (state == ViewerState::Playing)
                ? L"sin fotogramas recientes"
                : StatusText(state);
            power.ScheduleRelease(window, reason);
        }
    }

    void SetState(HWND window, ViewerState next) {
        if (state == next) {
            return;
        }
        state = next;
        renderer.SetStatusText(BuildStatusMessage(next).c_str());
        renderer.SetActive(next == ViewerState::Playing);
        audioController.SetPlaybackActive(next == ViewerState::Playing);
        std::fwprintf(stderr, L"%ls\n", next == ViewerState::Playing ? L"Señal activa" : StatusText(next));
        EvaluatePowerState(window, next == ViewerState::Playing ? L"señal activa" : StatusText(next));
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        if (prefs.hudVisible || diag.IsSpeedBelowSuperSpeed()) {
            PushOverlaySnapshot(window);
        }
    }

    void Disconnect(HWND window, ViewerState reason) {
        KillTimer(window, captureTimer);
        KillTimer(window, hotplugReconnectTimer);
        if (capture) {
            capture->Stop(audioController);
        }
        mailbox.ClearPending();
        if (auto* rb = audioController.RingBuffer()) {
            rb->Reset(false);
        }
        RefreshUsbDiagnostics(nullptr);
        SetState(window, reason);
        // Always refresh the SwapChain status screen when transitioning to non-playing states.
        renderer.SetStatusText(BuildStatusMessage(reason).c_str());
        renderer.SetActive(false);
        EvaluatePowerState(window, StatusText(reason));
        PushOverlaySnapshot(window);
        if (probe.durationMs == 0 || probe.keepWindow) {
            SetTimer(window, captureTimer, retryMs, nullptr);
        }
    }

    void ReadSignal(HWND window) {
        if (!capture) {
            return;
        }
        const CapturePollResult poll = capture->PollSignal(
            mailbox, lastObservedReceivedFrames, lastFrameActivityTick, state);
        if (poll.shouldDisconnect) {
            Disconnect(window, poll.disconnectReason);
        } else {
            SetState(window, poll.nextState);
        }
    }

    bool Connect(HWND window) {
        KillTimer(window, captureTimer);
        KillTimer(window, hotplugReconnectTimer);
        if (!capture) {
            capture = CreateSelectedBackend();
        }
        connecting = true;

        CaptureStartOptions opts{};
        opts.window = window;
        opts.graphMessage = graphMessage;
        opts.backendStateMessage = backendStateMessage;
        opts.previewVideo = previewVideo;
        opts.applyPersistedAudioInput = persistPreferences;
        opts.desiredAudioInput = (prefs.hd60sAudioInput == 1u)
            ? HD60SAudioInput::Analog35mm
            : HD60SAudioInput::Hdmi;
        opts.winUsbTransport = EffectiveWinUsbBulk()
            ? WinUsbTransportMode::Bulk
            : WinUsbTransportMode::Isochronous;

        const CaptureStartResult startRes = capture->Start(opts, mailbox, renderer, audioController);
        if (startRes.started) {
            lastObservedReceivedFrames = mailbox.ReceivedFrames();
            lastFrameActivityTick = GetTickCount64();
            ReadSignal(window);
            PushOverlaySnapshot(window);
        } else {
            if (state != startRes.failureState) {
                std::fwprintf(stderr, L"%ls (0x%08lX)\n",
                              startRes.operation.empty() ? L"Error de captura" : startRes.operation.c_str(),
                              static_cast<unsigned long>(startRes.errorCode));
            }
            if (startRes.failureState == ViewerState::WinUsbDriverRequired) {
                std::fwprintf(stderr,
                              L"Guía WinUSB: sustituye el driver de VID 0x0FD9 por WinUSB con Zadig "
                              L"(aviso: oculta la HD60 S en OBS/4K Capture Utility) o vuelve a CY3014.X64.\n");
            }
            Disconnect(window, startRes.failureState);
        }
        connecting = false;
        if (capture && capture->IsRunning()) {
            SetTimer(window, captureTimer, signalPollMs, nullptr);
            if (!capture->IsWinUsbBackend()) {
                PostMessageW(window, graphMessage, 0, 0);
            }
        }
        return capture && capture->IsRunning();
    }

    void SwitchCaptureBackend(HWND window, CaptureBackendPreference newPref, bool newBulk) {
        KillTimer(window, captureTimer);
        KillTimer(window, hotplugReconnectTimer);

        if (capture) {
            capture->Stop(audioController);
        }
        mailbox.ClearPending();
        mailbox.ResetMetrics();
        audioController.SetPlaybackActive(false);
        if (auto* rb = audioController.RingBuffer()) {
            rb->Reset(false);
        }
        renderer.SetActive(false);

        hasCliBackendOverride = false;
        cliBulkOverride = false;
        prefs.captureBackendPreference = newPref;
        prefs.winUsbBulkTransport = newBulk;
        PersistPreferencesNow(window);

        state = ViewerState::Connecting;
        capture = CreateSelectedBackend();
        RefreshUsbDiagnostics(nullptr);
        renderer.SetStatusText(BuildStatusMessage(state).c_str());
        EvaluatePowerState(window, L"cambio de backend");
        PushOverlaySnapshot(window);

        Connect(window);
    }

    void SnapWindowToAspectRatio(HWND window) {
        if (!window || !IsWindow(window) || isFullscreen || IsIconic(window) || IsZoomed(window)) {
            return;
        }
        const double aspect = CurrentLockedAspectRatio();
        if (aspect <= 0.0) {
            return;
        }
        RECT wr{};
        if (!GetWindowRect(window, &wr)) {
            return;
        }
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
        int ncW = 0;
        int ncH = 0;
        ComputeNonClientInsets(style, exStyle, currentDpi, miniMonitorActive, ncW, ncH);
        const int minW = ScaleForDpi(kMinClientWidthDip, currentDpi);
        const int minH = ScaleForDpi(kMinClientHeightDip, currentDpi);

        EnforceAspectRatioOnSizing(WMSZ_BOTTOMRIGHT, wr, ncW, ncH, minW, minH, aspect);

        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
            wr = ClampRectToWorkArea(wr, monitor.rcWork, minW + ncW, minH + ncH);
        }
        SetWindowPos(window, nullptr, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        SaveCurrentWindowRect(window);
    }

    void EnableClickThrough(HWND window) {
        if (clickThroughActive || !window || !IsWindow(window)) {
            return;
        }
        if (isFullscreen) {
            ToggleFullscreen(window);
        }
        clickThroughActive = true;
        HideBarAndCursor(window);
        UpdateHudTimerState(window);

        const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
        SetWindowLongPtrW(window, GWL_EXSTYLE, ex | WS_EX_LAYERED | WS_EX_TRANSPARENT);
        renderer.SetWindowOpacity(static_cast<float>(prefs.clickThroughOpacityPercent) / 100.0f);

        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);

        if (RegisterHotKey(window, kClickThroughHotkeyId, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'T')) {
            clickThroughHotkeyRegistered = true;
        }

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = window;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = trayIconMessage;
        nid.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICONSM));
        if (!nid.hIcon) {
            nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }
        wcsncpy_s(nid.szTip,
                  L"ReCapture (clic transparente) — Ctrl+Shift+T o clic aquí para salir",
                  _TRUNCATE);
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            trayIconAdded = true;
        }
        PushOverlaySnapshot(window);
    }

    void DisableClickThrough(HWND window) {
        if (trayIconAdded && window) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = window;
            nid.uID = kTrayIconId;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            trayIconAdded = false;
        }
        if (clickThroughHotkeyRegistered && window) {
            UnregisterHotKey(window, kClickThroughHotkeyId);
            clickThroughHotkeyRegistered = false;
        }
        if (!clickThroughActive) {
            return;
        }
        clickThroughActive = false;
        renderer.SetWindowOpacity(1.0f);

        if (window && IsWindow(window)) {
            const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
            SetWindowLongPtrW(window, GWL_EXSTYLE, ex & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT));
            SetWindowPos(window, miniMonitorActive ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            UpdateHudTimerState(window);
            PushOverlaySnapshot(window);
        }
    }

    void ApplyMiniMonitorWindowMode(HWND window, bool enable) {
        if (!window || !IsWindow(window) || isFullscreen) {
            return;
        }
        SaveCurrentWindowRect(window);
        miniMonitorActive = enable;
        prefs.miniMonitorEnabled = enable;

        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);

        const DWORD visibleBit = (GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) ? WS_VISIBLE : 0;
        const DWORD newStyle = enable
            ? (WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | visibleBit)
            : (WS_OVERLAPPEDWINDOW | visibleBit);
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));

        int ncW = 0;
        int ncH = 0;
        ComputeNonClientInsets(newStyle, exStyle, currentDpi, enable, ncW, ncH);
        const int minWinW = ScaleForDpi(kMinClientWidthDip, currentDpi) + ncW;
        const int minWinH = ScaleForDpi(kMinClientHeightDip, currentDpi) + ncH;

        RECT target{};
        if (enable) {
            if (prefs.hasMiniMonitorRect) {
                target = ClampRectToWorkArea(prefs.miniMonitorRect, monitor.rcWork, minWinW, minWinH);
            } else {
                target = ComputeDefaultMiniMonitorRect(monitor.rcWork, currentDpi, CurrentLockedAspectRatio());
            }
        } else {
            if (prefs.hasStandardWindowRect) {
                target = ClampRectToWorkArea(prefs.standardWindowRect, monitor.rcWork, minWinW, minWinH);
            } else {
                const int w = ScaleForDpi(kDefaultStandardClientWidthDip, currentDpi) + ncW;
                const int h = ScaleForDpi(kDefaultStandardClientHeightDip, currentDpi) + ncH;
                const long cx = (monitor.rcWork.left + monitor.rcWork.right - w) / 2;
                const long cy = (monitor.rcWork.top + monitor.rcWork.bottom - h) / 2;
                target = ClampRectToWorkArea(RECT{cx, cy, cx + w, cy + h}, monitor.rcWork, minWinW, minWinH);
            }
        }

        SetWindowLongPtrW(window, GWL_STYLE, static_cast<LONG_PTR>(newStyle));
        ApplyDwmAttributes(window, false);

        HWND zOrder = (enable || clickThroughActive) ? HWND_TOPMOST : HWND_NOTOPMOST;
        SetWindowPos(window, zOrder,
                     target.left, target.top, target.right - target.left, target.bottom - target.top,
                     SWP_FRAMECHANGED | SWP_NOACTIVATE);
        SnapWindowToAspectRatio(window);
        PersistPreferencesNow(window);
        PushOverlaySnapshot(window);
    }

    void ToggleMiniMonitor(HWND window) {
        if (isFullscreen) {
            miniMonitorActive = true;
            prefs.miniMonitorEnabled = true;
            ToggleFullscreen(window);
            return;
        }
        ApplyMiniMonitorWindowMode(window, !miniMonitorActive);
    }

    void ToggleFullscreen(HWND window) {
        if (!window || !IsWindow(window)) {
            return;
        }
        if (!isFullscreen) {
            if (clickThroughActive) {
                DisableClickThrough(window);
            }
            SaveCurrentWindowRect(window);
            windowedPlacement.length = sizeof(windowedPlacement);
            GetWindowPlacement(window, &windowedPlacement);

            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
                return;
            }

            const DWORD visibleBit = (GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) ? WS_VISIBLE : 0;
            isFullscreen = true;
            renderer.SetFullscreen(true);
            SetWindowLongPtrW(window, GWL_STYLE, static_cast<LONG_PTR>(WS_POPUP | visibleBit));
            ApplyDwmAttributes(window, true);
            const RECT& area = monitor.rcMonitor;
            SetWindowPos(window, HWND_TOP, area.left, area.top,
                         area.right - area.left, area.bottom - area.top,
                         SWP_FRAMECHANGED);
            PushOverlaySnapshot(window);
            return;
        }

        isFullscreen = false;
        renderer.SetFullscreen(false);
        const DWORD visibleBit = (GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE) ? WS_VISIBLE : 0;
        if (miniMonitorActive) {
            SetWindowLongPtrW(window, GWL_STYLE,
                              static_cast<LONG_PTR>(WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | visibleBit));
            ApplyDwmAttributes(window, false);
            MONITORINFO monitor{};
            monitor.cbSize = sizeof(monitor);
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
            const int minW = ScaleForDpi(kMinClientWidthDip, currentDpi);
            const int minH = ScaleForDpi(kMinClientHeightDip, currentDpi);
            const RECT target = prefs.hasMiniMonitorRect
                ? ClampRectToWorkArea(prefs.miniMonitorRect, monitor.rcWork, minW, minH)
                : ComputeDefaultMiniMonitorRect(monitor.rcWork, currentDpi, CurrentLockedAspectRatio());
            SetWindowPos(window, HWND_TOPMOST, target.left, target.top,
                         target.right - target.left, target.bottom - target.top,
                         SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtrW(window, GWL_STYLE, static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | visibleBit));
            ApplyDwmAttributes(window, false);
            SetWindowPlacement(window, &windowedPlacement);
            SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        }
        PushOverlaySnapshot(window);
    }

    void ToggleMute(HWND window) {
        prefs.muted = !prefs.muted;
        SyncAudioState();
        PersistPreferencesNow(window);
        ShowBarAndCursor(window);
        PushOverlaySnapshot(window);
    }

    void AdjustVolume(HWND window, float delta) {
        prefs.volume = std::clamp(prefs.volume + delta, 0.0f, 1.0f);
        if (delta > 0.0f && prefs.muted) {
            prefs.muted = false;
        }
        SyncAudioState();
        PersistPreferencesNow(window);
        ShowBarAndCursor(window);
        PushOverlaySnapshot(window);
    }

    void ToggleHud(HWND window) {
        prefs.hudVisible = !prefs.hudVisible;
        UpdateHudTimerState(window);
        PersistPreferencesNow(window);
        PushOverlaySnapshot(window);
    }

    void SetHD60SAudioInput(HWND window, HD60SAudioInput mode) {
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        if (!capture || !diag.analogAudioSupported) {
            return;
        }
        if (capture->SetAudioInput(mode)) {
            prefs.hd60sAudioInput = (mode == HD60SAudioInput::Analog35mm) ? 1u : 0u;
            PersistPreferencesNow(window);
            std::fwprintf(stderr, L"Entrada de audio HD60 S: %ls\n", HD60SAudioInputLabel(mode));
            ShowBarAndCursor(window);
            PushOverlaySnapshot(window);
        } else {
            std::fwprintf(stderr, L"No se pudo cambiar la entrada de audio HD60 S a %ls.\n",
                          HD60SAudioInputLabel(mode));
        }
    }

    void ToggleHD60SAudioInput(HWND window) {
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        if (!capture || !diag.analogAudioSupported) {
            return;
        }
        const HD60SAudioInput next = (diag.activeAudioInput == HD60SAudioInput::Analog35mm)
            ? HD60SAudioInput::Hdmi
            : HD60SAudioInput::Analog35mm;
        SetHD60SAudioInput(window, next);
    }

    void ShowWinUsbGuideDialog(HWND window) {
        const auto diag = capture ? capture->GetUsbDiagnostics() : QueryHD60SUsbDiagnostics();
        wchar_t deviceSummary[320]{};
        if (diag.connected) {
            std::swprintf(
                deviceSummary, 320,
                L"Dispositivo detectado: VID 0x%04X · PID 0x%04X (%ls)\n"
                L"Controlador actual en Windows: %ls · Arquitectura compilada: %ls",
                diag.vendorId,
                diag.productId,
                HD60SGenerationLabel(diag.generation),
                diag.driverService.empty() ? L"desconocido" : diag.driverService.c_str(),
                IsArm64CompileTarget() ? L"Windows 11 ARM64" : L"Windows 11 x64");
        } else {
            std::swprintf(
                deviceSummary, 320,
                L"Dispositivo detectado: HD60 S no conectada actualmente\n"
                L"Arquitectura compilada: %ls",
                IsArm64CompileTarget() ? L"Windows 11 ARM64" : L"Windows 11 x64");
        }

        wchar_t msg[3072]{};
        std::swprintf(
            msg, 3072,
            L"Modo WinUSB en espacio de usuario (resiliencia y Windows 11 ARM64)\n\n"
            L"%ls\n\n"
            L"⚠ AVISO IMPORTANTE (Windows 11 x64):\n"
            L"  • Sustituir el controlador oficial CY3014.X64.SYS por WinUSB mediante Zadig\n"
            L"    hará que OBS Studio y Elgato 4K Capture Utility dejen de detectar la HD60 S\n"
            L"    hasta que restaures el controlador original.\n"
            L"  • Requiere permisos de Administrador y Windows Update puede restaurar el\n"
            L"    controlador oficial tras actualizaciones del sistema.\n\n"
            L"Cómo instalar WinUSB con Zadig (https://zadig.akeo.ie/):\n"
            L"  1. Descarga y ejecuta Zadig como Administrador.\n"
            L"  2. Menú Options → marca «List All Devices».\n"
            L"  3. Selecciona «Game Capture HD60 S» verificando USB ID: VID 0FD9\n"
            L"     (PID 004F, 005E, 0074 en Gen 1 o PID 0076 en Gen 2).\n"
            L"  4. En el selector de controlador destino elige «WinUSB» (NO libusbK).\n"
            L"  5. Pulsa «Replace Driver» y espera a que ReCapture reconecte la tarjeta.\n\n"
            L"Cómo restaurar el controlador oficial CY3014.X64.SYS:\n"
            L"  1. Abre el Administrador de dispositivos → «Dispositivos de bus serie universal».\n"
            L"  2. Clic derecho en «Game Capture HD60 S» → Desinstalar dispositivo\n"
            L"     (marca «Intentar quitar el controlador de este dispositivo»).\n"
            L"     Alternativa: Actualizar controlador → Examinar mi PC → Elegir de una lista →\n"
            L"     seleccionar «Game Capture HD60 S» (Elgato / CY3014.X64).\n"
            L"  3. Desconecta y reconecta el cable USB (o reinstala el paquete oficial de Elgato)\n"
            L"     y cambia ReCapture a «Automático» o «Controlador oficial (CY3014.X64)».",
            deviceSummary);

        menuTracking = true;
        KillTimer(window, uiHideTimer);
        MessageBoxW(window, msg, L"ReCapture — Guía WinUSB (Zadig) y restauración", MB_OK | MB_ICONINFORMATION);
        menuTracking = false;
        ArmUiHideTimer(window);
    }

    std::wstring BuildUsbDiagnosticsBlock() const {
        const auto diag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        const wchar_t* backendLabel = capture ? capture->BackendName() : L"Ninguno";
        if (!diag.connected || diag.productId == 0) {
            return std::wstring(L"Diagnóstico USB (HD60 S):\n  • Backend activo: ")
                + backendLabel
                + L"\n  • Estado: no detectada en el bus USB";
        }
        wchar_t usbBuf[1024]{};
        const wchar_t* speedAlert = diag.IsSpeedBelowSuperSpeed()
            ? L" ⚠️ ALERTA: enlace USB 2.0 (requiere USB 3.0 SuperSpeed)"
            : L"";
        const std::wstring serviceText = diag.driverService.empty() ? L"CY3014.X64" : diag.driverService;
        const std::wstring drvVerText = diag.driverVersion.empty() ? serviceText : (serviceText + L" (" + diag.driverVersion + L")");
        const wchar_t* audioInText = diag.analogAudioSupported
            ? HD60SAudioInputLabel(diag.activeAudioInput)
            : L"Audio HDMI (conmutador 3,5 mm no disponible)";
        if (capture && capture->IsWinUsbBackend()) {
            std::swprintf(
                usbBuf, 1024,
                L"Diagnóstico USB (HD60 S):\n"
                L"  • Backend activo: %ls\n"
                L"  • Dispositivo: VID 0x%04X · PID 0x%04X (%ls)\n"
                L"  • Velocidad USB: %ls%ls\n"
                L"  • Controlador / Puerto: %ls · Puerto %u\n"
                L"  • Entrada de audio: %ls\n"
                L"  • Transferencias / Errores USB: %llu / %llu\n"
                L"  • Estado del enlace: %ls",
                backendLabel,
                diag.vendorId,
                diag.productId,
                HD60SGenerationLabel(diag.generation),
                HD60SUsbSpeedLabel(diag.usbSpeed),
                speedAlert,
                drvVerText.c_str(),
                diag.portNumber,
                audioInText,
                static_cast<unsigned long long>(diag.usbTransferCount),
                static_cast<unsigned long long>(diag.usbErrorCount),
                LinkStateLabel());
        } else {
            std::swprintf(
                usbBuf, 1024,
                L"Diagnóstico USB (HD60 S):\n"
                L"  • Backend activo: %ls\n"
                L"  • Dispositivo: VID 0x%04X · PID 0x%04X (%ls)\n"
                L"  • Velocidad USB: %ls%ls\n"
                L"  • Controlador / Puerto: %ls · Puerto %u\n"
                L"  • Entrada de audio: %ls\n"
                L"  • Estado del enlace: %ls",
                backendLabel,
                diag.vendorId,
                diag.productId,
                HD60SGenerationLabel(diag.generation),
                HD60SUsbSpeedLabel(diag.usbSpeed),
                speedAlert,
                drvVerText.c_str(),
                diag.portNumber,
                audioInText,
                LinkStateLabel());
        }
        return usbBuf;
    }

    void ShowInfoDialog(HWND window) {
        const auto stats = renderer.GetStats();
        const auto fmt = mailbox.CurrentFormat();
        const auto audioStatus = audioController.GetStatus();
        const double fps = fmt.frameTime > 0 ? 10000000.0 / static_cast<double>(fmt.frameTime) : 0.0;
        const int scalePct = MulDiv(100, static_cast<int>(currentDpi), 96);
        const double audioPeriodMs = (audioStatus.initialized && audioStatus.sampleRate > 0)
            ? (1000.0 * static_cast<double>(audioStatus.enginePeriodFrames)
               / static_cast<double>(audioStatus.sampleRate))
            : 0.0;
        const wchar_t* audioModeLabel = audioStatus.exclusiveActive
            ? L"Exclusivo WASAPI"
            : (audioStatus.usingLowLatencyShared ? L"IAudioClient3 baja latencia" : L"Compartido WASAPI");
        const wchar_t* audioQueueLabel = audioStatus.usingRtwq
            ? L"Real-Time Work Queue"
            : L"MMCSS Pro Audio";
        const std::wstring usbBlock = BuildUsbDiagnosticsBlock();

        wchar_t msg[2560]{};
        std::swprintf(
            msg, 2560,
            L"ReCapture v2.0.0 — Visor HDMI de baja latencia (Windows 11)\n\n"
            L"%ls\n\n"
            L"Señal: %dx%d · %.2f fps\n"
            L"Presentación: DXGI FlipDiscard (%ls), Latencia=1, Búferes=%u%ls\n"
            L"Latencia media / máx: %.2f ms / %.2f ms (descartes: %llu)\n"
            L"Audio WASAPI: %ls (%ls, %.2f ms, %u Hz %u ch · %ls)\n"
            L"Escala HiDPI (PerMonitorV2): %u DPI (%d %%)\n"
            L"Relación de aspecto: %ls\n\n"
            L"Atajos:\n"
            L"  • Ctrl+F / F11 / Doble clic: Pantalla completa sin bordes\n"
            L"  • Ctrl+T: Minimonitor flotante sin bordes (Always-on-Top)\n"
            L"  • Ctrl+Shift+T: Activar/salir de clic transparente (%u %%)\n"
            L"  • M / Ctrl+↑ / Ctrl+↓: Silenciar y ajustar volumen\n"
            L"  • Ctrl+I: HUD técnico en vivo\n"
            L"  • Ctrl+B: Ocultar/mostrar barra flotante y cursor\n"
            L"  • Ctrl+Shift+V: Alternar ALLOW_TEARING (VRR fullscreen)\n"
            L"  • Clic derecho: Entrada HDMI/3,5 mm, salida de audio, aspecto y opciones",
            usbBlock.c_str(),
            stats.currentWidth > 0 ? stats.currentWidth : fmt.width,
            stats.currentHeight > 0 ? stats.currentHeight : fmt.height,
            fps,
            stats.usingCompositionSwapChain ? L"DirectComposition" : L"HWND directo",
            stats.bufferCount,
            stats.tearingActive ? L" · VRR ALLOW_TEARING" : L"",
            stats.avgLatencyMs,
            stats.maxLatencyMs,
            static_cast<unsigned long long>(mailbox.DroppedFrames()),
            audioController.ActiveDeviceName().c_str(),
            audioModeLabel,
            audioPeriodMs,
            audioStatus.sampleRate,
            audioStatus.channels,
            audioQueueLabel,
            currentDpi,
            scalePct,
            AspectRatioModeLabel(prefs.aspectRatioMode),
            prefs.clickThroughOpacityPercent);

        const auto diagForIcon = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        const UINT iconFlag = diagForIcon.IsSpeedBelowSuperSpeed()
            ? MB_ICONWARNING
            : MB_ICONINFORMATION;
        menuTracking = true;
        KillTimer(window, uiHideTimer);
        MessageBoxW(window, msg, L"ReCapture — Información y atajos", MB_OK | iconFlag);
        menuTracking = false;
        ArmUiHideTimer(window);
    }

    void AppendAudioMenuItems(HMENU menu, const std::vector<AudioOutputDeviceInfo>& devices) const {
        const std::wstring selectedId = audioController.SelectedDeviceId();
        const size_t maxEntries = (std::min<size_t>)(devices.size(), 200);
        for (size_t i = 0; i < maxEntries; ++i) {
            UINT flags = MF_STRING;
            if (devices[i].id == selectedId || (selectedId.empty() && devices[i].isDefault)) {
                flags |= MF_CHECKED;
            }
            AppendMenuW(menu, flags, kMenuAudioDeviceBase + static_cast<UINT>(i), devices[i].name.c_str());
        }
        if (audioController.IsUsingFallbackDevice()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0,
                        L"Dispositivo fijado desconectado (usando predeterminado)");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (audioController.IsExclusiveModeEnabled() ? MF_CHECKED : 0),
                    kMenuAudioExclusive, L"Modo exclusivo WASAPI (avanzado)");
    }

    bool HandleAudioMenuCommand(HWND window, UINT cmd, const std::vector<AudioOutputDeviceInfo>& devices) {
        if (cmd == kMenuAudioExclusive) {
            const bool next = !audioController.IsExclusiveModeEnabled();
            if (audioController.SetExclusiveMode(next)) {
                prefs.audioExclusiveMode = next;
                PersistPreferencesNow(window);
            }
            return true;
        }
        const size_t maxEntries = (std::min<size_t>)(devices.size(), 200);
        if (cmd >= kMenuAudioDeviceBase && cmd < kMenuAudioDeviceBase + maxEntries) {
            const auto& chosen = devices[cmd - kMenuAudioDeviceBase];
            if (audioController.SelectDevice(chosen.id)) {
                prefs.audioOutputDeviceId = chosen.id;
                PersistPreferencesNow(window);
            }
            return true;
        }
        return false;
    }

    void ShowAudioOutputPopup(HWND window, const OverlayLayout& layout) {
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }
        const auto devices = audioController.ListOutputDevices();
        AppendAudioMenuItems(menu, devices);

        POINT pt{
            static_cast<LONG>(layout.barWindowRect.left + layout.audioOutputBtn.left),
            layout.barWindowRect.top,
        };
        ClientToScreen(window, &pt);

        menuTracking = true;
        KillTimer(window, uiHideTimer);
        const UINT cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD,
                                          pt.x, pt.y, window, nullptr);
        menuTracking = false;
        DestroyMenu(menu);

        HandleAudioMenuCommand(window, cmd, devices);
        ArmUiHideTimer(window);
        PushOverlaySnapshot(window);
    }

    void ShowContextMenu(HWND window, int screenX, int screenY) {
        HMENU menu = CreatePopupMenu();
        HMENU aspectMenu = CreatePopupMenu();
        HMENU opacityMenu = CreatePopupMenu();
        HMENU audioMenu = CreatePopupMenu();
        HMENU audioInputMenu = CreatePopupMenu();
        HMENU backendMenu = CreatePopupMenu();
        if (!menu || !aspectMenu || !opacityMenu || !audioMenu || !audioInputMenu || !backendMenu) {
            if (menu) DestroyMenu(menu);
            if (aspectMenu) DestroyMenu(aspectMenu);
            if (opacityMenu) DestroyMenu(opacityMenu);
            if (audioMenu) DestroyMenu(audioMenu);
            if (audioInputMenu) DestroyMenu(audioInputMenu);
            if (backendMenu) DestroyMenu(backendMenu);
            return;
        }

        AppendMenuW(menu, MF_STRING | (miniMonitorActive ? MF_CHECKED : 0),
                    kMenuMiniMonitor, L"Minimonitor flotante Always-on-Top\tCtrl+T");
        AppendMenuW(menu, MF_STRING | (isFullscreen ? MF_CHECKED : 0),
                    kMenuFullscreen, L"Pantalla completa\tCtrl+F / F11");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        constexpr AspectRatioMode kModes[] = {
            AspectRatioMode::Auto,
            AspectRatioMode::Ratio16x9,
            AspectRatioMode::Ratio4x3,
            AspectRatioMode::Ratio16x10,
            AspectRatioMode::Ratio21x9,
            AspectRatioMode::Free,
        };
        for (const auto mode : kModes) {
            AppendMenuW(aspectMenu, MF_STRING | (prefs.aspectRatioMode == mode ? MF_CHECKED : 0),
                        kMenuAspectBase + static_cast<UINT>(mode), AspectRatioModeLabel(mode));
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(aspectMenu), L"Relación de aspecto");

        const auto audioDevices = audioController.ListOutputDevices();
        AppendAudioMenuItems(audioMenu, audioDevices);
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(audioMenu), L"Salida de audio");

        const auto usbDiag = capture ? capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        const bool inputSupported = usbDiag.analogAudioSupported;
        const bool analogActive = inputSupported
            && (usbDiag.activeAudioInput == HD60SAudioInput::Analog35mm);
        AppendMenuW(audioInputMenu,
                    MF_STRING | (!analogActive ? MF_CHECKED : 0) | (inputSupported ? 0 : MF_GRAYED),
                    kMenuAudioInputHdmi, L"Audio HDMI");
        AppendMenuW(audioInputMenu,
                    MF_STRING | (analogActive ? MF_CHECKED : 0) | (inputSupported ? 0 : MF_GRAYED),
                    kMenuAudioInputAnalog, L"Entrada analógica 3,5 mm (Chat Link)");
        if (!inputSupported) {
            AppendMenuW(audioInputMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(audioInputMenu, MF_STRING | MF_GRAYED, 0,
                        L"Conmutación no confirmada por el controlador actual");
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(audioInputMenu), L"Entrada de audio (HD60 S)");

        const auto activePref = EffectiveBackendPreference();
        const bool bulkActive = EffectiveWinUsbBulk();
        AppendMenuW(backendMenu,
                    MF_STRING | (activePref == CaptureBackendPreference::Auto ? MF_CHECKED : 0),
                    kMenuBackendAuto, L"Automático (oficial en x64 / WinUSB en ARM64)");
        AppendMenuW(backendMenu,
                    MF_STRING | (activePref == CaptureBackendPreference::DirectShow ? MF_CHECKED : 0),
                    kMenuBackendDirectShow, L"Controlador oficial Elgato (CY3014.X64 — DirectShow)");
        AppendMenuW(backendMenu,
                    MF_STRING | (activePref == CaptureBackendPreference::WinUsb ? MF_CHECKED : 0),
                    kMenuBackendWinUsb, L"WinUSB en espacio de usuario (ARM64 / resiliencia)");
        AppendMenuW(backendMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(backendMenu,
                    MF_STRING | (!bulkActive ? MF_CHECKED : 0),
                    kMenuWinUsbTransportIsoc, L"Transporte WinUSB: Isócrono (alt 2)");
        AppendMenuW(backendMenu,
                    MF_STRING | (bulkActive ? MF_CHECKED : 0),
                    kMenuWinUsbTransportBulk, L"Transporte WinUSB: Bulk (alt 4, corrección de errores)");
        AppendMenuW(backendMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(backendMenu, MF_STRING, kMenuWinUsbGuide,
                    L"Guía de instalación WinUSB (Zadig) y restauración de CY3014.X64…");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(backendMenu), L"Backend HD60 S (avanzado)");

        AppendMenuW(menu, MF_STRING | (prefs.muted ? MF_CHECKED : 0), kMenuMute, L"Silenciar audio\tM");
        AppendMenuW(menu, MF_STRING | (prefs.hudVisible ? MF_CHECKED : 0), kMenuHud, L"HUD técnico\tCtrl+I");
        AppendMenuW(menu, MF_STRING | (!barVisible ? MF_CHECKED : 0),
                    kMenuToggleBar, L"Ocultar barra y cursor\tCtrl+B");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(menu, MF_STRING | (clickThroughActive ? MF_CHECKED : 0),
                    kMenuClickThrough, L"Clic transparente\tCtrl+Shift+T");
        constexpr uint32_t kOpacities[] = {100, 85, 70, 55, 40};
        for (const uint32_t pct : kOpacities) {
            wchar_t label[32]{};
            std::swprintf(label, 32, L"%u %%", pct);
            AppendMenuW(opacityMenu, MF_STRING | (prefs.clickThroughOpacityPercent == pct ? MF_CHECKED : 0),
                        kMenuOpacityBase + pct, label);
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(opacityMenu), L"Opacidad clic transparente");

        const auto stats = renderer.GetStats();
        AppendMenuW(menu, MF_STRING | (stats.tearingRequested ? MF_CHECKED : 0) | (stats.tearingSupported ? 0 : MF_GRAYED),
                    kMenuAllowTearing, L"Baja latencia VRR (ALLOW_TEARING fullscreen)\tCtrl+Shift+V");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kMenuInfo, L"Información y atajos…");

        menuTracking = true;
        KillTimer(window, uiHideTimer);
        const UINT cmd = TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD,
                                          screenX, screenY, window, nullptr);
        menuTracking = false;
        DestroyMenu(menu);

        if (cmd == kMenuMiniMonitor) {
            ToggleMiniMonitor(window);
        } else if (cmd == kMenuFullscreen) {
            ToggleFullscreen(window);
        } else if (cmd == kMenuHud) {
            ToggleHud(window);
        } else if (cmd == kMenuToggleBar) {
            if (barVisible) HideBarAndCursor(window);
            else ShowBarAndCursor(window);
        } else if (cmd == kMenuMute) {
            ToggleMute(window);
        } else if (cmd == kMenuClickThrough) {
            if (clickThroughActive) DisableClickThrough(window);
            else EnableClickThrough(window);
        } else if (cmd == kMenuAllowTearing) {
            renderer.ToggleAllowTearing();
            PushOverlaySnapshot(window);
        } else if (cmd == kMenuInfo) {
            ShowInfoDialog(window);
        } else if (cmd == kMenuAudioInputHdmi) {
            SetHD60SAudioInput(window, HD60SAudioInput::Hdmi);
        } else if (cmd == kMenuAudioInputAnalog) {
            SetHD60SAudioInput(window, HD60SAudioInput::Analog35mm);
        } else if (cmd == kMenuBackendAuto) {
            SwitchCaptureBackend(window, CaptureBackendPreference::Auto, EffectiveWinUsbBulk());
        } else if (cmd == kMenuBackendDirectShow) {
            SwitchCaptureBackend(window, CaptureBackendPreference::DirectShow, EffectiveWinUsbBulk());
        } else if (cmd == kMenuBackendWinUsb) {
            const auto currentDiag = capture ? capture->GetUsbDiagnostics() : QueryHD60SUsbDiagnostics();
            bool proceed = true;
            if (currentDiag.connected && !currentDiag.isWinUsbDriver) {
                menuTracking = true;
                const int answer = MessageBoxW(
                    window,
                    L"El modo WinUSB en espacio de usuario requiere que la HD60 S (VID 0x0FD9) utilice "
                    L"el controlador WinUSB en lugar del controlador oficial CY3014.X64.SYS.\n\n"
                    L"⚠ Aviso: sustituir el controlador mediante Zadig ocultará temporalmente la capturadora "
                    L"en OBS Studio y 4K Capture Utility hasta restaurar CY3014.X64.\n\n"
                    L"¿Deseas activar el modo WinUSB ahora y consultar la guía paso a paso?",
                    L"ReCapture — Activar modo WinUSB",
                    MB_YESNO | MB_ICONWARNING);
                menuTracking = false;
                proceed = (answer == IDYES);
            }
            if (proceed) {
                SwitchCaptureBackend(window, CaptureBackendPreference::WinUsb, EffectiveWinUsbBulk());
                if (state == ViewerState::WinUsbDriverRequired) {
                    ShowWinUsbGuideDialog(window);
                }
            }
        } else if (cmd == kMenuWinUsbTransportIsoc || cmd == kMenuWinUsbTransportBulk) {
            const bool nextBulk = (cmd == kMenuWinUsbTransportBulk);
            if (nextBulk != EffectiveWinUsbBulk()) {
                cliBulkOverride = false;
                prefs.winUsbBulkTransport = nextBulk;
                PersistPreferencesNow(window);
                if (capture && capture->IsWinUsbBackend()) {
                    SwitchCaptureBackend(window, EffectiveBackendPreference(), nextBulk);
                } else {
                    PushOverlaySnapshot(window);
                }
            }
        } else if (cmd == kMenuWinUsbGuide) {
            ShowWinUsbGuideDialog(window);
        } else if (HandleAudioMenuCommand(window, cmd, audioDevices)) {
            PushOverlaySnapshot(window);
        } else if (cmd >= kMenuAspectBase && cmd <= kMenuAspectBase + static_cast<UINT>(AspectRatioMode::Free)) {
            prefs.aspectRatioMode = static_cast<AspectRatioMode>(cmd - kMenuAspectBase);
            SnapWindowToAspectRatio(window);
            PersistPreferencesNow(window);
        } else if (cmd >= kMenuOpacityBase + kMinClickThroughOpacityPercent
                   && cmd <= kMenuOpacityBase + kMaxClickThroughOpacityPercent) {
            prefs.clickThroughOpacityPercent = cmd - kMenuOpacityBase;
            if (clickThroughActive) {
                renderer.SetWindowOpacity(static_cast<float>(prefs.clickThroughOpacityPercent) / 100.0f);
            }
            PersistPreferencesNow(window);
        }
        ArmUiHideTimer(window);
    }

    void ExecuteBarButton(HWND window, OverlayControlId control, const OverlayLayout& layout) {
        switch (control) {
        case OverlayControlId::Mute:
            ToggleMute(window);
            break;
        case OverlayControlId::AudioOutput:
            ShowAudioOutputPopup(window, layout);
            break;
        case OverlayControlId::AudioInput:
            ToggleHD60SAudioInput(window);
            break;
        case OverlayControlId::PinMiniMonitor:
            ToggleMiniMonitor(window);
            break;
        case OverlayControlId::ToggleHud:
            ToggleHud(window);
            break;
        case OverlayControlId::Info:
            ShowInfoDialog(window);
            break;
        case OverlayControlId::Fullscreen:
            ToggleFullscreen(window);
            break;
        case OverlayControlId::None:
        case OverlayControlId::VolumeSlider:
            break;
        }
    }
};

void RegisterHotPlugNotifications(HWND window, App& app) {
    DEV_BROADCAST_DEVICEINTERFACE_W usbFilter{};
    usbFilter.dbcc_size = sizeof(usbFilter);
    usbFilter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    usbFilter.dbcc_classguid = kGuidDevInterfaceUsbDevice;
    app.usbNotifyHandle = RegisterDeviceNotificationW(window, &usbFilter, DEVICE_NOTIFY_WINDOW_HANDLE);

    DEV_BROADCAST_DEVICEINTERFACE_W captureFilter{};
    captureFilter.dbcc_size = sizeof(captureFilter);
    captureFilter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    captureFilter.dbcc_classguid = kGuidKsCategoryCapture;
    app.captureNotifyHandle = RegisterDeviceNotificationW(window, &captureFilter, DEVICE_NOTIFY_WINDOW_HANDLE);
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!app) {
        return DefWindowProcW(window, message, wParam, lParam);
    }

    switch (message) {
    case WM_NCCALCSIZE:
        if (wParam == TRUE && app->miniMonitorActive && !app->isFullscreen) {
            return 0;
        }
        break;
    case WM_NCHITTEST:
        if (app->miniMonitorActive && !app->isFullscreen && !app->clickThroughActive && !IsZoomed(window)) {
            const POINT pt{
                static_cast<int>(static_cast<short>(LOWORD(lParam))),
                static_cast<int>(static_cast<short>(HIWORD(lParam))),
            };
            RECT wr{};
            if (GetWindowRect(window, &wr)) {
                const int edge = ScaleForDpi(8, app->currentDpi);
                const int corner = ScaleForDpi(14, app->currentDpi);
                const bool nearLeft = pt.x < wr.left + edge;
                const bool nearRight = pt.x >= wr.right - edge;
                const bool nearTop = pt.y < wr.top + edge;
                const bool nearBottom = pt.y >= wr.bottom - edge;

                const bool cornerLeft = pt.x < wr.left + corner;
                const bool cornerRight = pt.x >= wr.right - corner;
                const bool cornerTop = pt.y < wr.top + corner;
                const bool cornerBottom = pt.y >= wr.bottom - corner;

                if ((nearLeft && cornerTop) || (nearTop && cornerLeft)) return HTTOPLEFT;
                if ((nearRight && cornerTop) || (nearTop && cornerRight)) return HTTOPRIGHT;
                if ((nearLeft && cornerBottom) || (nearBottom && cornerLeft)) return HTBOTTOMLEFT;
                if ((nearRight && cornerBottom) || (nearBottom && cornerRight)) return HTBOTTOMRIGHT;
                if (nearLeft) return HTLEFT;
                if (nearRight) return HTRIGHT;
                if (nearTop) return HTTOP;
                if (nearBottom) return HTBOTTOM;
                return HTCLIENT;
            }
        }
        break;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
        int ncW = 0;
        int ncH = 0;
        ComputeNonClientInsets(style, exStyle, app->currentDpi, app->miniMonitorActive || app->isFullscreen, ncW, ncH);
        mmi->ptMinTrackSize.x = ScaleForDpi(kMinClientWidthDip, app->currentDpi) + ncW;
        mmi->ptMinTrackSize.y = ScaleForDpi(kMinClientHeightDip, app->currentDpi) + ncH;
        return 0;
    }
    case WM_GETDPISCALEDSIZE: {
        if (!app->isFullscreen && lParam) {
            const double aspect = app->CurrentLockedAspectRatio();
            if (aspect > 0.0) {
                RECT cur{};
                if (GetWindowRect(window, &cur)) {
                    const UINT newDpi = static_cast<UINT>(wParam);
                    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
                    const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
                    *reinterpret_cast<SIZE*>(lParam) = ComputeDpiScaledWindowSize(
                        cur, app->currentDpi, newDpi, style, exStyle, app->miniMonitorActive, aspect);
                    return TRUE;
                }
            }
        }
        break;
    }
    case WM_DPICHANGED: {
        app->currentDpi = HIWORD(wParam) > 0 ? HIWORD(wParam) : 96u;
        app->renderer.SetDpi(app->currentDpi);
        if (!app->isFullscreen && !IsZoomed(window) && lParam) {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(window, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        app->PushOverlaySnapshot(window);
        return 0;
    }
    case WM_SIZING: {
        if (!app->isFullscreen && lParam) {
            const double aspect = app->CurrentLockedAspectRatio();
            auto* wr = reinterpret_cast<RECT*>(lParam);
            const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE));
            const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE));
            int ncW = 0;
            int ncH = 0;
            ComputeNonClientInsets(style, exStyle, app->currentDpi, app->miniMonitorActive, ncW, ncH);
            const int minW = ScaleForDpi(kMinClientWidthDip, app->currentDpi);
            const int minH = ScaleForDpi(kMinClientHeightDip, app->currentDpi);
            EnforceAspectRatioOnSizing(wParam, *wr, ncW, ncH, minW, minH, aspect);
            return TRUE;
        }
        break;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && app->cursorHidden && !app->barVisible && !app->clickThroughActive) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: {
        if (app->clickThroughActive) {
            break;
        }
        const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)));

        if (app->dragPending) {
            const int dx = std::abs(x - app->dragStartPt.x);
            const int dy = std::abs(y - app->dragStartPt.y);
            if (dx >= GetSystemMetrics(SM_CXDRAG) || dy >= GetSystemMetrics(SM_CYDRAG)) {
                app->dragPending = false;
                ReleaseCapture();
                SendMessageW(window, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }
        }

        if (!app->mouseTracking) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = window;
            TrackMouseEvent(&tme);
            app->mouseTracking = true;
        }

        const auto usbDiagLayout = app->capture ? app->capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        const OverlayLayout layout = ComputeOverlayLayout(
            app->clientWidth, app->clientHeight, app->currentDpi, app->prefs.hudVisible,
            usbDiagLayout.analogAudioSupported,
            usbDiagLayout.IsSpeedBelowSuperSpeed());
        if (app->draggingSlider) {
            app->prefs.volume = SliderValueFromClientX(layout, x);
            if (app->prefs.volume > 0.001f && app->prefs.muted) {
                app->prefs.muted = false;
            }
            app->SyncAudioState();
            app->ArmUiHideTimer(window);
            app->PushOverlaySnapshot(window);
            return 0;
        }

        if (x != app->lastMousePt.x || y != app->lastMousePt.y) {
            app->lastMousePt = POINT{x, y};
            app->ShowBarAndCursor(window);
        }

        if (app->barVisible) {
            const OverlayControlId hit = HitTestFloatingBar(layout, x, y);
            if (hit != app->hoveredControl) {
                app->hoveredControl = hit;
                app->PushOverlaySnapshot(window);
            }
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        app->mouseTracking = false;
        if (app->hoveredControl != OverlayControlId::None) {
            app->hoveredControl = OverlayControlId::None;
            app->PushOverlaySnapshot(window);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        if (app->clickThroughActive) {
            break;
        }
        const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        app->ShowBarAndCursor(window);
        const auto usbDiagLayout = app->capture ? app->capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
        const OverlayLayout layout = ComputeOverlayLayout(
            app->clientWidth, app->clientHeight, app->currentDpi, app->prefs.hudVisible,
            usbDiagLayout.analogAudioSupported,
            usbDiagLayout.IsSpeedBelowSuperSpeed());
        const OverlayControlId hit = HitTestFloatingBar(layout, x, y);
        if (hit == OverlayControlId::VolumeSlider) {
            app->draggingSlider = true;
            app->pressedControl = hit;
            app->prefs.volume = SliderValueFromClientX(layout, x);
            if (app->prefs.volume > 0.001f && app->prefs.muted) {
                app->prefs.muted = false;
            }
            app->SyncAudioState();
            SetCapture(window);
            app->PushOverlaySnapshot(window);
            return 0;
        }
        if (hit != OverlayControlId::None) {
            app->pressedControl = hit;
            SetCapture(window);
            app->PushOverlaySnapshot(window);
            return 0;
        }
        const bool insideBar = layout.barFits
            && x >= layout.barWindowRect.left && x < layout.barWindowRect.right
            && y >= layout.barWindowRect.top && y < layout.barWindowRect.bottom;
        if (!insideBar && !app->isFullscreen) {
            app->dragPending = true;
            app->dragStartPt = POINT{x, y};
            SetCapture(window);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        if (app->dragPending) {
            app->dragPending = false;
            if (GetCapture() == window) {
                ReleaseCapture();
            }
        }
        if (app->draggingSlider) {
            app->draggingSlider = false;
            app->pressedControl = OverlayControlId::None;
            if (GetCapture() == window) {
                ReleaseCapture();
            }
            app->PersistPreferencesNow(window);
            app->ArmUiHideTimer(window);
            app->PushOverlaySnapshot(window);
            return 0;
        }
        if (app->pressedControl != OverlayControlId::None) {
            const OverlayControlId pressed = app->pressedControl;
            app->pressedControl = OverlayControlId::None;
            if (GetCapture() == window) {
                ReleaseCapture();
            }
            const auto usbDiagUp = app->capture ? app->capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
            const OverlayLayout layout = ComputeOverlayLayout(
                app->clientWidth, app->clientHeight, app->currentDpi, app->prefs.hudVisible,
                usbDiagUp.analogAudioSupported,
                usbDiagUp.IsSpeedBelowSuperSpeed());
            const OverlayControlId hit = HitTestFloatingBar(layout, x, y);
            app->PushOverlaySnapshot(window);
            if (hit == pressed) {
                app->ExecuteBarButton(window, pressed, layout);
            }
            return 0;
        }
        break;
    }
    case WM_CAPTURECHANGED:
        app->dragPending = false;
        app->draggingSlider = false;
        app->pressedControl = OverlayControlId::None;
        break;
    case WM_LBUTTONDBLCLK: {
        const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        if (app->barVisible) {
            const auto usbDiagUp = app->capture ? app->capture->GetUsbDiagnostics() : HD60SUsbDiagnostics{};
            const OverlayLayout layout = ComputeOverlayLayout(
                app->clientWidth, app->clientHeight, app->currentDpi, app->prefs.hudVisible,
                usbDiagUp.analogAudioSupported,
                usbDiagUp.IsSpeedBelowSuperSpeed());
            if (layout.barFits && x >= layout.barWindowRect.left && x < layout.barWindowRect.right
                && y >= layout.barWindowRect.top && y < layout.barWindowRect.bottom) {
                return 0;
            }
        }
        app->ToggleFullscreen(window);
        return 0;
    }
    case WM_RBUTTONUP: {
        if (!app->clickThroughActive) {
            POINT pt{
                static_cast<int>(static_cast<short>(LOWORD(lParam))),
                static_cast<int>(static_cast<short>(HIWORD(lParam))),
            };
            ClientToScreen(window, &pt);
            app->ShowContextMenu(window, pt.x, pt.y);
        }
        return 0;
    }
    case WM_HOTKEY:
        if (wParam == kClickThroughHotkeyId && app->clickThroughActive) {
            app->DisableClickThrough(window);
            return 0;
        }
        break;
    case trayIconMessage:
        if (lParam == WM_LBUTTONUP || lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            app->DisableClickThrough(window);
        }
        return 0;
    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool repeat = (lParam & (1L << 30)) != 0;

        if (wParam == 'F' && ctrl && !repeat) {
            app->ToggleFullscreen(window);
            return 0;
        }
        if (wParam == VK_F11 && !repeat) {
            app->ToggleFullscreen(window);
            return 0;
        }
        if (wParam == 'T' && ctrl && shift && !repeat) {
            if (app->clickThroughActive) app->DisableClickThrough(window);
            else app->EnableClickThrough(window);
            return 0;
        }
        if (wParam == 'T' && ctrl && !shift && !repeat) {
            app->ToggleMiniMonitor(window);
            return 0;
        }
        if (wParam == 'M' && !ctrl && !repeat) {
            app->ToggleMute(window);
            return 0;
        }
        if (wParam == VK_UP && ctrl) {
            app->AdjustVolume(window, 0.05f);
            return 0;
        }
        if (wParam == VK_DOWN && ctrl) {
            app->AdjustVolume(window, -0.05f);
            return 0;
        }
        if (wParam == 'I' && ctrl && !repeat) {
            app->ToggleHud(window);
            return 0;
        }
        if (wParam == 'B' && ctrl && !repeat) {
            if (app->barVisible) app->HideBarAndCursor(window);
            else app->ShowBarAndCursor(window);
            return 0;
        }
        if (wParam == 'V' && ctrl && shift && !repeat) {
            const bool enabled = app->renderer.ToggleAllowTearing();
            std::fwprintf(stderr, L"Modo ALLOW_TEARING (VRR fullscreen): %ls\n",
                          enabled ? L"activado" : L"desactivado");
            if (app->prefs.hudVisible) {
                app->PushOverlaySnapshot(window);
            }
            return 0;
        }
        if (wParam == VK_ESCAPE && app->isFullscreen) {
            app->ToggleFullscreen(window);
            return 0;
        }
        break;
    }
    case WM_SIZE: {
        const uint32_t w = LOWORD(lParam);
        const uint32_t h = HIWORD(lParam);
        const bool minimized = (wParam == SIZE_MINIMIZED) || w == 0 || h == 0;
        const bool wasMinimized = app->windowMinimized;
        app->windowMinimized = minimized;
        app->clientWidth = w;
        app->clientHeight = h;
        app->renderer.SetWindowSize(w, h, minimized);
        if (wasMinimized && !minimized) {
            app->renderer.RearmFrameActivityNotification();
        }
        app->EvaluatePowerState(window, minimized ? L"ventana minimizada" : L"ventana restaurada");
        return 0;
    }
    case WM_EXITSIZEMOVE:
        app->PersistPreferencesNow(window);
        break;
    case WM_SHOWWINDOW: {
        app->windowHidden = (wParam == FALSE);
        if (!app->windowHidden) {
            app->renderer.RearmFrameActivityNotification();
        }
        app->EvaluatePowerState(window, app->windowHidden ? L"ventana oculta" : L"ventana visible");
        break;
    }
    case frameActivityMessage:
        app->EvaluatePowerState(window, L"fotograma valido");
        return 0;
    case formatChangedMessage: {
        const auto fmt = app->mailbox.CurrentFormat();
        if (fmt.width > 0 && fmt.height > 0) {
            const double fps = fmt.frameTime > 0 ? 10000000.0 / static_cast<double>(fmt.frameTime) : 0.0;
            std::fwprintf(stderr,
                          L"Formato HDMI activo: %dx%d (%.2f fps, aspecto %d:%d, cambios=%llu)\n",
                          fmt.width,
                          fmt.height,
                          fps,
                          fmt.aspectNum,
                          fmt.aspectDen,
                          static_cast<unsigned long long>(app->mailbox.FormatChanges()));
            if (app->prefs.aspectRatioMode == AspectRatioMode::Auto) {
                app->SnapWindowToAspectRatio(window);
            }
            if (app->prefs.hudVisible) {
                app->PushOverlaySnapshot(window);
            }
        }
        return 0;
    }
    case audioStateChangedMessage:
        app->PushOverlaySnapshot(window);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        ValidateRect(window, nullptr);
        return 0;
    case graphMessage:
    case backendStateMessage: {
        if (app->connecting || !app->capture) {
            return 0;
        }
        CaptureSignalState disconnectReason = ViewerState::Missing;
        if (app->capture->HandleBackendMessage(message, disconnectReason)) {
            app->Disconnect(window, disconnectReason);
        }
        return 0;
    }
    case WM_DEVICECHANGE:
        if (app->connecting || !app->capture) {
            break;
        }
        if (wParam == DBT_DEVICEREMOVECOMPLETE) {
            if (app->capture->IsRunning() && !app->capture->IsDevicePresent()) {
                app->Disconnect(window, ViewerState::Missing);
            } else {
                app->RefreshUsbDiagnostics(window);
            }
        } else if (wParam == DBT_DEVICEARRIVAL) {
            app->RefreshUsbDiagnostics(window);
            if (!app->capture->IsRunning() && (app->probe.durationMs == 0 || app->probe.keepWindow)) {
                SetTimer(window, hotplugReconnectTimer, hotplugDebounceMs, nullptr);
            }
        } else if (wParam == DBT_DEVNODES_CHANGED) {
            if (app->capture->IsRunning()) {
                if (!app->capture->IsDevicePresent()) {
                    app->Disconnect(window, ViewerState::Missing);
                } else {
                    app->RefreshUsbDiagnostics(window);
                }
            } else {
                app->RefreshUsbDiagnostics(window);
                if (app->probe.durationMs == 0 || app->probe.keepWindow) {
                    SetTimer(window, hotplugReconnectTimer, hotplugDebounceMs, nullptr);
                }
            }
        }
        break;
    case WM_TIMER:
        if (wParam == probeTimer) {
            if (app->capture) {
                app->probe.Tick(window, *app->capture, app->audioController, app->mailbox, app->renderer, app->power,
                                app->LinkStateLabel());
            }
            return 0;
        }
        if (wParam == hotplugReconnectTimer) {
            KillTimer(window, hotplugReconnectTimer);
            if (!app->connecting && (!app->capture || !app->capture->IsRunning())
                && (app->probe.durationMs == 0 || app->probe.keepWindow)) {
                app->Connect(window);
            }
            return 0;
        }
        if (wParam == captureTimer) {
            if (app->connecting) {
                return 0;
            }
            if (app->capture && app->capture->IsRunning()) {
                app->ReadSignal(window);
                app->EvaluatePowerState(window, L"verificacion periodica");
            } else if (app->probe.durationMs == 0 || app->probe.keepWindow) {
                app->Connect(window);
            }
            return 0;
        }
        if (wParam == powerReleaseTimer) {
            app->power.OnReleaseTimerFired(window, app->IsPowerEligible(window));
            return 0;
        }
        if (wParam == uiHideTimer) {
            if (!app->menuTracking && !app->draggingSlider && app->hoveredControl == OverlayControlId::None) {
                app->HideBarAndCursor(window);
            } else {
                app->ArmUiHideTimer(window);
            }
            return 0;
        }
        if (wParam == hudTimer) {
            if (app->prefs.hudVisible && !app->clickThroughActive) {
                const ULONGLONG now = GetTickCount64();
                const uint64_t frames = app->renderer.PresentedFrames();
                if (app->hudLastTickMs > 0 && now > app->hudLastTickMs && frames >= app->hudLastFrames) {
                    app->hudMeasuredFps = 1000.0 * static_cast<double>(frames - app->hudLastFrames)
                        / static_cast<double>(now - app->hudLastTickMs);
                }
                app->hudLastFrames = frames;
                app->hudLastTickMs = now;
                app->PushOverlaySnapshot(window);
            }
            return 0;
        }
        break;
    case WM_DESTROY:
        KillTimer(window, hotplugReconnectTimer);
        KillTimer(window, hudTimer);
        KillTimer(window, uiHideTimer);
        KillTimer(window, powerReleaseTimer);
        KillTimer(window, captureTimer);
        KillTimer(window, probeTimer);
        if (app->usbNotifyHandle) {
            UnregisterDeviceNotification(app->usbNotifyHandle);
            app->usbNotifyHandle = nullptr;
        }
        if (app->captureNotifyHandle) {
            UnregisterDeviceNotification(app->captureNotifyHandle);
            app->captureNotifyHandle = nullptr;
        }
        app->DisableClickThrough(window);
        app->PersistPreferencesNow(window);
        app->power.Shutdown(window);
        if (app->capture) {
            app->capture->Stop(app->audioController);
        }
        app->audioController.Shutdown();
        app->renderer.Stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int Run(UINT probeDuration,
        bool previewVideo,
        bool keepWindow,
        bool allowTearing,
        bool cliExclusiveAudio,
        bool hasCliBackendOverride,
        CaptureBackendPreference cliBackendOverride,
        bool cliBulkOverride) {
    auto app = std::make_unique<App>();
    const bool probe = probeDuration != 0;
    const bool interactive = !probe || keepWindow;
    app->probe.durationMs = probeDuration;
    app->probe.keepWindow = keepWindow;
    app->previewVideo = previewVideo;
    app->persistPreferences = interactive;
    app->hasCliBackendOverride = hasCliBackendOverride;
    app->cliBackendOverride = cliBackendOverride;
    app->cliBulkOverride = cliBulkOverride;
    if (interactive) {
        app->prefs = LoadViewerPreferences();
    } else {
        app->prefs = ViewerPreferences{};
        app->prefs.hudVisible = false;
    }
    app->capture = app->CreateSelectedBackend();
    const bool exclusiveAudio = cliExclusiveAudio || (interactive && app->prefs.audioExclusiveMode);

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DBLCLKS;
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instance;
    windowClass.hIcon = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_RECAPTURE), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_RECAPTURE), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"ReCaptureWindow";
    if (!RegisterClassExW(&windowClass)) {
        return 1;
    }

    const bool startMini = interactive && app->prefs.miniMonitorEnabled;
    app->miniMonitorActive = startMini;
    const DWORD initialStyle = startMini ? (WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX) : WS_OVERLAPPEDWINDOW;
    const HWND initialZOrder = startMini ? HWND_TOPMOST : HWND_NOTOPMOST;

    RECT initialRect{CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT + 976, CW_USEDEFAULT + 579};
    bool useExplicitRect = false;
    if (interactive) {
        if (startMini && app->prefs.hasMiniMonitorRect) {
            initialRect = app->prefs.miniMonitorRect;
            useExplicitRect = true;
        } else if (!startMini && app->prefs.hasStandardWindowRect) {
            initialRect = app->prefs.standardWindowRect;
            useExplicitRect = true;
        } else if (startMini) {
            POINT pt{};
            GetCursorPos(&pt);
            HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                initialRect = ComputeDefaultMiniMonitorRect(mi.rcWork, 96u, 16.0 / 9.0);
                useExplicitRect = true;
            }
        }
        if (useExplicitRect) {
            HMONITOR mon = MonitorFromRect(&initialRect, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                initialRect = ClampRectToWorkArea(initialRect, mi.rcWork, kMinClientWidthDip, kMinClientHeightDip);
            }
        }
    }

    const int initX = useExplicitRect ? initialRect.left : CW_USEDEFAULT;
    const int initY = useExplicitRect ? initialRect.top : CW_USEDEFAULT;
    const int initW = useExplicitRect ? (initialRect.right - initialRect.left) : 976;
    const int initH = useExplicitRect ? (initialRect.bottom - initialRect.top) : 579;

    HWND window = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, windowClass.lpszClassName, L"ReCapture",
                                  initialStyle,
                                  initX, initY, initW, initH,
                                  nullptr, nullptr, instance, app.get());
    if (!window) {
        return 1;
    }

    const UINT dpi = GetDpiForWindow(window);
    app->currentDpi = dpi > 0 ? dpi : 96u;
    ApplyDwmAttributes(window, false);
    if (startMini) {
        SetWindowPos(window, initialZOrder, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    RegisterHotPlugNotifications(window, *app);

    app->audioController.Initialize(
        window,
        audioStateChangedMessage,
        interactive ? app->prefs.audioOutputDeviceId : L"",
        exclusiveAudio);
    app->SyncAudioState();

    app->mailbox.SetFormatNotification(window, formatChangedMessage);
    app->renderer.SetFrameActivityNotification(frameActivityMessage);
    app->RefreshUsbDiagnostics(nullptr);
    app->renderer.SetStatusText(app->BuildStatusMessage(app->state).c_str());
    if (!app->renderer.Start(window, &app->mailbox, allowTearing)) {
        DestroyWindow(window);
        return 1;
    }
    app->renderer.SetDpi(app->currentDpi);
    app->UpdateHudTimerState(window);
    app->PushOverlaySnapshot(window);

    ShowWindow(window, probe && !keepWindow ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!app->Connect(window) && probe && !keepWindow) {
        DestroyWindow(window);
        return 1;
    }

    if (probe) {
        app->probe.started = GetTickCount64();
        if (!SetTimer(window, probeTimer, 1000, nullptr)) {
            DestroyWindow(window);
            return 1;
        }
    }

    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (IsWindow(window)) {
        DestroyWindow(window);
    }
    app->audioController.Shutdown();
    app->power.Shutdown(nullptr);
    return result < 0 ? 1 : static_cast<int>(message.wParam);
}

int RunFromArguments(int argc, wchar_t** argv) {
    UINT probeDuration = 0;
    bool previewVideo = true;
    bool keepWindow = false;
    bool allowTearing = false;
    bool cliExclusiveAudio = false;
    bool hasCliBackendOverride = false;
    CaptureBackendPreference cliBackendOverride = CaptureBackendPreference::Auto;
    bool cliBulkOverride = false;
    for (int index = 1; index < argc; ++index) {
        if (wcscmp(argv[index], L"--direct-video") == 0) {
            previewVideo = false;
        } else if (wcscmp(argv[index], L"--allow-tearing") == 0) {
            allowTearing = true;
        } else if (wcscmp(argv[index], L"--wasapi-exclusive") == 0) {
            cliExclusiveAudio = true;
        } else if (wcscmp(argv[index], L"--usb-winusb") == 0) {
            hasCliBackendOverride = true;
            cliBackendOverride = CaptureBackendPreference::WinUsb;
        } else if (wcscmp(argv[index], L"--usb-directshow") == 0) {
            hasCliBackendOverride = true;
            cliBackendOverride = CaptureBackendPreference::DirectShow;
        } else if (wcscmp(argv[index], L"--usb-bulk") == 0) {
            cliBulkOverride = true;
        } else if (wcscmp(argv[index], L"--probe") == 0 || wcscmp(argv[index], L"--monitor") == 0) {
            keepWindow = wcscmp(argv[index], L"--monitor") == 0;
            probeDuration = 5000;
            if (index + 1 < argc && argv[index + 1][0] != L'-') {
                wchar_t* end = nullptr;
                const long seconds = wcstol(argv[++index], &end, 10);
                if (*end || seconds < 2 || seconds > 3600) {
                    std::fputs("La duracion debe ser de 2 a 3600 segundos.\n", stderr);
                    return 2;
                }
                probeDuration = static_cast<UINT>(seconds) * 1000;
            }
        } else {
            std::fputs("Uso: ReCapture [--probe [segundos] | --monitor [segundos]] [--direct-video] [--allow-tearing] [--wasapi-exclusive] [--usb-winusb | --usb-directshow] [--usb-bulk]\n", stderr);
            return 2;
        }
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        return 1;
    }
    const int result = Run(probeDuration, previewVideo, keepWindow, allowTearing,
                           cliExclusiveAudio, hasCliBackendOverride, cliBackendOverride, cliBulkOverride);
    CoUninitialize();
    return result;
}
}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int count = 0;
    auto* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments) {
        return 1;
    }
    const int result = RunFromArguments(count, arguments);
    LocalFree(arguments);
    return result;
}
