// DSH-N 安装向导原生 UI 与系统辅助 DLL（x86，供 NSIS 3 System::Call 调用）
// 职责：
// 1. DWM 无边框圆角阴影与原生向导控件隐藏；
// 2. 统一浅/深色主题的 GDI+ 控件绘制（欢迎页按钮、圆角输入框边框、双缓冲 60fps 进度页与原地完成态）；
// 3. 按安装目录精准终止占用进程（规范化 8.3 短路径）；
// 4. 纯 Win32 注册表清理卸载关联的 dsh.cmd 与用户 PATH（零 PowerShell 依赖、保留 REG_EXPAND_SZ）。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <vector>

using namespace Gdiplus;

namespace {

constexpr UINT WM_NOTIFY_OUTER_NEXT = WM_USER + 8;
constexpr int kWindowLogicalSize = 600;
constexpr wchar_t kProgressClassName[] = L"DshInstallerProgress";
constexpr wchar_t kUiFontName[] = L"Microsoft YaHei UI";

// 欢迎页按钮视觉类型：0=主按钮，1=透明幽灵按钮（位置选择/标题栏），2=描边次按钮（浏览）
constexpr int kWelcomeBtnPrimary = 0;
constexpr int kWelcomeBtnGhost = 1;
constexpr int kWelcomeBtnOutline = 2;

// 统一深浅色主题调色板（欢迎页、进度页、完成态共用同一份颜色定义）
struct ThemePalette {
    Color bg;
    Color fg;
    Color primary;
    Color primaryHover;
    Color primaryPressed;
    Color controlHover;
    Color controlPressed;
    Color border;
    Color track;
    Color inverse;
    Color disabledInk;
};

ThemePalette GetPalette(bool dark) {
    if (dark) {
        return {
            Color(255, 21, 21, 23),     // bg
            Color(255, 255, 255, 255),  // fg
            Color(255, 249, 250, 251),  // primary
            Color(255, 233, 236, 242),  // primaryHover
            Color(255, 212, 219, 233),  // primaryPressed
            Color(255, 48, 48, 52),     // controlHover
            Color(255, 69, 69, 75),     // controlPressed
            Color(255, 97, 102, 107),   // border
            Color(255, 97, 102, 107),   // track
            Color(255, 15, 17, 21),     // inverse
            Color(96, 255, 255, 255),   // disabledInk
        };
    }
    return {
        Color(255, 255, 255, 255),  // bg
        Color(255, 15, 17, 21),     // fg
        Color(255, 15, 17, 21),     // primary
        Color(255, 45, 49, 53),     // primaryHover
        Color(255, 0, 0, 0),        // primaryPressed
        Color(255, 238, 240, 242),  // controlHover
        Color(255, 212, 219, 233),  // controlPressed
        Color(255, 187, 192, 200),  // border
        Color(255, 233, 236, 242),  // track
        Color(255, 255, 255, 255),  // inverse
        Color(96, 15, 17, 21),      // disabledInk
    };
}

// 进程级单次初始化 GDI+（DLL 常驻至进程退出，避免跨页重复启停）
bool EnsureGdiplusInitialized() {
    static ULONG_PTR token = 0;
    static bool initialized = false;
    if (initialized) return true;
    GdiplusStartupInput input;
    if (GdiplusStartup(&token, &input, nullptr) == Ok) {
        initialized = true;
        return true;
    }
    return false;
}

void AddRoundedRectPath(GraphicsPath& path, REAL x, REAL y, REAL w, REAL h, REAL d) {
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// 通用圆角按钮自绘（欢迎页按钮与完成态主按钮/顶栏按钮共用）
LRESULT DrawRoundedButton(NMCUSTOMDRAW& draw, int kind, bool dark, UINT dpi, HFONT font) {
    if (draw.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    const ThemePalette pal = GetPalette(dark);
    const HWND control = draw.hdr.hwndFrom;
    const bool pressed = (draw.uItemState & CDIS_SELECTED) != 0;
    const bool hot = (draw.uItemState & CDIS_HOT) != 0;

    RECT rect{};
    GetClientRect(control, &rect);
    HDC dc = draw.hdc;
    const int saved = SaveDC(dc);
    {
        Graphics graphics(dc);
        graphics.ScaleTransform(dpi / 96.0f, dpi / 96.0f);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        graphics.Clear(pal.bg);

        Color fill = pal.bg;
        if (kind == kWelcomeBtnPrimary) {
            fill = pressed ? pal.primaryPressed : (hot ? pal.primaryHover : pal.primary);
        } else if (pressed) {
            fill = pal.controlPressed;
        } else if (hot) {
            fill = pal.controlHover;
        }

        const REAL w = rect.right * 96.0f / dpi;
        const REAL h = rect.bottom * 96.0f / dpi;
        const REAL diameter = (kind == kWelcomeBtnOutline) ? 12.0f : 20.0f;
        const REAL inset = (kind == kWelcomeBtnOutline) ? 0.5f : 0.0f;
        GraphicsPath path;
        AddRoundedRectPath(path, inset, inset, w - inset * 2.0f, h - inset * 2.0f, diameter);
        SolidBrush brush(fill);
        graphics.FillPath(&brush, &path);
        if (kind == kWelcomeBtnOutline) {
            Pen pen(pal.border, 1.0f);
            graphics.DrawPath(&pen, &path);
        }
    }

    WCHAR textBuf[256]{};
    GetWindowTextW(control, textBuf, ARRAYSIZE(textBuf));
    const Color textCol = (kind == kWelcomeBtnPrimary) ? pal.inverse : pal.fg;
    SetTextColor(dc, RGB(textCol.GetR(), textCol.GetG(), textCol.GetB()));
    SetBkMode(dc, TRANSPARENT);
    if (font) SelectObject(dc, font);
    DrawTextW(dc, textBuf, -1, &rect, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_CENTER);
    if (draw.uItemState & CDIS_FOCUS) {
        InflateRect(&rect, -4, -4);
        DrawFocusRect(dc, &rect);
    }
    RestoreDC(dc, saved);
    return CDRF_SKIPDEFAULT;
}

// 平滑进度状态机：结合 NSIS 原生进度条与阶段推进，提供丝滑动画直至 100%。
struct ProgressTracker {
    int stage = 0;
    double value = 0.0;
    double target = 0.0;
    double from = 0.0;
    std::uint64_t stageStarted = 0;
    std::uint64_t animStarted = 0;
    bool succeeded = false;

    explicit ProgressTracker(std::uint64_t now) : stageStarted(now), animStarted(now) {}

    void Tick(std::uint64_t now) {
        const double duration = succeeded ? 480.0 : 220.0;
        const double frac = std::min(1.0, static_cast<double>(now - animStarted) / duration);
        const double eased = 1.0 - (1.0 - frac) * (1.0 - frac);
        value = from + (target - from) * eased;
    }

    void Advance(int nextStage, double nativeFrac, std::uint64_t now) {
        Tick(now);
        if (succeeded) return;
        nextStage = std::clamp(nextStage, 0, 2);
        if (nextStage > stage) {
            stage = nextStage;
            stageStarted = now;
        }
        // 三阶段区间：0=准备(0~12%)、1=安装文件(12~92%)、2=完成配置(92~98%)
        const double bounds[4] = {0.0, 12.0, 92.0, 98.0};
        double frac = 0.0;
        if (stage == 1 && nativeFrac > 0.0) {
            frac = std::clamp(nativeFrac, 0.0, 1.0);
        } else {
            const double tauMs = (stage == 1) ? 1800.0 : 900.0;
            frac = 1.0 - std::exp(-static_cast<double>(now - stageStarted) / tauMs);
        }
        const double next = bounds[stage] + (bounds[stage + 1] - bounds[stage]) * frac;
        if (next > target) {
            from = value;
            target = next;
            animStarted = now;
        }
    }

    void Complete(std::uint64_t now) {
        if (succeeded) return;
        Tick(now);
        succeeded = true;
        from = value;
        target = 100.0;
        animStarted = now;
    }

    int CaptionStage() const {
        if (value >= 92.0 && stage >= 2) return 2;
        if (value >= 12.0 && stage >= 1) return 1;
        return 0;
    }
};

struct ProgressPage {
    ProgressTracker tracker{GetTickCount64()};
    HWND stockBar = nullptr;
    bool dark = false;
    UINT dpi = 96;
    Bitmap* buffer = nullptr;
    HDC bufferDc = nullptr;
    HBITMAP bufferBitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;
    // 缓存 GDI+ 字体与排版格式，避免 60fps 重绘期间每帧重复构造
    std::unique_ptr<FontFamily> uiFamily;
    std::unique_ptr<Font> captionGdiFont;
    std::unique_ptr<Font> statusGdiFont;
    StringFormat centeredFormat;
    UINT pressedCommand = 0;
    UINT hoveredCommand = 0;
    WCHAR captions[3][128]{};
    HWND finishBtn = nullptr;
    HWND launchChk = nullptr;
    HWND minimizeBtn = nullptr;
    HWND closeBtn = nullptr;
    bool controlsVisible = false;
    int finishChoice = -1;
    HFONT finishFont = nullptr;
    HFONT captionWinFont = nullptr;
    HFONT launchFont = nullptr;

    ProgressPage() {
        centeredFormat.SetAlignment(StringAlignmentCenter);
        centeredFormat.SetLineAlignment(StringAlignmentCenter);
    }

    ~ProgressPage() {
        if (finishFont) DeleteObject(finishFont);
        if (captionWinFont) DeleteObject(captionWinFont);
        if (launchFont) DeleteObject(launchFont);
        statusGdiFont.reset();
        captionGdiFont.reset();
        uiFamily.reset();
        delete buffer;
        if (previousBitmap && bufferDc) SelectObject(bufferDc, previousBitmap);
        if (bufferBitmap) DeleteObject(bufferBitmap);
        if (bufferDc) DeleteDC(bufferDc);
    }
};

HRESULT ApplyDwmFrame(HWND window) {
    SetWindowLongW(window, GWL_STYLE, GetWindowLongW(window, GWL_STYLE) | WS_THICKFRAME | WS_CAPTION);
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_ENABLED;
    HRESULT hr = DwmSetWindowAttribute(window, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    if (FAILED(hr)) return hr;
    // DWMWA_WINDOW_CORNER_PREFERENCE = 33, DWMWCP_ROUND = 2（Windows 10 上安全忽略）
    const DWORD rounded = 2;
    DwmSetWindowAttribute(window, 33, &rounded, sizeof(rounded));
    const MARGINS margins = {1, 1, 1, 1};
    hr = DwmExtendFrameIntoClientArea(window, &margins);
    SetWindowPos(window, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    return hr;
}

// 拦截 NSIS 自动显示原生控件与原生安装页的行为，保持其常驻隐藏。
LRESULT CALLBACK HiddenControlProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                   UINT_PTR id, DWORD_PTR) {
    if (message == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lparam);
        pos->flags = (pos->flags & ~SWP_SHOWWINDOW) | SWP_HIDEWINDOW;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, HiddenControlProc, id);
    return DefSubclassProc(window, message, wparam, lparam);
}

void FillProgressBar(Graphics& graphics, Brush& brush, REAL width) {
    if (width <= 0.0f) return;
    if (width < 4.0f) {
        graphics.FillRectangle(&brush, 64.0f, 482.0f, width, 6.0f);
        return;
    }
    GraphicsPath path;
    AddRoundedRectPath(path, 64.0f, 482.0f, width, 6.0f, 4.0f);
    graphics.FillPath(&brush, &path);
}

UINT HitTestCaption(const ProgressPage& page, LPARAM lparam) {
    const int x = static_cast<short>(LOWORD(lparam));
    const int y = static_cast<short>(HIWORD(lparam));
    if (y < 0 || y >= MulDiv(48, page.dpi, 96) ||
        x < MulDiv(504, page.dpi, 96) || x >= MulDiv(600, page.dpi, 96)) {
        return 0;
    }
    // 安装进行中禁用关闭按钮，仅允许最小化
    return x >= MulDiv(548, page.dpi, 96) ? 0 : SC_MINIMIZE;
}

void PaintCaptionButtons(Graphics& graphics, const ProgressPage& page) {
    const ThemePalette pal = GetPalette(page.dark);
    SolidBrush bg(pal.bg);
    graphics.FillRectangle(&bg, 504, 0, 96, 48);
    SolidBrush ink(pal.fg);
    SolidBrush disabledInk(pal.disabledInk);

    for (UINT cmd : {SC_MINIMIZE, SC_CLOSE}) {
        const REAL x = (cmd == SC_MINIMIZE) ? 504.0f : 548.0f;
        if (page.hoveredCommand == cmd && (!page.pressedCommand || page.pressedCommand == cmd)) {
            const bool pressed = (page.pressedCommand == cmd);
            SolidBrush fill(pressed ? pal.controlPressed : pal.controlHover);
            GraphicsPath path;
            AddRoundedRectPath(path, x, 8.0f, 40.0f, 32.0f, 20.0f);
            graphics.FillPath(&fill, &path);
        }
        graphics.DrawString(cmd == SC_MINIMIZE ? L"\x2212" : L"\x00d7", -1, page.captionGdiFont.get(),
                            RectF(x, 8.0f, 40.0f, 32.0f), &page.centeredFormat,
                            cmd == SC_CLOSE ? &disabledInk : &ink);
    }
}

void InvalidateCaptionArea(HWND window, const ProgressPage& page) {
    RECT rc{MulDiv(504, page.dpi, 96), 0, MulDiv(600, page.dpi, 96), MulDiv(48, page.dpi, 96)};
    InvalidateRect(window, &rc, FALSE);
}

void RequestFinish(HWND window, ProgressPage& page, bool launch) {
    if (!page.controlsVisible || page.finishChoice >= 0) return;
    if (PostMessageW(GetParent(window), WM_NOTIFY_OUTER_NEXT, 1, 0)) {
        page.finishChoice = launch ? 1 : 0;
    }
}

void RevealFinishControls(HWND window, ProgressPage& page) {
    page.controlsVisible = true;
    KillTimer(window, 1);
    InvalidateRect(window, nullptr, FALSE);
    for (HWND child : {page.finishBtn, page.launchChk, page.minimizeBtn, page.closeBtn}) {
        ShowWindow(child, SW_SHOWNA);
    }
    HWND frame = GetParent(window);
    if (GetForegroundWindow() != frame || IsIconic(frame)) {
        FLASHWINFO flash{sizeof(flash), frame, FLASHW_TRAY, 3, 0};
        FlashWindowEx(&flash);
    }
}

LRESULT DrawFinishCheckbox(const ProgressPage& page, NMCUSTOMDRAW& draw) {
    if (draw.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    const ThemePalette pal = GetPalette(page.dark);
    const HWND control = draw.hdr.hwndFrom;
    RECT rect{};
    GetClientRect(control, &rect);
    HDC dc = draw.hdc;
    const int saved = SaveDC(dc);
    {
        Graphics graphics(dc);
        graphics.ScaleTransform(page.dpi / 96.0f, page.dpi / 96.0f);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        graphics.Clear(pal.bg);

        const bool checked = (SendMessageW(control, BM_GETCHECK, 0, 0) == BST_CHECKED);
        GraphicsPath path;
        AddRoundedRectPath(path, 8.0f, 7.0f, 18.0f, 18.0f, 6.0f);
        SolidBrush brush(checked ? pal.primary : pal.bg);
        graphics.FillPath(&brush, &path);

        if (!checked) {
            Pen border(pal.border, 1.0f);
            graphics.DrawPath(&border, &path);
        } else {
            Pen pen(pal.inverse, 2.0f);
            pen.SetStartCap(LineCapRound);
            pen.SetEndCap(LineCapRound);
            pen.SetLineJoin(LineJoinRound);
            PointF pts[] = {{12.5f, 16.0f}, {16.0f, 19.5f}, {22.0f, 12.5f}};
            graphics.DrawLines(&pen, pts, 3);
        }
    }

    WCHAR textBuf[256]{};
    GetWindowTextW(control, textBuf, ARRAYSIZE(textBuf));
    SetTextColor(dc, RGB(pal.fg.GetR(), pal.fg.GetG(), pal.fg.GetB()));
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, page.launchFont);
    rect.left += MulDiv(34, page.dpi, 96);
    DrawTextW(dc, textBuf, -1, &rect, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_LEFT);
    if (draw.uItemState & CDIS_FOCUS) {
        InflateRect(&rect, -3, -3);
        DrawFocusRect(dc, &rect);
    }
    RestoreDC(dc, saved);
    return CDRF_SKIPDEFAULT;
}

LRESULT DrawFinishControl(const ProgressPage& page, NMCUSTOMDRAW& draw) {
    const HWND control = draw.hdr.hwndFrom;
    if (control == page.launchChk) return DrawFinishCheckbox(page, draw);
    const bool primary = (control == page.finishBtn);
    return DrawRoundedButton(draw, primary ? kWelcomeBtnPrimary : kWelcomeBtnGhost,
                             page.dark, page.dpi, primary ? page.finishFont : page.captionWinFont);
}

double ReadNativeProgressRatio(HWND stockBar) {
    if (!stockBar || !IsWindow(stockBar)) return 0.0;
    PBRANGE range{};
    SendMessageW(stockBar, PBM_GETRANGE, FALSE, reinterpret_cast<LPARAM>(&range));
    if (range.iHigh <= range.iLow) return 0.0;
    const LRESULT pos = SendMessageW(stockBar, PBM_GETPOS, 0, 0);
    return static_cast<double>(pos - range.iLow) / static_cast<double>(range.iHigh - range.iLow);
}

LRESULT CALLBACK ProgressProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* page = reinterpret_cast<ProgressPage*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_CREATE) {
        page = static_cast<ProgressPage*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(page));
    }
    if (message == WM_ERASEBKGND) return 1;

