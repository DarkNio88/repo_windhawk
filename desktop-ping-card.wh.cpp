// ==WindhawkMod==
// @id              desktop-ping-card
// @name            Desktop Ping Card
// @description     Desktop widget in the style of a dark server card: scrolling dotted heartbeat (ECG) ping trace, server name and online/offline status.
// @version         1.9
// @include         explorer.exe
// @author          DarkNio
// @github          https://github.com/DarkNio88/repo_windhawk
// @architecture    x86-64
// @compilerOptions -lgdiplus -liphlpapi -lgdi32 -luser32 -lws2_32 -lshell32 -ld3d11 -ldxgi -ldcomp -lole32 -luuid -DWIN32_LEAN_AND_MEAN
// @license         MIT
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Desktop Ping Card

A small card placed on the desktop: a dark rounded card with a dotted grid
panel, a scrolling dotted heartbeat (ECG) trace — built from dots instead of
a line, one beat per ping, taller and brighter for lower latency, flatline for
a lost ping — and a bottom row with the server name on the left and the
online/offline status on the right.

Colors follow the state: mint green while the host answers, red-pink while it
doesn't.

The card is embedded in the desktop wallpaper layer (behind the icons), is
click-through and never takes focus, so it does not get in the way.

Runs as a dedicated `explorer.exe` helper process (mods-as-tools pattern). A
second "Windows Explorer" entry may show up in Task Manager; that is the helper
process.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- serverName: Server 5
  $name: Server name
  $description: Label shown on the left side of the card.
- targetHost: 8.8.8.8
  $name: Target host
  $description: Host to ping (IP address or hostname).
- secondaryHost: 1.1.1.1
  $name: Fallback host
  $description: Pinged only when the target host does not answer. Leave empty to disable.
- pingIntervalMs: 1000
  $name: Ping interval (ms)
  $description: Time between two pings (300-10000).
- pingTimeoutMs: 1000
  $name: Ping timeout (ms)
  $description: How long to wait for a reply before counting the ping as lost (200-5000).
- width: 180
  $name: Widget width (px)
  $description: Width of the card in pixels at 100% display scaling.
- height: 60
  $name: Widget height (px)
  $description: Height of the card in pixels at 100% display scaling (60-400).
- horizontalPosition: 100
  $name: Horizontal position (%)
  $description: Position on the desktop work area, 0 = left edge, 100 = right edge.
- verticalPosition: 100
  $name: Vertical position (%)
  $description: Position on the desktop work area, 0 = top edge, 100 = bottom edge.
- edgeMargin: 12
  $name: Edge margin (px)
  $description: Gap in pixels from the screen edges at 100 percent.
- opacity: 255
  $name: Opacity (0-255)
  $description: Window opacity.
*/
// ==/WindhawkModSettings==

// iphlpapi.h needs winsock2 types in scope first.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windhawk_utils.h>
#include <windows.h>
#include <shellapi.h>
#include <wtypes.h>
#include <gdiplus.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

constexpr int kMaxSamples = 64;
constexpr UINT kMsgRefresh = WM_APP + 1;
constexpr UINT kMsgSample = WM_APP + 2;
constexpr LPCWSTR kClassName = L"WindhawkDesktopPingCard";

struct Settings {
    std::wstring serverName;
    std::wstring targetHost;
    std::wstring secondaryHost;
    int pingIntervalMs = 1000;
    int pingTimeoutMs = 1000;
    int width = 180;
    int height = 60;
    int horizontalPosition = 100;
    int verticalPosition = 100;
    int edgeMargin = 12;
    int opacity = 255;
};

struct PingSample {
    bool ok = false;
    int ms = -1;
    ULONGLONG t = 0;
};

Settings g_settings;
std::mutex g_settingsMutex;

Settings GetSettings() {
    std::lock_guard<std::mutex> lock(g_settingsMutex);
    return g_settings;
}

void LoadSettings() {
    std::lock_guard<std::mutex> lock(g_settingsMutex);
    g_settings.serverName = WindhawkUtils::StringSetting::make(L"serverName").get();
    if (g_settings.serverName.empty()) {
        g_settings.serverName = L"Server";
    }
    g_settings.targetHost = WindhawkUtils::StringSetting::make(L"targetHost").get();
    g_settings.secondaryHost =
        WindhawkUtils::StringSetting::make(L"secondaryHost").get();
    g_settings.pingIntervalMs =
        std::clamp((int)Wh_GetIntSetting(L"pingIntervalMs"), 300, 10000);
    g_settings.pingTimeoutMs =
        std::clamp((int)Wh_GetIntSetting(L"pingTimeoutMs"), 200, 5000);
    g_settings.width = std::clamp((int)Wh_GetIntSetting(L"width"), 120, 600);
    g_settings.height =
        std::clamp((int)Wh_GetIntSetting(L"height"), 60, 400);
    g_settings.horizontalPosition =
        std::clamp((int)Wh_GetIntSetting(L"horizontalPosition"), 0, 100);
    g_settings.verticalPosition =
        std::clamp((int)Wh_GetIntSetting(L"verticalPosition"), 0, 100);
    g_settings.edgeMargin =
        std::clamp((int)Wh_GetIntSetting(L"edgeMargin"), 0, 200);
    g_settings.opacity = std::clamp((int)Wh_GetIntSetting(L"opacity"), 0, 255);
}

