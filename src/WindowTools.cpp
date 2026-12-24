// WindowTools — keeps a small, configurable rounded corner on maximized windows.
//
// A single-file Win32 tray application (C++17, Unicode). No external runtime.
//   * DWM never rounds maximized windows, so four tiny layered windows sit at
//     the corners of each eligible maximized window.  They paint an antialiased
//     alpha mask of the real backdrop outside a quarter circle, without
//     touching the target window (no window region, no hooking).

#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <objidl.h>
#include <sddl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "resource.h"

using namespace Gdiplus;

namespace {

// ---------------------------------------------------------------------------
// Constants / state
// ---------------------------------------------------------------------------

constexpr wchar_t kHiddenClass[] = L"WindowTools.HiddenWindow";
constexpr wchar_t kSettingsClass[] = L"WindowTools.SettingsWindow";
constexpr wchar_t kMutexName[] = L"Local\\WindowTools.SingleInstance.v1";

constexpr int kMinRadius = 0;
constexpr int kMaxRadius = 48;
constexpr int kDefaultRadius = 16;
constexpr UINT kScanIntervalMs = 250;
constexpr UINT_PTR kScanTimerId = 1;
constexpr UINT_PTR kRetireTimerId = 2;
constexpr UINT_PTR kDockRaiseTimerId = 3;
constexpr UINT kTrayIconId = 1;
constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_SHOW_SETTINGS = WM_APP + 2;
constexpr UINT WM_APP_RESCAN = WM_APP + 3;

constexpr UINT kIdmSettings = 201;
constexpr UINT kIdmEnabled = 202;
constexpr UINT kIdmAutostart = 203;
constexpr UINT kIdmExit = 204;
constexpr UINT kIdmPresetBase = 220;
const int kPresets[] = {8, 12, 16, 24, 32, 48};
constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));

const int kClientWidthDip = 440;
const int kClientHeightDip = 462;

HINSTANCE g_inst = nullptr;
HWND g_hidden = nullptr;
HWND g_settings = nullptr;
HICON g_icon = nullptr;
HBRUSH g_whiteBrush = nullptr;
UINT g_dpi = 96;

HFONT g_fontTitle = nullptr;
HFONT g_fontBody = nullptr;
HFONT g_fontSmall = nullptr;
HFONT g_fontValue = nullptr;

// These two values mirror the monitor currently selected in the settings UI.
bool g_enabled = true;
int g_radiusDip = kDefaultRadius;
struct MonitorPref {
    std::wstring device;
    std::wstring label;
    int radiusDip = kDefaultRadius;
    bool enabled = true;
};
std::vector<MonitorPref> g_monitors;
size_t g_monitorIndex = 0;
int g_defaultRadius = kDefaultRadius;
bool g_defaultEnabled = true;

MonitorPref* FindMonitorPref(const wchar_t* device) {
    for (auto& monitor : g_monitors) {
        if (_wcsicmp(monitor.device.c_str(), device) == 0) return &monitor;
    }
    return nullptr;
}

bool g_trayAdded = false;
bool g_rescanQueued = false;
UINT g_msgTaskbarCreated = 0;
std::wstring g_settingsPath;
RECT g_previewRect{};

// Forward declarations
void ShowSettings();
void HideSettings();
void SyncSettingsUI();
void SyncMirrorFromMonitor();
void RefreshMonitors();
void UpdateMonitorCombo();
void SaveSettings();
void SetEnabled(bool enabled);
void SetRadiusDip(int dip);
void AddTrayIcon();
void RemoveTrayIcon();
void ShowTrayMenu(HWND owner);
void Shutdown();

int Dip(int value) { return MulDiv(value, static_cast<int>(g_dpi), 96); }

std::wstring RadiusText() { return std::to_wstring(g_radiusDip) + L" px"; }

// ---------------------------------------------------------------------------
// Rounding engine
// ---------------------------------------------------------------------------

namespace Rounding {

// DWM's own corner for a maximized window is always square.  A window region
// can cut the pixels, but regions are binary (stair-stepped) and DWM ignores
// them while painting the title bar.  Instead, four tiny layered windows sit
// right above the target window at its corners.  Each one paints alpha-blended
// pixels of the real backdrop outside a mathematical quarter-circle; the
// interior is fully transparent, so the window content shows through with a
// smooth, configurable edge.
//
// The backdrop is sampled through a temporary DWM thumbnail.  The probe is a
// layered window with 1/255 opacity, so it is effectively invisible on screen.
// PrintWindow(PW_RENDERFULLCONTENT) still reads the composited thumbnail into
// a bitmap without a screen capture and without showing a black square.  DWM
// thumbnails render the source window's own pixels, ignoring what covers it,
// so this also works while the target is maximized and covers the screen.

constexpr wchar_t kOverlayClass[] = L"WindowTools.CornerOverlay";
constexpr wchar_t kProbeClass[] = L"WindowTools.BackdropProbe";

struct Tracked {
    DWORD pid = 0;
    RECT frame{};          // screen rect that receives the rounded corners (the work area)
    int radius = 0;        // physical pixels
    HWND overlay[4] = {};  // TL, TR, BL, BR
    RECT corner[4] = {};   // screen rect of each corner overlay
    bool visible[4] = {};
    // One byte per overlay pixel: 1 where the target is visible, 0 where a
    // higher window covers it.  A higher window may cover only part of the
    // corner tile; hiding the whole tile in that case would leave the exposed
    // remainder of the target's corner square.
    std::vector<uint8_t> mask[4];
    int overlayCount = 0;
    // Backdrop tiles are sampled once at the largest possible radius (48 DIP).
    // Radius changes then only re-crop and repaint these cached pixels: the
    // sampling probe never appears while the user drags the slider.
    int backdropSize = 0;
    RECT backdropFrame{};
    std::vector<uint32_t> backdrop[4];
    bool seen = false;
    // When a target is closing or in a system show/hide transition it stops
    // qualifying before DWM has finished animating its last frame. Remember
    // when it went missing so the visible corner pixels can finish the
    // animation instead of disappearing before the window does.
    ULONGLONG missingSince = 0;
    // MyDockFinder draws the end of its open animation in a layered host above
    // the restored frame, then takes that host away. During that handoff keep
    // the already-rounded pixels and reassert them above the host continuously
    // instead of letting a transient z-order/mask change expose square corners.
    ULONGLONG dockHoldUntil = 0;
};

std::unordered_map<HWND, Tracked> g_tracked;
HWND g_probe = nullptr;
bool g_scanning = false;
HWINEVENTHOOK g_hooks[2] = {};

constexpr ULONGLONG kRetireGraceMs = 280;
// MyDockFinder's close transition can keep drawing its snapshot after the real
// window has gone. Its animation host stays visible for that whole interval.
constexpr ULONGLONG kMyDockRetireGraceMs = 1200;
constexpr ULONGLONG kDockHandoffMs = 1000;
constexpr UINT kDockRaiseIntervalMs = 8;
constexpr ULONGLONG kBackdropCacheMs = 120000;

struct BackdropCacheEntry {
    RECT corner{};
    int size = 0;
    ULONGLONG stamp = 0;
    std::vector<uint32_t> pixels;
};
std::vector<BackdropCacheEntry> g_backdropCache;

bool TryCachedBackdrop(const RECT& corner, int size, std::vector<uint32_t>& pixels) {
    const ULONGLONG now = GetTickCount64();
    for (auto it = g_backdropCache.begin(); it != g_backdropCache.end();) {
        if (now - it->stamp > kBackdropCacheMs) {
            it = g_backdropCache.erase(it);
            continue;
        }
        if (it->size == size && EqualRect(&it->corner, &corner)) {
            pixels = it->pixels;
            return true;
        }
        ++it;
    }
    return false;
}

void RememberBackdrop(const RECT& corner, int size, const std::vector<uint32_t>& pixels) {
    const ULONGLONG now = GetTickCount64();
    for (auto& item : g_backdropCache) {
        if (item.size == size && EqualRect(&item.corner, &corner)) {
            item.stamp = now;
            item.pixels = pixels;
            return;
        }
    }
    g_backdropCache.push_back({corner, size, now, pixels});
}

// Explorer, the shell, and other apps change the window stack without sending
// us a message. A win-event hook turns those changes into an immediate scan:
// waiting for the 250 ms poll would leave an old target's topmost corner over
// a newly maximized window, which looks like a flash.
void QueueRescan() {
    if (g_rescanQueued || !g_hidden) return;
    g_rescanQueued = true;
    if (!PostMessageW(g_hidden, WM_APP_RESCAN, 0, 0)) g_rescanQueued = false;
}

void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                           LONG idChild, DWORD, DWORD) {
    if (!hwnd) return;
    if (event >= EVENT_OBJECT_DESTROY && event <= EVENT_OBJECT_LOCATIONCHANGE) {
        if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    }
    // DESTROY is delivered after the HWND is already invalid. It is still the
    // earliest reliable cue that a top-level window has gone, so start its
    // exit animation promptly instead of waiting for the next poll.
    if (event == EVENT_OBJECT_DESTROY) {
        QueueRescan();
        return;
    }
    if (!IsWindow(hwnd) || GetAncestor(hwnd, GA_ROOT) != hwnd) return;
    QueueRescan();
}

void InstallEventHooks() {
    const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    g_hooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND,
                                 nullptr, WinEventProc, 0, 0, flags);
    g_hooks[1] = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_LOCATIONCHANGE,
                                 nullptr, WinEventProc, 0, 0, flags);
}

void UninstallEventHooks() {
    for (HWINEVENTHOOK& hook : g_hooks) {
        if (hook) {
            UnhookWinEvent(hook);
            hook = nullptr;
        }
    }
}

bool IsExcludedClass(const wchar_t* cls) {
    static const wchar_t* const kSkip[] = {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow",
        L"MultitaskingViewFrame",
        L"ForegroundStaging",
        L"Xaml_WindowedPopupClass",
        L"ApplicationManager_DesktopShellWindow",
    };
    for (const wchar_t* s : kSkip) {
        if (_wcsicmp(cls, s) == 0) return true;
    }
    return false;
}