    if (message == WM_TIMER && page && wparam == 1) {
        if (page->controlsVisible) return 0;
        InvalidateRect(window, nullptr, FALSE);
        if (page->tracker.succeeded && GetTickCount64() - page->tracker.animStarted >= 560) {
            UpdateWindow(window);
            RevealFinishControls(window, *page);
        }
        return 0;
    }

    if (message == WM_NOTIFY && page && reinterpret_cast<NMHDR*>(lparam)->code == NM_CUSTOMDRAW) {
        return DrawFinishControl(*page, *reinterpret_cast<NMCUSTOMDRAW*>(lparam));
    }

    if (message == WM_COMMAND && page && page->controlsVisible && HIWORD(wparam) == BN_CLICKED) {
        HWND ctrl = reinterpret_cast<HWND>(lparam);
        if (ctrl == page->finishBtn || ctrl == page->closeBtn) {
            const bool launch = (ctrl == page->finishBtn) &&
                                (SendMessageW(page->launchChk, BM_GETCHECK, 0, 0) == BST_CHECKED);
            RequestFinish(window, *page, launch);
        } else if (ctrl == page->minimizeBtn) {
            ShowWindow(GetParent(window), SW_MINIMIZE);
        }
        return 0;
    }

    if (message == WM_MOUSEMOVE && page && !page->controlsVisible) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, window, 0};
        TrackMouseEvent(&tme);
        const UINT hovered = HitTestCaption(*page, lparam);
        if (page->hoveredCommand != hovered) {
            page->hoveredCommand = hovered;
            InvalidateCaptionArea(window, *page);
        }
        return 0;
    }

    if (message == WM_MOUSELEAVE && page && !page->controlsVisible) {
        page->hoveredCommand = 0;
        InvalidateCaptionArea(window, *page);
        return 0;
    }

    if (message == WM_LBUTTONDOWN && page) {
        const int x = static_cast<short>(LOWORD(lparam));
        const int y = static_cast<short>(HIWORD(lparam));
        if (!page->controlsVisible) {
            page->pressedCommand = HitTestCaption(*page, lparam);
            if (page->pressedCommand) {
                page->hoveredCommand = page->pressedCommand;
                SetCapture(window);
                InvalidateCaptionArea(window, *page);
                return 0;
            }
        }
        if (x >= 0 && x < MulDiv(504, page->dpi, 96) && y >= 0 && y < MulDiv(48, page->dpi, 96)) {
            HWND parent = GetParent(window);
            ReleaseCapture();
            SendMessageW(parent, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        }
        return 0;
    }

    if (message == WM_LBUTTONUP && page && !page->controlsVisible) {
        const UINT cmd = page->pressedCommand;
        page->pressedCommand = 0;
        page->hoveredCommand = HitTestCaption(*page, lparam);
        InvalidateCaptionArea(window, *page);
        const bool activate = cmd && GetCapture() == window && HitTestCaption(*page, lparam) == cmd;
        if (GetCapture() == window) ReleaseCapture();
        if (activate) ShowWindow(GetParent(window), SW_MINIMIZE);
        return 0;
    }

    if ((message == WM_CAPTURECHANGED || message == WM_CANCELMODE) && page) {
        page->pressedCommand = 0;
        InvalidateCaptionArea(window, *page);
        if (message == WM_CANCELMODE && GetCapture() == window) ReleaseCapture();
        return 0;
    }

    if ((message == WM_PAINT || message == WM_PRINTCLIENT) && page) {
        PAINTSTRUCT ps{};
        const bool printing = (message == WM_PRINTCLIENT);
        HDC dc = printing ? reinterpret_cast<HDC>(wparam) : BeginPaint(window, &ps);
        if (printing) GetClientRect(window, &ps.rcPaint);
        {
            const ThemePalette pal = GetPalette(page->dark);
            Graphics graphics(page->buffer);
            graphics.ScaleTransform(page->dpi / 96.0f, page->dpi / 96.0f);
            graphics.SetSmoothingMode(SmoothingModeAntiAlias);
            graphics.SetPixelOffsetMode(PixelOffsetModeHalf);

            if (!page->controlsVisible) {
                PaintCaptionButtons(graphics, *page);
            }
            SolidBrush bg(pal.bg);
            graphics.FillRectangle(&bg, 48, 476, 504, 68);

            if (!page->controlsVisible) {
                const int stage = static_cast<int>(
                    reinterpret_cast<INT_PTR>(GetPropW(GetParent(window), L"DshInstaller.Stage")));
                page->tracker.Advance(stage, ReadNativeProgressRatio(page->stockBar), GetTickCount64());

                const int percent = std::clamp(static_cast<int>(page->tracker.value), 0, 100);
                SolidBrush track(pal.track);
                SolidBrush ink(pal.fg);
                FillProgressBar(graphics, track, 472.0f);
                FillProgressBar(graphics, ink, 472.0f * static_cast<REAL>(page->tracker.value) / 100.0f);

                WCHAR caption[160]{};
                wsprintfW(caption, page->captions[page->tracker.CaptionStage()], percent);
                graphics.DrawString(caption, -1, page->statusGdiFont.get(),
                                    RectF(48.0f, 512.0f, 504.0f, 22.0f), &page->centeredFormat, &ink);
            }
        }
        BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
               ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
               page->bufferDc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
        if (!printing) EndPaint(window, &ps);
        return 0;
    }

    if (message == WM_NCDESTROY && page) {
        KillTimer(window, 1);
        delete page;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

LRESULT CALLBACK FrameProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                           UINT_PTR id, DWORD_PTR) {
    HWND progress = FindWindowExW(window, nullptr, kProgressClassName, nullptr);
    auto* page = progress ? reinterpret_cast<ProgressPage*>(GetWindowLongPtrW(progress, GWLP_USERDATA)) : nullptr;

    if (message == WM_COMMAND && page) {
        const WORD cmdId = LOWORD(wparam);
        // 安装过程中拦截 Esc(IDCANCEL)，防止中断写文件
        if (!page->controlsVisible && cmdId == IDCANCEL) return 0;
        if (page->controlsVisible && HIWORD(wparam) == BN_CLICKED) {
            HWND ctrl = reinterpret_cast<HWND>(lparam);
            if (ctrl && GetParent(ctrl) == progress) {
                return SendMessageW(progress, WM_COMMAND, wparam, lparam);
            }
            if (cmdId == IDOK) {
                const bool launch = (SendMessageW(page->launchChk, BM_GETCHECK, 0, 0) == BST_CHECKED);
                RequestFinish(progress, *page, launch);
                return 0;
            }
            if (cmdId == IDCANCEL) {
                RequestFinish(progress, *page, false);
                return 0;
            }
        }
    }
    if (message == WM_CLOSE && page) {
        if (!page->controlsVisible) return 0;
        RequestFinish(progress, *page, false);
        return 0;
    }
    if (message == WM_NCCALCSIZE && wparam) return 0;
    if (message == WM_NCACTIVATE) return DefSubclassProc(window, message, wparam, -1);
    if (message == WM_NCHITTEST) {
        const LRESULT hit = DefSubclassProc(window, message, wparam, lparam);
        return (hit >= HTLEFT && hit <= HTBOTTOMRIGHT) ? HTCLIENT : hit;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, FrameProc, id);
    return DefSubclassProc(window, message, wparam, lparam);
}

// 规范化路径（展开相对路径与 8.3 短路径并去尾斜杠）
std::wstring NormalizeLongDir(LPCWSTR rawPath) {
    if (!rawPath || !rawPath[0]) return {};
    WCHAR full[MAX_PATH * 4]{};
    DWORD len = GetFullPathNameW(rawPath, ARRAYSIZE(full), full, nullptr);
    if (len == 0 || len >= ARRAYSIZE(full)) return {};

    WCHAR longBuf[MAX_PATH * 4]{};
    DWORD longLen = GetLongPathNameW(full, longBuf, ARRAYSIZE(longBuf));
    std::wstring out = (longLen > 0 && longLen < ARRAYSIZE(longBuf)) ? std::wstring(longBuf, longLen)
                                                                     : std::wstring(full, len);
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    return out;
}

std::wstring NormalizeCompareKey(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch == L'"') continue;
        out.push_back(ch == L'/' ? L'\\' : static_cast<wchar_t>(towlower(ch)));
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t' || out.back() == L'\\')) out.pop_back();
    size_t start = 0;
    while (start < out.size() && (out[start] == L' ' || out[start] == L'\t')) ++start;
    return out.substr(start);
}

