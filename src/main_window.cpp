#include "main_window.hpp"
#include "resource.h"
#include "strings.hpp"
#include "utils.hpp"
#include "zip_extractor.hpp"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <thread>

namespace msstore {

namespace {

constexpr wchar_t kWindowClassName[] = L"MSStoreDownloaderMainWnd";

// Native Windows / WinUI Light Theme semantic palette (neutral grays + system accent/status colors)
constexpr COLORREF kColorTextSecondary = RGB(92, 92, 92);     // #5C5C5C neutral secondary on COLOR_BTNFACE
constexpr COLORREF kColorInfo          = RGB(0, 90, 158);     // #005A9E Windows informational blue
constexpr COLORREF kColorWorking       = RGB(0, 103, 192);    // #0067C0 Windows 10/11 accent/progress blue
constexpr COLORREF kColorSuccess       = RGB(15, 123, 15);    // #0F7B0F WinUI SystemFillColorSuccess
constexpr COLORREF kColorWarning       = RGB(157, 93, 0);     // #9D5D00 WinUI SystemFillColorCaution
constexpr COLORREF kColorError         = RGB(196, 43, 28);    // #C42B1C WinUI SystemFillColorCritical
constexpr COLORREF kColorRowAlt        = RGB(247, 247, 247);  // #F7F7F7 pure neutral table stripe

COLORREF status_color_for(RowStatus st) {
    switch (st) {
        case RowStatus::Waiting:     return kColorTextSecondary;
        case RowStatus::Downloading: return kColorWorking;
        case RowStatus::Done:        return kColorSuccess;
        case RowStatus::Error:       return kColorError;
        case RowStatus::Cancelled:   return kColorWarning;
        default:                     return GetSysColor(COLOR_WINDOWTEXT);
    }
}

std::string format_row_status_text(const RowState& st) {
    switch (st.status) {
        case RowStatus::Waiting:
            return strings::ST_WAITING;
        case RowStatus::Downloading:
            if (st.percent >= 0) {
                return std::string(strings::ST_DOWNLOADING) + " " + std::to_string(st.percent) + "%";
            }
            return strings::ST_DOWNLOADING;
        case RowStatus::Done:
            return strings::ST_DONE;
        case RowStatus::Error:
            return strings::ST_ERROR;
        case RowStatus::Cancelled:
            return strings::ST_CANCELLED;
        default:
            return strings::ST_READY;
    }
}

std::string get_window_text_utf8(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len + 1), L'\0');
    int got = GetWindowTextW(hwnd, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(std::max(0, got)));
    return wide_to_utf8(buf);
}

void set_window_text_utf8(HWND hwnd, std::string_view text) {
    std::wstring w = utf8_to_wide(text);
    SetWindowTextW(hwnd, w.c_str());
}

UINT get_dpi_for_window_compat(HWND hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static auto fn = reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (fn && hwnd) {
        UINT d = fn(hwnd);
        if (d >= 96) return d;
    }
    HDC hdc = GetDC(hwnd);
    UINT d = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
    if (hdc) ReleaseDC(hwnd, hdc);
    return d >= 96 ? d : 96;
}

int get_system_metrics_for_dpi_compat(int nIndex, UINT dpi) {
    using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
    static auto fn = reinterpret_cast<GetSystemMetricsForDpiFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi"));
    if (fn) {
        return fn(nIndex, dpi >= 96 ? dpi : 96);
    }
    return GetSystemMetrics(nIndex);
}

bool is_high_contrast_enabled() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
           (hc.dwFlags & HCF_HIGHCONTRASTON);
}

double dist_point_to_seg(double px, double py, double x0, double y0, double x1, double y1) {
    const double vx = x1 - x0;
    const double vy = y1 - y0;
    const double len2 = vx * vx + vy * vy;
    const double t = (len2 > 0.0) ? std::clamp(((px - x0) * vx + (py - y0) * vy) / len2, 0.0, 1.0) : 0.0;
    return std::hypot(px - (x0 + t * vx), py - (y0 + t * vy));
}

// Render crisp DPI-scaled native Windows 11 style checkbox into a 32-bit premultiplied ARGB DIB
HBITMAP create_checkbox_bitmap(int sz, UINT dpi, bool checked) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sz;
    bi.bmiHeader.biHeight = -sz; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hbm = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hbm || !bits) return nullptr;

    auto* out = static_cast<uint32_t*>(bits);
    const double s = static_cast<double>(dpi) / 96.0;
    const double cx = sz * 0.5;
    const double cy = sz * 0.5;
    const double pad = std::max(1.0, std::round(1.0 * s));
    const double half = std::max(4.0, cx - pad);
    const double rad = 2.0 * s;
    const double border_w = std::max(1.0, std::round(1.0 * s));

    const double x0 = cx - half * 0.46, y0 = cy + half * 0.02;
    const double x1 = cx - half * 0.12, y1 = cy + half * 0.36;
    const double x2 = cx + half * 0.48, y2 = cy - half * 0.34;
    const double tick_r = 0.78 * s;

    for (int y = 0; y < sz; ++y) {
        const double py = y + 0.5;
        for (int x = 0; x < sz; ++x) {
            const double px = x + 0.5;
            const double dx = std::abs(px - cx) - (half - rad);
            const double dy = std::abs(py - cy) - (half - rad);
            const double sd_box = std::hypot(std::max(dx, 0.0), std::max(dy, 0.0)) +
                                  std::min(std::max(dx, dy), 0.0) - rad;
            const double cov_outer = std::clamp(0.5 - sd_box, 0.0, 1.0);

            double r = 0.0, g = 0.0, b = 0.0;
            if (cov_outer > 0.0) {
                if (!checked) {
                    const double cov_inner = std::clamp(0.5 - (sd_box + border_w), 0.0, 1.0);
                    r = 118.0 + (255.0 - 118.0) * cov_inner;
                    g = 118.0 + (255.0 - 118.0) * cov_inner;
                    b = 118.0 + (255.0 - 118.0) * cov_inner;
                } else {
                    const double d1 = dist_point_to_seg(px, py, x0, y0, x1, y1);
                    const double d2 = dist_point_to_seg(px, py, x1, y1, x2, y2);
                    const double cov_tick = std::clamp(0.5 + tick_r - std::min(d1, d2), 0.0, 1.0);
                    r = 0.0   + (255.0 - 0.0)   * cov_tick;
                    g = 103.0 + (255.0 - 103.0) * cov_tick;
                    b = 192.0 + (255.0 - 192.0) * cov_tick;
                }
            }

            const uint32_t ua = static_cast<uint32_t>(std::round(cov_outer * 255.0));
            const uint32_t ur = static_cast<uint32_t>(std::round(r * cov_outer));
            const uint32_t ug = static_cast<uint32_t>(std::round(g * cov_outer));
            const uint32_t ub = static_cast<uint32_t>(std::round(b * cov_outer));
            out[y * sz + x] = (ua << 24) | (ur << 16) | (ug << 8) | ub;
        }
    }
    return hbm;
}

} // namespace

MainWindow::MainWindow(HINSTANCE hInstance, std::wstring config_path)
    : hInstance_(hInstance), config_store_(std::move(config_path)) {
    config_ = config_store_.load();
    download_dir_ = config_.download_dir.empty() ? get_default_download_dir() : config_.download_dir;
}

MainWindow::~MainWindow() {
    closing_.store(true, std::memory_order_release);
    cancel_requested_.store(true, std::memory_order_release);
    api_.close();
    join_all_workers();
    destroy_checkbox_images();
    destroy_fonts();
}

bool MainWindow::create(int nCmdShow) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = 0;
    wc.lpfnWndProc = &MainWindow::wnd_proc;
    wc.hInstance = hInstance_;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON),
                                             IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON),
                                               IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kWindowClassName;

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    std::wstring title = utf8_to_wide(strings::APP_TITLE);
    hwnd_ = CreateWindowExW(
        0,
        kWindowClassName,
        title.c_str(),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1060, 680,
        nullptr, nullptr, hInstance_, this);

    if (!hwnd_) return false;

    apply_initial_window_state(nCmdShow);
    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    SetFocus(edit_query_);
    return true;
}

LRESULT CALLBACK MainWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        std::lock_guard<std::mutex> lk(self->queue_mu_);
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        LRESULT res = self->handle_message(msg, wParam, lParam);
        if (msg == WM_NCDESTROY) {
            {
                std::lock_guard<std::mutex> lk(self->queue_mu_);
                self->hwnd_ = nullptr;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        return res;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWindow::edit_subclass_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    if (msg == WM_GETDLGCODE) {
        LRESULT code = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (lParam != 0) {
            const auto* m = reinterpret_cast<const MSG*>(lParam);
            if (m->wParam == VK_RETURN || m->wParam == VK_ESCAPE) {
                return code | DLGC_WANTMESSAGE;
            }
        }
        return code;
    } else if (msg == WM_KEYDOWN && wParam == VK_RETURN) {
        auto* self = reinterpret_cast<MainWindow*>(dwRefData);
        if (self) {
            self->start_search();
            return 0;
        }
    } else if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
        if (GetWindowTextLengthW(hwnd) > 0) {
            SetWindowTextW(hwnd, L"");
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    } else if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && GetWindowTextLengthW(hwnd) == 0) {
        // Prevent comctl32 EditSL direct-DC selection redraw from erasing focused cue banner when empty
        if (GetFocus() != hwnd) {
            SetFocus(hwnd);
        }
        return 0;
    } else if (msg == WM_MOUSEMOVE && (wParam & MK_LBUTTON) && GetWindowTextLengthW(hwnd) == 0) {
        return 0;
    } else if (msg == WM_SETFOCUS) {
        LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (GetWindowTextLengthW(hwnd) > 0) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return res;
    } else if (msg == WM_CHAR && (wParam == VK_RETURN || wParam == VK_ESCAPE)) {
        return 0; // Suppress beep
    } else if (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_SETTEXT ||
               msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO) {
        LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (GetWindowTextLengthW(hwnd) == 0) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return res;
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &MainWindow::edit_subclass_proc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void MainWindow::create_fonts(UINT dpi) {
    dpi_ = dpi >= 96 ? dpi : 96;

    auto make_font = [&](int pt, int weight) -> HFONT {
        int height = -MulDiv(pt, static_cast<int>(dpi_), 72);
        return CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    };

    HFONT old_ui = font_ui_;
    HFONT old_bold = font_ui_bold_;
    HFONT old_title = font_title_;

    font_ui_ = make_font(9, FW_NORMAL);
    font_ui_bold_ = make_font(9, FW_SEMIBOLD);
    font_title_ = make_font(14, FW_BOLD);

    // Apply new fonts to all controls BEFORE deleting old HFONTs
    if (lbl_title_) {
        apply_all_fonts();
    }

    if (old_ui) DeleteObject(old_ui);
    if (old_bold) DeleteObject(old_bold);
    if (old_title) DeleteObject(old_title);
}

void MainWindow::apply_all_fonts() {
    HWND all_normal[] = {
        lbl_subtitle_, edit_query_, combo_ring_, btn_search_,
        lbl_arch_, combo_arch_, btn_clear_, btn_download_, list_packages_,
        lbl_save_dir_, btn_change_dir_, btn_open_dir_
    };
    for (HWND h : all_normal) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font_ui_), TRUE);
    }
    if (lbl_title_) SendMessageW(lbl_title_, WM_SETFONT, reinterpret_cast<WPARAM>(font_title_), TRUE);

    last_app_info_font_ = app_info_bold_ ? font_ui_bold_ : font_ui_;
    if (edit_app_info_) SendMessageW(edit_app_info_, WM_SETFONT, reinterpret_cast<WPARAM>(last_app_info_font_), TRUE);

    last_summary_font_ = summary_bold_ ? font_ui_bold_ : font_ui_;
    if (lbl_summary_) SendMessageW(lbl_summary_, WM_SETFONT, reinterpret_cast<WPARAM>(last_summary_font_), TRUE);

    last_status_font_ = status_bold_ ? font_ui_bold_ : font_ui_;
    if (edit_status_) SendMessageW(edit_status_, WM_SETFONT, reinterpret_cast<WPARAM>(last_status_font_), TRUE);
}