// ---------------------------------------------------------------------------
// Shared ping history (written by ping thread, read by UI thread).
// ---------------------------------------------------------------------------
PingSample g_samples[kMaxSamples];
int g_sampleCount = 0;
bool g_online = false;
std::mutex g_samplesMutex;

std::atomic<HWND> g_hWnd{nullptr};
std::mutex g_wndLifecycleMutex;
HWND g_hDesktopParent = nullptr;
std::atomic<bool> g_exiting{false};
std::atomic<bool> g_stopPing{false};

HANDLE g_hWidgetThread = nullptr;
DWORD g_widgetThreadId = 0;
HANDLE g_hQueueReady = nullptr;
HANDLE g_hExitEvent = nullptr;
HANDLE g_hStopPing = nullptr;
HANDLE g_hPingThread = nullptr;
ULONG_PTR g_gdiplusToken = 0;

// ---------------------------------------------------------------------------
// Ping engine
// ---------------------------------------------------------------------------
bool PingOnce(const std::wstring& host, int timeoutMs, int& outMs) {
    outMs = -1;
    if (host.empty()) {
        return false;
    }

    IPAddr addr = 0;
    if (InetPtonW(AF_INET, host.c_str(), &addr) != 1) {
        int n = WideCharToMultiByte(CP_UTF8, 0, host.c_str(), -1, nullptr, 0,
                                    nullptr, nullptr);
        if (n <= 0) {
            return false;
        }
        std::string hostUtf8(n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, host.c_str(), -1, hostUtf8.data(), n,
                            nullptr, nullptr);
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* result = nullptr;
        if (getaddrinfo(hostUtf8.c_str(), nullptr, &hints, &result) != 0 ||
            !result) {
            return false;
        }
        addr = ((sockaddr_in*)result->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(result);
    }

    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) {
        return false;
    }

    char payload[32] = "ping";
    DWORD replySize = sizeof(ICMP_ECHO_REPLY) + sizeof(payload) + 8;
    std::vector<BYTE> replyBuf(replySize, 0);

    DWORD n = IcmpSendEcho(icmp, addr, payload, (WORD)sizeof(payload), nullptr,
                           replyBuf.data(), replySize, (DWORD)timeoutMs);
    bool ok = false;
    if (n > 0) {
        auto* reply = (PICMP_ECHO_REPLY)replyBuf.data();
        if (reply->Status == IP_SUCCESS) {
            ok = true;
            outMs = (int)reply->RoundTripTime;
        }
    }
    IcmpCloseHandle(icmp);
    return ok;
}