bool PathStartsWithDir(LPCWSTR fullPath, const std::wstring& dirPrefix) {
    if (dirPrefix.empty()) return false;
    if (_wcsnicmp(fullPath, dirPrefix.c_str(), dirPrefix.size()) != 0) return false;
    const wchar_t next = fullPath[dirPrefix.size()];
    return next == L'\\' || next == L'\0';
}

// 检测 %USERPROFILE%\.dsh\bin\dsh.cmd 是否精确指向当前安装目录的 dsh_cli.exe
bool WrapperTargetsCli(const std::wstring& cmdPath, const std::wstring& expectedCliExe) {
    HANDLE file = CreateFileW(cmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char buf[4096]{};
    DWORD read = 0;
    const BOOL ok = ReadFile(file, buf, sizeof(buf) - 1, &read, nullptr);
    CloseHandle(file);
    if (!ok || read == 0) return false;

    const int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, static_cast<int>(read), nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring content(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, buf, static_cast<int>(read), content.data(), wlen);

    // 统一分隔符与小写后做精确全路径匹配（含引号或空白边界，杜绝前缀误匹配）
    std::wstring lowerContent;
    lowerContent.reserve(content.size());
    for (wchar_t ch : content) lowerContent.push_back(ch == L'/' ? L'\\' : static_cast<wchar_t>(towlower(ch)));
    const std::wstring needle = NormalizeCompareKey(expectedCliExe);
    const size_t pos = lowerContent.find(needle);
    if (pos == std::wstring::npos) return false;
    const size_t endPos = pos + needle.size();
    const bool leftOk = (pos == 0 || lowerContent[pos - 1] == L'"' || lowerContent[pos - 1] == L' ' ||
                         lowerContent[pos - 1] == L'\n' || lowerContent[pos - 1] == L'\r');
    const bool rightOk = (endPos == lowerContent.size() || lowerContent[endPos] == L'"' ||
                          lowerContent[endPos] == L' ' || lowerContent[endPos] == L'\r' ||
                          lowerContent[endPos] == L'\n');
    return leftOk && rightOk;
}

}  // namespace