void MainWindow::destroy_fonts() {
    if (font_ui_) { DeleteObject(font_ui_); font_ui_ = nullptr; }
    if (font_ui_bold_) { DeleteObject(font_ui_bold_); font_ui_bold_ = nullptr; }
    if (font_title_) { DeleteObject(font_title_); font_title_ = nullptr; }
}

void MainWindow::destroy_checkbox_images() {
    if (check_img_list_) {
        ImageList_Destroy(check_img_list_);
        check_img_list_ = nullptr;
    }
}

void MainWindow::setup_checkbox_images() {
    if (!list_packages_) return;
    HWND hHeader = ListView_GetHeader(list_packages_);
    high_contrast_ = is_high_contrast_enabled();

    if (high_contrast_) {
        if (check_img_list_) {
            ListView_SetImageList(list_packages_, nullptr, LVSIL_STATE);
            if (hHeader) Header_SetImageList(hHeader, nullptr);
            destroy_checkbox_images();
            // Restore native comctl32 system checkboxes on rows
            DWORD ex = ListView_GetExtendedListViewStyle(list_packages_);
            ListView_SetExtendedListViewStyle(list_packages_, ex & ~LVS_EX_CHECKBOXES);
            ListView_SetExtendedListViewStyle(list_packages_, ex | LVS_EX_CHECKBOXES);
        }
        if (hHeader) {
            LONG_PTR hstyle = GetWindowLongPtrW(hHeader, GWL_STYLE);
            SetWindowLongPtrW(hHeader, GWL_STYLE, hstyle | HDS_CHECKBOXES);
            HDITEMW hdi{};
            hdi.mask = HDI_FORMAT;
            if (Header_GetItem(hHeader, 0, &hdi)) {
                hdi.fmt = (hdi.fmt & ~HDF_IMAGE) | HDF_CHECKBOX;
                Header_SetItem(hHeader, 0, &hdi);
            }
        }
        return;
    }

    const int sz = scale(16);
    HIMAGELIST himl = ImageList_Create(sz, sz, ILC_COLOR32, 2, 0);
    if (!himl) return;

    HBITMAP hbm_off = create_checkbox_bitmap(sz, dpi_, false);
    HBITMAP hbm_on  = create_checkbox_bitmap(sz, dpi_, true);
    if (!hbm_off || !hbm_on) {
        if (hbm_off) DeleteObject(hbm_off);
        if (hbm_on)  DeleteObject(hbm_on);
        ImageList_Destroy(himl);
        return;
    }
    ImageList_Add(himl, hbm_off, nullptr); // index 0 -> unchecked (state 1)
    ImageList_Add(himl, hbm_on, nullptr);  // index 1 -> checked   (state 2)
    DeleteObject(hbm_off);
    DeleteObject(hbm_on);

    HIMAGELIST old = check_img_list_;
    check_img_list_ = himl;

    ListView_SetImageList(list_packages_, check_img_list_, LVSIL_STATE);
    if (hHeader) {
        LONG_PTR hstyle = GetWindowLongPtrW(hHeader, GWL_STYLE);
        if (hstyle & HDS_CHECKBOXES) {
            SetWindowLongPtrW(hHeader, GWL_STYLE, hstyle & ~HDS_CHECKBOXES);
        }
        Header_SetImageList(hHeader, check_img_list_);
        // Match ListView's LVSIL_STATE horizontal inset (4px at 96 DPI vs Header's default 6px)
        Header_SetBitmapMargin(hHeader, scale(4));
        HDITEMW hdi{};
        hdi.mask = HDI_FORMAT | HDI_IMAGE;
        if (Header_GetItem(hHeader, 0, &hdi)) {
            hdi.fmt = (hdi.fmt & ~HDF_CHECKBOX) | HDF_IMAGE;
            hdi.iImage = 0;
            Header_SetItem(hHeader, 0, &hdi);
        }
    }

    if (old) ImageList_Destroy(old);
}

void MainWindow::create_controls() {
    auto apply_font = [](HWND h, HFONT f) {
        if (h && f) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    };

    // Header
    lbl_title_ = CreateWindowExW(0, L"STATIC", utf8_to_wide(strings::APP_TITLE).c_str(),
                                 WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                 0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LBL_TITLE), hInstance_, nullptr);
    lbl_subtitle_ = CreateWindowExW(0, L"STATIC", utf8_to_wide(strings::APP_SUBTITLE).c_str(),
                                    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
                                    0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LBL_SUBTITLE), hInstance_, nullptr);

    // Search row
    edit_query_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                  0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_EDIT_QUERY), hInstance_, nullptr);
    SendMessageW(edit_query_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"Product ID (e.g. 9WZDNCRFJBMP) or Microsoft Store link... (Press Enter to search)"));
    SetWindowSubclass(edit_query_, &MainWindow::edit_subclass_proc, 1, reinterpret_cast<DWORD_PTR>(this));

    combo_ring_ = CreateWindowExW(0, L"COMBOBOX", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                                  0, 0, 0, 200, hwnd_, reinterpret_cast<HMENU>(IDC_COMBO_RING), hInstance_, nullptr);
    for (const char* r : strings::RING_DISPLAY_NAMES) {
        std::wstring wr = utf8_to_wide(r);
        SendMessageW(combo_ring_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wr.c_str()));
    }
    SendMessageW(combo_ring_, CB_SETCURSEL, 0, 0);

    btn_search_ = CreateWindowExW(0, L"BUTTON", utf8_to_wide(strings::SEARCH).c_str(),
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_BTN_SEARCH), hInstance_, nullptr);

    // Separators for clean visual hierarchy
    sep_top_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                               0, 0, 0, 0, hwnd_, nullptr, hInstance_, nullptr);

    // App identity bar (full-width above table toolbar)
    edit_app_info_ = CreateWindowExW(0, L"EDIT", L"",
                                     WS_CHILD | WS_VISIBLE | ES_READONLY | ES_AUTOHSCROLL,
                                     0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_EDIT_APP_INFO), hInstance_, nullptr);

    // Table toolbar (Architecture filter | Selection summary | Clear session | Download selected)
    lbl_arch_ = CreateWindowExW(0, L"STATIC", utf8_to_wide(strings::ARCH_LABEL).c_str(),
                                WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LBL_ARCH), hInstance_, nullptr);
    combo_arch_ = CreateWindowExW(0, L"COMBOBOX", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                                  0, 0, 0, 200, hwnd_, reinterpret_cast<HMENU>(IDC_COMBO_ARCH), hInstance_, nullptr);
    {
        std::wstring all_w = utf8_to_wide(strings::ARCH_ALL);
        SendMessageW(combo_arch_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(all_w.c_str()));
        for (const char* a : strings::ARCH_FILTERS) {
            std::wstring wa = utf8_to_wide(a);
            SendMessageW(combo_arch_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wa.c_str()));
        }
        SendMessageW(combo_arch_, CB_SETCURSEL, 0, 0);
    }

    lbl_summary_ = CreateWindowExW(0, L"STATIC", L"",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
                                   0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LBL_SUMMARY), hInstance_, nullptr);

    btn_clear_ = CreateWindowExW(0, L"BUTTON", utf8_to_wide(strings::CLEAR_LIST).c_str(),
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                 0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_BTN_CLEAR), hInstance_, nullptr);
    btn_download_ = CreateWindowExW(0, L"BUTTON", utf8_to_wide(strings::DOWNLOAD).c_str(),
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                    0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_BTN_DOWNLOAD), hInstance_, nullptr);

    // Native Classic ListView with Checkboxes & Header Checkbox
    list_packages_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS,
        0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LIST_PACKAGES), hInstance_, nullptr);

    ListView_SetExtendedListViewStyle(
        list_packages_,
        LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES | LVS_EX_CHECKBOXES | LVS_EX_LABELTIP);

    // Enable native Explorer visual theme on ListView for crisp classic selection
    SetWindowTheme(list_packages_, L"Explorer", nullptr);

    // Insert columns
    auto add_col = [&](int idx, const char* text, int width, int fmt) {
        std::wstring wt = utf8_to_wide(text);
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        col.fmt = fmt;
        col.cx = scale(width);
        col.pszText = wt.data();
        ListView_InsertColumn(list_packages_, idx, &col);
    };
    add_col(0, strings::COL_NAME,   460, LVCFMT_LEFT);
    add_col(1, strings::COL_FORMAT,  95, LVCFMT_CENTER);
    add_col(2, strings::COL_ARCH,    95, LVCFMT_CENTER);
    add_col(3, strings::COL_SIZE,   100, LVCFMT_RIGHT);
    add_col(4, strings::COL_STATUS, 130, LVCFMT_CENTER);

    // Apply DPI-scaled Windows 11 blue checkboxes to both rows and column 0 header
    setup_checkbox_images();

    // Live status / progress bar directly below package list
    edit_status_ = CreateWindowExW(0, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | ES_READONLY | ES_AUTOHSCROLL,
                                   0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_EDIT_STATUS), hInstance_, nullptr);

    sep_bottom_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ,
                                  0, 0, 0, 0, hwnd_, nullptr, hInstance_, nullptr);

    // Footer
    lbl_save_dir_ = CreateWindowExW(0, L"STATIC", L"",
                                    WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_PATHELLIPSIS | SS_NOPREFIX | SS_NOTIFY,
                                    0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_LBL_SAVE_DIR), hInstance_, nullptr);
    btn_change_dir_ = CreateWindowExW(0, L"BUTTON", utf8_to_wide(strings::CHANGE_FOLDER).c_str(),
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                      0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_BTN_CHANGE_DIR), hInstance_, nullptr);
    btn_open_dir_ = CreateWindowExW(0, L"BUTTON", utf8_to_wide(strings::OPEN_FOLDER).c_str(),
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                    0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(IDC_BTN_OPEN_DIR), hInstance_, nullptr);

    // Apply DPI-scaled fonts (uniform regular font across all buttons)
    apply_font(lbl_title_, font_title_);
    apply_font(lbl_subtitle_, font_ui_);
    apply_font(edit_query_, font_ui_);
    apply_font(combo_ring_, font_ui_);
    apply_font(btn_search_, font_ui_);
    apply_font(edit_app_info_, font_ui_bold_);
    apply_font(lbl_arch_, font_ui_);
    apply_font(combo_arch_, font_ui_);
    apply_font(lbl_summary_, font_ui_bold_);
    apply_font(btn_clear_, font_ui_);
    apply_font(btn_download_, font_ui_);
    apply_font(list_packages_, font_ui_);
    apply_font(edit_status_, font_ui_);
    apply_font(lbl_save_dir_, font_ui_);
    apply_font(btn_change_dir_, font_ui_);
    apply_font(btn_open_dir_, font_ui_);

    // Native Tooltip Control
    tooltip_ = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASS, nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        hwnd_, nullptr, hInstance_, nullptr);
    if (tooltip_) {
        SetWindowPos(tooltip_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, scale(360));

        add_tooltip(edit_query_, L"Enter Microsoft Store URL, Product ID (e.g. 9WZDNCRFJBMP), or package name.\nPress Enter to search, Esc to clear.");
        add_tooltip(combo_ring_, L"Select update ring / channel:\n\x2022 Retail (Stable official releases)\n\x2022 Release Preview\n\x2022 Insider Slow (Beta)\n\x2022 Insider Fast (Dev/Canary)");
        add_tooltip(btn_search_, L"Query Microsoft Store catalog for packages (Alt+S, or press Enter)");
        add_tooltip(combo_arch_, L"Filter package table by CPU architecture (Alt+A)");
        add_tooltip(btn_clear_, L"Clear current session, search input, and package list (Alt+L)");
        add_tooltip(btn_download_, L"Download checked packages sequentially with resume support (Alt+D)");
        add_tooltip(lbl_save_dir_, L"Current save folder path");
        add_tooltip(btn_change_dir_, L"Choose a different destination folder for downloaded files (Alt+C)");
        add_tooltip(btn_open_dir_, L"Open the download folder in Windows File Explorer (Alt+O)");
    }

    refresh_save_dir_label();
}