// MyDockFinder briefly cloaks a real top-level window (DWMWA_CLOAKED returns
// DWM_CLOAKED_SHELL) while its own animation window draws the open/close
// transition.  In that interval the window still has its final maximized
// rectangle and is still eligible for rounded corners.  A shell-cloaked window
// on another virtual desktop looks similar, so only accept that state while
// MyDockFinder's animation host is actually visible.
bool IsMyDockFinderAnimating() {
    HWND host = FindWindowW(L"MyDockIconsCwnd", nullptr);
    return host != nullptr && IsWindowVisible(host);
}

// The animation host is not necessarily the same surface for the open and
// close effects.  These windows stay alive for as long as MyDockFinder is
// running, so use them (not the transient animation canvas) for lifetime
// decisions.
bool IsMyDockFinderPresent() {
    static const wchar_t* const kWindows[] = {
        L"MyDockFinderCaptureHwnd", L"MyDockAPP", L"MyFinderApp", L"MyDockIconsCwnd",
    };
    for (const wchar_t* name : kWindows) {
        if (FindWindowW(name, nullptr)) return true;
    }
    return false;
}

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool VisibleFrame(HWND hwnd, RECT& out);

// Returns true when hwnd occupies a whole display: either a regular maximized
// window (including one in the background) or a borderless/fullscreen window
// covering its monitor.  Foreground/z-order state is deliberately irrelevant.
// "out" is the visible screen-space rectangle that will be rounded.
bool ComputeTarget(HWND hwnd, RECT& out, int& outRadius) {
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    // Skip tool windows and click-through/transparent notification overlays.
    // Ordinary app windows, including borderless and fullscreen ones, pass.
    if (exStyle & (WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) return false;

    wchar_t cls[128] = {};
    if (GetClassNameW(hwnd, cls, 128) > 0 && IsExcludedClass(cls)) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        // Other virtual desktops / fully hidden windows are not shown.
        // MyDockFinder cloaks a real maximized window while it paints the
        // open/close transition, then restores it.  The open effect uses a
        // shell cloak; the close effect can use another cloak flag.  Keep an
        // already-tracked window alive for the entire handoff instead of
        // requiring it to look uncloaked on every 250 ms scan.
        const auto known = g_tracked.find(hwnd);
        const bool alreadyTracked = known != g_tracked.end() && known->second.pid == pid;
        const bool myDockTransition =
            IsMyDockFinderPresent() &&
            (alreadyTracked ||
             (cloaked == DWM_CLOAKED_SHELL && IsMyDockFinderAnimating()));
        if (!myDockTransition) return false;
    }

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    RECT visible{};
    if (!VisibleFrame(hwnd, visible)) visible = wr;
    if (visible.right - visible.left < 160 || visible.bottom - visible.top < 120) return false;

    // Pick the display on which this window is most visible.  This also lets a
    // background fullscreen window on a secondary display be tracked with that
    // display's own profile.
    HMONITOR mon = MonitorFromRect(&visible, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    const MonitorPref* pref = FindMonitorPref(mi.szDevice);
    if (!pref || !pref->enabled || pref->radiusDip <= 0) return false;
    const RECT& monitor = mi.rcMonitor;
    const RECT& work = mi.rcWork;

    auto covers = [](const RECT& a, const RECT& b) {
        return a.left <= b.left && a.top <= b.top && a.right >= b.right && a.bottom >= b.bottom;
    };
    const bool zoomed = IsZoomed(hwnd) != FALSE;
    const bool fullscreen = covers(wr, monitor) || covers(visible, monitor);
    const bool coversWork = covers(wr, work) || covers(visible, work);

    // This is the whole eligibility test: maximized or monitor-covering, no
    // foreground or "topmost visible window" requirement.  Multiple stacked
    // fullscreen windows are all tracked concurrently; the per-pixel visibility
    // mask decides which of their corner pixels are exposed.
    if (!zoomed && !fullscreen && !coversWork) return false;

    RECT frame = zoomed ? work : (fullscreen ? monitor : work);
    const int rw = frame.right - frame.left;
    const int rh = frame.bottom - frame.top;
    if (rw < 100 || rh < 100) return false;

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    int rad = MulDiv(pref->radiusDip, static_cast<int>(dpi), 96);
    if (rad < 1) rad = 1;
    const int maxRad = (std::min(rw, rh) - 1) / 2;
    if (maxRad < 1) return false;
    if (rad > maxRad) rad = maxRad;

    out = frame;
    outRadius = rad;
    return true;
}

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ProbeProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (dc) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool RegisterClasses() {
    WNDCLASSEXW overlay{};
    overlay.cbSize = sizeof(overlay);
    overlay.lpfnWndProc = OverlayProc;
    overlay.hInstance = g_inst;
    overlay.lpszClassName = kOverlayClass;
    if (!RegisterClassExW(&overlay)) return false;

    WNDCLASSEXW probe{};
    probe.cbSize = sizeof(probe);
    probe.lpfnWndProc = ProbeProc;
    probe.hInstance = g_inst;
    probe.lpszClassName = kProbeClass;
    if (!RegisterClassExW(&probe)) return false;
    return true;
}

void DestroyVisuals(Tracked& t) {
    for (int i = 0; i < 4; ++i) {
        if (t.overlay[i]) {
            DestroyWindow(t.overlay[i]);
            t.overlay[i] = nullptr;
        }
        t.corner[i] = {};
        t.visible[i] = false;
        t.mask[i].clear();
    }
    t.overlayCount = 0;
    t.backdropSize = 0;
    t.backdropFrame = {};
    for (auto& bg : t.backdrop) bg.clear();
}

void RestoreAll() {
    for (auto& kv : g_tracked) DestroyVisuals(kv.second);
    g_tracked.clear();
    if (g_probe) {
        DestroyWindow(g_probe);
        g_probe = nullptr;
    }
}

void EnsureProbe() {
    if (g_probe && IsWindow(g_probe)) return;
    g_probe = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                  WS_EX_TRANSPARENT | WS_EX_LAYERED,
                              kProbeClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, g_inst, nullptr);
    if (g_probe) {
        // Almost transparent to the user and to screen capture, but
        // PrintWindow still returns the DWM thumbnail painted into our surface.
        SetLayeredWindowAttributes(g_probe, 0, 1, LWA_ALPHA);
    }
}

bool VisibleFrame(HWND hwnd, RECT& out) {
    RECT visible{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &visible, sizeof(visible))) &&
        visible.right > visible.left && visible.bottom > visible.top) {
        out = visible;
        return true;
    }
    return GetWindowRect(hwnd, &out) != FALSE;
}

// Finds the first real window below the target that fully covers this corner.
// If there is no such window, the desktop wallpaper is the backdrop.
HWND FindBackdropSource(HWND target, const RECT& corner) {
    for (HWND h = GetWindow(target, GW_HWNDNEXT); h != nullptr; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h) || IsIconic(h)) continue;

        wchar_t cls[128] = {};
        const int n = GetClassNameW(h, cls, 128);
        if (n > 0) {
            if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0) break;
            if (IsExcludedClass(cls)) continue;
        }

        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ex & (WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) continue;
        const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
        if ((style & WS_CAPTION) != WS_CAPTION) continue;

        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) continue;

        // Another full-screen window that we also round is not a valid
        // backdrop: its raw corner is still square at sampling time.  Using it
        // would paint those square pixels into the front window's corner.
        // Look through it to the next backdrop (eventually the wallpaper).
        RECT candidateFrame{};
        int candidateRadius = 0;
        if (ComputeTarget(h, candidateFrame, candidateRadius)) continue;

        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) continue;

        RECT vr{};
        if (!VisibleFrame(h, vr)) continue;
        if (vr.left <= corner.left && vr.top <= corner.top &&
            vr.right >= corner.right && vr.bottom >= corner.bottom) {
            return h;
        }
    }
    HWND shell = GetShellWindow();
    if (!shell || !IsWindow(shell)) shell = FindWindowW(L"Progman", nullptr);
    return shell;
}