extern "C" __declspec(dllexport) HRESULT __cdecl InstallerApplyFrame(HWND window) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&FrameProc), &module)) {
        return E_FAIL;
    }
    if (!SetWindowSubclass(window, FrameProc, 1, 0)) return E_FAIL;
    const int stockIds[] = {1, 2, 3, 1028, 1256, 1034, 1035, 1036, 1037, 1038, 1039};
    for (int id : stockIds) {
        HWND child = GetDlgItem(window, id);
        if (child) {
            if (!SetWindowSubclass(child, HiddenControlProc, 1, 0)) return E_FAIL;
            ShowWindow(child, SW_HIDE);
        }
    }
    return ApplyDwmFrame(window);
}

extern "C" __declspec(dllexport) BOOL __cdecl InstallerPresentWelcome(HWND window) {
    if (!IsWindowVisible(window)) return FALSE;
    if (!SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
        return FALSE;
    }
    if (GetForegroundWindow() != window) {
        FLASHWINFO flash{sizeof(flash), window, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&flash);
    }
    return TRUE;
}

// 生成欢迎页路径输入框的抗锯齿圆角边框位图（调用方负责 DeleteObject）
extern "C" __declspec(dllexport) HBITMAP __cdecl InstallerCreateEditFrameBitmap(
    BOOL dark, UINT dpi, int logicalW, int logicalH) {
    if (!EnsureGdiplusInitialized()) return nullptr;
    const UINT safeDpi = dpi ? dpi : 96;
    const int w = MulDiv(logicalW, safeDpi, 96);
    const int h = MulDiv(logicalH, safeDpi, 96);
    if (w <= 2 || h <= 2) return nullptr;

    const ThemePalette pal = GetPalette(dark != FALSE);
    Bitmap bmp(w, h, PixelFormat32bppPARGB);
    if (bmp.GetLastStatus() != Ok) return nullptr;
    {
        Graphics graphics(&bmp);
        graphics.ScaleTransform(safeDpi / 96.0f, safeDpi / 96.0f);
        graphics.Clear(pal.bg);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        GraphicsPath path;
        AddRoundedRectPath(path, 0.5f, 0.5f, static_cast<REAL>(logicalW) - 1.0f,
                           static_cast<REAL>(logicalH) - 1.0f, 12.0f);
        Pen pen(pal.border, 1.0f);
        graphics.DrawPath(&pen, &path);
    }
    HBITMAP out = nullptr;
    return (bmp.GetHBITMAP(pal.bg, &out) == Ok) ? out : nullptr;
}