void MainWindow::add_tooltip(HWND ctrl, const wchar_t* text) {
    if (!tooltip_ || !ctrl || !text) return;
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(ctrl);
    ti.lpszText = const_cast<LPWSTR>(text);
    SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
}

void MainWindow::update_tooltip(HWND ctrl, const wchar_t* text) {
    if (!tooltip_ || !ctrl || !text) return;
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(ctrl);
    ti.lpszText = const_cast<LPWSTR>(text);
    SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

void MainWindow::layout_controls(int cw, int ch) {
    if (cw <= 0 || ch <= 0 || !list_packages_) return;

    const int pad = scale(14);
    const int gap = scale(8);
    const int ctrl_h = scale(24);
    const int content_w = std::max(scale(400), cw - 2 * pad);
    int y = scale(12);

    HDWP hdwp = BeginDeferWindowPos(18);
    auto move = [&](HWND h, int x, int yy, int w, int hh) {
        if (!h) return;
        if (hdwp) {
            hdwp = DeferWindowPos(hdwp, h, nullptr, x, yy, std::max(0, w), std::max(0, hh),
                                  SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            MoveWindow(h, x, yy, std::max(0, w), std::max(0, hh), TRUE);
        }
    };

    // 1. Header
    const int title_h = scale(24);
    const int sub_h = scale(18);
    move(lbl_title_, pad, y, content_w, title_h);
    y += title_h + scale(2);
    move(lbl_subtitle_, pad, y, content_w, sub_h);
    y += sub_h + scale(10);

    // 2. Search row (unified compact height across inputs & all buttons)
    const int btn_search_w = scale(90);
    const int combo_ring_w = scale(185);
    const int edit_q_w = std::max(scale(160), content_w - combo_ring_w - btn_search_w - 2 * gap);
    move(edit_query_, pad, y, edit_q_w, ctrl_h);
    move(combo_ring_, pad + edit_q_w + gap, y, combo_ring_w, scale(200));
    move(btn_search_, pad + content_w - btn_search_w, y, btn_search_w, ctrl_h);
    y += ctrl_h + scale(10);

    // Top divider between search input and workspace
    move(sep_top_, pad, y, content_w, scale(2));
    y += scale(10);

    // 3. Loaded App Identity Bar (full width)
    const int info_bar_h = scale(20);
    move(edit_app_info_, pad, y, content_w, info_bar_h);
    y += info_bar_h + scale(6);

    // 4. Table Toolbar (Architecture filter | Selection summary | Clear session | Download selected)
    const int lbl_arch_w = scale(78);
    const int combo_arch_w = scale(96);
    const int btn_clear_w = scale(102);
    const int btn_dl_w = scale(136);
    const int actions_w = btn_clear_w + scale(6) + btn_dl_w;
    int tx = pad;
    move(lbl_arch_, tx, y, lbl_arch_w, ctrl_h);
    tx += lbl_arch_w + scale(4);
    move(combo_arch_, tx, y, combo_arch_w, scale(200));
    tx += combo_arch_w + scale(14);
    const int summary_w = std::max(scale(80), pad + content_w - actions_w - scale(12) - tx);
    move(lbl_summary_, tx, y, summary_w, ctrl_h);
    move(btn_clear_, pad + content_w - actions_w, y, btn_clear_w, ctrl_h);
    move(btn_download_, pad + content_w - btn_dl_w, y, btn_dl_w, ctrl_h);
    y += ctrl_h + scale(8);

    // 5. Package ListView + Live Status Bar + Footer (exact bottom-aligned anchor)
    const int status_h = scale(20);
    const int footer_h = ctrl_h;
    const int below_list_h = scale(6) + status_h + scale(6) + scale(2) + scale(8) + footer_h;
    const int list_h = std::max(scale(100), ch - pad - y - below_list_h);
    const int status_y = y + list_h + scale(6);
    const int sep_bottom_y = status_y + status_h + scale(6);
    const int footer_y = sep_bottom_y + scale(2) + scale(8);

    move(list_packages_, pad, y, content_w, list_h);
    move(edit_status_, pad, status_y, content_w, status_h);
    move(sep_bottom_, pad, sep_bottom_y, content_w, scale(2));

    const int btn_open_w = scale(120);
    const int btn_change_w = scale(84);
    const int btns_right_total = btn_change_w + btn_open_w + 2 * scale(6);
    const int save_dir_w = std::max(scale(120), content_w - btns_right_total);

    move(lbl_save_dir_, pad, footer_y, save_dir_w, footer_h);
    int fx = pad + save_dir_w + scale(6);
    move(btn_change_dir_, fx, footer_y, btn_change_w, footer_h);
    move(btn_open_dir_, pad + content_w - btn_open_w, footer_y, btn_open_w, footer_h);

    if (hdwp) EndDeferWindowPos(hdwp);

    // Stretch Package Name column to absorb available width cleanly
    int fixed_cols = 0;
    for (int c = 1; c <= 4; ++c) {
        fixed_cols += ListView_GetColumnWidth(list_packages_, c);
    }
    int scroll_w = get_system_metrics_for_dpi_compat(SM_CXVSCROLL, dpi_) + scale(8);
    int name_w = std::max(scale(220), content_w - fixed_cols - scroll_w);
    ListView_SetColumnWidth(list_packages_, 0, name_w);
}

void MainWindow::run_on_ui(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(queue_mu_);
    if (closing_.load(std::memory_order_acquire) || !hwnd_) return;
    ui_queue_.push_back(std::move(fn));
    PostMessageW(hwnd_, WM_APP_DISPATCH, 0, 0);
}

void MainWindow::drain_ui_queue() {
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(queue_mu_);
            if (ui_queue_.empty()) break;
            fn = std::move(ui_queue_.front());
            ui_queue_.pop_front();
        }
        if (!closing_.load(std::memory_order_acquire) && fn) {
            fn();
        }
    }
}