// Captures the pixels behind one corner using a nearly invisible DWM thumbnail
// probe. "corner" is in physical screen coordinates and size x size pixels.
bool SampleBackdrop(HWND target, const RECT& corner, int size, std::vector<uint32_t>& bg) {
    bg.assign(static_cast<size_t>(size) * static_cast<size_t>(size), 0);
    EnsureProbe();
    if (!g_probe) return false;

    HWND source = FindBackdropSource(target, corner);
    if (!source || !IsWindow(source)) return false;
    RECT sr{};
    if (!GetWindowRect(source, &sr)) return false;
    if (sr.left > corner.left || sr.top > corner.top || sr.right < corner.right || sr.bottom < corner.bottom) {
        return false;
    }

    SetWindowPos(g_probe, HWND_TOPMOST, corner.left, corner.top, size, size,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateWindow(g_probe);

    HTHUMBNAIL thumb = nullptr;
    HRESULT hr = DwmRegisterThumbnail(g_probe, source, &thumb);
    if (FAILED(hr) || !thumb) {
        ShowWindow(g_probe, SW_HIDE);
        return false;
    }

    DWM_THUMBNAIL_PROPERTIES props{};
    props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE |
                    DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    props.rcDestination = {0, 0, size, size};
    props.rcSource = {corner.left - sr.left, corner.top - sr.top,
                      corner.right - sr.left, corner.bottom - sr.top};
    props.opacity = 255;
    props.fVisible = TRUE;
    props.fSourceClientAreaOnly = FALSE;

    bool success = false;
    hr = DwmUpdateThumbnailProperties(thumb, &props);
    if (SUCCEEDED(hr)) {
        HDC screenDC = GetDC(nullptr);
        HDC memDC = screenDC ? CreateCompatibleDC(screenDC) : nullptr;
        if (memDC) {
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = size;
            bmi.bmiHeader.biHeight = -size;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP bmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (bmp && bits) {
                HGDIOBJ old = SelectObject(memDC, bmp);
                // DWM commits the thumbnail asynchronously.  PrintWindow on a
                // visible layered probe returns the full-brightness thumbnail
                // even though the probe itself has 1/255 opacity on screen.
                // Retry briefly until the first non-black pixels arrive.
                bool printed = false;
                bool hasColor = false;
                for (int attempt = 0; attempt < 20; ++attempt) {
                    DwmFlush();
                    if (attempt > 0) Sleep(4);
                    std::memset(bits, 0, static_cast<size_t>(size) * size * sizeof(uint32_t));
                    if (!PrintWindow(g_probe, memDC, PW_RENDERFULLCONTENT)) continue;
                    printed = true;
                    const uint32_t* px = static_cast<const uint32_t*>(bits);
                    for (size_t i = 0; i < static_cast<size_t>(size) * size; ++i) {
                        if (px[i] & 0x00FFFFFFu) {
                            hasColor = true;
                            break;
                        }
                    }
                    if (hasColor) break;
                }
                if (printed) {
                    std::memcpy(bg.data(), bits, static_cast<size_t>(size) * size * sizeof(uint32_t));
                    success = true;
                }
                SelectObject(memDC, old);
            }
            if (bmp) DeleteObject(bmp);
            DeleteDC(memDC);
        }
        if (screenDC) ReleaseDC(nullptr, screenDC);
    }

    DwmUnregisterThumbnail(thumb);
    ShowWindow(g_probe, SW_HIDE);
    DwmFlush();
    if (success && source == GetShellWindow()) {
        // Desktop-background samples are expensive to acquire. Reuse a recent
        // one when the next full-screen window appears so its corners exist
        // from the first frame of the opening animation.
        RememberBackdrop(corner, size, bg);
    }
    return success;
}

// Builds the premultiplied 32-bpp bitmap for one corner.  outsideAlpha is the
// antialiased fraction of a pixel that lies beyond the rounded rectangle.
bool PaintOverlay(HWND overlay, const RECT& corner, int cornerIndex,
                  const std::vector<uint32_t>& bg, const std::vector<uint8_t>& mask) {
    const int size = static_cast<int>(std::sqrt(static_cast<double>(bg.size())));
    if (size < 1 || static_cast<size_t>(size) * size != bg.size() ||
        mask.size() != bg.size())
        return false;

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);
    if (!screenDC || !memDC) {
        if (memDC) DeleteDC(memDC);
        if (screenDC) ReleaseDC(nullptr, screenDC);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return false;
    }

    const float r = static_cast<float>(size);
    const float cx = (cornerIndex == 0 || cornerIndex == 2) ? r : 0.0f;
    const float cy = (cornerIndex == 0 || cornerIndex == 1) ? r : 0.0f;
    uint32_t* dst = static_cast<uint32_t*>(bits);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const size_t index = static_cast<size_t>(y) * size + x;
            if (!mask[index]) {
                dst[index] = 0;
                continue;
            }
            const float dx = (static_cast<float>(x) + 0.5f) - cx;
            const float dy = (static_cast<float>(y) + 0.5f) - cy;
            float a = std::sqrt(dx * dx + dy * dy) - r + 0.5f;
            if (a < 0.0f) a = 0.0f;
            else if (a > 1.0f) a = 1.0f;
            const unsigned alpha = static_cast<unsigned>(a * 255.0f + 0.5f);
            const uint32_t p = bg[index];
            const unsigned b = p & 0xFFu;
            const unsigned g = (p >> 8) & 0xFFu;
            const unsigned rd = (p >> 16) & 0xFFu;
            const unsigned pm = (alpha << 24) |
                                (((rd * alpha + 127u) / 255u) << 16) |
                                (((g * alpha + 127u) / 255u) << 8) |
                                ((b * alpha + 127u) / 255u);
            dst[index] = pm;
        }
    }

    HGDIOBJ old = SelectObject(memDC, dib);
    POINT dstPt{corner.left, corner.top};
    POINT srcPt{0, 0};
    SIZE dims{size, size};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    const BOOL ok = UpdateLayeredWindow(overlay, screenDC, &dstPt, &dims, memDC, &srcPt, 0, &blend, ULW_ALPHA);
    SelectObject(memDC, old);
    DeleteObject(dib);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
    return ok != FALSE;
}

bool IsOverlayWindow(HWND h) {
    wchar_t cls[64] = {};
    if (GetClassNameW(h, cls, 64) == 0) return false;
    return wcscmp(cls, kOverlayClass) == 0 ||
           wcscmp(cls, L"WindowTools.BackdropProbe") == 0;
}

// Maximized windows live in the normal (non-topmost) z-order band.  Windows
// refuses to lift another process's window above such a full-screen window
// within that band (SetWindowPos(ov, target, ...) is silently ignored), so the
// corner layers are topmost.  To avoid stale masks over other apps, compute
// per-pixel visibility: the target supplies the rounded corner only where it
// is not covered by a window higher in the z-order.
void BuildVisibilityMask(HWND target, const RECT& corner, int size, std::vector<uint8_t>& mask) {
    mask.assign(static_cast<size_t>(size) * size, 1);
    for (HWND h = GetTopWindow(nullptr); h != nullptr; h = GetWindow(h, GW_HWNDNEXT)) {
        if (h == target) break;
        if (h == g_probe || IsOverlayWindow(h)) continue;   // our own transient/overlay layers
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        // Only opaque application windows occlude a target.  Explorer/shell
        // surfaces and utility overlays (input UI, GPU/notification layers)
        // can be "visible" full-screen rectangles without painting an opaque
        // pixel.  Treating those as occluders would mask every corner.
        const LONG_PTR ocEx = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (ocEx & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_LAYERED)) continue;
        wchar_t ocClass[128] = {};
        if (GetClassNameW(h, ocClass, 128) > 0 && IsExcludedClass(ocClass)) continue;

        // A higher tracked full-screen window with the same frame and radius
        // draws the identical antialiased corner pixels.  Treat it as
        // transparent here: every full-screen window, foreground or background,
        // keeps its own overlays instead of having them hidden by the front one.
        const auto selfIt = g_tracked.find(target);
        const auto ocIt = g_tracked.find(h);
        if (selfIt != g_tracked.end() && ocIt != g_tracked.end() &&
            ocIt->second.seen && ocIt->second.overlayCount == 4 &&
            ocIt->second.radius == selfIt->second.radius &&
            SameRect(ocIt->second.frame, selfIt->second.frame)) {
            continue;
        }

        // GetWindowRect includes the invisible DWM resize borders. A window
        // maximized on one monitor can therefore have a raw rectangle that
        // overlaps a neighbouring monitor by several pixels, even though it
        // paints nothing there. That used to hide the other monitor's corners.
        // Test occlusion against the pixels the window really shows instead.
        RECT wr{};
        if (!VisibleFrame(h, wr)) continue;
        if (wr.right <= wr.left || wr.bottom <= wr.top) continue;

        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0) {
            continue;
        }
        RECT hit{};
        if (!IntersectRect(&hit, &wr, &corner)) continue;
        const int x0 = (std::max)(hit.left, corner.left) - corner.left;
        const int x1 = (std::min)(hit.right, corner.right) - corner.left;
        const int y0 = (std::max)(hit.top, corner.top) - corner.top;
        const int y1 = (std::min)(hit.bottom, corner.bottom) - corner.top;
        if (x0 >= x1 || y0 >= y1) continue;
        for (int y = y0; y < y1; ++y) {
            std::memset(mask.data() + static_cast<size_t>(y) * size + x0, 0, x1 - x0);
        }
    }
}

