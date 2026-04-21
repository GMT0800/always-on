// always-on — Win32 + GDI+ desktop utility that keeps the system awake.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <cmath>
#include <thread>
#include <mutex>
#include <condition_variable>

#include "resource.h"

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

using namespace Gdiplus;

// ============================================================
// Layout constants (logical 400x400 coordinate space)
// ============================================================
static constexpr int   LOGICAL_W = 400;
static constexpr int   LOGICAL_H = 400;
static constexpr float CTR_X     = 200.0f;   // center X
static constexpr float CTR_Y     = 200.0f;   // center Y
static constexpr float R_OUTER   = 150.0f;   // bezel outer radius
static constexpr float R_INNER   = 140.0f;   // inner face radius
static constexpr float PI_F      = 3.14159265358979323846f;

// Win32 IDs
static constexpr UINT     WM_TRAYICON = WM_USER + 1;
static constexpr UINT     IDM_SHOW    = 40001;
static constexpr UINT     IDM_QUIT    = 40002;
static constexpr UINT_PTR TIMER_ANIM  = 1;
static constexpr DWORD    ANIM_MS     = 800;

static const wchar_t* const WNDCLS   = L"AlwaysOnWndCls";
static const wchar_t* const WNDTITLE = L"always-on";
static constexpr DWORD WND_STYLE = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;

// ============================================================
// Global state
// ============================================================
static std::mutex              g_mtx;
static std::condition_variable g_cv;
static bool                    g_enabled = false;

static HINSTANCE        g_hInst   = nullptr;
static HWND             g_hwnd    = nullptr;
static HICON            g_hIcon   = nullptr;
static NOTIFYICONDATAW  g_nid     = {};
static ULONG_PTR        g_gdipTok = 0;

// ============================================================
// Needle animation
// ============================================================
static float    g_angle     = -90.0f;
static float    g_angleTo   = -90.0f;
static float    g_angleFrom = -90.0f;
static ULONGLONG g_animT0   = 0;
static bool     g_animRun   = false;

// Static background cache
static Bitmap*  g_bgCache   = nullptr;
static int      g_bgCacheW  = 0;
static int      g_bgCacheH  = 0;

// cubic-bezier(0.34, 1.4, 0.64, 1)
static float Ease(float x) {
    const float x1 = 0.34f, y1 = 1.4f, x2 = 0.64f, y2 = 1.0f;
    float lo = 0.0f, hi = 1.0f, t = 0.5f;
    for (int i = 0; i < 20; ++i) {
        float u = 1.0f - t;
        float bx = 3*u*u*t*x1 + 3*u*t*t*x2 + t*t*t;
        if (bx < x) lo = t; else hi = t;
        t = (lo + hi) * 0.5f;
    }
    float u = 1.0f - t;
    return 3*u*u*t*y1 + 3*u*t*t*y2 + t*t*t;
}

// ============================================================
// Bezel conic-gradient color interpolation
// ============================================================
struct ColorStop { float angle; BYTE r, g, b; };

static const ColorStop kBezel[] = {
    {  0, 212,212,216}, { 40, 250,250,250}, { 90, 161,161,170},
    {140, 228,228,231}, {180, 250,250,250}, {220, 161,161,170},
    {270, 212,212,216}, {320, 228,228,231}, {360, 212,212,216},
};

static Color BezelColor(float deg) {
    constexpr int N = sizeof(kBezel)/sizeof(kBezel[0]);
    for (int i = 0; i < N - 1; ++i) {
        if (deg >= kBezel[i].angle && deg <= kBezel[i+1].angle) {
            float t = (deg - kBezel[i].angle) /
                      (kBezel[i+1].angle - kBezel[i].angle);
            return Color(255,
                (BYTE)(kBezel[i].r + t*(kBezel[i+1].r - kBezel[i].r)),
                (BYTE)(kBezel[i].g + t*(kBezel[i+1].g - kBezel[i].g)),
                (BYTE)(kBezel[i].b + t*(kBezel[i+1].b - kBezel[i].b)));
        }
    }
    return Color(255, 212, 212, 216);
}