void MainWindow::reap_finished_workers() {
    auto it = workers_.begin();
    while (it != workers_.end()) {
        if ((*it)->done.load(std::memory_order_acquire)) {
            if ((*it)->thread.joinable()) {
                (*it)->thread.join();
            }
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

void MainWindow::spawn_worker(std::function<void()> fn) {
    reap_finished_workers();
    auto slot = std::make_unique<WorkerSlot>();
    auto* raw_slot = slot.get();
    slot->thread = std::thread([raw_slot, fn = std::move(fn)]() mutable {
        try {
            fn();
        } catch (...) {}
        raw_slot->done.store(true, std::memory_order_release);
    });
    workers_.push_back(std::move(slot));
}

void MainWindow::join_all_workers() {
    for (auto& w : workers_) {
        if (w && w->thread.joinable()) {
            w->thread.join();
        }
    }
    workers_.clear();
}

void MainWindow::set_controls_busy(bool busy, const char* search_text, bool lock_dir) {
    BOOL en = busy ? FALSE : TRUE;
    EnableWindow(btn_search_, en);
    set_window_text_utf8(btn_search_, search_text ? search_text : strings::SEARCH);

    if (downloading_) {
        // When downloading, primary button transforms into an active Cancel button
        EnableWindow(btn_download_, TRUE);
        set_window_text_utf8(btn_download_, strings::BTN_CANCEL);
        update_tooltip(btn_download_, L"Cancel active package download (Alt+C)");
    } else {
        EnableWindow(btn_download_, en);
        set_window_text_utf8(btn_download_, strings::DOWNLOAD);
        update_tooltip(btn_download_, L"Download checked packages sequentially with resume support (Alt+D)");
    }

    bool can_clear = !busy && extracting_paths_.empty();
    EnableWindow(btn_clear_, can_clear ? TRUE : FALSE);
    if (lock_dir || !busy) {
        bool can_change = (!busy && extracting_paths_.empty());
        EnableWindow(btn_change_dir_, can_change ? TRUE : FALSE);
    }
}

void MainWindow::render_info() {
    // 1. App identity bar (placeholder muted regular when idle; primary semibold when loaded)
    std::string app_header;
    if (product_info_.has_value()) {
        app_header = product_info_->title + "   \xE2\x80\xA2   ID: " + product_info_->product_id;
        if (!product_info_->publisher.empty()) {
            app_header += "   \xE2\x80\xA2   " + product_info_->publisher;
        }
        app_info_color_ = GetSysColor(COLOR_WINDOWTEXT);
        app_info_bold_ = true;
    } else if (info_state_ == InfoState::Connecting) {
        app_header = strings::info_connecting(info_text_);
        app_info_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorWorking;
        app_info_bold_ = false;
    } else {
        app_header = strings::INFO_IDLE_TITLE;
        app_info_color_ = GetSysColor(COLOR_GRAYTEXT);
        app_info_bold_ = false;
    }

    HFONT desired_app_font = app_info_bold_ ? font_ui_bold_ : font_ui_;
    bool app_font_changed = (desired_app_font != last_app_info_font_);
    bool app_text_changed = (app_header != last_app_info_text_);
    bool app_color_changed = (app_info_color_ != last_app_info_color_);
    if (app_font_changed) {
        last_app_info_font_ = desired_app_font;
        SendMessageW(edit_app_info_, WM_SETFONT, reinterpret_cast<WPARAM>(desired_app_font), TRUE);
    }
    if (app_text_changed) {
        last_app_info_text_ = app_header;
        set_window_text_utf8(edit_app_info_, app_header);
    }
    if (app_color_changed) {
        last_app_info_color_ = app_info_color_;
        if (!app_text_changed) InvalidateRect(edit_app_info_, nullptr, TRUE);
    }

    // 2. Status bar + selection summary
    render_status();
    update_summary();
}

void MainWindow::render_status() {
    std::string status_line;
    if (notice_kind_ != NoticeKind::None) {
        switch (notice_kind_) {
            case NoticeKind::Info:
                status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorInfo;
                status_bold_ = false;
                break;
            case NoticeKind::Working:
                status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorWorking;
                status_bold_ = false;
                break;
            case NoticeKind::Success:
                status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorSuccess;
                status_bold_ = true;
                break;
            case NoticeKind::Warning:
                status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorWarning;
                status_bold_ = true;
                break;
            case NoticeKind::Error:
                status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorError;
                status_bold_ = true;
                break;
            default:
                status_color_ = GetSysColor(COLOR_WINDOWTEXT);
                status_bold_ = false;
                break;
        }
        status_line = notice_text_;
    } else {
        if (info_state_ == InfoState::Idle) {
            status_line = strings::INFO_IDLE_META;
            status_color_ = high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary;
            status_bold_ = false;
        } else if (info_state_ == InfoState::Connecting) {
            status_line = progress_text_.empty() ? strings::INFO_INIT : progress_text_;
            status_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorWorking;
            status_bold_ = false;
        } else if (info_state_ == InfoState::Result && product_info_.has_value()) {
            status_line = session_restored_ ? strings::STATUS_SESSION_RESTORED : strings::STATUS_READY_SELECT;
            status_color_ = high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary;
            status_bold_ = false;
        } else {
            status_color_ = high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary;
            status_bold_ = false;
        }
    }

    HFONT desired_font = status_bold_ ? font_ui_bold_ : font_ui_;
    bool font_changed = (desired_font != last_status_font_);
    bool text_changed = (status_line != last_status_text_);
    bool color_changed = (status_color_ != last_status_color_);

    if (font_changed) {
        last_status_font_ = desired_font;
        SendMessageW(edit_status_, WM_SETFONT, reinterpret_cast<WPARAM>(desired_font), TRUE);
    }
    if (text_changed) {
        last_status_text_ = status_line;
        set_window_text_utf8(edit_status_, status_line);
    }
    if (color_changed) {
        last_status_color_ = status_color_;
        if (!text_changed) InvalidateRect(edit_status_, nullptr, TRUE);
    }
}

void MainWindow::notify(NoticeKind kind, const std::string& text, const std::string& reason) {
    notice_kind_ = kind;
    notice_text_ = text;
    notice_reason_ = reason;
    render_status();
}

void MainWindow::update_summary() {
    auto checked_vis = get_visible_checked_rows();
    std::string summary_text;
    if (!checked_vis.empty()) {
        if (notice_reason_ == "warn_nosel") {
            notice_kind_ = NoticeKind::None;
            notice_text_.clear();
            notice_reason_.clear();
            render_status();
        }
        uint64_t total_sz = 0;
        for (size_t idx : checked_vis) {
            if (idx < packages_.size()) total_sz += packages_[idx].size;
        }
        summary_color_ = high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorWorking;
        summary_bold_ = true;
        summary_text = strings::selected_summary(checked_vis.size(), visible_rows_.size(), format_size(total_sz));
    } else if (info_state_ == InfoState::Result && !packages_.empty()) {
        int arch_idx = static_cast<int>(SendMessageW(combo_arch_, CB_GETCURSEL, 0, 0));
        summary_color_ = high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary;
        summary_bold_ = false;
        if (arch_idx > 0 && arch_idx <= 5) {
            summary_text = strings::files_ready_filtered(visible_rows_.size(), packages_.size(),
                                                         strings::ARCH_FILTERS[arch_idx - 1]);
        } else {
            summary_text = strings::files_ready(packages_.size());
        }
    } else {
        summary_color_ = high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary;
        summary_bold_ = false;
    }

    HFONT desired_font = summary_bold_ ? font_ui_bold_ : font_ui_;
    bool font_changed = (desired_font != last_summary_font_);
    bool text_changed = (summary_text != last_summary_text_);
    bool color_changed = (summary_color_ != last_summary_color_);

    if (font_changed) {
        last_summary_font_ = desired_font;
        SendMessageW(lbl_summary_, WM_SETFONT, reinterpret_cast<WPARAM>(desired_font), TRUE);
    }
    if (text_changed) {
        last_summary_text_ = summary_text;
        set_window_text_utf8(lbl_summary_, summary_text);
    }
    if (color_changed) {
        last_summary_color_ = summary_color_;
        if (!text_changed) InvalidateRect(lbl_summary_, nullptr, TRUE);
    }
}

void MainWindow::refresh_save_dir_label() {
    if (lbl_save_dir_) {
        set_window_text_utf8(lbl_save_dir_, strings::save_dir_label(wide_to_utf8(download_dir_)));
        std::wstring tip = L"Save folder: " + download_dir_;
        update_tooltip(lbl_save_dir_, tip.c_str());
    }
}

void MainWindow::reset_table_data() {
    suppress_check_events_ = true;
    ListView_DeleteAllItems(list_packages_);
    suppress_check_events_ = false;
    packages_.clear();
    row_states_.clear();
    checked_rows_.clear();
    visible_rows_.clear();
    last_clicked_row_.reset();
    context_row_.reset();
    sync_header_checkbox();
    set_window_text_utf8(lbl_summary_, "");
    InvalidateRect(list_packages_, nullptr, TRUE);
}

int MainWindow::find_listview_row_for_pkg(size_t pkg_idx) const {
    for (size_t i = 0; i < visible_rows_.size(); ++i) {
        if (visible_rows_[i] == pkg_idx) return static_cast<int>(i);
    }
    return -1;
}

std::vector<size_t> MainWindow::get_visible_checked_rows() const {
    std::vector<size_t> out;
    for (size_t pkg_idx : visible_rows_) {
        if (checked_rows_.count(pkg_idx)) {
            out.push_back(pkg_idx);
        }
    }
    return out;
}

void MainWindow::sync_header_checkbox() {
    HWND hHeader = ListView_GetHeader(list_packages_);
    if (!hHeader) return;
    bool all_checked = !visible_rows_.empty() &&
                       std::all_of(visible_rows_.begin(), visible_rows_.end(),
                                   [this](size_t r) { return checked_rows_.count(r) > 0; });
    if (check_img_list_) {
        HDITEMW hdi{};
        hdi.mask = HDI_IMAGE;
        hdi.iImage = all_checked ? 1 : 0;
        Header_SetItem(hHeader, 0, &hdi);
        return;
    }
    HDITEMW hdi{};
    hdi.mask = HDI_FORMAT;
    if (Header_GetItem(hHeader, 0, &hdi)) {
        if (all_checked) hdi.fmt |= HDF_CHECKED;
        else hdi.fmt &= ~HDF_CHECKED;
        Header_SetItem(hHeader, 0, &hdi);
    }
}

void MainWindow::set_row_checked(size_t pkg_idx, bool checked, bool update_ui) {
    if (checked) checked_rows_.insert(pkg_idx);
    else checked_rows_.erase(pkg_idx);

    int lv_idx = find_listview_row_for_pkg(pkg_idx);
    if (lv_idx >= 0) {
        suppress_check_events_ = true;
        ListView_SetCheckState(list_packages_, lv_idx, checked ? TRUE : FALSE);
        suppress_check_events_ = false;
    }
    if (update_ui) {
        sync_header_checkbox();
        update_summary();
        save_session();
    }
}

void MainWindow::set_all_visible_checked(bool checked) {
    if (checked && visible_rows_.empty()) return;
    SendMessageW(list_packages_, WM_SETREDRAW, FALSE, 0);
    suppress_check_events_ = true;
    for (size_t i = 0; i < visible_rows_.size(); ++i) {
        size_t pkg_idx = visible_rows_[i];
        if (checked) checked_rows_.insert(pkg_idx);
        else checked_rows_.erase(pkg_idx);
        ListView_SetCheckState(list_packages_, static_cast<int>(i), checked ? TRUE : FALSE);
    }
    suppress_check_events_ = false;
    SendMessageW(list_packages_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list_packages_, nullptr, FALSE);

    if (!checked) {
        int arch_idx = static_cast<int>(SendMessageW(combo_arch_, CB_GETCURSEL, 0, 0));
        if (arch_idx <= 0) {
            checked_rows_.clear();
        }
    }
    sync_header_checkbox();
    update_summary();
    save_session();
}

void MainWindow::toggle_all_checked() {
    if (visible_rows_.empty()) return;
    bool all_checked = std::all_of(visible_rows_.begin(), visible_rows_.end(),
                                   [this](size_t r) { return checked_rows_.count(r) > 0; });
    set_all_visible_checked(!all_checked);
}

void MainWindow::render_row_status(size_t pkg_idx) {
    if (pkg_idx >= row_states_.size()) return;
    int lv_idx = find_listview_row_for_pkg(pkg_idx);
    if (lv_idx < 0) return;
    std::wstring txt = utf8_to_wide(format_row_status_text(row_states_[pkg_idx]));
    ListView_SetItemText(list_packages_, lv_idx, 4, txt.data());
}

void MainWindow::apply_arch_filter() {
    context_row_.reset();
    int arch_idx = static_cast<int>(SendMessageW(combo_arch_, CB_GETCURSEL, 0, 0));
    std::string wanted = (arch_idx > 0 && arch_idx <= 5) ? strings::ARCH_FILTERS[arch_idx - 1] : "";

    std::optional<size_t> prev_selected_pkg;
    int sel_lv = ListView_GetNextItem(list_packages_, -1, LVNI_SELECTED);
    if (sel_lv >= 0 && static_cast<size_t>(sel_lv) < visible_rows_.size()) {
        prev_selected_pkg = visible_rows_[static_cast<size_t>(sel_lv)];
    }

    SendMessageW(list_packages_, WM_SETREDRAW, FALSE, 0);
    suppress_check_events_ = true;
    ListView_DeleteAllItems(list_packages_);
    visible_rows_.clear();

    int refocus_lv = -1;
    for (size_t r = 0; r < packages_.size(); ++r) {
        const auto& pkg = packages_[r];
        std::string arch = get_architecture(pkg.name);
        if (!wanted.empty() && arch != wanted) continue;

        int lv_idx = static_cast<int>(visible_rows_.size());
        visible_rows_.push_back(r);

        std::wstring wname = utf8_to_wide(pkg.name);
        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = lv_idx;
        item.pszText = wname.data();
        item.lParam = static_cast<LPARAM>(r);
        ListView_InsertItem(list_packages_, &item);

        std::string ext = pkg.extension();
        std::wstring wext = utf8_to_wide(ext.empty() ? "" : ("." + ext));
        std::wstring warch = utf8_to_wide(arch.empty() ? strings::ARCH_OTHER : arch);
        std::wstring wsize = utf8_to_wide(pkg.size_str());
        std::wstring wst = (r < row_states_.size())
            ? utf8_to_wide(format_row_status_text(row_states_[r]))
            : L"";

        ListView_SetItemText(list_packages_, lv_idx, 1, wext.data());
        ListView_SetItemText(list_packages_, lv_idx, 2, warch.data());
        ListView_SetItemText(list_packages_, lv_idx, 3, wsize.data());
        ListView_SetItemText(list_packages_, lv_idx, 4, wst.data());
        ListView_SetCheckState(list_packages_, lv_idx, checked_rows_.count(r) ? TRUE : FALSE);

        if (prev_selected_pkg.has_value() && *prev_selected_pkg == r) {
            refocus_lv = lv_idx;
        }
    }

    if (refocus_lv >= 0) {
        ListView_SetItemState(list_packages_, refocus_lv, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }

    suppress_check_events_ = false;
    SendMessageW(list_packages_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list_packages_, nullptr, TRUE);

    sync_header_checkbox();
    if (notice_reason_ == "warn_nosel" || notice_reason_ == "copied") {
        notice_kind_ = NoticeKind::None;
        notice_text_.clear();
        notice_reason_.clear();
    }
    if (info_state_ == InfoState::Result && notice_kind_ == NoticeKind::None) {
        render_info();
    }
    update_summary();
    save_session();
}

std::wstring MainWindow::get_package_save_path(size_t pkg_idx) const {
    if (pkg_idx >= packages_.size()) return {};
    std::string safe = sanitize_filename(packages_[pkg_idx].name);
    return join_path(download_dir_, utf8_to_wide(safe));
}

bool MainWindow::can_open_row_file(std::optional<size_t> pkg_idx) const {
    if (!pkg_idx.has_value() || *pkg_idx >= packages_.size() || *pkg_idx >= row_states_.size()) {
        return false;
    }
    if (row_states_[*pkg_idx].status != RowStatus::Done) {
        return false;
    }
    return file_exists(get_package_save_path(*pkg_idx));
}

bool MainWindow::can_extract_row_file(std::optional<size_t> pkg_idx) const {
    if (!can_open_row_file(pkg_idx)) return false;
    std::string ext = packages_[*pkg_idx].extension();
    return is_extractable_extension(ext);
}

std::optional<size_t> MainWindow::resolve_target_row() const {
    if (context_row_.has_value() && *context_row_ < packages_.size()) {
        return context_row_;
    }
    int sel = ListView_GetNextItem(list_packages_, -1, LVNI_SELECTED);
    if (sel >= 0 && static_cast<size_t>(sel) < visible_rows_.size()) {
        return visible_rows_[static_cast<size_t>(sel)];
    }
    return std::nullopt;
}

// ═════════════════════════════════════════════════════════════════════════════
// Search
// ═════════════════════════════════════════════════════════════════════════════
void MainWindow::start_search() {
    if (worker_active_) return;
    std::string query = trim(get_window_text_utf8(edit_query_));
    if (query.empty()) {
        notify(NoticeKind::Warning, strings::WARN_MISSING_CONTENT, "warn_missing");
        return;
    }

    int ring_idx = static_cast<int>(SendMessageW(combo_ring_, CB_GETCURSEL, 0, 0));
    if (ring_idx < 0 || ring_idx > 3) ring_idx = 0;
    std::string ring = strings::RING_API_NAMES[ring_idx];

    worker_active_ = true;
    set_controls_busy(true, strings::SEARCHING);
    notice_kind_ = NoticeKind::None;
    notice_text_.clear();
    notice_reason_.clear();
    progress_text_.clear();
    product_info_.reset();
    info_state_ = InfoState::Connecting;
    info_text_ = query;
    render_info();
    reset_table_data();

    spawn_worker([this, query, ring]() {
        try {
            auto [info, pkgs] = api_.search(query, ring, [this](const SearchStatusEvent& ev) {
                run_on_ui([this, ev]() { on_search_step(ev); });
            });
            run_on_ui([this, info = std::move(info), pkgs = std::move(pkgs)]() mutable {
                on_search_ok(std::move(info), std::move(pkgs));
            });
        } catch (const StoreError& e) {
            std::string msg = e.what();
            run_on_ui([this, msg = std::move(msg)]() { on_search_error(msg); });
        } catch (const std::exception& e) {
            std::string msg = strings::err_network(e.what());
            run_on_ui([this, msg = std::move(msg)]() { on_search_error(msg); });
        }
    });
}

void MainWindow::on_search_step(const SearchStatusEvent& ev) {
    if (info_state_ != InfoState::Connecting) return;
    if (ev.key == "prog_found") {
        ProductInfo pi;
        pi.product_id = ev.product_id.empty() ? MSStoreAPI::extract_product_id(info_text_) : ev.product_id;
        pi.title = ev.title.empty() ? "Unknown" : ev.title;
        pi.publisher = ev.publisher;
        product_info_ = std::move(pi);
        progress_text_ = ev.message;
        render_info();
    } else {
        progress_text_ = ev.message;
        render_status();
    }
}

void MainWindow::on_search_ok(ProductInfo info, std::vector<PackageFile> packages) {
    worker_active_ = false;
    set_controls_busy(false);
    product_info_ = std::move(info);

    MSStoreAPI::sort_packages(packages);
    packages_ = std::move(packages);
    row_states_.assign(packages_.size(), RowState{RowStatus::Ready, -1});
    checked_rows_.clear();
    last_clicked_row_.reset();
    context_row_.reset();
    session_restored_ = false;
    info_state_ = InfoState::Result;
    notice_kind_ = NoticeKind::None;
    notice_text_.clear();
    notice_reason_.clear();
    if (packages_.empty()) {
        notice_kind_ = NoticeKind::Warning;
        notice_text_ = strings::NO_FILES_FOUND;
        notice_reason_ = "no_files";
    }
    apply_arch_filter();
    if (notice_kind_ != NoticeKind::None) {
        render_info();
    }
}

void MainWindow::on_search_error(const std::string& message) {
    worker_active_ = false;
    set_controls_busy(false);
    info_state_ = InfoState::Error;
    notice_kind_ = NoticeKind::Error;
    notice_text_ = message;
    notice_reason_ = "search_error";
    render_info();
}

// ═════════════════════════════════════════════════════════════════════════════
// Download
// ═════════════════════════════════════════════════════════════════════════════
std::string MainWindow::format_dl_start_msg(size_t idx, size_t total,
                                            const PackageFile& pkg,
                                            const std::wstring& save_path) const {
    if (!save_path.empty()) {
        std::wstring part_path = save_path + L".part";
        uint64_t have = 0;
        if (get_file_size(part_path, have) && have > 0) {
            uint64_t eff_total = pkg.size > 0 ? pkg.size : have;
            int pct = eff_total > 0 ? static_cast<int>((have * 100ULL) / eff_total) : 0;
            return strings::msg_dl_resuming(idx, total, pkg.name, pct,
                                            format_size(have), format_size(eff_total));
        }
    }
    if (pkg.size > 0) {
        return strings::msg_dl_progress(idx, total, pkg.name, 0,
                                        format_size(0), format_size(pkg.size));
    }
    return strings::msg_dl_starting(idx, total, pkg.name);
}

void MainWindow::download_single_row(size_t pkg_idx) {
    if (pkg_idx < packages_.size()) {
        set_row_checked(pkg_idx, true);
        start_download();
    }
}

void MainWindow::start_download() {
    if (downloading_) {
        cancel_download();
        return;
    }
    if (worker_active_) return;

    auto checked_vis = get_visible_checked_rows();
    struct DownloadTask {
        size_t row;
        PackageFile pkg;
        std::wstring save_path;
    };
    std::vector<DownloadTask> tasks;
    for (size_t r : checked_vis) {
        if (r < packages_.size()) {
            tasks.push_back(DownloadTask{r, packages_[r], get_package_save_path(r)});
        }
    }

    if (tasks.empty()) {
        notify(NoticeKind::Warning, strings::WARN_NOSEL_CONTENT, "warn_nosel");
        return;
    }

    worker_active_ = true;
    downloading_ = true;
    cancel_requested_.store(false, std::memory_order_release);
    set_controls_busy(true, nullptr, true);

    int ring_idx = static_cast<int>(SendMessageW(combo_ring_, CB_GETCURSEL, 0, 0));
    if (ring_idx < 0 || ring_idx > 3) ring_idx = 0;
    std::string dl_ring = strings::RING_API_NAMES[ring_idx];
    std::wstring dl_dir = download_dir_;

    for (const auto& t : tasks) {
        on_row_state(t.row, RowStatus::Waiting, false);
    }
    save_session();

    const size_t total_tasks = tasks.size();
    notify(NoticeKind::Working,
           format_dl_start_msg(1, total_tasks, tasks[0].pkg, tasks[0].save_path),
           "downloading");

    spawn_worker([this, tasks = std::move(tasks), dl_ring, dl_dir, total_tasks]() mutable {
        size_t ok = 0;
        size_t fail = 0;
        bool cancelled = false;
        ensure_directory(dl_dir);

        auto cancel_check = [this]() -> bool {
            return cancel_requested_.load(std::memory_order_acquire) ||
                   closing_.load(std::memory_order_acquire);
        };

        for (size_t idx = 0; idx < tasks.size(); ++idx) {
            if (cancel_check()) {
                cancelled = true;
                for (size_t k = idx; k < tasks.size(); ++k) {
                    size_t rem_r = tasks[k].row;
                    run_on_ui([this, rem_r]() { on_row_state(rem_r, RowStatus::Cancelled); });
                }
                break;
            }

            auto& task = tasks[idx];
            size_t file_idx = idx + 1;
            std::string start_msg = format_dl_start_msg(file_idx, total_tasks, task.pkg, task.save_path);
            run_on_ui([this, r = task.row, start_msg]() { on_file_download_start(r, start_msg); });

            int last_pct = -1;
            auto last_time = std::chrono::steady_clock::now() - std::chrono::seconds(1);

            auto on_prog = [&, r = task.row, fi = file_idx, pname = task.pkg.name, psize = task.pkg.size](
                               uint64_t dl, uint64_t total) {
                uint64_t eff_total = total > 0 ? total : psize;
                int pct = eff_total > 0 ? static_cast<int>((dl * 100ULL) / eff_total) : -1;
                auto now = std::chrono::steady_clock::now();
                auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time).count();
                if (elapsed_ms >= 80 || (pct == 100 && last_pct != 100)) {
                    last_pct = pct;
                    last_time = now;
                    run_on_ui([this, r, pct, dl, eff_total, fi, total_tasks, pname]() {
                        on_progress(r, pct, dl, eff_total, fi, total_tasks, pname);
                    });
                }
            };

            auto download_with_refresh = [&]() {
                if (task.pkg.download_url.empty() && !task.pkg.update_id.empty()) {
                    std::string fresh = api_.refresh_package_url(task.pkg, dl_ring);
                    if (!fresh.empty()) {
                        task.pkg.download_url = fresh;
                        run_on_ui([this, r = task.row, fresh]() {
                            if (r < packages_.size()) {
                                packages_[r].download_url = fresh;
                                save_session();
                            }
                        });
                    }
                }
                try {
                    api_.download_file(task.pkg.download_url, task.save_path, on_prog, cancel_check,
                                       task.pkg.size, task.pkg.digest, task.pkg.digest_sha256);
                } catch (const HttpStatusError& he) {
                    int sc = he.status_code();
                    if ((sc == 401 || sc == 403 || sc == 404 || sc == 410) && !task.pkg.update_id.empty()) {
                        std::string fresh = api_.refresh_package_url(task.pkg, dl_ring);
                        if (!fresh.empty() && fresh != task.pkg.download_url) {
                            task.pkg.download_url = fresh;
                            run_on_ui([this, r = task.row, fresh]() {
                                if (r < packages_.size()) {
                                    packages_[r].download_url = fresh;
                                    save_session();
                                }
                            });
                            api_.download_file(fresh, task.save_path, on_prog, cancel_check,
                                               task.pkg.size, task.pkg.digest, task.pkg.digest_sha256);
                            return;
                        }
                    }
                    throw;
                }
            };

            try {
                download_with_refresh();
                run_on_ui([this, r = task.row]() { on_row_state(r, RowStatus::Done); });
                ++ok;
            } catch (const DownloadCancelledError&) {
                cancelled = true;
                for (size_t k = idx; k < tasks.size(); ++k) {
                    size_t rem_r = tasks[k].row;
                    run_on_ui([this, rem_r]() { on_row_state(rem_r, RowStatus::Cancelled); });
                }
                break;
            } catch (...) {
                run_on_ui([this, r = task.row]() { on_row_state(r, RowStatus::Error); });
                ++fail;
            }
        }

        run_on_ui([this, ok, fail, cancelled]() { on_download_done(ok, fail, cancelled); });
    });
}

void MainWindow::cancel_download() {
    if (downloading_) {
        cancel_requested_.store(true, std::memory_order_release);
        EnableWindow(btn_download_, FALSE);
        set_window_text_utf8(btn_download_, strings::BTN_CANCELLING);
        notify(NoticeKind::Warning, strings::MSG_DL_CANCELLING, "cancelling");
    }
}

void MainWindow::on_file_download_start(size_t pkg_idx, const std::string& msg) {
    on_row_state(pkg_idx, RowStatus::Downloading, false);
    if (!cancel_requested_.load(std::memory_order_acquire)) {
        notify(NoticeKind::Working, msg, "downloading");
    }
}

void MainWindow::on_progress(size_t pkg_idx, int pct, uint64_t dl, uint64_t total,
                             size_t file_idx, size_t total_tasks, const std::string& pkg_name) {
    if (pkg_idx < row_states_.size()) {
        row_states_[pkg_idx] = RowState{RowStatus::Downloading, pct};
        render_row_status(pkg_idx);
    }
    if (!cancel_requested_.load(std::memory_order_acquire) && !pkg_name.empty()) {
        std::string msg = (total > 0 && pct >= 0)
            ? strings::msg_dl_progress(file_idx, total_tasks, pkg_name, pct,
                                       format_size(dl), format_size(total))
            : strings::msg_dl_starting(file_idx, total_tasks, pkg_name);
        notify(NoticeKind::Working, msg, "downloading");
    }
}

void MainWindow::on_row_state(size_t pkg_idx, RowStatus status, bool save_after) {
    if (pkg_idx < row_states_.size()) {
        row_states_[pkg_idx] = RowState{status, -1};
        render_row_status(pkg_idx);
        if ((status == RowStatus::Done || status == RowStatus::Error) && save_after) {
            save_session();
        }
    }
}

void MainWindow::on_download_done(size_t ok, size_t fail, bool cancelled) {
    worker_active_ = false;
    downloading_ = false;
    set_controls_busy(false);

    std::string dir_utf8 = wide_to_utf8(download_dir_);
    if (cancelled) {
        notify(NoticeKind::Warning, strings::msg_dl_cancelled(ok), "dl_cancelled");
    } else if (fail > 0 && ok == 0) {
        notify(NoticeKind::Error, strings::err_dl_all_failed(fail), "dl_error");
    } else if (fail > 0) {
        notify(NoticeKind::Warning, strings::err_dl_content(ok, fail, dir_utf8), "dl_partial");
    } else {
        notify(NoticeKind::Success, strings::ok_dl_content(ok, dir_utf8), "dl_ok");
    }
    save_session();
}

// ═════════════════════════════════════════════════════════════════════════════
// Context Menu, Clipboard, Explorer & Extraction
// ═════════════════════════════════════════════════════════════════════════════
void MainWindow::show_context_menu(POINT screen_pt) {
    auto checked_vis = get_visible_checked_rows();
    if (!context_row_.has_value() && checked_vis.empty() && !downloading_) {
        return;
    }

    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    auto add_item = [&](UINT id, const std::string& label, bool enabled) {
        std::wstring wl = utf8_to_wide(label);
        AppendMenuW(hMenu, MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED), id, wl.c_str());
    };

    bool has_top = false;
    if (downloading_) {
        add_item(IDM_CTX_CANCEL, strings::CTX_CANCEL, true);
        has_top = true;
    } else if (!checked_vis.empty()) {
        add_item(IDM_CTX_DOWNLOAD, strings::ctx_download(checked_vis.size()), !worker_active_);
        has_top = true;
    } else if (context_row_.has_value()) {
        add_item(IDM_CTX_DOWNLOAD_1, strings::CTX_DOWNLOAD_ONE, !worker_active_);
        has_top = true;
    }

    if (context_row_.has_value()) {
        if (has_top) AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        add_item(IDM_CTX_COPY_URL, strings::CTX_COPY_URL, true);
        add_item(IDM_CTX_COPY_NAME, strings::CTX_COPY_NAME, true);
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    add_item(IDM_CTX_OPEN_LOC, strings::CTX_OPEN_LOCATION, can_open_row_file(context_row_));
    bool can_ext = can_extract_row_file(context_row_) && !worker_active_;
    if (can_ext) {
        std::error_code ec;
        std::wstring sp = std::filesystem::absolute(std::filesystem::path(get_package_save_path(*context_row_)), ec)
                              .lexically_normal().wstring();
        if (!ec && extracting_paths_.count(sp)) can_ext = false;
    }
    add_item(IDM_CTX_EXTRACT, strings::CTX_EXTRACT, can_ext);

    UINT cmd = TrackPopupMenuEx(hMenu, TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                screen_pt.x, screen_pt.y, hwnd_, nullptr);
    DestroyMenu(hMenu);

    switch (cmd) {
        case IDM_CTX_CANCEL:     cancel_download(); break;
        case IDM_CTX_DOWNLOAD:   start_download(); break;
        case IDM_CTX_DOWNLOAD_1:
            if (context_row_.has_value()) download_single_row(*context_row_);
            break;
        case IDM_CTX_COPY_URL:   copy_selected_url(); break;
        case IDM_CTX_COPY_NAME:  copy_selected_name(); break;
        case IDM_CTX_OPEN_LOC:   open_selected_file_location(); break;
        case IDM_CTX_EXTRACT:    extract_selected_package(); break;
        default: break;
    }
    context_row_.reset();
}

bool MainWindow::copy_text_to_clipboard(const std::string& text) {
    if (text.empty()) return false;
    std::wstring w = utf8_to_wide(text);
    if (!OpenClipboard(hwnd_)) return false;
    EmptyClipboard();
    bool ok = false;
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, w.c_str(), bytes);
            GlobalUnlock(hMem);
            if (SetClipboardData(CF_UNICODETEXT, hMem)) {
                ok = true;
            } else {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return ok;
}

void MainWindow::copy_selected_url() {
    auto row = resolve_target_row();
    if (!row.has_value()) return;
    const auto& url = packages_[*row].download_url;
    if (!url.empty() && copy_text_to_clipboard(url)) {
        notify(NoticeKind::Success, strings::MSG_COPIED_URL, "copied");
    }
}

void MainWindow::copy_selected_name() {
    auto row = resolve_target_row();
    if (!row.has_value()) return;
    const auto& name = packages_[*row].name;
    if (!name.empty() && copy_text_to_clipboard(name)) {
        notify(NoticeKind::Success, strings::MSG_COPIED_NAME, "copied");
    }
}

void MainWindow::open_selected_file_location() {
    auto row = resolve_target_row();
    if (!can_open_row_file(row)) return;

    std::error_code ec;
    std::wstring raw_path = get_package_save_path(*row);
    std::filesystem::path abs_p = std::filesystem::absolute(std::filesystem::path(raw_path), ec);
    std::wstring path = (ec ? std::filesystem::path(raw_path) : abs_p).lexically_normal().wstring();

    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) {
        HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
        if (SUCCEEDED(hr)) return;
    }
    std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(hwnd_, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void MainWindow::extract_selected_package() {
    auto row = resolve_target_row();
    if (!can_extract_row_file(row)) return;

    std::string pkg_name = packages_[*row].name;
    std::error_code ec;
    std::wstring raw_path = get_package_save_path(*row);
    std::filesystem::path abs_p = std::filesystem::absolute(std::filesystem::path(raw_path), ec);
    if (ec) {
        notify(NoticeKind::Error, strings::err_extract("Invalid package file path."), "extract_err");
        return;
    }
    std::filesystem::path save_path = abs_p.lexically_normal();
    std::wstring save_w = save_path.wstring();
    if (extracting_paths_.count(save_w)) return;

    std::filesystem::path out_dir = save_path.parent_path() / save_path.stem();

    extracting_paths_.insert(save_w);
    set_controls_busy(worker_active_, nullptr, true);
    notify(NoticeKind::Working, strings::msg_extracting(pkg_name), "extracting");

    spawn_worker([this, pkg_name, save_w, out_w = out_dir.wstring()]() {
        auto last_time = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        auto on_prog = [&](uint64_t done, uint64_t total) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time).count();
            if (elapsed >= 100 || done == total) {
                last_time = now;
                int pct = total > 0 ? static_cast<int>((done * 100ULL) / total) : 0;
                std::string msg = strings::msg_extracting(pkg_name) + " (" + std::to_string(pct) + "%)";
                run_on_ui([this, msg]() {
                    if (notice_reason_ == "extracting") {
                        notify(NoticeKind::Working, msg, "extracting");
                    }
                });
            }
        };

        try {
            std::wstring dest = extract_package(save_w, out_w, on_prog, [this]() {
                return closing_.load(std::memory_order_acquire);
            });
            run_on_ui([this, save_w, dest]() {
                extracting_paths_.erase(save_w);
                set_controls_busy(worker_active_);
                std::string folder = wide_to_utf8(std::filesystem::path(dest).filename().wstring());
                notify(NoticeKind::Success, strings::ok_extract(folder), "extracted");
                ShellExecuteW(hwnd_, L"open", dest.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            });
        } catch (const std::exception& e) {
            std::string err = e.what();
            run_on_ui([this, save_w, err]() {
                extracting_paths_.erase(save_w);
                set_controls_busy(worker_active_);
                if (err.rfind("Extraction failed:", 0) == 0) {
                    notify(NoticeKind::Error, err, "extract_err");
                } else {
                    notify(NoticeKind::Error, strings::err_extract(err), "extract_err");
                }
            });
        }
    });
}

void MainWindow::change_download_dir() {
    if (worker_active_ || !extracting_paths_.empty()) return;
    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dlg));
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        std::wstring title = utf8_to_wide(strings::CHOOSE_FOLDER_TITLE);
        dlg->SetTitle(title.c_str());

        IShellItem* init_item = nullptr;
        if (dir_exists(download_dir_) &&
            SUCCEEDED(SHCreateItemFromParsingName(download_dir_.c_str(), nullptr, IID_PPV_ARGS(&init_item)))) {
            dlg->SetFolder(init_item);
            init_item->Release();
        }

        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* result = nullptr;
            if (SUCCEEDED(dlg->GetResult(&result)) && result) {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                    download_dir_ = normalize_path(pszPath);
                    CoTaskMemFree(pszPath);
                    config_.download_dir = download_dir_;
                    if (!packages_.empty()) {
                        reconcile_row_states();
                        for (size_t r = 0; r < packages_.size(); ++r) {
                            render_row_status(r);
                        }
                    }
                    save_session();
                    refresh_save_dir_label();
                }
                result->Release();
            }
        }
        dlg->Release();
    }
}