void RefreshVisibility(HWND target, Tracked& t) {
    const int size = t.radius;
    const bool dockHold =
        GetTickCount64() < t.dockHoldUntil &&
        !t.mask[0].empty() && t.mask[1].size() == t.mask[2].size() &&
        t.mask[1].size() == t.mask[3].size();
    for (int i = 0; i < 4; ++i) {
        HWND ov = t.overlay[i];
        if (!ov) continue;
        if (dockHold && t.mask[i].size() == static_cast<size_t>(size) * size) {
            // Do not recompute visibility in the handoff window. MyDockFinder
            // briefly puts its animation helper above the uncloaked frame; a
            // normal mask would hide the corner for exactly that frame.
            t.visible[i] = true;
            SetWindowPos(ov, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            continue;
        }
        std::vector<uint8_t> mask;
        BuildVisibilityMask(target, t.corner[i], size, mask);
        const bool show = std::any_of(mask.begin(), mask.end(), [](uint8_t v) { return v != 0; });

        // A window moving over just part of the tile changes the visibility
        // mask but leaves some (or all) of the target's corner exposed.  Only
        // the covered pixels are cleared, and the rest keeps its antialiasing.
        if (t.mask[i] != mask) {
            if (t.backdropSize < size ||
                t.backdrop[i].size() != static_cast<size_t>(t.backdropSize) * t.backdropSize) {
                ShowWindow(ov, SW_HIDE);
                t.visible[i] = false;
                continue;
            }
            const bool left = (i == 0 || i == 2);
            const bool top = (i == 0 || i == 1);
            const int offsetX = left ? 0 : t.backdropSize - size;
            const int offsetY = top ? 0 : t.backdropSize - size;
            std::vector<uint32_t> tile(static_cast<size_t>(size) * size);
            for (int y = 0; y < size; ++y) {
                std::memcpy(tile.data() + static_cast<size_t>(y) * size,
                            t.backdrop[i].data() +
                                static_cast<size_t>(y + offsetY) * t.backdropSize + offsetX,
                            static_cast<size_t>(size) * sizeof(uint32_t));
            }
            if (!PaintOverlay(ov, t.corner[i], i, tile, mask)) {
                DestroyWindow(ov);
                t.overlay[i] = nullptr;
                t.mask[i].clear();
                t.visible[i] = false;
                --t.overlayCount;
                continue;
            }
            t.mask[i] = mask;
        }
        t.visible[i] = show;
        const bool currentlyVisible = IsWindowVisible(ov) != FALSE;
        if (show) {
            const LONG_PTR ex = GetWindowLongPtrW(ov, GWL_EXSTYLE);
            // MyDockFinder raises its layered animation surface above other
            // topmost windows while it hands the real window back. Z-order
            // changes arrive as WinEvents, so put every exposed corner back on
            // top immediately. Otherwise the newly uncloaked square frame is
            // visible for a frame before the next timer tick.
            if (!(ex & WS_EX_TOPMOST) || IsMyDockFinderPresent()) {
                SetWindowPos(ov, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            } else if (!currentlyVisible) {
                ShowWindow(ov, SW_SHOWNOACTIVATE);
            }
        } else if (currentlyVisible) {
            ShowWindow(ov, SW_HIDE);
        }
    }
}

void BuildVisuals(HWND target, Tracked& t) {
    const int size = t.radius;
    if (size < 1) return;

    const int frameWidth = t.frame.right - t.frame.left;
    const int frameHeight = t.frame.bottom - t.frame.top;
    const int maxAllowed = (std::min(frameWidth, frameHeight) - 1) / 2;
    UINT dpi = GetDpiForWindow(target);
    if (dpi == 0) dpi = 96;
    int sampleSize = MulDiv(kMaxRadius, static_cast<int>(dpi), 96);
    if (sampleSize > maxAllowed) sampleSize = maxAllowed;
    if (sampleSize < size) sampleSize = size;
    if (sampleSize < 1) return;

    // The wallpaper/window behind a target can change when the target moves
    // to another monitor. Resample the full-size tiles only in that case.
    if (t.backdropSize != sampleSize || !SameRect(t.backdropFrame, t.frame)) {
        for (auto& bg : t.backdrop) bg.clear();
        t.backdropSize = sampleSize;
        t.backdropFrame = t.frame;
    }

    t.corner[0] = {t.frame.left, t.frame.top, t.frame.left + size, t.frame.top + size};
    t.corner[1] = {t.frame.right - size, t.frame.top, t.frame.right, t.frame.top + size};
    t.corner[2] = {t.frame.left, t.frame.bottom - size, t.frame.left + size, t.frame.bottom};
    t.corner[3] = {t.frame.right - size, t.frame.bottom - size, t.frame.right, t.frame.bottom};

    for (int i = 0; i < 4; ++i) {
        t.mask[i].clear();
        const bool left = (i == 0 || i == 2);
        const bool top = (i == 0 || i == 1);
        if (t.backdrop[i].size() != static_cast<size_t>(sampleSize) * sampleSize) {
            RECT fullCorner{left ? t.frame.left : t.frame.right - sampleSize,
                            top ? t.frame.top : t.frame.bottom - sampleSize,
                            left ? t.frame.left + sampleSize : t.frame.right,
                            top ? t.frame.top + sampleSize : t.frame.bottom};
            // Cached tiles are desktop/wallpaper samples only. Use one only
            // when the desktop really is the next visible backdrop for this
            // particular window and corner.
            const bool desktopIsBackdrop =
                FindBackdropSource(target, fullCorner) == GetShellWindow();
            if (!(desktopIsBackdrop &&
                  TryCachedBackdrop(fullCorner, sampleSize, t.backdrop[i])) &&
                !SampleBackdrop(target, fullCorner, sampleSize, t.backdrop[i])) {
                t.backdrop[i].clear();
                if (t.overlay[i]) {
                    DestroyWindow(t.overlay[i]);
                    t.overlay[i] = nullptr;
                    --t.overlayCount;
                }
                continue;
            }
        }

        // Crop the current radius from the cached full-size backdrop tile.
        const int offsetX = left ? 0 : sampleSize - size;
        const int offsetY = top ? 0 : sampleSize - size;
        std::vector<uint32_t> tile(static_cast<size_t>(size) * size);
        for (int y = 0; y < size; ++y) {
            std::memcpy(tile.data() + static_cast<size_t>(y) * size,
                        t.backdrop[i].data() +
                            static_cast<size_t>(y + offsetY) * sampleSize + offsetX,
                        static_cast<size_t>(size) * sizeof(uint32_t));
        }

        HWND ov = t.overlay[i];
        if (ov && !IsWindow(ov)) {
            ov = t.overlay[i] = nullptr;
            t.overlayCount = 0;
            for (int k = 0; k < 4; ++k)
                if (t.overlay[k]) ++t.overlayCount;
        }
        bool created = false;
        if (!ov) {
            ov = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                 kOverlayClass, L"", WS_POPUP,
                                 t.corner[i].left, t.corner[i].top, size, size,
                                 nullptr, nullptr, g_inst, nullptr);
            if (!ov) continue;
            t.overlay[i] = ov;
            ++t.overlayCount;
            created = true;
        }
        // Repaint the existing layered window in place. UpdateLayeredWindow
        // changes position, size and pixels in one atomic composition step, so
        // the old rounded corners never disappear while dragging the slider.
        std::vector<uint8_t> mask;
        if (GetTickCount64() < t.dockHoldUntil) {
            mask.assign(static_cast<size_t>(size) * size, 1);
        } else {
            BuildVisibilityMask(target, t.corner[i], size, mask);
        }
        if (!PaintOverlay(ov, t.corner[i], i, tile, mask)) {
            DestroyWindow(ov);
            t.overlay[i] = nullptr;
            --t.overlayCount;
            continue;
        }
        t.mask[i] = std::move(mask);
        // A non-topmost layer cannot be placed above another process's
        // full-screen maximized window; use the topmost band instead.
        const LONG_PTR ex = GetWindowLongPtrW(ov, GWL_EXSTYLE);
        if (created || !(ex & WS_EX_TOPMOST)) {
            if (!SetWindowPos(ov, HWND_TOPMOST, 0, 0, 0, 0,
                              SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
                DestroyWindow(ov);
                t.overlay[i] = nullptr;
                --t.overlayCount;
                continue;
            }
        }
    }
    RefreshVisibility(target, t);
}

void ExtendDockHandoff(HWND hwnd, Tracked& t, ULONGLONG now) {
    // Only the actual open/close animation creates a handoff window. A window
    // merely sitting cloaked on another virtual desktop must not keep an
    // overlay raised forever.
    if (!IsMyDockFinderAnimating()) return;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        const ULONGLONG until = now + kDockHandoffMs;
        if (until > t.dockHoldUntil) t.dockHoldUntil = until;
    }
}

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM) {
    RECT frame{};
    int radius = 0;
    if (!ComputeTarget(hwnd, frame, radius)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    auto it = g_tracked.find(hwnd);
    if (it != g_tracked.end()) {
        if (it->second.pid == pid) {
            Tracked& t = it->second;
            t.seen = true;
            ExtendDockHandoff(hwnd, t, GetTickCount64());
            bool incomplete = false;
            for (int i = 0; i < 4; ++i) {
                if (!t.overlay[i] || t.backdrop[i].empty()) incomplete = true;
            }
            if (t.radius != radius || !SameRect(t.frame, frame) || incomplete) {
                t.frame = frame;
                t.radius = radius;
                BuildVisuals(hwnd, t);
            } else {
                RefreshVisibility(hwnd, t);
            }
            return TRUE;
        }
        DestroyVisuals(it->second);
        g_tracked.erase(it);
    }

    Tracked t{};
    t.pid = pid;
    t.frame = frame;
    t.radius = radius;
    t.seen = true;
    auto inserted = g_tracked.emplace(hwnd, t);
    ExtendDockHandoff(hwnd, inserted.first->second, GetTickCount64());
    BuildVisuals(hwnd, inserted.first->second);
    return TRUE;
}

void Scan() {
    bool anyEnabled = false;
    for (const auto& monitor : g_monitors) {
        if (monitor.enabled && monitor.radiusDip > 0) { anyEnabled = true; break; }
    }
    if (!anyEnabled) {
        if (!g_tracked.empty() || g_probe) RestoreAll();
        if (g_hidden) KillTimer(g_hidden, kDockRaiseTimerId);
        return;
    }
    if (g_scanning) return;
    g_scanning = true;

    for (auto& kv : g_tracked) kv.second.seen = false;
    EnumWindows(EnumProc, 0);
    const ULONGLONG now = GetTickCount64();
    ULONGLONG nextRetireIn = 0;
    bool dockHold = false;
    const bool dockAnim = IsMyDockFinderAnimating();
    for (auto it = g_tracked.begin(); it != g_tracked.end();) {
        // Retiring overlays are frozen during the close grace and do not need
        // the fast raise loop; only live targets are being handed back.
        if (it->second.seen && it->second.dockHoldUntil > now) dockHold = true;
        if (!it->second.seen) {
            if (it->second.missingSince == 0) it->second.missingSince = now;
            if (dockAnim) {
                // Measured MyDockFinder open sequence: the previously maximized
                // window is un-maximized while its animation is drawn, stays
                // ineligible for longer than the normal grace period, then is
                // maximized again while the animation host is still visible.
                // The whole interval belongs to one transition. Its old corner
                // layers remained above the animation host (z-order trace);
                // they only vanished because the grace period expired 400 ms
                // before the real window became maximized again. Restart the
                // grace clock on every animation-observed scan, and remember
                // that this absent window is part of the animation. Once it is
                // seen again below, normal tracking resumes without rebuilding.
                it->second.missingSince = now;
            }
            const ULONGLONG elapsed = now - it->second.missingSince;
            const ULONGLONG grace = IsMyDockFinderPresent() ? kMyDockRetireGraceMs
                                                             : kRetireGraceMs;
            if (elapsed < grace) {
                // Keep the last composited corners on screen while DWM fades
                // or animates the disappearing window. Do not query the old
                // HWND here: it may already be destroyed.
                const ULONGLONG remaining = grace - elapsed;
                if (nextRetireIn == 0 || remaining < nextRetireIn) nextRetireIn = remaining;
                ++it;
                continue;
            }
            DestroyVisuals(it->second);
            it = g_tracked.erase(it);
        } else {
            it->second.missingSince = 0;
            ++it;
        }
    }
    if (g_hidden) {
        if (nextRetireIn != 0) {
            SetTimer(g_hidden, kRetireTimerId, static_cast<UINT>(nextRetireIn), nullptr);
        } else {
            KillTimer(g_hidden, kRetireTimerId);
        }
        if (dockHold) {
            SetTimer(g_hidden, kDockRaiseTimerId, kDockRaiseIntervalMs, nullptr);
        } else {
            KillTimer(g_hidden, kDockRaiseTimerId);
        }
    }
    g_scanning = false;
}

// The next timer scan compares each window's radius to its tracked radius and
// repaints only the cached tiles that changed.
void NotifyOptionsChanged() {}

}  // namespace Rounding

