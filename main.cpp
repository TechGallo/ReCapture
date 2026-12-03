#include <windows.h>
#include <dbt.h>
#include <shellapi.h>
#include <dshow.h>
#include <d3d9.h>
#include <vmr9.h>
#include <dvdmedia.h>
#include <wrl/client.h>

#include <cstdio>
#include <cwchar>

#include "resource.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT graphMessage = WM_APP + 1;
constexpr UINT_PTR probeTimer = 1;
constexpr UINT_PTR captureTimer = 2;
constexpr UINT signalPollMs = 500;
constexpr UINT retryMs = 3000;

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

ComPtr<IBaseFilter> FindSource(REFCLSID category, const wchar_t* name) {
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
                ComPtr<IBaseFilter> filter;
                Check(source->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter)), name);
                return filter;
            }
        }
    }
    return {};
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

struct Capture {
    ComPtr<IGraphBuilder> graph;
    ComPtr<IMediaControl> control;
    ComPtr<IMediaEventEx> events;
    ComPtr<IVMRWindowlessControl9> display;
    ComPtr<IQualProp> quality;
    ComPtr<IAMAudioRendererStats> audioStats;
    ComPtr<IAMAnalogVideoDecoder> signalDecoder;

    void Resize(HWND window) const {
        if (display) {
            RECT area{};
            GetClientRect(window, &area);
            if (area.right > 0 && area.bottom > 0) {
                display->SetVideoPosition(nullptr, &area);
            }
        }
    }