void MainWindow::open_download_dir() {
    std::error_code ec;
    std::filesystem::path abs_p = std::filesystem::absolute(std::filesystem::path(download_dir_), ec);
    std::wstring folder = (ec ? std::filesystem::path(download_dir_) : abs_p).lexically_normal().wstring();
    if (!ensure_directory(folder)) {
        notify(NoticeKind::Error, "Could not create or access save folder: " + wide_to_utf8(folder), "dir_err");
        return;
    }
    ShellExecuteW(hwnd_, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void MainWindow::clear_list() {
    if (worker_active_ || !extracting_paths_.empty()) return;
    if (edit_query_) {
        SetWindowTextW(edit_query_, L"");
    }
    product_info_.reset();
    session_restored_ = false;
    reset_table_data();
    SendMessageW(combo_arch_, CB_SETCURSEL, 0, 0);
    info_state_ = InfoState::Idle;
    info_text_.clear();
    progress_text_.clear();
    notice_kind_ = NoticeKind::None;
    notice_text_.clear();
    notice_reason_.clear();
    render_info();

    config_.download_dir = download_dir_;
    capture_window_state();
    config_.session.reset();
    config_store_.save(config_);
}

// ═════════════════════════════════════════════════════════════════════════════
// Window Placement & Session Persistence
// ═════════════════════════════════════════════════════════════════════════════
void MainWindow::apply_initial_window_state(int& nCmdShow) {
    if (!hwnd_) return;

    // Pick monitor under cursor (fallback to primary) so the window centers on the active display
    POINT cursor_pt{};
    HMONITOR hMon = GetCursorPos(&cursor_pt)
        ? MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST)
        : MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        work = mi.rcWork;
    }

    int work_w = std::max(scale(780), static_cast<int>(work.right - work.left));
    int work_h = std::max(scale(480), static_cast<int>(work.bottom - work.top));

    int log_w = config_.window.has_value() ? config_.window->width : 1060;
    int log_h = config_.window.has_value() ? config_.window->height : 680;
    int w = std::clamp(scale(log_w), scale(780), work_w);
    int h = std::clamp(scale(log_h), scale(480), work_h);

    // Center restored (normal) window on the monitor work area
    int x = work.left + (work_w - w) / 2;
    int y = work.top + (work_h - h) / 2;

    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);

    if (config_.window.has_value() && config_.window->maximized &&
        nCmdShow != SW_SHOWMINIMIZED && nCmdShow != SW_SHOWMINNOACTIVE) {
        nCmdShow = SW_SHOWMAXIMIZED;
    }
}