// ---------------------------------------------------------------------------
// Settings storage
// ---------------------------------------------------------------------------

std::wstring GetExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return std::wstring();
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring GetExeDir() {
    const std::wstring exe = GetExePath();
    const size_t pos = exe.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : exe.substr(0, pos);
}

void InitSettingsPath() {
    // Portable layout: keep the handful of preferences next to the exe so the
    // folder (exe + optional WindowTools.ini) can be moved as one unit.  The file
    // is optional and is only created when the user changes a setting.
    g_settingsPath = GetExeDir() + L"\\WindowTools.ini";
    const std::wstring legacyPath = GetExeDir() + L"\\MaxRound.ini";
    if (GetFileAttributesW(g_settingsPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(legacyPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        CopyFileW(legacyPath.c_str(), g_settingsPath.c_str(), TRUE);
    }
}

void SyncMirrorFromMonitor() {
    if (g_monitorIndex < g_monitors.size()) {
        g_enabled = g_monitors[g_monitorIndex].enabled;
        g_radiusDip = g_monitors[g_monitorIndex].radiusDip;
    } else {
        g_enabled = g_defaultEnabled;
        g_radiusDip = g_defaultRadius;
    }
}

struct FoundMonitor {
    std::wstring device;
    RECT bounds{};
    bool primary = false;
};

BOOL CALLBACK CollectMonitorProc(HMONITOR mon, HDC, LPRECT, LPARAM param) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(mon, &info)) {
        reinterpret_cast<std::vector<FoundMonitor>*>(param)->push_back(
            {info.szDevice, info.rcMonitor, (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
    }
    return TRUE;
}

// Every physical monitor gets its own profile, keyed by the stable display
// device name (for example \\.\DISPLAY1).  The previous [settings] section is
// kept as the default for a monitor that has never been configured.
void RefreshMonitors() {
    std::wstring previousDevice;
    if (g_monitorIndex < g_monitors.size()) previousDevice = g_monitors[g_monitorIndex].device;

    std::vector<FoundMonitor> found;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitorProc, reinterpret_cast<LPARAM>(&found));
    std::sort(found.begin(), found.end(), [](const FoundMonitor& a, const FoundMonitor& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.bounds.top != b.bounds.top) return a.bounds.top < b.bounds.top;
        return a.bounds.left < b.bounds.left;
    });

    std::vector<MonitorPref> next;
    for (size_t i = 0; i < found.size(); ++i) {
        const FoundMonitor& fm = found[i];
        MonitorPref pref;
        pref.device = fm.device;
        const auto old = std::find_if(g_monitors.begin(), g_monitors.end(),
                                      [&](const MonitorPref& m) { return m.device == fm.device; });
        if (old != g_monitors.end()) {
            pref.radiusDip = old->radiusDip;
            pref.enabled = old->enabled;
        } else {
            const std::wstring section = L"monitor." + fm.device;
            pref.radiusDip = static_cast<int>(GetPrivateProfileIntW(
                section.c_str(), L"radius", g_defaultRadius, g_settingsPath.c_str()));
            pref.enabled = GetPrivateProfileIntW(section.c_str(), L"enabled",
                                                 g_defaultEnabled ? 1 : 0,
                                                 g_settingsPath.c_str()) != 0;
        }
        pref.radiusDip = std::clamp(pref.radiusDip, kMinRadius, kMaxRadius);
        wchar_t label[160]{};
        swprintf_s(label, L"显示器 %zu%s  ·  %ld × %ld", i + 1, fm.primary ? L"（主显示器）" : L"",
                   fm.bounds.right - fm.bounds.left, fm.bounds.bottom - fm.bounds.top);
        pref.label = label;
        next.push_back(std::move(pref));
    }
    g_monitors = std::move(next);
    g_monitorIndex = 0;
    if (!previousDevice.empty()) {
        for (size_t i = 0; i < g_monitors.size(); ++i) {
            if (g_monitors[i].device == previousDevice) { g_monitorIndex = i; break; }
        }
    }
    SyncMirrorFromMonitor();
    UpdateMonitorCombo();
}

void LoadSettings() {
    g_defaultRadius = kDefaultRadius;
    g_defaultEnabled = true;
    if (!g_settingsPath.empty()) {
        g_defaultRadius = static_cast<int>(GetPrivateProfileIntW(
            L"settings", L"radius", kDefaultRadius, g_settingsPath.c_str()));
        g_defaultRadius = std::clamp(g_defaultRadius, kMinRadius, kMaxRadius);
        g_defaultEnabled = GetPrivateProfileIntW(L"settings", L"enabled", 1,
                                                 g_settingsPath.c_str()) != 0;
    }
    g_monitors.clear();
    RefreshMonitors();
}

void SaveSettings() {
    if (g_settingsPath.empty()) return;
    wchar_t num[16];
    for (const auto& monitor : g_monitors) {
        const std::wstring section = L"monitor." + monitor.device;
        swprintf_s(num, L"%d", monitor.radiusDip);
        WritePrivateProfileStringW(section.c_str(), L"radius", num, g_settingsPath.c_str());
        WritePrivateProfileStringW(section.c_str(), L"enabled", monitor.enabled ? L"1" : L"0",
                                   g_settingsPath.c_str());
    }
    const bool useActive = g_monitorIndex < g_monitors.size();
    swprintf_s(num, L"%d", useActive ? g_monitors[g_monitorIndex].radiusDip : g_defaultRadius);
    WritePrivateProfileStringW(L"settings", L"radius", num, g_settingsPath.c_str());
    const bool enabled = useActive ? g_monitors[g_monitorIndex].enabled : g_defaultEnabled;
    WritePrivateProfileStringW(L"settings", L"enabled", enabled ? L"1" : L"0", g_settingsPath.c_str());
}

// ---------------------------------------------------------------------------
// Autostart via Windows Task Scheduler.
//
// The task runs only for the current user, after that user logs on, with the
// normal (limited) interactive token. Registering a task needs administrator
// rights, so a medium-integrity process calls the elevated schtasks.exe helper
// through the standard Windows elevation prompt. The task definition is
// written as UTF-16 XML beside the portable exe and uses the current user's
// SID, which also works for account names containing spaces or non-ASCII text.
// ---------------------------------------------------------------------------

constexpr wchar_t kTaskName[] = L"WindowTools";

std::wstring SystemSchtasksPath() {
    wchar_t systemDir[MAX_PATH] = {};
    const UINT count = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (count > 0 && count < MAX_PATH) {
        std::wstring path(systemDir, count);
        path += L"\\schtasks.exe";
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    }
    return L"schtasks.exe";
}

std::wstring CurrentUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        return {};
    }
    std::vector<unsigned char> buffer(needed);
    std::wstring result;
    if (GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed)) {
        const TOKEN_USER* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
        LPWSTR sid = nullptr;
        if (ConvertSidToStringSidW(user->User.Sid, &sid)) {
            result = sid;
            LocalFree(sid);
        }
    }
    CloseHandle(token);
    return result;
}

std::wstring XmlEscape(const std::wstring& input) {
    std::wstring out;
    out.reserve(input.size());
    for (wchar_t ch : input) {
        switch (ch) {
        case L'&':  out += L"&amp;";  break;
        case L'<':  out += L"&lt;";   break;
        case L'>':  out += L"&gt;";   break;
        case L'"':  out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default:    out.push_back(ch); break;
        }
    }
    return out;
}

bool WriteUtf16File(const std::wstring& path, const std::wstring& text) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::vector<wchar_t> data;
    data.reserve(text.size() + 1);
    data.push_back(static_cast<wchar_t>(0xFEFF));   // UTF-16LE BOM for schtasks /XML
    data.insert(data.end(), text.begin(), text.end());
    DWORD written = 0;
    const DWORD bytes = static_cast<DWORD>(data.size() * sizeof(wchar_t));
    const BOOL ok = WriteFile(file, data.data(), bytes, &written, nullptr);
    CloseHandle(file);
    return ok && written == bytes;
}