    void Start(HWND window, HWND videoWindow, bool previewVideo) {
        auto video = FindSource(CLSID_VideoInputDeviceCategory, L"Game Capture HD60 S");
        if (!video) {
            throw CaptureError{L"Game Capture HD60 S", HRESULT_FROM_WIN32(ERROR_NOT_FOUND)};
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

        auto renderer = Create<IBaseFilter>(CLSID_VideoMixingRenderer9, L"Crear renderizador VMR-9");
        Check(graph->AddFilter(renderer.Get(), L"VMR-9"), L"Añadir renderizador de vídeo");
        ComPtr<IVMRFilterConfig9> rendererConfig;
        Check(renderer.As(&rendererConfig), L"Consultar configuración del renderizador");
        Check(rendererConfig->SetRenderingMode(VMR9Mode_Windowless), L"Configurar renderizador");
        Check(renderer.As(&display), L"Consultar salida de vídeo");
        Check(display->SetVideoClippingWindow(videoWindow), L"Asignar ventana de vídeo");
        Check(display->SetAspectRatioMode(VMR9ARMode_LetterBox), L"Configurar proporción de vídeo");
        renderer->QueryInterface(IID_IQualProp, reinterpret_cast<void**>(quality.GetAddressOf()));

        ComPtr<IPin> videoPin;
        Check(builder->FindPin(video.Get(), PINDIR_OUTPUT, &PIN_CATEGORY_CAPTURE,
                               &MEDIATYPE_Video, TRUE, 0, &videoPin), L"Encontrar salida de vídeo");
        Prefer1080p60(videoPin.Get());
        if (previewVideo) {
            const HRESULT result = builder->RenderStream(&PIN_CATEGORY_PREVIEW, &MEDIATYPE_Video,
                                                          video.Get(), nullptr, renderer.Get());
            Check(result, L"Conectar vista previa al renderizador");
            std::puts(result == VFW_S_NOPREVIEWPIN ? "Video: vista previa (Smart Tee)."
                                                 : "Video: salida de vista previa del controlador.");
        } else {
            Check(builder->RenderStream(nullptr, nullptr, videoPin.Get(), nullptr, renderer.Get()),
                  L"Conectar vídeo al renderizador");
            std::puts("Video: salida de captura directa.");
        }

        auto speakers = Create<IBaseFilter>(CLSID_DSoundRender, L"Abrir salida de audio predeterminada");
        Check(graph->AddFilter(speakers.Get(), L"Salida de audio"), L"Añadir salida de audio");
        speakers->QueryInterface(IID_IAMAudioRendererStats, reinterpret_cast<void**>(audioStats.GetAddressOf()));
        ComPtr<IPin> audioPin;
        Check(builder->FindPin(audio.Get(), PINDIR_OUTPUT, nullptr, &MEDIATYPE_Audio, TRUE, 0, &audioPin),
              L"Encontrar salida de audio");
        Check(builder->RenderStream(nullptr, nullptr, audioPin.Get(), nullptr, speakers.Get()),
              L"Conectar audio a la salida de Windows");

        MediaType connectedVideo;
        ComPtr<IPin> rendererInput;
        Check(builder->FindPin(renderer.Get(), PINDIR_INPUT, nullptr, nullptr, FALSE, 0,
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
        // Play the live samples as they arrive to avoid DirectSound's rate correction.
        ComPtr<IMediaFilter> graphFilter;
        Check(graph.As(&graphFilter), L"Consultar reloj del grafo");
        Check(graphFilter->SetSyncSource(nullptr), L"Desactivar el reloj de presentación");

        Check(graph.As(&control), L"Consultar control de reproducción");
        Check(graph->QueryInterface(IID_IMediaEventEx, reinterpret_cast<void**>(events.GetAddressOf())),
              L"Consultar eventos de captura");
        Check(events->SetNotifyWindow(reinterpret_cast<OAHWND>(window), graphMessage, 0),
              L"Activar eventos de captura");
        Resize(videoWindow);
        Check(control->Run(), L"Iniciar reproducción");
        std::puts("Reproduccion iniciada.");
    }

    void Stop() {
        if (events) {
            events->SetNotifyWindow(0, 0, 0);
        }
        if (control) {
            control->Stop();
        }
        quality.Reset();
        audioStats.Reset();
        signalDecoder.Reset();
        display.Reset();
        events.Reset();
        control.Reset();
        graph.Reset();
    }

    bool ReportProbe(int drawn) const {
        if (audioStats) {
            constexpr struct { DWORD id; const char* label; } counters[] = {
                {AM_AUDREND_STAT_PARAM_BREAK_COUNT, "Interrupciones de audio"},
                {AM_AUDREND_STAT_PARAM_SILENCE_DUR, "Silencio insertado (ms)"},
                {AM_AUDREND_STAT_PARAM_DISCONTINUITIES, "Discontinuidades de audio"},
                {AM_AUDREND_STAT_PARAM_LAST_BUFFER_DUR, "Duracion del ultimo bloque de audio (ms)"},
                {AM_AUDREND_STAT_PARAM_SLAVE_MODE, "Modo de ajuste del reloj"},
                {AM_AUDREND_STAT_PARAM_SLAVE_RATE, "Frecuencia del ajuste (Hz)"},
                {AM_AUDREND_STAT_PARAM_BUFFERFULLNESS, "Ocupacion del bufer (%)"},
            };
            for (const auto& counter : counters) {
                DWORD value = 0;
                DWORD unused = 0;
                if (audioStats->GetStatParam(counter.id, &value, &unused) == S_OK) {
                    std::printf("%s: %lu.\n", counter.label, value);
                }
            }
        }
        int dropped = 0;
        if (drawn < 0) {
            std::puts("El renderizador no ofrece el contador de fotogramas.");
            return false;
        }
        std::printf("Fotogramas presentados: %d.\n", drawn);
        if (quality->get_FramesDroppedInRenderer(&dropped) == S_OK) {
            std::printf("Descartados en el renderizador: %d.\n", dropped);
        }
        return drawn > 0;
    }
};

enum class ViewerState { Connecting, Playing, NoSignal, Missing, Busy, Failed };

const wchar_t* StatusText(ViewerState state) {
    switch (state) {
    case ViewerState::Connecting: return L"Conectando…";
    case ViewerState::Playing: return L"";
    case ViewerState::NoSignal: return L"Sin señal";
    case ViewerState::Missing: return L"Capturadora no encontrada";
    case ViewerState::Busy: return L"Capturadora ocupada";
    case ViewerState::Failed: return L"No se puede iniciar la captura";
    }
    return L"";
}

ViewerState ErrorState(HRESULT error) {
    switch (error) {
    case HRESULT_FROM_WIN32(ERROR_NOT_FOUND):
    case HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED):
    case HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST):
        return ViewerState::Missing;
    case HRESULT_FROM_WIN32(ERROR_BUSY):
    case HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE):
    case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
        return ViewerState::Busy;
    default:
        return ViewerState::Failed;
    }
}

struct Probe {
    UINT durationMs{};
    bool keepWindow = false;
    ULONGLONG started{};
    ULONGLONG previousTick{};
    int previousDrawn = -1;
    double worstRate = 0;
    bool hasRate = false;