void MainWindow::capture_window_state() {
    if (!hwnd_) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd_, &wp)) return;

    int phys_w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    int phys_h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    if (phys_w <= 0 || phys_h <= 0) return;

    WindowState ws;
    ws.width = std::max(780, MulDiv(phys_w, 96, static_cast<int>(dpi_)));
    ws.height = std::max(480, MulDiv(phys_h, 96, static_cast<int>(dpi_)));
    ws.maximized = (wp.showCmd == SW_SHOWMAXIMIZED) ||
                   (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED) != 0);
    config_.window = ws;
}

void MainWindow::save_session(bool force_write) {
    if (restoring_ || closing_.load(std::memory_order_acquire) || !edit_query_) return;

    config_.download_dir = download_dir_;
    capture_window_state();

    std::string query = trim(get_window_text_utf8(edit_query_));
    if (packages_.empty() && !product_info_.has_value() && query.empty()) {
        bool had_session = config_.session.has_value();
        config_.session.reset();
        if (had_session || force_write) {
            config_store_.save(config_);
        }
        return;
    }

    SessionData sd;
    sd.query = query;
    int ring_idx = static_cast<int>(SendMessageW(combo_ring_, CB_GETCURSEL, 0, 0));
    int arch_idx = static_cast<int>(SendMessageW(combo_arch_, CB_GETCURSEL, 0, 0));
    sd.ring_idx = std::max(0, ring_idx);
    sd.arch_idx = std::max(0, arch_idx);
    sd.product_info = product_info_;
    sd.packages = packages_;
    sd.checked_rows = checked_rows_;
    sd.row_states.reserve(row_states_.size());
    for (const auto& rs : row_states_) {
        RowStatus st = rs.status;
        if (st == RowStatus::Downloading || st == RowStatus::Waiting) {
            st = RowStatus::Cancelled;
        }
        sd.row_states.push_back(st);
    }

    config_.session = std::move(sd);
    config_store_.save(config_);
}