std::wstring BuildAutostartTaskXml(const std::wstring& userSid) {
    const std::wstring exe = GetExePath();
    const std::wstring dir = GetExeDir();
    if (exe.empty() || dir.empty() || userSid.empty()) return {};

    std::wstring xml;
    xml += L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n";
    xml += L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n";
    xml += L"  <RegistrationInfo>\r\n";
    xml += L"    <Description>WindowTools 开机自启动</Description>\r\n";
    xml += L"    <URI>\\WindowTools</URI>\r\n";
    xml += L"  </RegistrationInfo>\r\n";
    xml += L"  <Triggers>\r\n";
    xml += L"    <LogonTrigger>\r\n";
    xml += L"      <Enabled>true</Enabled>\r\n";
    xml += L"      <UserId>" + userSid + L"</UserId>\r\n";
    xml += L"      <Delay>PT3S</Delay>\r\n";
    xml += L"    </LogonTrigger>\r\n";
    xml += L"  </Triggers>\r\n";
    xml += L"  <Principals>\r\n";
    xml += L"    <Principal id=\"Author\">\r\n";
    xml += L"      <UserId>" + userSid + L"</UserId>\r\n";
    xml += L"      <LogonType>InteractiveToken</LogonType>\r\n";
    xml += L"      <RunLevel>LeastPrivilege</RunLevel>\r\n";
    xml += L"    </Principal>\r\n";
    xml += L"  </Principals>\r\n";
    xml += L"  <Settings>\r\n";
    xml += L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n";
    xml += L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n";
    xml += L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n";
    xml += L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n";
    xml += L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n";
    xml += L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n";
    xml += L"    <IdleSettings>\r\n";
    xml += L"      <StopOnIdleEnd>false</StopOnIdleEnd>\r\n";
    xml += L"      <RestartOnIdle>false</RestartOnIdle>\r\n";
    xml += L"    </IdleSettings>\r\n";
    xml += L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n";
    xml += L"    <Enabled>true</Enabled>\r\n";
    xml += L"    <Hidden>false</Hidden>\r\n";
    xml += L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n";
    xml += L"    <WakeToRun>false</WakeToRun>\r\n";
    xml += L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n";
    xml += L"    <Priority>7</Priority>\r\n";
    xml += L"  </Settings>\r\n";
    xml += L"  <Actions Context=\"Author\">\r\n";
    xml += L"    <Exec>\r\n";
    xml += L"      <Command>" + XmlEscape(exe) + L"</Command>\r\n";
    xml += L"      <Arguments>--autostart</Arguments>\r\n";
    xml += L"      <WorkingDirectory>" + XmlEscape(dir) + L"</WorkingDirectory>\r\n";
    xml += L"    </Exec>\r\n";
    xml += L"  </Actions>\r\n";
    xml += L"</Task>\r\n";
    return xml;
}

bool QueryAutostartTask() {
    // The Task Scheduler keeps each registered task as a file under
    // System32\Tasks. Reading its attributes works for a medium-integrity
    // user and avoids starting a console helper just to refresh the UI.
    wchar_t systemDir[MAX_PATH] = {};
    const UINT count = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (count == 0 || count >= MAX_PATH) return false;
    std::wstring taskPath(systemDir, count);
    taskPath += L"\\Tasks\\";
    taskPath += kTaskName;
    const DWORD attributes = GetFileAttributesW(taskPath.c_str());
    const bool exists = attributes != INVALID_FILE_ATTRIBUTES &&
                        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    return exists;
}

// Runs SCHTASKS.EXE elevated. ShellExecuteExW shows the normal Windows UAC
// consent dialog (the user sees the trusted Windows prompt, not a custom one);
// ERROR_CANCELLED simply means the user declined. Returns true when the helper
// process ran to completion and fills exitCode with its exit status.
bool RunElevatedTaskCommand(const std::wstring& arguments, DWORD* exitCode) {
    if (exitCode) *exitCode = 1;
    const std::wstring schtasks = SystemSchtasksPath();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.hwnd = (g_settings && IsWindowVisible(g_settings)) ? g_settings : nullptr;
    info.lpVerb = L"runas";
    info.lpFile = schtasks.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_HIDE;
    const BOOL shellOk = ShellExecuteExW(&info);
    if (!shellOk || !info.hProcess) return false;

    const DWORD waited = WaitForSingleObject(info.hProcess, 60000);
    DWORD code = 1;
    if (waited == WAIT_TIMEOUT) {
        TerminateProcess(info.hProcess, 1);
    } else if (waited == WAIT_OBJECT_0) {
        GetExitCodeProcess(info.hProcess, &code);
    }
    CloseHandle(info.hProcess);
    if (exitCode) *exitCode = code;
    return waited == WAIT_OBJECT_0;
}

bool IsAutostartEnabled() {
    return QueryAutostartTask();
}

bool SetAutostart(bool on) {
    if (!on) {
        if (!QueryAutostartTask()) return true;
        DWORD exitCode = 1;
        if (!RunElevatedTaskCommand(L"/Delete /TN \"" + std::wstring(kTaskName) + L"\" /F",
                                    &exitCode)) {
            return false;
        }
        return exitCode == 0;
    }

    const std::wstring userSid = CurrentUserSidString();
    const std::wstring xml = BuildAutostartTaskXml(userSid);
    if (xml.empty()) return false;

    // Keep the temporary task XML beside the portable exe. Besides making the
    // elevated schtasks.exe able to read it reliably, this avoids a denied
    // write to the user's Temp folder on locked-down accounts.
    const std::wstring xmlPath = GetExeDir() + L"\\WindowTools-task-" +
                                std::to_wstring(GetCurrentProcessId()) + L".xml";
    if (!WriteUtf16File(xmlPath, xml)) return false;

    DWORD exitCode = 1;
    const std::wstring arguments =
        L"/Create /TN \"" + std::wstring(kTaskName) + L"\" /XML \"" + xmlPath + L"\" /F";
    const bool launched = RunElevatedTaskCommand(arguments, &exitCode);
    DeleteFileW(xmlPath.c_str());
    if (!launched || exitCode != 0) return false;
    // The Task Scheduler service usually writes the task file immediately;
    // retry briefly to tolerate a small delay right after registration.
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (QueryAutostartTask()) return true;
        Sleep(100);
    }
    return false;
}


// ---------------------------------------------------------------------------
// Small UI helpers
// ---------------------------------------------------------------------------