    void Tick(HWND window, Capture& capture) {
        const auto now = GetTickCount64();
        int drawn = -1;
        if (!capture.quality || capture.quality->get_FramesDrawn(&drawn) != S_OK) {
            drawn = -1;
        }
        if (previousDrawn >= 0 && drawn >= previousDrawn && now > previousTick) {
            const double rate = 1000.0 * (drawn - previousDrawn) / (now - previousTick);
            if (!hasRate || rate < worstRate) {
                worstRate = rate;
                hasRate = true;
            }
        }
        previousTick = now;
        previousDrawn = drawn;
        if (now - started < durationMs - 30) {
            return;
        }
        std::printf("Duracion medida: %.2f s.\n", (now - started) / 1000.0);
        if (hasRate) {
            std::printf("Peor intervalo de aproximadamente 1 s: %.1f fps.\n", worstRate);
        }
        const bool rendered = capture.ReportProbe(drawn);
        std::fflush(stdout);
        KillTimer(window, probeTimer);
        durationMs = 0;
        if (keepWindow) {
            if (!capture.control) {
                SetTimer(window, captureTimer, retryMs, nullptr);
            }
            return;
        }
        KillTimer(window, captureTimer);
        capture.Stop();
        PostQuitMessage(rendered ? 0 : 1);
    }
};

struct App {
    Capture capture;
    HWND videoWindow{};
    ViewerState state = ViewerState::Connecting;
    WINDOWPLACEMENT windowedPlacement{};
    Probe probe;
    bool previewVideo = true;
    bool connecting = false;

    void SetState(HWND window, ViewerState next) {
        if (state == next) {
            return;
        }
        state = next;
        if (next == ViewerState::Playing) {
            ShowWindow(videoWindow, SW_SHOWNOACTIVATE);
            InvalidateRect(videoWindow, nullptr, FALSE);
        } else {
            ShowWindow(videoWindow, SW_HIDE);
        }
        InvalidateRect(window, nullptr, FALSE);
        std::fwprintf(stderr, L"%ls\n", next == ViewerState::Playing ? L"Señal activa" : StatusText(next));
    }

    void Disconnect(HWND window, ViewerState reason) {
        KillTimer(window, captureTimer);
        SetState(window, reason);
        capture.Stop();
        if (probe.durationMs == 0 || probe.keepWindow) {
            SetTimer(window, captureTimer, retryMs, nullptr);
        }
    }

    void ReadSignal(HWND window) {
        LONG locked = 0;
        const HRESULT result = capture.signalDecoder
            ? capture.signalDecoder->get_HorizontalLocked(&locked) : E_NOINTERFACE;
        if (result == S_OK) {
            SetState(window, locked ? ViewerState::Playing : ViewerState::NoSignal);
        } else if (ErrorState(result) == ViewerState::Missing) {
            Disconnect(window, ViewerState::Missing);
        } else if (state != ViewerState::NoSignal || result == E_NOINTERFACE) {
            SetState(window, ViewerState::Playing);
        }
    }

    bool Connect(HWND window) {
        KillTimer(window, captureTimer);
        connecting = true;
        try {
            capture.Start(window, videoWindow, previewVideo);
            ReadSignal(window);
        } catch (const CaptureError& error) {
            const auto reason = ErrorState(error.code);
            if (state != reason) {
                std::fwprintf(stderr, L"%ls (0x%08lX)\n", error.operation, static_cast<unsigned long>(error.code));
            }
            Disconnect(window, reason);
        }
        connecting = false;
        if (capture.control) {
            SetTimer(window, captureTimer, signalPollMs, nullptr);
            PostMessageW(window, graphMessage, 0, 0);
        }
        return capture.control != nullptr;
    }

    void ResizeVideo(HWND window) {
        if (videoWindow) {
            RECT area{};
            GetClientRect(window, &area);
            MoveWindow(videoWindow, 0, 0, area.right, area.bottom, TRUE);
        }
    }