size_t MainWindow::reconcile_row_states(const std::vector<RowStatus>* saved_states) {
    size_t resumable_count = 0;
    std::vector<RowState> updated;
    updated.reserve(packages_.size());

    for (size_t r = 0; r < packages_.size(); ++r) {
        RowStatus st = RowStatus::Ready;
        if (saved_states) {
            st = (r < saved_states->size()) ? (*saved_states)[r] : RowStatus::Ready;
        } else if (r < row_states_.size()) {
            st = row_states_[r].status;
        }
        std::wstring save_path = get_package_save_path(r);
        std::wstring part_path = save_path + L".part";
        uint64_t part_sz = 0;
        bool has_part = get_file_size(part_path, part_sz) && part_sz > 0;
        bool has_final = file_exists(save_path);

        if (st == RowStatus::Downloading || st == RowStatus::Waiting) {
            st = RowStatus::Cancelled;
        } else if (st == RowStatus::Done && !has_final) {
            st = has_part ? RowStatus::Cancelled : RowStatus::Ready;
        } else if (st == RowStatus::Ready && has_part) {
            st = RowStatus::Cancelled;
        }

        if (st == RowStatus::Cancelled || has_part) {
            ++resumable_count;
        }
        updated.push_back(RowState{st, -1});
    }
    row_states_ = std::move(updated);
    return resumable_count;
}

void MainWindow::restore_session() {
    if (!config_.session.has_value()) return;

    restoring_ = true;
    const auto& sd = *config_.session;

    if (!sd.query.empty()) {
        set_window_text_utf8(edit_query_, sd.query);
    }
    if (sd.ring_idx >= 0 && sd.ring_idx < 4) {
        SendMessageW(combo_ring_, CB_SETCURSEL, static_cast<WPARAM>(sd.ring_idx), 0);
    }

    if (sd.packages.empty()) {
        restoring_ = false;
        return;
    }

    product_info_ = sd.product_info;
    packages_ = sd.packages;

    size_t resumable_count = reconcile_row_states(&sd.row_states);

    checked_rows_.clear();
    for (size_t idx : sd.checked_rows) {
        if (idx < packages_.size()) {
            checked_rows_.insert(idx);
        }
    }
    if (sd.arch_idx >= 0 && sd.arch_idx <= 5) {
        SendMessageW(combo_arch_, CB_SETCURSEL, static_cast<WPARAM>(sd.arch_idx), 0);
    }

    session_restored_ = true;
    info_state_ = InfoState::Result;
    apply_arch_filter();
    if (resumable_count > 0) {
        notify(NoticeKind::Info, strings::status_session_resumable(resumable_count), "session_restored");
    }
    restoring_ = false;
}

// ═════════════════════════════════════════════════════════════════════════════
// Win32 Message & Notification Handling
// ═════════════════════════════════════════════════════════════════════════════
LRESULT MainWindow::on_listview_custom_draw(NMLVCUSTOMDRAW* cd) {
    switch (cd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT;

        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;

        case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
            int lv_idx = static_cast<int>(cd->nmcd.dwItemSpec);
            if (!high_contrast_ && (lv_idx % 2 == 1)) {
                cd->clrTextBk = kColorRowAlt;
            } else {
                cd->clrTextBk = GetSysColor(COLOR_WINDOW);
            }
            if (cd->iSubItem == 4 && !high_contrast_ && lv_idx >= 0 &&
                static_cast<size_t>(lv_idx) < visible_rows_.size()) {
                size_t pkg_idx = visible_rows_[static_cast<size_t>(lv_idx)];
                if (pkg_idx < row_states_.size()) {
                    cd->clrText = status_color_for(row_states_[pkg_idx].status);
                }
            } else {
                cd->clrText = GetSysColor(COLOR_WINDOWTEXT);
            }
            return CDRF_DODEFAULT;
        }

        case CDDS_POSTPAINT: {
            if (ListView_GetItemCount(list_packages_) == 0) {
                RECT rc{};
                GetClientRect(list_packages_, &rc);
                HWND hHeader = ListView_GetHeader(list_packages_);
                if (hHeader) {
                    RECT hrc{};
                    GetWindowRect(hHeader, &hrc);
                    rc.top += (hrc.bottom - hrc.top);
                }
                int arch_idx = static_cast<int>(SendMessageW(combo_arch_, CB_GETCURSEL, 0, 0));
                std::wstring title_str;
                std::wstring hint_str;
                if (!packages_.empty() && arch_idx > 0 && arch_idx <= 5) {
                    title_str = utf8_to_wide(strings::EMPTY_TABLE_FILTER_TITLE);
                    hint_str = utf8_to_wide(strings::empty_table_filtered(strings::ARCH_FILTERS[arch_idx - 1])) +
                               L" Select 'All' to view all packages.";
                } else {
                    title_str = utf8_to_wide(strings::EMPTY_TABLE_IDLE_TITLE);
                    hint_str = utf8_to_wide(strings::EMPTY_TABLE_IDLE_HINT);
                }

                HDC hdc = cd->nmcd.hdc;
                int cy_mid = rc.top + (rc.bottom - rc.top) / 2;
                RECT r_title = rc;
                r_title.bottom = cy_mid - scale(2);
                RECT r_hint = rc;
                r_hint.top = cy_mid + scale(2);

                int old_bk = SetBkMode(hdc, TRANSPARENT);
                HFONT old_font = static_cast<HFONT>(SelectObject(hdc, font_ui_bold_));
                COLORREF old_txt = SetTextColor(hdc, high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : kColorTextSecondary);
                DrawTextW(hdc, title_str.c_str(), -1, &r_title, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);

                SelectObject(hdc, font_ui_);
                SetTextColor(hdc, GetSysColor(COLOR_GRAYTEXT));
                DrawTextW(hdc, hint_str.c_str(), -1, &r_hint, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);

                SetTextColor(hdc, old_txt);
                SelectObject(hdc, old_font);
                SetBkMode(hdc, old_bk);
            }
            return CDRF_DODEFAULT;
        }

        default:
            return CDRF_DODEFAULT;
    }
}