// 欢迎页按钮 NM_CUSTOMDRAW 统一入口
extern "C" __declspec(dllexport) LRESULT __cdecl InstallerDrawWelcomeButton(
    NMCUSTOMDRAW* draw, int kind, BOOL dark, UINT dpi, HFONT font) {
    if (!draw || !EnsureGdiplusInitialized()) return CDRF_DODEFAULT;
    return DrawRoundedButton(*draw, kind, dark != FALSE, dpi ? dpi : 96, font);
}

extern "C" __declspec(dllexport) HWND __cdecl InstallerShowProgress(
    HWND parent, HWND stockBar, BOOL dark, UINT dpi,
    LPCWSTR brandBmp, LPCWSTR capPrepare, LPCWSTR capInstall, LPCWSTR capFinish) {
    if (!EnsureGdiplusInitialized()) return nullptr;
    HINSTANCE module = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ProgressProc;
    wc.hInstance = module;
    wc.lpszClassName = kProgressClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    auto* page = new (std::nothrow) ProgressPage{};
    if (!page) return nullptr;
    page->stockBar = stockBar;
    page->dark = (dark != FALSE);
    page->dpi = dpi ? dpi : 96;
    lstrcpynW(page->captions[0], capPrepare ? capPrepare : L"", 128);
    lstrcpynW(page->captions[1], capInstall ? capInstall : L"", 128);
    lstrcpynW(page->captions[2], capFinish ? capFinish : L"", 128);

    page->uiFamily = std::make_unique<FontFamily>(kUiFontName);
    page->captionGdiFont = std::make_unique<Font>(page->uiFamily.get(), 16.0f, FontStyleRegular, UnitPixel);
    page->statusGdiFont = std::make_unique<Font>(page->uiFamily.get(), 14.0f, FontStyleRegular, UnitPixel);

    Image brand(brandBmp);
    if (brand.GetLastStatus() != Ok) {
        delete page;
        return nullptr;
    }

    const int size = MulDiv(kWindowLogicalSize, page->dpi, 96);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    page->bufferDc = CreateCompatibleDC(nullptr);
    page->bufferBitmap = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!page->bufferDc || !page->bufferBitmap) {
        delete page;
        return nullptr;
    }
    page->previousBitmap = SelectObject(page->bufferDc, page->bufferBitmap);
    page->buffer = new Bitmap(size, size, size * 4, PixelFormat32bppPARGB,
                              static_cast<BYTE*>(pixels));
    if (!page->buffer || page->buffer->GetLastStatus() != Ok) {
        delete page;
        return nullptr;
    }

    // 静态底色与品牌图一次性绘制到双缓冲位图
    {
        const ThemePalette pal = GetPalette(page->dark);
        Graphics graphics(page->buffer);
        graphics.ScaleTransform(page->dpi / 96.0f, page->dpi / 96.0f);
        graphics.Clear(pal.bg);
        graphics.SetSmoothingMode(SmoothingModeAntiAlias);
        graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        graphics.SetPixelOffsetMode(PixelOffsetModeHalf);
        graphics.DrawImage(&brand, Rect(0, 174, 600, 196));
        PaintCaptionButtons(graphics, *page);
    }

    HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, kProgressClassName, L"",
                                  WS_CHILD | WS_CLIPCHILDREN, 0, 0, size, size,
                                  parent, nullptr, module, page);
    if (!window) {
        delete page;
        return nullptr;
    }
    if (!SetTimer(window, 1, 16, nullptr)) {
        DestroyWindow(window);
        return nullptr;
    }
    HWND stockPage = GetParent(stockBar);
    if (stockPage) {
        SetWindowSubclass(stockPage, HiddenControlProc, 1, 0);
        ShowWindow(stockPage, SW_HIDE);
    }
    ShowWindow(window, SW_SHOW);
    return window;
}