HFONT CreateUiFont(int points, int weight, UINT dpi) {
    return CreateFontW(-MulDiv(points, static_cast<int>(dpi), 72), 0, 0, 0, weight, FALSE, FALSE,
                       FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

void ApplyFonts(HWND hwnd, UINT dpi) {
    HFONT ft = CreateUiFont(17, FW_SEMIBOLD, dpi);
    HFONT fb = CreateUiFont(10, FW_NORMAL, dpi);
    HFONT fs = CreateUiFont(9, FW_NORMAL, dpi);
    HFONT fv = CreateUiFont(11, FW_SEMIBOLD, dpi);

    const struct { int id; HFONT font; } items[] = {
        {IDC_TITLE, ft},
        {IDC_MONITOR_LABEL, fb},
        {IDC_MONITOR, fb},
        {IDC_ENABLED, fb},
        {IDC_RADIUS_LABEL, fb},
        {IDC_RADIUS_VALUE, fv},
        {IDC_RADIUS, fb},
        {IDC_SLIDER_MIN, fs},
        {IDC_SLIDER_MAX, fs},
        {IDC_AUTOSTART, fb},
        {IDC_NOTE, fs},
        {IDC_EXITAPP, fb},
        {IDCANCEL, fb},
    };
    for (const auto& item : items) {
        if (HWND c = GetDlgItem(hwnd, item.id)) {
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(item.font), TRUE);
        }
    }

    if (g_fontTitle) DeleteObject(g_fontTitle);
    if (g_fontBody) DeleteObject(g_fontBody);
    if (g_fontSmall) DeleteObject(g_fontSmall);
    if (g_fontValue) DeleteObject(g_fontValue);
    g_fontTitle = ft;
    g_fontBody = fb;
    g_fontSmall = fs;
    g_fontValue = fv;
}

void LayoutSettings(HWND hwnd) {
    const int cw = Dip(kClientWidthDip);
    const int margin = Dip(28);

    auto place = [hwnd](int id, int x, int y, int w, int h) {
        if (HWND c = GetDlgItem(hwnd, id)) {
            SetWindowPos(c, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    };

    place(IDC_TITLE, margin, Dip(20), cw - 2 * margin, Dip(36));
    place(IDC_MONITOR_LABEL, margin, Dip(70), Dip(60), Dip(24));
    place(IDC_MONITOR, margin + Dip(62), Dip(66), cw - 2 * margin - Dip(62), Dip(230));

    g_previewRect = {margin, Dip(104), cw - margin, Dip(192)};

    place(IDC_ENABLED, margin - Dip(4), Dip(206), Dip(260), Dip(26));
    place(IDC_RADIUS_LABEL, margin, Dip(243), Dip(160), Dip(24));
    place(IDC_RADIUS_VALUE, cw - margin - Dip(120), Dip(241), Dip(120), Dip(28));
    place(IDC_RADIUS, margin - Dip(8), Dip(270), cw - 2 * (margin - Dip(8)), Dip(32));
    place(IDC_SLIDER_MIN, margin + Dip(2), Dip(300), Dip(30), Dip(18));
    place(IDC_SLIDER_MAX, cw - margin - Dip(50), Dip(300), Dip(50), Dip(18));

    place(IDC_AUTOSTART, margin - Dip(4), Dip(337), cw - 2 * margin + Dip(8), Dip(26));
    place(IDC_NOTE, margin, Dip(366), cw - 2 * margin, Dip(22));
    place(IDC_EXITAPP, margin, Dip(396), Dip(142), Dip(32));
    place(IDCANCEL, cw - margin - Dip(88), Dip(396), Dip(88), Dip(32));

    InvalidateRect(hwnd, &g_previewRect, FALSE);
}

void AddRoundedRect(GraphicsPath& path, const RectF& r, float radius) {
    if (radius <= 0.01f) {
        path.AddRectangle(r);
        return;
    }
    float d = radius * 2.0f;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void AddTopLeftRoundedRect(GraphicsPath& path, const RectF& r, float radius) {
    float rad = std::min(radius, std::min(r.Width, r.Height));
    if (rad <= 0.01f) {
        path.AddRectangle(r);
        return;
    }
    const float d = rad * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddLine(r.X + rad, r.Y, r.X + r.Width, r.Y);
    path.AddLine(r.X + r.Width, r.Y, r.X + r.Width, r.Y + r.Height);
    path.AddLine(r.X + r.Width, r.Y + r.Height, r.X, r.Y + r.Height);
    path.AddLine(r.X, r.Y + r.Height, r.X, r.Y + rad);
    path.CloseFigure();
}

void DrawPreview(Graphics& g, const RECT& rc, UINT dpi, bool enabled, int radiusDip) {
    const auto S = [dpi](float v) { return static_cast<float>(MulDiv(static_cast<int>(v), static_cast<int>(dpi), 96)); };
    const float x = static_cast<float>(rc.left);
    const float y = static_cast<float>(rc.top);
    const float w = static_cast<float>(rc.right - rc.left);
    const float h = static_cast<float>(rc.bottom - rc.top);

    // Single inner card, with only its top-left corner rounded.  There is no
    // outer frame around the preview.
    RectF card(x, y, w, h);
    float rad = enabled ? S(static_cast<float>(radiusDip)) : 0.0f;

    GraphicsPath cardPath;
    AddTopLeftRoundedRect(cardPath, card, rad);
    if (enabled) {
        // Start/end at opposite corners so the gradient covers the whole card
        // (points outside the gradient span would otherwise tile).
        LinearGradientBrush cardBrush(PointF(card.X, card.Y),
                                      PointF(card.X + card.Width, card.Y + card.Height),
                                      Color(255, 116, 170, 255), Color(255, 34, 80, 222));
        g.FillPath(&cardBrush, &cardPath);
    } else {
        LinearGradientBrush cardBrush(PointF(card.X, card.Y),
                                      PointF(card.X, card.Y + card.Height),
                                      Color(255, 200, 208, 222), Color(255, 158, 170, 188));
        g.FillPath(&cardBrush, &cardPath);
    }

    // Three stylized title-bar dots to read as a window.
    const float d = S(6);
    const float gap = S(7);
    const float dx = card.X + S(18);
    const float dy = card.Y + S(15);
    const BYTE alpha = enabled ? 190 : 135;
    for (int i = 0; i < 3; ++i) {
        SolidBrush dot(Color(alpha, 255, 255, 255));
        g.FillEllipse(&dot, dx + i * (d + gap), dy, d, d);
    }
}

HWND MakeControl(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
}

void CreateSettingsControls(HWND hwnd) {
    MakeControl(hwnd, WC_STATIC, L"WindowTools", SS_LEFT | SS_CENTERIMAGE, IDC_TITLE);
    MakeControl(hwnd, WC_STATIC, L"显示器", SS_LEFT | SS_CENTERIMAGE, IDC_MONITOR_LABEL);
    MakeControl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_MONITOR);
    MakeControl(hwnd, WC_BUTTON, L"启用圆角效果", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_ENABLED);
    MakeControl(hwnd, WC_STATIC, L"圆角半径", SS_LEFT | SS_CENTERIMAGE, IDC_RADIUS_LABEL);
    MakeControl(hwnd, WC_STATIC, RadiusText().c_str(), SS_RIGHT | SS_CENTERIMAGE | SS_NOPREFIX, IDC_RADIUS_VALUE);

    HWND slider = MakeControl(hwnd, TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, IDC_RADIUS);
    SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(kMinRadius, kMaxRadius));
    SendMessageW(slider, TBM_SETPAGESIZE, 0, 4);
    SendMessageW(slider, TBM_SETLINESIZE, 0, 1);
    SendMessageW(slider, TBM_SETPOS, TRUE, g_radiusDip);

    MakeControl(hwnd, WC_STATIC, L"0", SS_LEFT | SS_CENTERIMAGE, IDC_SLIDER_MIN);
    MakeControl(hwnd, WC_STATIC, L"48", SS_RIGHT | SS_CENTERIMAGE, IDC_SLIDER_MAX);

    MakeControl(hwnd, WC_BUTTON, L"登录 Windows 后自动启动（驻留托盘）", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_AUTOSTART);
    MakeControl(hwnd, WC_STATIC, L"关闭后仅在系统托盘驻留；单击托盘图标可重新打开。", SS_LEFT | SS_CENTERIMAGE, IDC_NOTE);
    MakeControl(hwnd, WC_BUTTON, L"退出 WindowTools", BS_PUSHBUTTON | WS_TABSTOP, IDC_EXITAPP);
    MakeControl(hwnd, WC_BUTTON, L"关闭", BS_DEFPUSHBUTTON | WS_TABSTOP, IDCANCEL);
}

void UpdateMonitorCombo() {
    if (!g_settings) return;
    HWND combo = GetDlgItem(g_settings, IDC_MONITOR);
    if (!combo) return;
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (const auto& monitor : g_monitors) {
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(monitor.label.c_str()));
    }
    SendMessageW(combo, CB_SETCURSEL,
                 g_monitorIndex < g_monitors.size() ? static_cast<WPARAM>(g_monitorIndex) : static_cast<WPARAM>(-1), 0);
}

void SyncSettingsUI() {
    if (!g_settings) return;
    SendDlgItemMessageW(g_settings, IDC_MONITOR, CB_SETCURSEL, g_monitorIndex, 0);
    SendDlgItemMessageW(g_settings, IDC_ENABLED, BM_SETCHECK, g_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(g_settings, IDC_AUTOSTART, BM_SETCHECK, IsAutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(g_settings, IDC_RADIUS, TBM_SETPOS, TRUE, g_radiusDip);
    SetDlgItemTextW(g_settings, IDC_RADIUS_VALUE, RadiusText().c_str());
    InvalidateRect(g_settings, &g_previewRect, FALSE);
}

void SetEnabled(bool enabled) {
    if (g_monitorIndex >= g_monitors.size()) return;
    g_monitors[g_monitorIndex].enabled = enabled;
    g_enabled = enabled;
    SaveSettings();
    Rounding::Scan();
    SyncSettingsUI();
}

void SetRadiusDip(int dip) {
    if (g_monitorIndex >= g_monitors.size()) return;
    dip = std::clamp(dip, kMinRadius, kMaxRadius);
    g_monitors[g_monitorIndex].radiusDip = dip;
    g_radiusDip = dip;
    SaveSettings();
    if (g_settings) {
        SetDlgItemTextW(g_settings, IDC_RADIUS_VALUE, RadiusText().c_str());
        InvalidateRect(g_settings, &g_previewRect, FALSE);
    }
    Rounding::NotifyOptionsChanged();
}

void HideSettings() {
    if (!g_settings) return;
    // Closing the settings window only hides it. Do not minimize it to the
    // taskbar: a resident tray application should leave just its notification
    // icon there. The tray callback (or launching the exe again) restores it.
    ShowWindow(g_settings, SW_HIDE);
}

void ShowSettings() {
    if (!g_settings) {
        const UINT sysDpi = GetDpiForSystem() ? GetDpiForSystem() : 96;
        RECT rc{0, 0, MulDiv(kClientWidthDip, static_cast<int>(sysDpi), 96),
                MulDiv(kClientHeightDip, static_cast<int>(sysDpi), 96)};
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
        const DWORD exStyle = WS_EX_APPWINDOW;
        AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, sysDpi);

        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        const int x = work.left + ((work.right - work.left) - w) / 2;
        const int y = work.top + ((work.bottom - work.top) - h) / 2;

        HWND created = CreateWindowExW(exStyle, kSettingsClass, L"WindowTools", style,
                                       x, y, w, h, nullptr, nullptr, g_inst, nullptr);
        g_settings = created;
        if (!created) {
            MessageBoxW(nullptr, L"无法创建设置窗口。", L"WindowTools", MB_OK | MB_ICONERROR);
            return;
        }
    }
    SyncSettingsUI();
    if (IsIconic(g_settings)) ShowWindow(g_settings, SW_RESTORE);
    ShowWindow(g_settings, SW_SHOW);
    SetForegroundWindow(g_settings);
}

// ---------------------------------------------------------------------------
// Settings window procedure
// ---------------------------------------------------------------------------

LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_settings = hwnd;
        g_dpi = GetDpiForWindow(hwnd);
        if (g_dpi == 0) g_dpi = 96;

        // Keep a light title bar above the light settings surface.
        BOOL dark = FALSE;
        DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

        CreateSettingsControls(hwnd);
        ApplyFonts(hwnd, g_dpi);
        LayoutSettings(hwnd);
        UpdateMonitorCombo();
        SyncSettingsUI();
        return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        const RECT* suggested = reinterpret_cast<const RECT*>(lp);
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left, suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        ApplyFonts(hwnd, g_dpi);
        LayoutSettings(hwnd);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        {
            Graphics g(hdc);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
            g.SetCompositingQuality(CompositingQualityHighQuality);
            DrawPreview(g, g_previewRect, g_dpi, g_enabled, g_radiusDip);

            // Hairline divider between the effect settings and the startup settings.
            const int m = Dip(28);
            const int y = Dip(330);
            const int width = std::max(1, Dip(kClientWidthDip - 56));
            const int height = std::max(1, Dip(1));
            SolidBrush line(Color(255, 231, 236, 245));
            g.FillRectangle(&line, static_cast<REAL>(m), static_cast<REAL>(y),
                            static_cast<REAL>(width), static_cast<REAL>(height));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        HWND ctrl = reinterpret_cast<HWND>(lp);
        const int id = GetDlgCtrlID(ctrl);
        COLORREF color = RGB(31, 41, 55);
        switch (id) {
        case IDC_TITLE:        color = RGB(17, 24, 39);    break;
        case IDC_SUBTITLE:     color = RGB(100, 116, 139); break;
        case IDC_MONITOR_LABEL:
        case IDC_RADIUS_LABEL: color = RGB(55, 65, 81);    break;
        case IDC_RADIUS_VALUE: color = RGB(37, 99, 235);   break;
        case IDC_NOTE:
        case IDC_SLIDER_MIN:
        case IDC_SLIDER_MAX:   color = RGB(130, 143, 163); break;
        default: break;
        }
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, color);
        return reinterpret_cast<LRESULT>(g_whiteBrush);
    }
    case WM_HSCROLL: {
        HWND slider = reinterpret_cast<HWND>(lp);
        if (slider && slider == GetDlgItem(hwnd, IDC_RADIUS)) {
            const int pos = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
            SetRadiusDip(pos);
            return 0;
        }
        break;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);

        // The dialog manager sends IDCANCEL for Esc/Enter; the close button sends BN_CLICKED.
        if (id == IDCANCEL) {
            HideSettings();
            return 0;
        }
        if (id == IDC_EXITAPP && (code == BN_CLICKED || lp == 0)) {
            if (g_hidden) PostMessageW(g_hidden, WM_CLOSE, 0, 0);
            return 0;
        }
        if (id == IDC_MONITOR && code == CBN_SELCHANGE) {
            const int selected = static_cast<int>(SendDlgItemMessageW(hwnd, IDC_MONITOR, CB_GETCURSEL, 0, 0));
            if (selected >= 0 && static_cast<size_t>(selected) < g_monitors.size()) {
                g_monitorIndex = static_cast<size_t>(selected);
                SyncMirrorFromMonitor();
                SyncSettingsUI();
            }
            return 0;
        }
        if (code == BN_CLICKED) {
            switch (id) {
            case IDC_ENABLED: {
                const bool on = Button_GetCheck(reinterpret_cast<HWND>(lp)) == BST_CHECKED;
                SetEnabled(on);
                return 0;
            }
            case IDC_AUTOSTART: {
                const bool on = Button_GetCheck(reinterpret_cast<HWND>(lp)) == BST_CHECKED;
                if (!SetAutostart(on)) {
                    MessageBoxW(hwnd,
                                L"无法修改开机启动设置。\n创建或删除开机任务需要你的管理员授权。",
                                L"WindowTools", MB_OK | MB_ICONWARNING);
                    SyncSettingsUI();
                }
                return 0;
            }
            default:
                break;
            }
        }
        break;
    }
    case WM_CLOSE:
        HideSettings();
        return 0;
    case WM_DESTROY:
        if (g_settings == hwnd) g_settings = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Tray icon and hidden message window