LRESULT MainWindow::on_notify(NMHDR* nm) {
    if (!nm) return 0;

    // Header checkbox click (Select All / Deselect All)
    HWND hHeader = ListView_GetHeader(list_packages_);
    if (nm->hwndFrom == hHeader && nm->code == HDN_ITEMSTATEICONCLICK) {
        auto* hdn = reinterpret_cast<NMHEADERW*>(nm);
        if (hdn->iItem == 0) {
            toggle_all_checked();
            return TRUE;
        }
    }

    if (nm->hwndFrom != list_packages_) return 0;

    switch (nm->code) {
        case NM_CUSTOMDRAW:
            return on_listview_custom_draw(reinterpret_cast<NMLVCUSTOMDRAW*>(nm));

        case LVN_COLUMNCLICK: {
            auto* lv = reinterpret_cast<NMLISTVIEW*>(nm);
            if (lv->iSubItem == 0 && check_img_list_) {
                toggle_all_checked();
            }
            return 0;
        }

        case LVN_ITEMCHANGED: {
            if (suppress_check_events_) return 0;
            auto* lv = reinterpret_cast<NMLISTVIEW*>(nm);
            if ((lv->uChanged & LVIF_STATE) &&
                ((lv->uNewState ^ lv->uOldState) & LVIS_STATEIMAGEMASK)) {
                int lv_idx = lv->iItem;
                if (lv_idx >= 0 && static_cast<size_t>(lv_idx) < visible_rows_.size()) {
                    bool now_checked = ((lv->uNewState & LVIS_STATEIMAGEMASK) >> 12) == 2;
                    size_t pkg_idx = visible_rows_[static_cast<size_t>(lv_idx)];

                    if ((GetKeyState(VK_SHIFT) & 0x8000) && last_clicked_row_.has_value()) {
                        int prev_lv = find_listview_row_for_pkg(*last_clicked_row_);
                        if (prev_lv >= 0) {
                            int lo = std::min(prev_lv, lv_idx);
                            int hi = std::max(prev_lv, lv_idx);
                            SendMessageW(list_packages_, WM_SETREDRAW, FALSE, 0);
                            suppress_check_events_ = true;
                            for (int i = lo; i <= hi; ++i) {
                                size_t p_idx = visible_rows_[static_cast<size_t>(i)];
                                if (now_checked) checked_rows_.insert(p_idx);
                                else checked_rows_.erase(p_idx);
                                ListView_SetCheckState(list_packages_, i, now_checked ? TRUE : FALSE);
                            }
                            suppress_check_events_ = false;
                            SendMessageW(list_packages_, WM_SETREDRAW, TRUE, 0);
                            InvalidateRect(list_packages_, nullptr, FALSE);
                            last_clicked_row_ = pkg_idx;
                            sync_header_checkbox();
                            update_summary();
                            save_session();
                            return 0;
                        }
                    }

                    if (now_checked) checked_rows_.insert(pkg_idx);
                    else checked_rows_.erase(pkg_idx);
                    last_clicked_row_ = pkg_idx;
                    sync_header_checkbox();
                    update_summary();
                    save_session();
                }
            }
            return 0;
        }

        case NM_DBLCLK: {
            auto* nmia = reinterpret_cast<NMITEMACTIVATE*>(nm);
            if (nmia->iItem >= 0 && static_cast<size_t>(nmia->iItem) < visible_rows_.size()) {
                size_t pkg_idx = visible_rows_[static_cast<size_t>(nmia->iItem)];
                if (can_open_row_file(pkg_idx)) {
                    context_row_ = pkg_idx;
                    open_selected_file_location();
                    context_row_.reset();
                } else if (!worker_active_) {
                    bool cur = checked_rows_.count(pkg_idx) > 0;
                    set_row_checked(pkg_idx, !cur);
                }
            }
            return 0;
        }

        case NM_RCLICK: {
            auto* nmia = reinterpret_cast<NMITEMACTIVATE*>(nm);
            if (nmia->iItem >= 0 && static_cast<size_t>(nmia->iItem) < visible_rows_.size()) {
                context_row_ = visible_rows_[static_cast<size_t>(nmia->iItem)];
                ListView_SetItemState(list_packages_, nmia->iItem,
                                      LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            } else {
                context_row_.reset();
            }
            POINT pt{};
            GetCursorPos(&pt);
            show_context_menu(pt);
            return 0;
        }

        case LVN_KEYDOWN: {
            auto* kd = reinterpret_cast<NMLVKEYDOWN*>(nm);
            if ((kd->wVKey == 'A' || kd->wVKey == 'a') && (GetKeyState(VK_CONTROL) & 0x8000)) {
                set_all_visible_checked(true);
                return 0;
            } else if ((kd->wVKey == 'D' || kd->wVKey == 'd') && (GetKeyState(VK_CONTROL) & 0x8000)) {
                set_all_visible_checked(false);
                return 0;
            } else if (kd->wVKey == VK_RETURN) {
                auto row = resolve_target_row();
                if (row.has_value()) {
                    if (can_open_row_file(row)) {
                        open_selected_file_location();
                    } else if (!worker_active_) {
                        bool cur = checked_rows_.count(*row) > 0;
                        set_row_checked(*row, !cur);
                    }
                }
                return 0;
            }
            return 0;
        }

        default:
            return 0;
    }
}

LRESULT MainWindow::on_ctl_color_static(HDC hdc, HWND hCtrl) {
    SetBkMode(hdc, TRANSPARENT);
    if (hCtrl == edit_status_) {
        SetTextColor(hdc, status_color_);
    } else if (hCtrl == edit_app_info_) {
        SetTextColor(hdc, app_info_color_);
    } else if (hCtrl == lbl_summary_) {
        SetTextColor(hdc, summary_color_);
    } else if (hCtrl == lbl_subtitle_ || hCtrl == lbl_save_dir_) {
        SetTextColor(hdc, high_contrast_ ? GetSysColor(COLOR_GRAYTEXT) : kColorTextSecondary);
    } else {
        SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
    }
    return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
}

LRESULT MainWindow::handle_message(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            high_contrast_ = is_high_contrast_enabled();
            create_fonts(get_dpi_for_window_compat(hwnd_));
            create_controls();
            restore_session();
            render_info();
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            layout_controls(rc.right - rc.left, rc.bottom - rc.top);
            return 0;
        }

        case WM_SIZE: {
            if (wParam != SIZE_MINIMIZED) {
                layout_controls(LOWORD(lParam), HIWORD(lParam));
            }
            return 0;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = scale(780);
            mmi->ptMinTrackSize.y = scale(480);
            return 0;
        }

        case WM_DPICHANGED: {
            UINT new_dpi = HIWORD(wParam);
            create_fonts(new_dpi);
            setup_checkbox_images();
            sync_header_checkbox();
            ListView_SetColumnWidth(list_packages_, 1, scale(95));
            ListView_SetColumnWidth(list_packages_, 2, scale(95));
            ListView_SetColumnWidth(list_packages_, 3, scale(100));
            ListView_SetColumnWidth(list_packages_, 4, scale(130));
            if (tooltip_) {
                SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, scale(360));
            }

            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd_, nullptr,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED: {
            bool now_hc = is_high_contrast_enabled();
            if (now_hc != high_contrast_) {
                setup_checkbox_images();
                sync_header_checkbox();
                last_app_info_color_ = CLR_INVALID;
                last_status_color_ = CLR_INVALID;
                last_summary_color_ = CLR_INVALID;
                render_info();
                InvalidateRect(hwnd_, nullptr, TRUE);
            }
            break;
        }

        case WM_APP_DISPATCH:
            drain_ui_queue();
            return 0;

        case WM_CTLCOLORSTATIC:
            return on_ctl_color_static(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam));

        case WM_NOTIFY:
            return on_notify(reinterpret_cast<NMHDR*>(lParam));

        case WM_CONTEXTMENU: {
            if (reinterpret_cast<HWND>(wParam) == list_packages_) {
                POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                if (pt.x == -1 && pt.y == -1) {
                    // Keyboard invocation (Apps key / Shift+F10)
                    context_row_.reset();
                    context_row_ = resolve_target_row();
                    RECT rc{};
                    GetWindowRect(list_packages_, &rc);
                    pt.x = rc.left + scale(40);
                    pt.y = rc.top + scale(40);
                    int sel = ListView_GetNextItem(list_packages_, -1, LVNI_SELECTED);
                    if (sel >= 0) {
                        RECT irc{};
                        if (ListView_GetItemRect(list_packages_, sel, &irc, LVIR_BOUNDS)) {
                            POINT item_pt{ irc.left + scale(40), (irc.top + irc.bottom) / 2 };
                            ClientToScreen(list_packages_, &item_pt);
                            pt = item_pt;
                        }
                    }
                    show_context_menu(pt);
                    return 0;
                }
            }
            break;
        }

        case WM_COMMAND: {
            WORD id = LOWORD(wParam);
            WORD code = HIWORD(wParam);
            switch (id) {
                case IDOK:
                    if (GetFocus() == list_packages_) {
                        auto row = resolve_target_row();
                        if (row.has_value()) {
                            if (can_open_row_file(row)) {
                                open_selected_file_location();
                            } else if (!worker_active_) {
                                bool cur = checked_rows_.count(*row) > 0;
                                set_row_checked(*row, !cur);
                            }
                        }
                    }
                    return 0;
                case IDC_BTN_SEARCH:
                    if (code == BN_CLICKED) start_search();
                    return 0;
                case IDC_BTN_DOWNLOAD:
                    if (code == BN_CLICKED) start_download();
                    return 0;
                case IDC_BTN_CHANGE_DIR:
                    if (code == BN_CLICKED) change_download_dir();
                    return 0;
                case IDC_BTN_OPEN_DIR:
                    if (code == BN_CLICKED) open_download_dir();
                    return 0;
                case IDC_BTN_CLEAR:
                    if (code == BN_CLICKED) clear_list();
                    return 0;
                case IDC_COMBO_ARCH:
                    if (code == CBN_SELCHANGE) apply_arch_filter();
                    return 0;
                case IDC_EDIT_QUERY:
                    if (code == EN_CHANGE && notice_reason_ == "warn_missing") {
                        if (!trim(get_window_text_utf8(edit_query_)).empty()) {
                            notice_kind_ = NoticeKind::None;
                            notice_text_.clear();
                            notice_reason_.clear();
                            render_info();
                        }
                    }
                    return 0;
                default:
                    break;
            }
            break;
        }

        case WM_CLOSE:
            save_session(/*force_write=*/true);
            closing_.store(true, std::memory_order_release);
            cancel_requested_.store(true, std::memory_order_release);
            api_.close();
            DestroyWindow(hwnd_);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace msstore