extern "C" __declspec(dllexport) BOOL __cdecl InstallerFinishProgress(
    HWND window, LPCWSTR finishText, LPCWSTR launchText) {
    auto* page = reinterpret_cast<ProgressPage*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!page) return FALSE;
    if (page->tracker.succeeded) return TRUE;

    const auto scaled = [&](int n) { return MulDiv(n, page->dpi, 96); };
    page->finishFont = CreateFontW(-scaled(16), 0, 0, 0, FW_MEDIUM, 0, 0, 0,
                                   DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, kUiFontName);
    page->captionWinFont = CreateFontW(-scaled(16), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                       DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, kUiFontName);
    page->launchFont = CreateFontW(-scaled(14), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                   DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, kUiFontName);
    if (!page->finishFont || !page->captionWinFont || !page->launchFont) return FALSE;

    HDC dc = GetDC(window);
    if (!dc) return FALSE;
    HGDIOBJ oldFont = SelectObject(dc, page->launchFont);
    SIZE textSize{};
    const BOOL measured = GetTextExtentPoint32W(dc, launchText, lstrlenW(launchText), &textSize);
    SelectObject(dc, oldFont);
    ReleaseDC(window, dc);
    if (!measured) return FALSE;

    const int launchWidth = std::min(scaled(600), static_cast<int>(textSize.cx) + scaled(42));
    auto createChild = [&](INT_PTR id, LPCWSTR title, DWORD style, int x, int y, int w, int h, HFONT font) {
        HWND child = CreateWindowW(L"BUTTON", title, WS_CHILD | WS_TABSTOP | style,
                                   x, y, w, h, window, reinterpret_cast<HMENU>(id),
                                   GetModuleHandleW(nullptr), nullptr);
        if (child) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        return child;
    };

    page->finishBtn = createChild(0x6100, finishText, BS_DEFPUSHBUTTON,
                                  scaled(240), scaled(490), scaled(120), scaled(44), page->finishFont);
    page->launchChk = createChild(0x6101, launchText, BS_AUTOCHECKBOX,
                                  (scaled(600) - launchWidth) / 2, scaled(438), launchWidth, scaled(32), page->launchFont);
    page->minimizeBtn = createChild(0x6102, L"\x2212", BS_PUSHBUTTON,
                                    scaled(504), scaled(8), scaled(40), scaled(32), page->captionWinFont);
    page->closeBtn = createChild(0x6103, L"\x00d7", BS_PUSHBUTTON,
                                 scaled(548), scaled(8), scaled(40), scaled(32), page->captionWinFont);
    if (!page->finishBtn || !page->launchChk || !page->minimizeBtn || !page->closeBtn) return FALSE;

    SendMessageW(page->launchChk, BM_SETCHECK, BST_CHECKED, 0);
    page->tracker.Complete(GetTickCount64());
    return TRUE;
}