DWORD WINAPI PingLoop(LPVOID) {
    while (!g_stopPing.load()) {
        Settings s = GetSettings();

        int ms = -1;
        bool ok = PingOnce(s.targetHost, s.pingTimeoutMs, ms);
        if (!ok && !s.secondaryHost.empty()) {
            int ms2 = -1;
            if (PingOnce(s.secondaryHost, s.pingTimeoutMs, ms2)) {
                ok = true;
                ms = ms2;
            }
        }

        {
            std::lock_guard<std::mutex> lock(g_samplesMutex);
            g_samples[g_sampleCount % kMaxSamples] = {
                ok, ok ? ms : -1, GetTickCount64()};
            g_sampleCount++;
            g_online = ok;
        }

        if (HWND hwnd = g_hWnd.load()) {
            PostMessageW(hwnd, kMsgSample, 0, 0);
        }

        WaitForSingleObject(g_hStopPing, (DWORD)s.pingIntervalMs);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
void AddRoundRect(GraphicsPath& path, const RectF& r, float d) {
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// Latency -> 0..1 quality. 0 ms = 1.0, >= 450 ms = 0.18 floor.
float QualityFromMs(int ms) {
    if (ms < 0) {
        return 0.0f;
    }
    return std::clamp(1.0f - (float)ms / 450.0f, 0.18f, 1.0f);
}

// Latency -> trace color: mint green for low ping, amber in the middle, red
// for high ping. Offline (ms < 0) is red.
Color ColorForMs(int ms) {
    if (ms < 0) {
        return Color(255, 238, 123, 130);
    }
    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    auto mix = [&](const Color& a, const Color& b, float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        return Color(255, (BYTE)lerp((float)a.GetR(), (float)b.GetR(), t),
                     (BYTE)lerp((float)a.GetG(), (float)b.GetG(), t),
                     (BYTE)lerp((float)a.GetB(), (float)b.GetB(), t));
    };
    const Color green(255, 123, 224, 160);
    const Color amber(255, 238, 190, 100);
    const Color red(255, 238, 110, 110);
    if (ms <= 100) {
        return green;
    }
    if (ms <= 250) {
        return mix(green, amber, (ms - 100) / 150.0f);
    }
    return mix(amber, red, (ms - 250) / 200.0f);
}

// One ECG beat on the dot lattice, left to right, in grid rows above the
// baseline, scaled to fit 6 rows of headroom. Each column covers levels
// lo..hi (hi==lo: single dot, lo<hi: a vertical run of dots, as in the tall
// R spike).
// P bump = ping sent (always the same shape); R column = reply received
// (height and colour follow the round-trip time); a lost ping leaves only
// the P bump and the flat baseline.
struct BeatCol {
    signed char lo, hi;
};
constexpr int kBeatCols = 30;
// P bump columns: 3..6. Everything from 7 on is the reply.
constexpr BeatCol kBeatSend[kBeatCols] = {
    {0, 0}, {0, 0}, {0, 0}, {1, 1}, {2, 2}, {2, 2}, {1, 1},  // P bump (sent)
    {0, 0}, {0, 0}, {0, 0},                                  // pause
    {0, 0}, {0, 0}, {0, 0}, {0, 0},                          // reply slot
    {0, 0}, {0, 0},                                          // notch
    {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},
    {0, 0},                                                  // T hill
    {0, 0}, {0, 0}, {0, 0}, {0, 0},                          // tail
    {0, 0}, {0, 0}};
constexpr BeatCol kBeatReply[kBeatCols] = {
    {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},  // P bump
    {0, 0}, {0, 0}, {0, 0},                                  // pause
    {1, 1}, {2, 4}, {4, 6}, {1, 4},                          // Q, R column, S
    {2, 2}, {1, 1},                                          // notch
    {2, 2}, {2, 2}, {2, 2}, {3, 3}, {3, 3}, {3, 3}, {3, 3},
    {3, 3},                                                  // T hill
    {2, 2}, {2, 2}, {1, 1}, {1, 1},                          // tail
    {0, 0}, {0, 0}};

void Paint(Graphics& g, int w, int h, float sc, const Settings& s) {
    // Snapshot history so the ping thread can't change it mid-paint.
    std::vector<PingSample> samples;
    bool online;
    {
        std::lock_guard<std::mutex> lock(g_samplesMutex);
        online = g_online;
        for (int i = std::max(0, g_sampleCount - kMaxSamples); i < g_sampleCount;
             i++) {
            samples.push_back(g_samples[i % kMaxSamples]);
        }
    }

    const Color accent =
        online ? Color(255, 123, 224, 160) : Color(255, 238, 123, 130);

    // Card.
    {
        GraphicsPath card;
        AddRoundRect(card, RectF(0, 0, (float)w - 0.5f, (float)h - 0.5f),
                     8.0f * sc);
        SolidBrush brush(Color(255, 46, 46, 46));
        g.FillPath(&brush, &card);
    }

    float pad = 4.0f * sc;
    float barH = 15.0f * sc;
    RectF panel(pad, pad, (float)w - 2.0f * pad, (float)h - pad - barH);

    // Inner panel.
    {
        GraphicsPath pp;
        AddRoundRect(pp, panel, 5.0f * sc);
        SolidBrush brush(Color(255, 31, 31, 31));
        g.FillPath(&brush, &pp);
    }

    float gridStep = 5.0f * sc;

    // Dotted grid, aligned to the panel.
    {
        SolidBrush grid(Color(255, 40, 40, 40));
        float dotR = 0.8f * sc;
        float botY = panel.Y + panel.Height - 2.0f * sc;
        for (float gy = panel.Y + 3.0f * sc; gy <= botY; gy += gridStep) {
            for (float gx = panel.X + 3.0f * sc;
                 gx <= panel.X + panel.Width - 3.0f * sc; gx += gridStep) {
                g.FillEllipse(&grid, gx - dotR, gy - dotR, 2.0f * dotR,
                              2.0f * dotR);
            }
        }
    }

    // Heartbeat trace made of dots: dots sit on the same 5px lattice as the
    // background grid, one beat per ping. The P bump is the ping being sent
    // (same shape every time), the QRS/T part is the reply: its height and
    // colour follow the round-trip time. Dots scroll left as time passes.
    {
        float rowStep = 5.0f * sc;
        float traceRight = panel.X + panel.Width - 4.0f * sc;
        float traceLeft = panel.X + 4.0f * sc;
        // Grid rows available inside the panel. Baseline sits 6 rows above
        // the panel bottom so the tallest R spike always fits; taller panels
        // get extra headroom above and the beat scales into it.
        float gridTop = panel.Y + 3.0f * sc;
        float gridBot = panel.Y + panel.Height - 2.0f * sc;
        int rowsAvail =
            std::max(6, (int)floorf((gridBot - gridTop) / rowStep));
        // Baseline on the bottom grid row; all rows above it are headroom.
        float baselineY = gridTop + rowsAvail * rowStep;
        // Extra rows above the 6-row beat -> scale the beat up.
        float beatScale =
            std::max(1.0f, (float)rowsAvail / 6.0f);

        // Time since the newest sample, in dots of the current beat.
        double slotMs =
            (double)std::max(s.pingIntervalMs, 300) / kBeatCols;
        ULONGLONG now = GetTickCount64();
        double q =
            samples.empty()
                ? 0.0
                : (double)(now - samples.back().t) / slotMs;
        q = std::clamp(q, 0.0, (double)(kBeatCols - 1) + 0.999);
        int m = (int)q;
        float frac = (float)(q - m);

        int total = (int)samples.size();
        int maxDots = (int)floorf((traceRight - traceLeft) / rowStep);
        float rdot = 1.45f * sc;
        for (int i = 0; i <= maxDots; i++) {
            float x = traceRight - (i + frac) * rowStep;
            if (x < traceLeft) {
                break;
            }
            // Dot i steps back from the newest dot: find its beat age and
            // position inside the beat (0 = left end, k-1 = right end).
            int r = m - i;
            int age = 0;
            while (r < 0) {
                r += kBeatCols;
                age++;
            }
            if (age >= total) {
                continue;
            }
            int beatNo = total - 1 - age;
            const PingSample& smp = samples[beatNo];
            int gLo = kBeatSend[r].lo;
            int gHi = kBeatSend[r].hi;
            bool isSend = kBeatSend[r].lo != 0 || kBeatSend[r].hi != 0;
            if (smp.ok) {
                float k = (0.30f + 0.70f * QualityFromMs(smp.ms)) * beatScale;
                gLo = (int)lroundf(kBeatReply[r].lo * k);
                gHi = (int)lroundf(kBeatReply[r].hi * k);
            }
            if (isSend) {
                gLo = (int)lroundf(kBeatSend[r].lo * beatScale);
                gHi = (int)lroundf(kBeatSend[r].hi * beatScale);
            }
            // P bump (ping sent) is always neutral grey; the reply part takes
            // the latency colour (red when the ping is lost).
            Color dotColor = isSend ? Color(255, 200, 205, 212)
                                    : ColorForMs(smp.ok ? smp.ms : -1);
            SolidBrush dot(dotColor);
            for (int row = gLo; row <= gHi; row++) {
                float y = baselineY - row * rowStep;
                g.FillEllipse(&dot, x - rdot, y - rdot, 2.0f * rdot,
                              2.0f * rdot);
            }
        }
    }

    // Bottom row: latest ping time (left) and status icon + text (right).
    float barTop = panel.Y + panel.Height;
    float barCx = barTop + (float)(h - barTop) / 2.0f;
    FontFamily family(L"Segoe UI");
    Font labelFont(&family, 11.5f * sc, FontStyleBold, UnitPixel);
    Font statusFont(&family, 11.5f * sc, FontStyleRegular, UnitPixel);

    StringFormat fmt(StringFormat::GenericTypographic());
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);
    fmt.SetLineAlignment(StringAlignmentCenter);

    float leftX = 9.0f * sc;
    float rightX = (float)w - 9.0f * sc;

    {
        int lastMs = (!samples.empty() && samples.back().ok)
                         ? samples.back().ms
                         : -1;
        wchar_t pingLabel[32];
        if (lastMs >= 0) {
            swprintf_s(pingLabel, L"%d ms", lastMs);
        } else {
            wcscpy_s(pingLabel, L"-- ms");
        }
        SolidBrush labelBrush(ColorForMs(lastMs));
        fmt.SetAlignment(StringAlignmentNear);
        g.DrawString(pingLabel, -1, &labelFont,
                     RectF(leftX, barTop - 1.0f * sc, rightX - leftX,
                           (float)h - barTop + 2.0f * sc),
                     &fmt, &labelBrush);
    }

    const wchar_t* status = online ? L"Online" : L"Offline";
    float textW = 0.0f;
    {
        RectF bounds;
        StringFormat measureFmt(StringFormat::GenericTypographic());
        measureFmt.SetFormatFlags(StringFormatFlagsNoWrap);
        g.MeasureString(status, -1, &statusFont, PointF(0, 0), &measureFmt,
                        &bounds);
        textW = bounds.Width;
    }

    SolidBrush accentBrush(accent);
    fmt.SetAlignment(StringAlignmentFar);
    g.DrawString(status, -1, &statusFont,
                 RectF(rightX - textW - 2.0f * sc, barTop - 1.0f * sc,
                       textW + 2.0f * sc, (float)h - barTop + 2.0f * sc),
                 &fmt, &accentBrush);

    // Status icon: ring with slash (offline) or ring with center dot (online).
    {
        float r = 5.2f * sc;
        float cx = rightX - textW - 5.0f * sc - r;
        Pen pen(accent, 1.7f * sc);
        g.DrawEllipse(&pen, cx - r, barCx - r, 2.0f * r, 2.0f * r);
        if (online) {
            float dr = 1.9f * sc;
            g.FillEllipse(&accentBrush, cx - dr, barCx - dr, 2.0f * dr,
                          2.0f * dr);
        } else {
            float d = r * 0.70f;
            g.DrawLine(&pen, cx - d, barCx + d, cx + d, barCx - d);
        }
    }
}

// ---------------------------------------------------------------------------
// DirectComposition renderer (child window on the desktop WorkerW, no
// GDI redirection bitmap).
// ---------------------------------------------------------------------------
struct Renderer {
    ID3D11Device* d3d = nullptr;
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIFactory2* factory = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain1* swapChain = nullptr;
    IDCompositionDevice* comp = nullptr;
    IDCompositionTarget* target = nullptr;
    IDCompositionVisual* visual = nullptr;
    ID3D11Texture2D* staging = nullptr;
    int w = 0;
    int h = 0;
    HDC memDC = nullptr;
    HBITMAP hbm = nullptr;
    void* bits = nullptr;

    bool InitDevice(HWND hwnd) {
        D3D_FEATURE_LEVEL fl;
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &d3d, &fl, nullptr);
        if (FAILED(hr)) {
            Wh_Log(L"D3D11CreateDevice failed: 0x%08lX", hr);
            return false;
        }
        if (FAILED(d3d->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
            return false;
        }
        {
            IDXGIAdapter* adapter = nullptr;
            if (FAILED(dxgiDev->GetAdapter(&adapter))) {
                return false;
            }
            hr = adapter->GetParent(IID_PPV_ARGS(&factory));
            adapter->Release();
            if (FAILED(hr)) {
                return false;
            }
        }
        d3d->GetImmediateContext(&ctx);

        hr = DCompositionCreateDevice(dxgiDev, IID_PPV_ARGS(&comp));
        if (FAILED(hr)) {
            Wh_Log(L"DCompositionCreateDevice failed: 0x%08lX", hr);
            return false;
        }
        hr = comp->CreateTargetForHwnd(hwnd, TRUE, &target);
        if (FAILED(hr)) {
            Wh_Log(L"CreateTargetForHwnd failed: 0x%08lX", hr);
            return false;
        }
        hr = comp->CreateVisual(&visual);
        if (FAILED(hr)) {
            return false;
        }
        return true;
    }

    bool EnsureSize(int newW, int newH) {
        if (newW == w && newH == h && swapChain) {
            return true;
        }
        ReleaseSize();
        if (!comp || newW <= 0 || newH <= 0) {
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = newW;
        scd.Height = newH;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        HRESULT hr =
            factory->CreateSwapChainForComposition(d3d, &scd, nullptr, &swapChain);
        if (FAILED(hr)) {
            Wh_Log(L"CreateSwapChainForComposition failed: 0x%08lX", hr);
            return false;
        }

        ID3D11Texture2D* back = nullptr;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC td{};
        back->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        td.MiscFlags = 0;
        hr = d3d->CreateTexture2D(&td, nullptr, &staging);
        back->Release();
        if (FAILED(hr)) {
            return false;
        }

        hr = visual->SetContent(swapChain);
        if (FAILED(hr)) {
            return false;
        }
        hr = target->SetRoot(visual);
        if (FAILED(hr)) {
            return false;
        }
        comp->Commit();

        HDC scr = GetDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = newW;
        bi.bmiHeader.biHeight = -newH;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        hbm = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        memDC = CreateCompatibleDC(scr);
        ReleaseDC(nullptr, scr);
        if (memDC && hbm) {
            SelectObject(memDC, hbm);
        } else {
            ReleaseDC(nullptr, scr);
        }
        w = newW;
        h = newH;
        return true;
    }

    void Draw(const Settings& s, float dpiScale) {
        if (!swapChain || !bits || w <= 0 || h <= 0) {
            return;
        }
        {
            Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppPARGB,
                                (BYTE*)bits);
            Graphics g(&bmp);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintAntiAlias);
            g.Clear(Color(0, 0, 0, 0));
            Paint(g, w, h, dpiScale, s);
        }

        // Opacity is folded into the premultiplied pixels (scales all four
        // channels), so no per-frame composition commit is needed.
        int op = std::clamp(s.opacity, 0, 255);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_WRITE, 0, &mapped))) {
            for (int y = 0; y < h; y++) {
                BYTE* dst = (BYTE*)mapped.pData + y * mapped.RowPitch;
                const BYTE* src = (const BYTE*)bits + y * w * 4;
                if (op == 255) {
                    memcpy(dst, src, w * 4);
                } else {
                    for (int x = 0; x < w * 4; x++) {
                        dst[x] = (BYTE)((src[x] * op) / 255);
                    }
                }
            }
            ctx->Unmap(staging, 0);
        }

        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            ctx->CopyResource(back, staging);
            back->Release();
        }
        swapChain->Present(1, 0);
    }

    void ReleaseSize() {
        if (visual) {
            visual->SetContent(nullptr);
        }
        if (swapChain) {
            swapChain->Release();
            swapChain = nullptr;
        }
        if (staging) {
            staging->Release();
            staging = nullptr;
        }
        if (memDC) {
            if (hbm) {
                SelectObject(memDC, (HBITMAP)nullptr);
                DeleteObject(hbm);
            }
            DeleteDC(memDC);
            memDC = nullptr;
        } else if (hbm) {
            DeleteObject(hbm);
        }
        hbm = nullptr;
        bits = nullptr;
        w = 0;
        h = 0;
    }

    void Shutdown() {
        ReleaseSize();
        if (visual) {
            visual->Release();
            visual = nullptr;
        }
        if (target) {
            target->Release();
            target = nullptr;
        }
        if (comp) {
            comp->Release();
            comp = nullptr;
        }
        if (swapChain) {
            swapChain->Release();
            swapChain = nullptr;
        }
        if (factory) {
            factory->Release();
            factory = nullptr;
        }
        if (ctx) {
            ctx->Release();
            ctx = nullptr;
        }
        if (dxgiDev) {
            dxgiDev->Release();
            dxgiDev = nullptr;
        }
        if (d3d) {
            d3d->Release();
            d3d = nullptr;
        }
    }
};