    void ToggleFullscreen(HWND window) {
        const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        if (!(style & WS_OVERLAPPEDWINDOW)) {
            SetWindowLongPtrW(window, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(window, &windowedPlacement);
            SetWindowPos(window, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
            return;
        }

        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        windowedPlacement.length = sizeof(windowedPlacement);
        if (!GetWindowPlacement(window, &windowedPlacement)
            || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
            return;
        }

        const RECT& area = monitor.rcMonitor;
        SetWindowLongPtrW(window, GWL_STYLE, style & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE));
        SetWindowPos(window, nullptr, area.left, area.top, area.right - area.left,
                     area.bottom - area.top, SWP_NOZORDER | SWP_FRAMECHANGED);
    }
};

LRESULT CALLBACK VideoProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_SIZE: {
        const auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(GetParent(window), GWLP_USERDATA));
        if (app) {
            app->capture.Resize(window);
        }
        return 0;
    }
    case WM_PAINT: {
        const auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(GetParent(window), GWLP_USERDATA));
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        if (!app || !app->capture.display || FAILED(app->capture.display->RepaintVideo(window, dc))) {
            FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(window, &paint);
        return 0;
    }
    }
    return DefWindowProcW(window, message, wParam, lParam);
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
    case WM_LBUTTONDBLCLK:
        app->ToggleFullscreen(window);
        return 0;
    case WM_KEYDOWN:
        if (wParam == 'F' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            if (!(lParam & (1L << 30))) {
                app->ToggleFullscreen(window);
            }
            return 0;
        }
        if (wParam == VK_ESCAPE && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_OVERLAPPEDWINDOW)) {
            app->ToggleFullscreen(window);
            return 0;
        }
        break;
    case WM_SIZE:
        app->ResizeVideo(window);
        return 0;
    case WM_DISPLAYCHANGE:
        if (app->capture.display) {
            app->capture.display->DisplayModeChanged();
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT area{};
        GetClientRect(window, &area);
        FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(245, 245, 245));
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        DrawTextW(dc, StatusText(app->state), -1, &area, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        EndPaint(window, &paint);
        return 0;
    }
    case graphMessage: {
        if (app->connecting) {
            return 0;
        }
        long code = 0;
        LONG_PTR first = 0;
        LONG_PTR second = 0;
        bool deviceLost = false;
        bool failed = false;
        HRESULT failure = E_FAIL;
        while (app->capture.events && app->capture.events->GetEvent(&code, &first, &second, 0) == S_OK) {
            if (code == EC_DEVICE_LOST) {
                deviceLost = true;
            } else if (code == EC_ERRORABORT || code == EC_ERROR_STILLPLAYING) {
                failed = true;
                failure = static_cast<HRESULT>(first);
            }
            app->capture.events->FreeEventParams(code, first, second);
        }
        if (deviceLost || failed) {
            app->Disconnect(window, deviceLost ? ViewerState::Missing : ErrorState(failure));
        }
        return 0;
    }
    case WM_DEVICECHANGE:
        if (wParam == DBT_DEVNODES_CHANGED && !app->connecting && !app->capture.control
            && (app->probe.durationMs == 0 || app->probe.keepWindow)) {
            SetTimer(window, captureTimer, 250, nullptr);
        }
        break;
    case WM_TIMER:
        if (wParam == probeTimer) {
            app->probe.Tick(window, app->capture);
            return 0;
        }
        if (wParam == captureTimer) {
            if (app->connecting) {
                return 0;
            }
            if (app->capture.control) {
                app->ReadSignal(window);
            } else if (app->probe.durationMs == 0 || app->probe.keepWindow) {
                app->Connect(window);
            }
            return 0;
        }
        break;
    case WM_DESTROY:
        KillTimer(window, captureTimer);
        KillTimer(window, probeTimer);
        app->capture.Stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int Run(UINT probeDuration, bool previewVideo, bool keepWindow) {
    App app;
    const bool probe = probeDuration != 0;
    app.probe.durationMs = probeDuration;
    app.probe.keepWindow = keepWindow;
    app.previewVideo = previewVideo;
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
    WNDCLASSW videoClass{};
    videoClass.lpfnWndProc = VideoProcedure;
    videoClass.hInstance = instance;
    videoClass.lpszClassName = L"ReCaptureVideo";
    if (!RegisterClassW(&videoClass)) {
        return 1;
    }
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"ReCapture",
                                  WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 976, 579,
                                  nullptr, nullptr, instance, &app);
    if (!window) {
        return 1;
    }
    app.videoWindow = CreateWindowExW(0, videoClass.lpszClassName, nullptr, WS_CHILD,
                                     0, 0, 0, 0, window, nullptr, instance, nullptr);
    if (!app.videoWindow) {
        DestroyWindow(window);
        return 1;
    }
    app.ResizeVideo(window);
    ShowWindow(window, probe && !keepWindow ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!app.Connect(window) && probe && !keepWindow) {
        DestroyWindow(window);
        return 1;
    }

    if (probe) {
        app.probe.started = GetTickCount64();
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
    return result < 0 ? 1 : static_cast<int>(message.wParam);
}
int RunFromArguments(int argc, wchar_t** argv) {
    UINT probeDuration = 0;
    bool previewVideo = true;
    bool keepWindow = false;
    for (int index = 1; index < argc; ++index) {
        if (wcscmp(argv[index], L"--direct-video") == 0) {
            previewVideo = false;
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
            std::fputs("Uso: ReCapture [--probe [segundos] | --monitor [segundos]] [--direct-video]\n", stderr);
            return 2;
        }
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        return 1;
    }
    const int result = Run(probeDuration, previewVideo, keepWindow);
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