// ---------------------------------------------------------------------------

void AddTrayIcon() {
    if (g_trayAdded || !g_hidden) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hidden;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = g_icon;
    wcscpy_s(nid.szTip, L"WindowTools");

    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        // Modern notification protocol: wParam gives the anchor and lParam's
        // low word gives the event (NIN_SELECT / WM_CONTEXTMENU / ...).
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        g_trayAdded = true;
    } else {
        // Explorer may not be ready during sign-in; the scan timer retries.
        g_trayAdded = false;
    }
}

void RemoveTrayIcon() {
    if (!g_trayAdded || !g_hidden) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hidden;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

void ShowTrayMenu(HWND owner) {
    POINT pt{};
    GetCursorPos(&pt);
    // The tray is usually on one particular display, so menu commands apply
    // to the display under the pointer.
    const HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        for (size_t i = 0; i < g_monitors.size(); ++i) {
            if (g_monitors[i].device == mi.szDevice) {
                g_monitorIndex = i;
                SyncMirrorFromMonitor();
                break;
            }
        }
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kIdmSettings, L"设置…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_enabled ? MF_CHECKED : MF_UNCHECKED), kIdmEnabled, L"启用此显示器圆角");

    HMENU radiusMenu = CreatePopupMenu();
    if (radiusMenu) {
        for (int i = 0; i < kPresetCount; ++i) {
            wchar_t label[32];
            swprintf_s(label, L"%d px", kPresets[i]);
            AppendMenuW(radiusMenu, MF_STRING | (g_radiusDip == kPresets[i] ? MF_CHECKED : 0),
                        kIdmPresetBase + i, label);
        }
        AppendMenuW(menu, MF_STRING | MF_POPUP, reinterpret_cast<UINT_PTR>(radiusMenu), L"此显示器圆角半径");
    }

    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0), kIdmAutostart,
                L"开机自启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdmExit, L"退出 WindowTools");

    SetForegroundWindow(owner);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, owner, nullptr));
    PostMessageW(owner, WM_NULL, 0, 0);   // KB135788: makes the menu dismiss correctly
    DestroyMenu(menu);

    if (cmd == kIdmSettings) {
        ShowSettings();
    } else if (cmd == kIdmEnabled) {
        SetEnabled(!g_enabled);
    } else if (cmd == kIdmAutostart) {
        const bool want = !IsAutostartEnabled();
        if (!SetAutostart(want)) {
            MessageBoxW(g_settings && IsWindowVisible(g_settings) ? g_settings : nullptr,
                        L"无法修改开机启动设置。\n创建或删除开机任务需要你的管理员授权。",
                        L"WindowTools", MB_OK | MB_ICONWARNING);
        }
        SyncSettingsUI();
    } else if (cmd >= kIdmPresetBase && cmd < kIdmPresetBase + kPresetCount) {
        SetRadiusDip(kPresets[cmd - kIdmPresetBase]);
        SyncSettingsUI();
    } else if (cmd == kIdmExit) {
        DestroyWindow(owner);
    }
}

void Shutdown() {
    if (g_hidden) {
        KillTimer(g_hidden, kScanTimerId);
        KillTimer(g_hidden, kRetireTimerId);
        KillTimer(g_hidden, kDockRaiseTimerId);
    }
    Rounding::UninstallEventHooks();
    RemoveTrayIcon();
    Rounding::RestoreAll();
    if (g_settings) {
        HWND s = g_settings;
        g_settings = nullptr;
        DestroyWindow(s);
    }
    PostQuitMessage(0);
}

LRESULT CALLBACK HiddenProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_TRAY: {
        const UINT ev = LOWORD(lp);
        if (ev == NIN_SELECT || ev == NIN_KEYSELECT || ev == WM_LBUTTONDBLCLK) {
            ShowSettings();
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            ShowTrayMenu(hwnd);
        }
        return 0;
    }
    case WM_APP_SHOW_SETTINGS:
        ShowSettings();
        return 0;
    case WM_APP_RESCAN:
        g_rescanQueued = false;
        Rounding::Scan();
        return 0;
    case WM_TIMER:
        if (wp == kScanTimerId) {
            if (!g_trayAdded) AddTrayIcon();
            Rounding::Scan();
        } else if (wp == kRetireTimerId) {
            KillTimer(hwnd, kRetireTimerId);
            Rounding::Scan();
        } else if (wp == kDockRaiseTimerId) {
            Rounding::Scan();
        }
        return 0;
    case WM_DISPLAYCHANGE:
        RefreshMonitors();
        SyncSettingsUI();
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        Shutdown();
        return 0;
    default:
        break;
    }
    if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
        // Explorer restarted: our tray icon is gone, add it again.
        g_trayAdded = false;
        AddTrayIcon();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

bool HasArgument(LPCWSTR wanted) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], wanted) == 0) {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

bool RegisterWindowClasses() {
    WNDCLASSEXW hidden{};
    hidden.cbSize = sizeof(hidden);
    hidden.lpfnWndProc = HiddenProc;
    hidden.hInstance = g_inst;
    hidden.lpszClassName = kHiddenClass;
    if (!RegisterClassExW(&hidden)) return false;

    WNDCLASSEXW settings{};
    settings.cbSize = sizeof(settings);
    settings.style = CS_HREDRAW | CS_VREDRAW;
    settings.lpfnWndProc = SettingsProc;
    settings.hInstance = g_inst;
    settings.hIcon = g_icon;
    settings.hIconSm = g_icon;
    settings.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    settings.hbrBackground = g_whiteBrush;
    settings.lpszClassName = kSettingsClass;
    if (!RegisterClassExW(&settings)) return false;
    if (!Rounding::RegisterClasses()) return false;
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    g_inst = hInstance;

    const bool silent = HasArgument(L"--autostart");

    // One instance per user session. A second normal launch brings up the first one's settings.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!silent) {
            if (HWND existing = FindWindowW(kHiddenClass, nullptr)) {
                PostMessageW(existing, WM_APP_SHOW_SETTINGS, 0, 0);
            }
        }
        CloseHandle(mutex);
        return 0;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    if (GdiplusStartup(&gdiToken, &gdiInput, nullptr) != Ok) {
        MessageBoxW(nullptr, L"无法初始化绘图组件。", L"WindowTools", MB_OK | MB_ICONERROR);
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    g_whiteBrush = CreateSolidBrush(RGB(255, 255, 255));
    g_icon = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP_ICON));
    if (!g_icon) g_icon = LoadIconW(nullptr, IDI_APPLICATION);
    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    InitSettingsPath();
    LoadSettings();

    int exitCode = 0;
    if (!RegisterWindowClasses()) {
        MessageBoxW(nullptr, L"无法注册窗口类。", L"WindowTools", MB_OK | MB_ICONERROR);
        exitCode = 1;
    } else {
        g_hidden = CreateWindowExW(0, kHiddenClass, L"WindowTools", WS_OVERLAPPED,
                                   0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
        if (!g_hidden) {
            MessageBoxW(nullptr, L"无法启动 WindowTools。", L"WindowTools", MB_OK | MB_ICONERROR);
            exitCode = 1;
        } else {
            Rounding::InstallEventHooks();
            AddTrayIcon();
            SetTimer(g_hidden, kScanTimerId, kScanIntervalMs, nullptr);
            Rounding::Scan();             // apply immediately to already-maximized windows
            if (!silent) ShowSettings();

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (g_settings && (msg.hwnd == g_settings || IsChild(g_settings, msg.hwnd))) {
                    if (IsDialogMessageW(g_settings, &msg)) continue;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            exitCode = static_cast<int>(msg.wParam);
        }
    }

    // Safety net: normal exit already did this in Shutdown().
    Rounding::UninstallEventHooks();
    Rounding::RestoreAll();
    if (g_fontTitle) DeleteObject(g_fontTitle);
    if (g_fontBody) DeleteObject(g_fontBody);
    if (g_fontSmall) DeleteObject(g_fontSmall);
    if (g_fontValue) DeleteObject(g_fontValue);
    if (g_whiteBrush) DeleteObject(g_whiteBrush);
    GdiplusShutdown(gdiToken);
    if (mutex) CloseHandle(mutex);
    return exitCode;
}