Renderer g_renderer;

// ---------------------------------------------------------------------------
// Desktop embedding
// ---------------------------------------------------------------------------
// Returns the wallpaper WorkerW:
// - Windows 11: WorkerW is a visible child of Progman.
// - Windows 10: WorkerW is a top-level sibling after the window hosting
//   SHELLDLL_DefView.
HWND FindDesktopParent() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) {
        return nullptr;
    }

    // Ask Progman to spawn the wallpaper WorkerW if needed.
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);

    // Win11 path: visible WorkerW child of Progman.
    for (HWND w = FindWindowExW(progman, nullptr, L"WorkerW", nullptr); w;
         w = FindWindowExW(progman, w, L"WorkerW", nullptr)) {
        if (IsWindowVisible(w)) {
            return w;
        }
    }

    // Win10 path: WorkerW sibling after the SHELLDLL_DefView host.
    HWND host = nullptr;
    EnumWindows(
        [](HWND top, LPARAM lp) -> BOOL {
            if (FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr)) {
                *(HWND*)lp = top;
                return FALSE;
            }
            return TRUE;
        },
        (LPARAM)&host);
    if (host) {
        for (HWND w = FindWindowExW(nullptr, host, L"WorkerW", nullptr); w;
             w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)) {
            if (IsWindowVisible(w)) {
                return w;
            }
        }
    }
    return progman;
}