// ============================================================
// Text helper — draw letter-spaced, centered text
// ============================================================
static void DrawSpaced(Graphics& g, const wchar_t* text,
                       float fontPx, bool bold,
                       float CTR_X, float CTR_Y,
                       const Color& color, float spacing) {
    FontFamily ff(L"Segoe UI");
    int style = bold ? FontStyleBold : FontStyleRegular;
    Font font(&ff, fontPx, style, UnitPixel);
    SolidBrush brush(color);
    StringFormat fmt(StringFormat::GenericTypographic());
    fmt.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces);

    int len = (int)wcslen(text);
    if (len == 0) return;

    float cw[32]{};
    float totalW = 0;
    for (int i = 0; i < len && i < 32; ++i) {
        RectF r;
        g.MeasureString(&text[i], 1, &font, PointF(0,0), &fmt, &r);
        cw[i] = r.Width;
        totalW += r.Width;
    }
    totalW += spacing * (len - 1);

    RectF hb;
    g.MeasureString(text, 1, &font, PointF(0,0), &fmt, &hb);

    float x = CTR_X - totalW / 2.0f;
    float y = CTR_Y - hb.Height / 2.0f;
    for (int i = 0; i < len; ++i) {
        g.DrawString(&text[i], 1, &font, PointF(x, y), &fmt, &brush);
        x += cw[i] + spacing;
    }
}