extern "C" __declspec(dllexport) int __cdecl InstallerTakeFinishChoice(HWND window) {
    auto* page = reinterpret_cast<ProgressPage*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!page) return -1;
    const int choice = page->finishChoice;
    page->finishChoice = -1;
    return choice;
}

// 仅终止指定安装目录下的 dsh_desktop.exe 与旧版遗留 dsh_cua_agent.exe（规范化 8.3 短路径）。
// 返回值：0=已全部清理无占用；1=存在无法终止的残留进程（如高权限运行或超时未退出）。
extern "C" __declspec(dllexport) int __cdecl InstallerTerminateDirProcesses(LPCWSTR installDir) {
    const std::wstring dirPrefix = NormalizeLongDir(installDir);
    if (dirPrefix.empty()) return 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    int remaining = 0;
    if (Process32FirstW(snap, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, L"dsh_desktop.exe") != 0 &&
                _wcsicmp(entry.szExeFile, L"dsh_cua_agent.exe") != 0) {
                continue;
            }
            HANDLE queryProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (!queryProc) continue;
            WCHAR exePath[MAX_PATH * 4]{};
            DWORD pathLen = ARRAYSIZE(exePath);
            const bool matched = QueryFullProcessImageNameW(queryProc, 0, exePath, &pathLen) &&
                                 PathStartsWithDir(exePath, dirPrefix);
            CloseHandle(queryProc);
            if (!matched) continue;

            HANDLE killProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID);
            if (!killProc) {
                ++remaining;
                continue;
            }
            if (!TerminateProcess(killProc, 0) || WaitForSingleObject(killProc, 3000) != WAIT_OBJECT_0) {
                ++remaining;
            }
            CloseHandle(killProc);
        } while (Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return remaining > 0 ? 1 : 0;
}