void UpdateWidget(HWND hWnd) {
    if (!IsWindow(g_hDesktopParent)) {
        HWND parent = FindDesktopParent();
        g_hDesktopParent = parent;
        if (parent) {
            SetParent(hWnd, parent);
        }
    }

    Settings s = GetSettings();
    HWND parent = g_hDesktopParent;

    UINT dpi = parent ? GetDpiForWindow(parent) : 0;
    if (!dpi) {
        dpi = GetDpiForSystem();
    }
    if (!dpi) {
        dpi = 96;
    }

    int width = MulDiv(s.width, dpi, 96);
    int height = MulDiv(s.height, dpi, 96);

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int margin = MulDiv(s.edgeMargin, dpi, 96);
    // Position within the work area minus the edge margin, so 0/100 land on
    // the margin instead of flush against the screen edge.
    RECT avail{work.left + margin, work.top + margin, work.right - margin,
               work.bottom - margin};
    int availW = avail.right - avail.left;
    int availH = avail.bottom - avail.top;
    if (availW <= 0 || availH <= 0) {
        return;
    }

    int screenX = avail.left +
                  (int)((std::max(availW - width, 0) * s.horizontalPosition) /
                        100.0);
    int screenY = avail.top +
                  (int)((std::max(availH - height, 0) * s.verticalPosition) /
                        100.0);

    // Child window coordinates are relative to the parent's client area.
    POINT pt{screenX, screenY};
    if (parent) {
        MapWindowPoints(nullptr, parent, &pt, 1);
    }

    SetWindowPos(hWnd, HWND_TOP, pt.x, pt.y, width, height, SWP_NOACTIVATE);

    if (g_renderer.EnsureSize(width, height)) {
        g_renderer.Draw(s, dpi / 96.0f);
    }
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case kMsgRefresh:
        case kMsgSample:
        case WM_TIMER:
            UpdateWidget(hWnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            DestroyWindow(hWnd);
            return 0;
        case WM_NCDESTROY:
            g_hWnd.store(nullptr);
            PostQuitMessage(0);
            break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

DWORD WINAPI WidgetMessageLoop(LPVOID) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    SetEvent(g_hQueueReady);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    if (!RegisterClassW(&wc)) {
        Wh_Log(L"RegisterClassW failed, gle=%lu", GetLastError());
        return 0;
    }

    while (!g_exiting.load()) {
        HWND parent = FindDesktopParent();
        if (!parent) {
            // Explorer not there right now (restarting): wait, then retry.
            if (WaitForSingleObject(g_hExitEvent, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT |
                        WS_EX_NOACTIVATE;

        HWND hwnd;
        {
            std::lock_guard<std::mutex> lock(g_wndLifecycleMutex);
            if (g_exiting.load()) {
                break;
            }
            g_hDesktopParent = parent;
            hwnd = CreateWindowExW(exStyle, kClassName, L"",
                                   WS_CHILD | WS_VISIBLE, 0, 0, 1, 1, parent,
                                   nullptr, wc.hInstance, nullptr);
        }
        if (!hwnd) {
            Wh_Log(L"CreateWindowExW failed, gle=%lu", GetLastError());
            if (WaitForSingleObject(g_hExitEvent, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        if (!g_renderer.InitDevice(hwnd)) {
            Wh_Log(L"Renderer init failed");
            g_renderer.Shutdown();
            DestroyWindow(hwnd);
            if (WaitForSingleObject(g_hExitEvent, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(g_wndLifecycleMutex);
            g_hWnd.store(hwnd);
        }
        PostMessageW(hwnd, kMsgRefresh, 0, 0);
        SetTimer(hwnd, 1, 33, nullptr);  // ~30 fps scroll animation

        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Window destroyed: explorer restarted (and took our parent with it),
        // or we are exiting.
        g_renderer.Shutdown();
        if (!g_exiting.load() &&
            WaitForSingleObject(g_hExitEvent, 1000) == WAIT_OBJECT_0) {
            break;
        }
    }

    UnregisterClassW(kClassName, wc.hInstance);
    return 0;
}

}  // namespace

BOOL WhTool_ModInit() {
    LoadSettings();

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    GdiplusStartupInput gdiplusInput;
    if (GdiplusStartup(&g_gdiplusToken, &gdiplusInput, nullptr) != Ok) {
        Wh_Log(L"GdiplusStartup failed");
        return FALSE;
    }

    g_exiting.store(false);
    g_stopPing.store(false);
    g_hExitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hQueueReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hStopPing = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hExitEvent || !g_hQueueReady || !g_hStopPing) {
        Wh_Log(L"CreateEventW failed, gle=%lu", GetLastError());
        return FALSE;
    }

    g_hWidgetThread =
        CreateThread(nullptr, 0, WidgetMessageLoop, nullptr, 0,
                     &g_widgetThreadId);
    g_hPingThread = CreateThread(nullptr, 0, PingLoop, nullptr, 0, nullptr);
    if (!g_hWidgetThread || !g_hPingThread) {
        Wh_Log(L"CreateThread failed, gle=%lu", GetLastError());
        return FALSE;
    }
    return TRUE;
}

void WhTool_ModUninit() {
    g_stopPing.store(true);
    if (g_hStopPing) {
        SetEvent(g_hStopPing);
    }
    if (g_hPingThread) {
        WaitForSingleObject(g_hPingThread, 10000);
        CloseHandle(g_hPingThread);
        g_hPingThread = nullptr;
    }

    g_exiting.store(true);
    if (g_hExitEvent) {
        SetEvent(g_hExitEvent);
    }
    if (g_hWidgetThread) {
        WaitForSingleObject(g_hQueueReady, INFINITE);
        {
            std::lock_guard<std::mutex> lock(g_wndLifecycleMutex);
            if (HWND hwnd = g_hWnd.load()) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
        PostThreadMessageW(g_widgetThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hWidgetThread, INFINITE);
        CloseHandle(g_hWidgetThread);
        g_hWidgetThread = nullptr;
    }

    for (HANDLE* e : {&g_hQueueReady, &g_hExitEvent, &g_hStopPing}) {
        if (*e) {
            CloseHandle(*e);
            *e = nullptr;
        }
    }

    if (g_gdiplusToken) {
        GdiplusShutdown(g_gdiplusToken);
        g_gdiplusToken = 0;
    }
    WSACleanup();
}

void WhTool_ModSettingsChanged() {
    LoadSettings();
    if (HWND hwnd = g_hWnd.load()) {
        PostMessageW(hwnd, kMsgRefresh, 0, 0);
    }
}

////////////////////////////////////////////////////////////////////////////////
// Mods-as-tools launcher (pattern from windhawk-mods, MIT).
// Only the real shell explorer.exe (no command-line args) launches the helper.
////////////////////////////////////////////////////////////////////////////////

bool g_isToolModProcessLauncher;
HANDLE g_toolModProcessMutex;

void WINAPI EntryPoint_Hook() {
    Wh_Log(L">");
    ExitThread(0);
}

BOOL Wh_ModInit() {
    DWORD sessionId;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) &&
        sessionId == 0) {
        return FALSE;
    }

    bool isExcluded = false;
    bool isToolModProcess = false;
    bool isCurrentToolModProcess = false;
    int argc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLine(), &argc);
    if (!argv) {
        Wh_Log(L"CommandLineToArgvW failed");
        return FALSE;
    }

    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-service") == 0 ||
            wcscmp(argv[i], L"-service-start") == 0 ||
            wcscmp(argv[i], L"-service-stop") == 0) {
            isExcluded = true;
            break;
        }
    }

    for (int i = 1; i < argc - 1; i++) {
        if (wcscmp(argv[i], L"-tool-mod") == 0) {
            isToolModProcess = true;
            if (wcscmp(argv[i + 1], WH_MOD_ID) == 0) {
                isCurrentToolModProcess = true;
            }
            break;
        }
    }

    LocalFree(argv);

    if (isExcluded) {
        return FALSE;
    }

    if (isCurrentToolModProcess) {
        g_toolModProcessMutex =
            CreateMutex(nullptr, TRUE, L"windhawk-tool-mod_" WH_MOD_ID);
        if (!g_toolModProcessMutex) {
            Wh_Log(L"CreateMutex failed");
            ExitProcess(1);
        }
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            Wh_Log(L"Tool mod already running (%s)", WH_MOD_ID);
            ExitProcess(1);
        }
        if (!WhTool_ModInit()) {
            ExitProcess(1);
        }

        IMAGE_DOS_HEADER* dosHeader =
            (IMAGE_DOS_HEADER*)GetModuleHandle(nullptr);
        IMAGE_NT_HEADERS* ntHeaders =
            (IMAGE_NT_HEADERS*)((BYTE*)dosHeader + dosHeader->e_lfanew);
        DWORD entryPointRVA = ntHeaders->OptionalHeader.AddressOfEntryPoint;
        void* entryPoint = (BYTE*)dosHeader + entryPointRVA;
        Wh_SetFunctionHook(entryPoint, (void*)EntryPoint_Hook, nullptr);
        return TRUE;
    }

    if (isToolModProcess || argc != 1) {
        return FALSE;
    }

    g_isToolModProcessLauncher = true;
    return TRUE;
}

void Wh_ModAfterInit() {
    if (!g_isToolModProcessLauncher) {
        return;
    }

    WCHAR currentProcessPath[MAX_PATH];
    switch (GetModuleFileName(nullptr, currentProcessPath,
                              ARRAYSIZE(currentProcessPath))) {
        case 0:
        case ARRAYSIZE(currentProcessPath):
            Wh_Log(L"GetModuleFileName failed");
            return;
    }

    WCHAR commandLine[MAX_PATH + 2 +
                     (sizeof(L" -tool-mod \"" WH_MOD_ID "\"") / sizeof(WCHAR)) -
                     1];
    swprintf_s(commandLine, L"\"%s\" -tool-mod \"%s\"", currentProcessPath,
               WH_MOD_ID);

    HMODULE kernelModule = GetModuleHandle(L"kernelbase.dll");
    if (!kernelModule) {
        kernelModule = GetModuleHandle(L"kernel32.dll");
        if (!kernelModule) {
            Wh_Log(L"No kernelbase.dll/kernel32.dll");
            return;
        }
    }

    using CreateProcessInternalW_t = BOOL(WINAPI*)(
        HANDLE hUserToken, LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
        LPSECURITY_ATTRIBUTES lpProcessAttributes,
        LPSECURITY_ATTRIBUTES lpThreadAttributes, WINBOOL bInheritHandles,
        DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
        LPSTARTUPINFOW lpStartupInfo,
        LPPROCESS_INFORMATION lpProcessInformation,
        PHANDLE hRestrictedUserToken);
    auto pCreateProcessInternalW =
        (CreateProcessInternalW_t)GetProcAddress(kernelModule,
                                                 "CreateProcessInternalW");
    if (!pCreateProcessInternalW) {
        Wh_Log(L"No CreateProcessInternalW");
        return;
    }

    STARTUPINFO si{
        .cb = sizeof(STARTUPINFO),
        .dwFlags = STARTF_FORCEOFFFEEDBACK,
    };
    PROCESS_INFORMATION pi;
    if (!pCreateProcessInternalW(nullptr, currentProcessPath, commandLine,
                                 nullptr, nullptr, FALSE,
                                 NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si,
                                 &pi, nullptr)) {
        Wh_Log(L"CreateProcess failed, gle=%lu", GetLastError());
        return;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

void Wh_ModSettingsChanged() {
    if (g_isToolModProcessLauncher) {
        return;
    }
    WhTool_ModSettingsChanged();
}

void Wh_ModUninit() {
    if (g_isToolModProcessLauncher) {
        return;
    }
    WhTool_ModUninit();
    ExitProcess(0);
}