// ============================================================
// Painting — static elements cached, dynamic redrawn each frame
// ============================================================
static void PaintStatic(Graphics& g) {
    g.SetSmoothingMode(SmoothingModeHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    // ---- 1. Background ----
    SolidBrush bgBrush(Color(255, 26, 26, 30));
    g.FillRectangle(&bgBrush, 0, 0, LOGICAL_W, LOGICAL_H);

    // ---- 2. Drop shadow behind bezel ----
    SolidBrush sh1(Color(60, 0, 0, 0));
    g.FillEllipse(&sh1, CTR_X-R_OUTER+1, CTR_Y-R_OUTER+4, R_OUTER*2, R_OUTER*2);
    SolidBrush sh2(Color(30, 0, 0, 0));
    g.FillEllipse(&sh2, CTR_X-R_OUTER, CTR_Y-R_OUTER+2, R_OUTER*2+2, R_OUTER*2+2);

    // ---- 3. Bezel — conic gradient via pie segments ----
    RectF bezelRect(CTR_X - R_OUTER, CTR_Y - R_OUTER, R_OUTER*2, R_OUTER*2);
    for (int deg = 0; deg < 360; deg += 4) {
        Color col = BezelColor((float)deg);
        SolidBrush segBrush(col);
        g.FillPie(&segBrush, bezelRect, (float)deg - 90.0f, 5.0f);
    }

    // Bezel inner highlight ring
    Pen hlPen(Color(50, 255, 255, 255), 1.0f);
    g.DrawEllipse(&hlPen, CTR_X-R_OUTER+3, CTR_Y-R_OUTER+3, (R_OUTER-3)*2, (R_OUTER-3)*2);

    // ---- 4. Inner face (dark radial gradient) ----
    {
        float ix = CTR_X - R_INNER, iy = CTR_Y - R_INNER, id = R_INNER * 2;
        GraphicsPath path;
        path.AddEllipse(ix, iy, id, id);
        PathGradientBrush pb(&path);
        pb.SetCenterColor(Color(255, 58, 58, 64));          // #3a3a40
        Color surr[] = { Color(255, 17, 17, 20) };           // #111114
        int sc = 1;
        pb.SetSurroundColors(surr, &sc);
        pb.SetCenterPoint(PointF(ix + id*0.35f, iy + id*0.30f));
        g.FillEllipse(&pb, ix, iy, id, id);
    }

    // ---- 5. Crown (button on top) ----
    {
        float cw = 28.0f, ch = 28.0f;
        float crX = CTR_X - cw/2.0f;
        float crY = (CTR_Y - R_OUTER) - 24.0f;

        // Rounded-rect path (top-r=6, bottom-r=4)
        GraphicsPath cp;
        float r1 = 6.0f, r2 = 4.0f;
        cp.AddArc(crX, crY, r1*2, r1*2, 180, 90);
        cp.AddArc(crX+cw-r1*2, crY, r1*2, r1*2, 270, 90);
        cp.AddArc(crX+cw-r2*2, crY+ch-r2*2, r2*2, r2*2, 0, 90);
        cp.AddArc(crX, crY+ch-r2*2, r2*2, r2*2, 90, 90);
        cp.CloseFigure();

        LinearGradientBrush cb(
            PointF(crX, crY), PointF(crX, crY+ch),
            Color(255, 228,228,231), Color(255, 113,113,122));
        g.FillPath(&cb, &cp);

        // Horizontal ridges
        SolidBrush ridge(Color(255, 82, 82, 91));
        float rx = crX + 4, rw = 20;
        for (int i = 0; i < 4; ++i)
            g.FillRectangle(&ridge, rx, crY + 6 + i*4.0f, rw, 1.5f);
    }

    // ---- 6. Tick marks (-90° to +90°, 10° steps) ----
    for (int i = 0; i <= 18; ++i) {
        float ang = (-90.0f + i * 10.0f) * PI_F / 180.0f;
        bool major = (i % 3 == 0);
        float rO = 122.0f, rI = major ? 102.0f : 108.0f;
        float sn = sinf(ang), cs = cosf(ang);
        Pen tp(major ? Color(255,228,228,231) : Color(255,161,161,170),
               major ? 3.0f : 2.0f);
        tp.SetStartCap(LineCapRound);
        tp.SetEndCap(LineCapRound);
        g.DrawLine(&tp,
            CTR_X + rO*sn, CTR_Y - rO*cs,
            CTR_X + rI*sn, CTR_Y - rI*cs);
    }

    // ---- 7. Title "ALWAYS-ON" ----
    DrawSpaced(g, L"ALWAYS-ON", 10.0f, true, CTR_X, 145.0f,
               Color(255, 82, 82, 91), 4.0f);

    // ---- 8. Labels "OFF" / "ON" ----
    DrawSpaced(g, L"OFF", 11.0f, true, 124.0f, CTR_Y,
               Color(255, 113,113,122), 2.0f);
    DrawSpaced(g, L"ON",  11.0f, true, 280.0f, CTR_Y,
               Color(255, 113,113,122), 2.0f);
}

static void PaintDynamic(Graphics& g) {
    g.SetSmoothingMode(SmoothingModeHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    // ---- 9. Needle ----
    {
        float rad = g_angle * PI_F / 180.0f;
        float sn = sinf(rad), cs = cosf(rad);
        float tipX = CTR_X + 100.0f * sn;
        float tipY = CTR_Y - 100.0f * cs;

        // Subtle glow
        Pen glow(Color(40, 239, 68, 68), 10.0f);
        glow.SetStartCap(LineCapRound);
        glow.SetEndCap(LineCapRound);
        g.DrawLine(&glow, CTR_X, CTR_Y, tipX, tipY);

        // Needle body (gradient red)
        LinearGradientBrush nb(
            PointF(CTR_X, CTR_Y), PointF(tipX, tipY),
            Color(255, 153, 27, 27), Color(255, 239, 68, 68));
        Pen np(&nb, 4.0f);
        np.SetStartCap(LineCapRound);
        np.SetEndCap(LineCapRound);
        g.DrawLine(&np, CTR_X, CTR_Y, tipX, tipY);
    }

    // ---- 10. Center screw ----
    {
        float sr = 10.0f;
        // shadow
        SolidBrush ss(Color(60, 0, 0, 0));
        g.FillEllipse(&ss, CTR_X-sr+1, CTR_Y-sr+1, sr*2, sr*2);

        GraphicsPath sp;
        sp.AddEllipse(CTR_X-sr, CTR_Y-sr, sr*2, sr*2);
        PathGradientBrush sb(&sp);
        sb.SetCenterColor(Color(255, 113, 113, 122));
        Color ssurr[] = { Color(255, 63, 63, 70) };
        int sc = 1;
        sb.SetSurroundColors(ssurr, &sc);
        sb.SetCenterPoint(PointF(CTR_X - sr + sr*0.7f, CTR_Y - sr + sr*0.7f));
        g.FillPath(&sb, &sp);
    }

    // ---- 11. Status text ----
    {
        bool active = g_enabled;
        DrawSpaced(g, active ? L"ACTIVE" : L"IDLE", 12.0f, true,
                   CTR_X, 265.0f,
                   active ? Color(255, 34,197,94) : Color(255, 82,82,91),
                   3.0f);
    }
}

static void EnsureBgCache(int w, int h) {
    if (g_bgCache && g_bgCacheW == w && g_bgCacheH == h) return;
    delete g_bgCache;
    g_bgCache  = new Bitmap(w, h, PixelFormat32bppARGB);
    g_bgCacheW = w;
    g_bgCacheH = h;
    Graphics g(g_bgCache);
    g.ScaleTransform((float)w / LOGICAL_W, (float)h / LOGICAL_H);
    PaintStatic(g);
}

// ============================================================
// Mouse mover thread
// ============================================================
static void StartMouseMover() {
    std::thread([]() {
        for (;;) {
            { std::unique_lock<std::mutex> lk(g_mtx);
              g_cv.wait(lk, [] { return g_enabled; }); }

            INPUT inp{};
            inp.type = INPUT_MOUSE;
            inp.mi.dwFlags = MOUSEEVENTF_MOVE;
            inp.mi.dx = 1;
            SendInput(1, &inp, sizeof(INPUT));
            Sleep(50);
            inp.mi.dx = -1;
            SendInput(1, &inp, sizeof(INPUT));

            { std::unique_lock<std::mutex> lk(g_mtx);
              g_cv.wait_for(lk, std::chrono::seconds(30)); }
        }
    }).detach();
}

// ============================================================
// System tray
// ============================================================
static void AddTrayIcon(HWND hwnd) {
    g_nid = {};
    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = hwnd;
    g_nid.uID              = 1;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon            = g_hIcon;
    wcscpy_s(g_nid.szTip, L"always-on (idle)");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}
static void RemoveTrayIcon() { Shell_NotifyIconW(NIM_DELETE, &g_nid); }

static void UpdateTrayTip() {
    wcscpy_s(g_nid.szTip, g_enabled ? L"always-on (active)" : L"always-on (idle)");
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void ShowTrayMenu(HWND hwnd) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_SHOW, L"Show");
    AppendMenuW(m, MF_STRING, IDM_QUIT, L"Quit");
    POINT pt; GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_BOTTOMALIGN|TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
}

// ============================================================
// Toggle state + start animation
// ============================================================
static void Toggle() {
    { std::lock_guard<std::mutex> lk(g_mtx);
      g_enabled = !g_enabled; }
    g_cv.notify_one();
    UpdateTrayTip();

    g_angleFrom = g_angle;
    g_angleTo   = g_enabled ? 90.0f : -90.0f;
    g_animT0    = GetTickCount64();
    g_animRun   = true;
    SetTimer(g_hwnd, TIMER_ANIM, 16, nullptr);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ============================================================
// Window procedure
// ============================================================
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {

    case WM_CREATE:
        AddTrayIcon(hwnd);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        int w = rc.right, h = rc.bottom;
        if (w > 0 && h > 0) {
            EnsureBgCache(w, h);
            Bitmap buf(w, h, PixelFormat32bppARGB);
            Graphics g(&buf);
            g.DrawImage(g_bgCache, 0, 0);
            g.ScaleTransform((float)w / LOGICAL_W, (float)h / LOGICAL_H);
            PaintDynamic(g);
            Graphics scr(hdc);
            scr.DrawImage(&buf, 0, 0);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_TIMER:
        if (wParam == TIMER_ANIM && g_animRun) {
            ULONGLONG elapsed = GetTickCount64() - g_animT0;
            if (elapsed >= ANIM_MS) {
                g_angle   = g_angleTo;
                g_animRun = false;
                KillTimer(hwnd, TIMER_ANIM);
            } else {
                float t = Ease((float)elapsed / (float)ANIM_MS);
                g_angle = g_angleFrom + (g_angleTo - g_angleFrom) * t;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        RECT rc; GetClientRect(hwnd, &rc);
        float sx = (float)rc.right / LOGICAL_W;
        float sy = (float)rc.bottom / LOGICAL_H;
        float lx = GET_X_LPARAM(lParam) / sx;
        float ly = GET_Y_LPARAM(lParam) / sy;

        // Hit: inner face circle
        float dx = lx - CTR_X, dy = ly - CTR_Y;
        if (sqrtf(dx*dx + dy*dy) < R_INNER) { Toggle(); return 0; }

        // Hit: crown
        float crX = CTR_X - 14, crY = (CTR_Y - R_OUTER) - 24;
        if (lx >= crX && lx <= crX+28 && ly >= crY && ly <= crY+28)
            { Toggle(); return 0; }

        return 0;
    }

    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    case WM_DESTROY:
        RemoveTrayIcon();
        delete g_bgCache; g_bgCache = nullptr;
        PostQuitMessage(0);
        return 0;

    case WM_TRAYICON:
        switch (LOWORD(lParam)) {
        case WM_LBUTTONDBLCLK:
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            break;
        case WM_RBUTTONUP:
            ShowTrayMenu(hwnd);
            break;
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SHOW:
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            break;
        case IDM_QUIT:
            DestroyWindow(hwnd);
            break;
        }
        return 0;

    case WM_DPICHANGED: {
        RECT* prc = (RECT*)lParam;
        SetWindowPos(hwnd, nullptr, prc->left, prc->top,
                     prc->right - prc->left, prc->bottom - prc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        delete g_bgCache; g_bgCache = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// ============================================================
// Entry point
// ============================================================
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    // ---- Single-instance check ----
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, L"AlwaysOn_SingleInstance_Mutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(WNDCLS, WNDTITLE);
        if (existing) {
            ShowWindow(existing, SW_SHOW);
            SetForegroundWindow(existing);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    g_hInst = hInstance;

    // DPI awareness
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // GDI+
    GdiplusStartupInput gdipIn;
    GdiplusStartup(&g_gdipTok, &gdipIn, nullptr);

    g_hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPICON));

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance      = hInstance;
    wc.hIcon         = g_hIcon;
    wc.hIconSm       = g_hIcon;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(26, 26, 30));
    wc.lpszClassName = WNDCLS;
    RegisterClassExW(&wc);

    // DPI-scaled window size
    UINT dpi = GetDpiForSystem();
    int cw = MulDiv(LOGICAL_W, dpi, 96);
    int ch = MulDiv(LOGICAL_H, dpi, 96);
    RECT rect = {0, 0, cw, ch};
    AdjustWindowRectExForDpi(&rect, WND_STYLE, FALSE, 0, dpi);
    int ww = rect.right - rect.left;
    int wh = rect.bottom - rect.top;
    int sx = (GetSystemMetricsForDpi(SM_CXSCREEN, dpi) - ww) / 2;
    int sy = (GetSystemMetricsForDpi(SM_CYSCREEN, dpi) - wh) / 2;

    g_hwnd = CreateWindowExW(0, WNDCLS, WNDTITLE, WND_STYLE,
        sx, sy, ww, wh, nullptr, nullptr, hInstance, nullptr);
    if (!g_hwnd) { GdiplusShutdown(g_gdipTok); return 1; }

    ShowWindow(g_hwnd, nCmdShow);
    UpdateWindow(g_hwnd);

    StartMouseMover();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    GdiplusShutdown(g_gdipTok);
    if (hMutex) CloseHandle(hMutex);
    return (int)msg.wParam;
}