// 纯 Win32 卸载清理：移除指向当前安装目录的 dsh.cmd 包装脚本及用户 PATH 条目，保留原有 REG_EXPAND_SZ 类型。
extern "C" __declspec(dllexport) int __cdecl InstallerCleanUninstallPath(LPCWSTR installDir) {
    const std::wstring normDir = NormalizeLongDir(installDir);
    if (normDir.empty()) return 0;

    std::vector<std::wstring> removeKeys;
    removeKeys.push_back(NormalizeCompareKey(normDir));

    WCHAR userProfile[MAX_PATH * 2]{};
    const DWORD profLen = GetEnvironmentVariableW(L"USERPROFILE", userProfile, ARRAYSIZE(userProfile));
    if (profLen > 0 && profLen < ARRAYSIZE(userProfile)) {
        std::wstring binDir(userProfile, profLen);
        while (!binDir.empty() && binDir.back() == L'\\') binDir.pop_back();
        binDir += L"\\.dsh\\bin";
        const std::wstring cmdPath = binDir + L"\\dsh.cmd";
        const std::wstring cliExe = normDir + L"\\dsh_cli.exe";
        if (WrapperTargetsCli(cmdPath, cliExe)) {
            DeleteFileW(cmdPath.c_str());
            RemoveDirectoryW(binDir.c_str());
            removeKeys.push_back(NormalizeCompareKey(binDir));
        }
    }

    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ | KEY_SET_VALUE, &hk) != ERROR_SUCCESS) {
        return 0;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    LSTATUS st = RegQueryValueExW(hk, L"Path", nullptr, &type, nullptr, &bytes);
    if (st != ERROR_SUCCESS || bytes == 0 || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        RegCloseKey(hk);
        return 0;
    }
    std::wstring pathVal(bytes / sizeof(wchar_t), L'\0');
    st = RegQueryValueExW(hk, L"Path", nullptr, &type, reinterpret_cast<LPBYTE>(pathVal.data()), &bytes);
    if (st != ERROR_SUCCESS) {
        RegCloseKey(hk);
        return 0;
    }
    while (!pathVal.empty() && pathVal.back() == L'\0') pathVal.pop_back();

    bool changed = false;
    std::vector<std::wstring> kept;
    size_t pos = 0;
    while (pos <= pathVal.size()) {
        const size_t semi = pathVal.find(L';', pos);
        const std::wstring seg = (semi == std::wstring::npos) ? pathVal.substr(pos)
                                                              : pathVal.substr(pos, semi - pos);
        if (!seg.empty()) {
            // 仅在比对时展开环境变量（兼容 %USERPROFILE% 等 REG_EXPAND_SZ 写法），保留条目写回原串
            WCHAR expanded[MAX_PATH * 4]{};
            const DWORD expLen = ExpandEnvironmentStringsW(seg.c_str(), expanded, ARRAYSIZE(expanded));
            const std::wstring cmpSrc = (expLen > 0 && expLen <= ARRAYSIZE(expanded))
                                            ? std::wstring(expanded, expLen - 1)
                                            : seg;
            const std::wstring key = NormalizeCompareKey(cmpSrc);
            if (std::find(removeKeys.begin(), removeKeys.end(), key) != removeKeys.end()) {
                changed = true;
            } else {
                kept.push_back(seg);
            }
        }
        if (semi == std::wstring::npos) break;
        pos = semi + 1;
    }

    // 仅在 PATH 实际发生移除时才写回注册表并广播环境变更
    if (changed) {
        std::wstring joined;
        for (size_t i = 0; i < kept.size(); ++i) {
            if (i > 0) joined.push_back(L';');
            joined += kept[i];
        }
        const DWORD outBytes = static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(hk, L"Path", 0, type, reinterpret_cast<const BYTE*>(joined.c_str()), outBytes);
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                            reinterpret_cast<LPARAM>(L"Environment"), SMTO_ABORTIFHUNG, 1500, nullptr);
    }
    RegCloseKey(hk);
    return changed ? 1 : 0;
}

// 静默在线更新阶段等待旧主进程优雅退出（严格校验纯 ASCII 十进制 PID，超时交由 InstallerTerminateDirProcesses 清理）。
extern "C" __declspec(dllexport) int __cdecl InstallerWaitProcessExit(LPCWSTR pidStr, unsigned int timeoutMs) {
    if (!pidStr || !*pidStr) return 0;
    unsigned long long parsed = 0;
    for (const wchar_t* p = pidStr; *p; ++p) {
        if (*p < L'0' || *p > L'9') return 0;
        parsed = parsed * 10ULL + static_cast<unsigned long long>(*p - L'0');
        if (parsed > 0xFFFFFFFFULL) return 0;
    }
    if (parsed == 0) return 0;
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parsed));
    if (!proc) return 0;
    const DWORD waitRes = WaitForSingleObject(proc, static_cast<DWORD>(timeoutMs));
    CloseHandle(proc);
    return waitRes == WAIT_OBJECT_0 ? 0 : 1;
}
