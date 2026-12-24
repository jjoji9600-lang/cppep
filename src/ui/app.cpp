#include "app.h"
#include "../platform/wic_preview.h"
#include "../platform/drag_drop.h"
#include "../platform/everything_ipc.h"
#include "../core/format.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace cppep {

namespace {

#if __has_include("version.h")
#include "version.h"
#endif
#ifndef CPPEP_VERSION
#define CPPEP_VERSION "dev"
#endif

// 将编译期版本号转为宽字符串（供标题栏/侧边栏展示）
inline std::wstring app_version_wide() {
    return utf8_to_wide(CPPEP_VERSION);
}

constexpr DWORD kDwmDarkModeAttr = 20;
constexpr UINT_PTR kEditSubclassId = 1;
constexpr UINT_PTR kToastTimerId = 1001;
constexpr UINT_PTR kFilterTimerId = 1002;
constexpr UINT_PTR kSearchTimerId = 1003;
constexpr UINT_PTR kOpsHideTimerId = 1004;

// 内部异步消息载荷
struct DirLoadedPayload {
    int pane_idx;
    uint64_t tab_id;
    uint64_t gen;
    EnumResult result;
    std::vector<uint32_t> sorted_indices;
};

struct SortDonePayload {
    int pane_idx;
    uint64_t tab_id;
    uint64_t gen;
    std::vector<uint32_t> sorted_indices;
};

struct SearchDonePayload {
    uint64_t gen;
    std::vector<SearchHit> hits;
    double elapsed_ms;
    std::wstring engine_label;
};

struct TreeExpandedPayload {
    int pane_idx;
    uint64_t tab_id;
    uint64_t gen;
    std::wstring parent_full_path;
    uint16_t parent_depth;
    std::vector<FileEntry> children;
};

struct DirChangedPayload {
    int pane_idx;
    DirChangeEvent ev;
};

struct FolderSizeUpdate {
    std::wstring full_path;
    uint64_t bytes;
};

struct FolderSizePayload {
    int pane_idx;
    uint64_t tab_id;
    uint64_t gen;
    std::vector<FolderSizeUpdate> updates;
    bool finished;
};

struct DecodedIcon {
    std::wstring cache_key;
    std::vector<uint8_t> bgra;
    uint32_t width = 0;
    uint32_t height = 0;
};

// 判断该扩展名是否可能每个文件都有独立图标（需要按完整路径而非扩展名缓存）
inline bool has_per_file_icon(const std::wstring& ext) {
    return ext == L"exe" || ext == L"lnk" || ext == L"ico" || ext == L"url" ||
           ext == L"msi" || ext == L"scr" || ext == L"cpl";
}

// 安全 COM Release
template <typename T>
inline void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// 右键菜单命令 ID
enum MenuCmd : UINT {
    CMD_OPEN = 1001,
    CMD_OPEN_NEW_TAB,
    CMD_QUICK_LOOK,
    CMD_COPY,
    CMD_CUT,
    CMD_PASTE,
    CMD_COPY_PATH,
    CMD_NEW_FOLDER,
    CMD_NEW_FILE,
    CMD_RENAME,
    CMD_DELETE_RECYCLE,
    CMD_DELETE_PERM,
    CMD_TERMINAL,
    CMD_TERMINAL_ADMIN,
    CMD_RESTART_ADMIN,
    CMD_REVEAL,
    CMD_SHELL_MENU_ISOLATED,
    CMD_PROPERTIES,
    CMD_REFRESH,
    CMD_SELECT_ALL,
    CMD_OPEN_OTHER_PANE,
    CMD_SEARCH_OPEN,
    CMD_SEARCH_OPEN_PARENT,
    CMD_SEARCH_COPY_FULL_PATH,
    CMD_SEARCH_COPY_DIR_PATH,
    CMD_SEARCH_COPY_FILE,
    CMD_SEARCH_REVEAL,
    CMD_SEARCH_PROPS,
    CMD_OPEN_REPO,
    CMD_OPEN_RELEASES,
    CMD_COPY_VERSION,
};

// 构建简易面包屑段落
struct CrumbSeg {
    std::wstring label;
    std::wstring full_path;
};

std::vector<CrumbSeg> build_breadcrumbs(const std::wstring& path) {
    std::vector<CrumbSeg> segs;
    std::wstring norm = normalize_path(path);
    if (norm.empty()) return segs;

    if (norm.size() >= 2 && norm[1] == L':') {
        std::wstring root = norm.substr(0, 2) + L"\\";
        segs.push_back({ norm.substr(0, 2), root });
        size_t pos = 3;
        while (pos < norm.size()) {
            size_t next = norm.find(L'\\', pos);
            if (next == std::wstring::npos) {
                std::wstring part = norm.substr(pos);
                if (!part.empty()) {
                    segs.push_back({ part, norm });
                }
                break;
            }
            std::wstring part = norm.substr(pos, next - pos);
            if (!part.empty()) {
                segs.push_back({ part, norm.substr(0, next) });
            }
            pos = next + 1;
        }
    } else {
        segs.push_back({ norm, norm });
    }
    return segs;
}

} // namespace

// ============================================================================
// 构造 / 析构
// ============================================================================

CppepApp::CppepApp(HINSTANCE hinst) : hinst_(hinst) {
    folder_size_gen_[0].store(0);
    folder_size_gen_[1].store(0);
}

CppepApp::~CppepApp() {
    watcher_left_.stop();
    watcher_right_.stop();
    search_index_.cancel_build();
    cancel_active_op();
    pool_.shutdown();

    release_thumb_cache();
    release_icon_cache();
    safe_release(preview_bitmap_);
    discard_render_target();
    safe_release(fmt_ui_);
    safe_release(fmt_ui_sm_);
    safe_release(fmt_ui_bold_);
    safe_release(fmt_title_);
    safe_release(fmt_mono_);
    safe_release(fmt_mono_sm_);
    safe_release(dw_factory_);
    safe_release(d2d_factory_);

    if (edit_font_) DeleteObject(edit_font_);
    if (edit_bg_brush_) DeleteObject(edit_bg_brush_);
}

// ============================================================================
// Direct2D / DirectWrite 工厂与字体
// ============================================================================

bool CppepApp::init_d2d_factories() {
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory_);
    if (FAILED(hr) || !d2d_factory_) return false;

    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(&dw_factory_));
    if (FAILED(hr) || !dw_factory_) return false;

    auto make_fmt = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out) {
        if (FAILED(dw_factory_->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                size, L"zh-CN", out))) {
            return false;
        }
        (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        IDWriteInlineObject* ellipsis = nullptr;
        if (SUCCEEDED(dw_factory_->CreateEllipsisTrimmingSign(*out, &ellipsis)) && ellipsis) {
            (*out)->SetTrimming(&trim, ellipsis);
            ellipsis->Release();
        }
        return true;
    };

    make_fmt(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_NORMAL, &fmt_ui_);
    make_fmt(L"Microsoft YaHei UI", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, &fmt_ui_sm_);
    make_fmt(L"Microsoft YaHei UI", 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &fmt_ui_bold_);
    make_fmt(L"Microsoft YaHei UI", 14.5f, DWRITE_FONT_WEIGHT_BOLD, &fmt_title_);
    make_fmt(L"Consolas", 12.5f, DWRITE_FONT_WEIGHT_NORMAL, &fmt_mono_);
    make_fmt(L"Consolas", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, &fmt_mono_sm_);

    // 预览文本允许自动换行与顶对齐
    if (fmt_mono_) {
        fmt_mono_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        fmt_mono_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    return true;
}

bool CppepApp::ensure_render_target() {
    if (rt_) return true;
    if (!hwnd_ || !d2d_factory_) return false;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    UINT px_w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    UINT px_h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    D2D1_RENDER_TARGET_PROPERTIES props{};
    props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = dpi_;
    props.dpiY = dpi_;

    D2D1_HWND_RENDER_TARGET_PROPERTIES hprops{};
    hprops.hwnd = hwnd_;
    hprops.pixelSize = D2D1_SIZE_U{ px_w, px_h };
    hprops.presentOptions = D2D1_PRESENT_OPTIONS_NONE;

    HRESULT hr = d2d_factory_->CreateHwndRenderTarget(&props, &hprops, &rt_);
    if (FAILED(hr) || !rt_) return false;

    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->CreateSolidColorBrush(theme_.text_primary, &shared_brush_);
    return true;
}

void CppepApp::discard_render_target() {
    release_thumb_cache();
    release_icon_cache();
    safe_release(preview_bitmap_);
    safe_release(shared_brush_);
    safe_release(rt_);
}

void CppepApp::release_icon_cache() {
    for (auto& kv : icon_cache_) {
        safe_release(kv.second);
    }
    icon_cache_.clear();
    icon_inflight_.clear();
}

void CppepApp::release_thumb_cache() {
    for (auto& kv : thumb_cache_) {
        safe_release(kv.second.bitmap);
    }
    thumb_cache_.clear();
    thumb_lru_.clear();
    thumb_inflight_.clear();
}

ID2D1SolidColorBrush* CppepApp::brush(const D2D1_COLOR_F& c) {
    if (shared_brush_) shared_brush_->SetColor(c);
    return shared_brush_;
}

// ============================================================================
// 窗口初始化与消息循环
// ============================================================================

bool CppepApp::init(const std::wstring& initial_dir, int nCmdShow, const std::wstring& select_name) {
    pending_select_name_ = select_name;
    // 启用 Per-Monitor DPI v2 感知
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (!init_d2d_factories()) {
        MessageBoxW(nullptr, L"初始化 Direct2D / DirectWrite 失败", L"cppep", MB_ICONERROR);
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProcStatic;
    wc.hInstance = hinst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(101));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hinst_, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.lpszClassName = L"CppepExplorerWindow";
    RegisterClassExW(&wc);

    // 读取持久化会话配置（窗口尺寸/主题/列宽/标签页/工作区）
    AppSettings saved;
    bool has_saved = load_settings(saved);
    if (has_saved) {
        theme_ = saved.dark_theme ? Theme::make_dark() : Theme::make_light();
        dual_pane_ = saved.dual_pane;
        split_ratio_ = saved.split_ratio;
        show_hidden_ = saved.show_hidden;
        folder_sizes_enabled_ = saved.folder_sizes;
        grid_card_target_w_ = saved.grid_card_w;
        col_w_modified_ = saved.col_w_modified;
        col_w_type_ = saved.col_w_type;
        col_w_size_ = saved.col_w_size;
        workspaces_ = std::move(saved.workspaces);
    }

    int wx = (has_saved && saved.win_x >= 0) ? saved.win_x : CW_USEDEFAULT;
    int wy = (has_saved && saved.win_y >= 0) ? saved.win_y : CW_USEDEFAULT;
    int ww = (has_saved && saved.win_w >= 640) ? saved.win_w : 1280;
    int wh = (has_saved && saved.win_h >= 420) ? saved.win_h : 780;

    std::wstring win_title = L"cppep " + app_version_wide();
    hwnd_ = CreateWindowExW(
        WS_EX_APPWINDOW | WS_EX_ACCEPTFILES,
        wc.lpszClassName,
        win_title.c_str(),
        WS_OVERLAPPEDWINDOW,
        wx, wy, ww, wh,
        nullptr, nullptr, hinst_, this);
    if (!hwnd_) return false;

    UINT sys_dpi = GetDpiForWindow(hwnd_);
    dpi_ = sys_dpi ? static_cast<float>(sys_dpi) : 96.0f;

    // 同步窗口客户区大小与 DPI 缩放
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    client_w_ = to_dip(rc.right - rc.left);
    client_h_ = to_dip(rc.bottom - rc.top);

    apply_dwm_dark_mode();

    // 初始化内联 Edit 子控件（隐藏态，按需弹出用于地址栏/过滤/重命名/搜索）
    edit_hwnd_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL,
        0, 0, 100, 24,
        hwnd_, reinterpret_cast<HMENU>(static_cast<uintptr_t>(2001)), hinst_, nullptr);
    SetWindowSubclass(edit_hwnd_, EditSubclassProc, kEditSubclassId, reinterpret_cast<DWORD_PTR>(this));

    edit_font_ = CreateFontW(-to_px(13.0f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    SendMessageW(edit_hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);

    // 确定初始目录
    std::wstring start_dir = initial_dir;
    if (start_dir.empty() || !path_is_directory(start_dir)) {
        wchar_t cur[MAX_PATH] = {};
        if (GetCurrentDirectoryW(MAX_PATH, cur) && path_is_directory(cur)) {
            start_dir = cur;
        } else {
            start_dir = L"C:\\";
        }
    }
    start_dir = normalize_path(start_dir);

    // 快速获取已知目录（无网络阻塞）
    quick_links_ = get_quick_links();

    // 恢复上次会话标签页；若传入命令行目录参数或无历史会话则打开初始目录
    if (has_saved && initial_dir.empty() && !saved.left_tabs.empty()) {
        for (const auto& st : saved.left_tabs) {
            if (!is_network_path(st.path) && !path_is_directory(st.path)) continue;
            open_new_tab(0, st.path);
            if (auto* t = panes_[0].current()) {
                t->sort_spec.column = static_cast<SortColumn>(std::min<uint8_t>(st.sort_col, 3));
                t->sort_spec.ascending = st.sort_asc;
                t->view_mode = (st.view_mode == 1) ? ViewMode::Grid : ViewMode::Details;
            }
        }
        if (!panes_[0].tabs.empty()) {
            panes_[0].active_tab = std::clamp(saved.left_active, 0, static_cast<int>(panes_[0].tabs.size()) - 1);
            start_dir = panes_[0].current()->path;
        }
    }
    if (panes_[0].tabs.empty()) {
        open_new_tab(0, start_dir);
    }

    if (has_saved && !saved.right_tabs.empty()) {
        for (const auto& st : saved.right_tabs) {
            if (!is_network_path(st.path) && !path_is_directory(st.path)) continue;
            open_new_tab(1, st.path);
            if (auto* t = panes_[1].current()) {
                t->sort_spec.column = static_cast<SortColumn>(std::min<uint8_t>(st.sort_col, 3));
                t->sort_spec.ascending = st.sort_asc;
                t->view_mode = (st.view_mode == 1) ? ViewMode::Grid : ViewMode::Details;
            }
        }
        if (!panes_[1].tabs.empty()) {
            panes_[1].active_tab = std::clamp(saved.right_active, 0, static_cast<int>(panes_[1].tabs.size()) - 1);
        }
    }
    if (panes_[1].tabs.empty()) {
        open_new_tab(1, start_dir);
    }
    active_pane_ = 0;

    ShowWindow(hwnd_, (has_saved && saved.maximized) ? SW_SHOWMAXIMIZED : nCmdShow);
    UpdateWindow(hwnd_);

    // 后台异步加载磁盘信息与构建即时索引（绝不阻塞启动首帧）
    async_load_drives();
    async_build_index(start_dir);

    return true;
}

int CppepApp::run() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void CppepApp::apply_dwm_dark_mode() {
    if (!hwnd_) return;
    BOOL use_dark = theme_.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, kDwmDarkModeAttr, &use_dark, sizeof(use_dark));
    if (edit_bg_brush_) DeleteObject(edit_bg_brush_);
    COLORREF bg = theme_.dark ? RGB(13, 16, 22) : RGB(255, 255, 255);
    edit_bg_brush_ = CreateSolidBrush(bg);
}

// ============================================================================
// 窗口与 Edit 子类过程
// ============================================================================

LRESULT CALLBACK CppepApp::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CppepApp* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<CppepApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<CppepApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_message(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK CppepApp::EditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto* self = reinterpret_cast<CppepApp*>(data);
    if (!self) return DefSubclassProc(hwnd, msg, wp, lp);

    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN) {
            if (self->edit_mode_ == InlineEditMode::SearchPalette && !self->search_hits_.empty()) {
                int sel = std::clamp(self->search_selected_, 0, static_cast<int>(self->search_hits_.size()) - 1);
                std::wstring hit_path = self->search_hits_[sel].full_path;
                bool is_dir = self->search_hits_[sel].is_dir;
                self->cancel_inline_edit();
                self->search_open_ = false;
                if (is_dir) {
                    self->navigate_pane(self->active_pane_, hit_path);
                } else {
                    self->navigate_pane(self->active_pane_, parent_path(hit_path));
                    cppep::open_path_default(self->hwnd_, hit_path);
                }
                self->invalidate();
                return 0;
            }
            self->commit_inline_edit();
            return 0;
        }
        if (wp == VK_ESCAPE) {
            self->cancel_inline_edit();
            if (self->search_open_) {
                self->search_open_ = false;
                self->invalidate();
            }
            return 0;
        }
        if (self->edit_mode_ == InlineEditMode::SearchPalette && (wp == VK_DOWN || wp == VK_UP)) {
            if (!self->search_hits_.empty()) {
                int dir = (wp == VK_DOWN) ? 1 : -1;
                self->search_selected_ = std::clamp(self->search_selected_ + dir, 0, static_cast<int>(self->search_hits_.size()) - 1);
                self->invalidate();
            }
            return 0;
        }
    } else if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) {
        return 0; // 避免单行 Edit 触发系统提示音
    } else if (msg == WM_KILLFOCUS && self->edit_mode_ != InlineEditMode::None) {
        // 搜索浮层时允许点击命中条目，由 LButtonDown 处理
        if (self->edit_mode_ != InlineEditMode::SearchPalette) {
            self->cancel_inline_edit();
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CppepApp::handle_message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1; // 全由 Direct2D 接管，避免闪烁

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            render();
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_SIZE: {
            UINT px_w = LOWORD(lp);
            UINT px_h = HIWORD(lp);
            if (px_w > 0 && px_h > 0) {
                client_w_ = to_dip(px_w);
                client_h_ = to_dip(px_h);
                if (rt_) {
                    rt_->Resize(D2D1_SIZE_U{ px_w, px_h });
                }
                position_inline_edit();
                invalidate();
            }
            return 0;
        }

        case WM_DPICHANGED: {
            dpi_ = static_cast<float>(HIWORD(wp));
            auto* prc = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, prc->left, prc->top,
                         prc->right - prc->left, prc->bottom - prc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            if (rt_) rt_->SetDpi(dpi_, dpi_);
            if (edit_font_) {
                DeleteObject(edit_font_);
                edit_font_ = CreateFontW(-to_px(13.0f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
                SendMessageW(edit_hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);
            }
            invalidate();
            return 0;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, theme_.dark ? RGB(232, 237, 245) : RGB(15, 23, 42));
            SetBkColor(hdc, theme_.dark ? RGB(13, 16, 22) : RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(edit_bg_brush_);
        }

        case WM_COMMAND: {
            if (reinterpret_cast<HWND>(lp) == edit_hwnd_ && HIWORD(wp) == EN_CHANGE) {
                int len = GetWindowTextLengthW(edit_hwnd_);
                std::wstring txt(static_cast<size_t>(len), L'\0');
                if (len > 0) GetWindowTextW(edit_hwnd_, txt.data(), len + 1);

                if (edit_mode_ == InlineEditMode::FilterBar) {
                    if (auto* t = panes_[active_pane_].current()) {
                        t->filter_text = txt;
                        t->scroll_y = 0.0f;
                        t->rebuild_visible();
                        invalidate();
                    }
                } else if (edit_mode_ == InlineEditMode::SearchPalette) {
                    search_query_ = txt;
                    SetTimer(hwnd_, kSearchTimerId, 90, nullptr); // 防抖即时搜索
                }
            }
            return 0;
        }

        case WM_TIMER: {
            if (wp == kToastTimerId) {
                KillTimer(hwnd_, kToastTimerId);
                if (GetTickCount64() >= toast_expire_tick_) {
                    toast_text_.clear();
                    invalidate();
                }
            } else if (wp == kSearchTimerId) {
                KillTimer(hwnd_, kSearchTimerId);
                async_run_search(search_query_);
            } else if (wp == kOpsHideTimerId) {
                KillTimer(hwnd_, kOpsHideTimerId);
                // 仅在没有进行中的任务时自动收起操作中心
                if (!active_op_cancel_) {
                    ops_drawer_open_ = false;
                    invalidate();
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_mouse_move(x, y);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd_);
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_lbutton_down(x, y, false, wp);
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_lbutton_down(x, y, true, wp);
            return 0;
        }

        case WM_LBUTTONUP: {
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_lbutton_up(x, y);
            return 0;
        }

        case WM_RBUTTONUP: {
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_rbutton_up(x, y);
            return 0;
        }

        case WM_MBUTTONUP: {
            float x = to_dip(static_cast<short>(LOWORD(lp)));
            float y = to_dip(static_cast<short>(HIWORD(lp)));
            on_mbutton_up(x, y);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
            ScreenToClient(hwnd_, &pt);
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            on_mouse_wheel(to_dip(pt.x), to_dip(pt.y), delta, GET_KEYSTATE_WPARAM(wp));
            return 0;
        }

        case WM_KEYDOWN: {
            on_key_down(wp);
            return 0;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wp);
            UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                std::wstring p(len, L'\0');
                DragQueryFileW(hDrop, i, p.data(), len + 1);
                paths.push_back(normalize_path(p));
            }
            DragFinish(hDrop);
            if (!paths.empty()) {
                if (auto* t = panes_[active_pane_].current()) {
                    start_copy_or_move_op(paths, t->path, false);
                }
            }
            return 0;
        }

        // ---------------- 异步后台结果投递 ----------------
        case WM_APP_DIR_LOADED: {
            std::unique_ptr<DirLoadedPayload> p(reinterpret_cast<DirLoadedPayload*>(lp));
            if (!p || p->pane_idx < 0 || p->pane_idx > 1) return 0;
            auto& pane = panes_[p->pane_idx];
            if (p->gen != pane.load_gen.load(std::memory_order_relaxed)) return 0;
            TabState* tab = nullptr;
            for (auto& tb : pane.tabs) {
                if (tb.id == p->tab_id) { tab = &tb; break; }
            }
            if (!tab) return 0;

            tab->loading = false;
            tab->load_ms = p->result.elapsed_ms;
            if (p->result.ok) {
                tab->load_failed = false;
                tab->error_msg.clear();
                tab->entries = std::move(p->result.entries);
                tab->visible_indices = std::move(p->sorted_indices);
                tab->folder_count = p->result.folder_count;
                tab->file_count = p->result.file_count;
                tab->total_size = p->result.total_size;
                // 应用已有文件夹大小缓存（仅当目录 mtime 未变化时命中，外部改动后自动失效重算）
                for (auto& e : tab->entries) {
                    if (e.is_dir) {
                        uint64_t cached_bytes = 0;
                        if (folder_size_cache_.lookup(entry_full_path(tab->path, e), e.mtime, cached_bytes)) {
                            e.size = cached_bytes;
                            e.folder_size_ready = true;
                        }
                    }
                }
                tab->recompute_max_size();

                // 更新目录快照 LRU 缓存（供后退/前进 0ms 秒开）
                std::wstring ck = to_lower_copy(tab->path) + (show_hidden_ ? L"|1" : L"|0");
                auto dit = dir_cache_.find(ck);
                if (dit != dir_cache_.end()) {
                    dir_cache_lru_.erase(dit->second.lru_it);
                    dir_cache_.erase(dit);
                }
                while (dir_cache_.size() >= kMaxDirCache && !dir_cache_lru_.empty()) {
                    dir_cache_.erase(dir_cache_lru_.back());
                    dir_cache_lru_.pop_back();
                }
                dir_cache_lru_.push_front(ck);
                dir_cache_[ck] = DirCacheEntry{ tab->entries, tab->folder_count, tab->file_count, tab->total_size, dir_cache_lru_.begin() };

                tab->selected_entries.clear();
                if (!tab->filter_text.empty() || (folder_sizes_enabled_ && tab->sort_spec.column == SortColumn::Size)) {
                    tab->rebuild_visible();
                }
                tab->focus_visible_row = tab->visible_indices.empty() ? -1 : 0;
                tab->anchor_visible_row = tab->focus_visible_row;

                // 若由 /select,<path> 浏览器「在文件夹中显示」唤起，自动选中并滚动定位目标文件
                if (p->pane_idx == 0 && !pending_select_name_.empty()) {
                    std::wstring want = to_lower_copy(pending_select_name_);
                    for (int vi = 0; vi < static_cast<int>(tab->visible_indices.size()); ++vi) {
                        const auto& cand = tab->entries[tab->visible_indices[vi]];
                        if (to_lower_copy(cand.name) == want) {
                            tab->select_single_visible(vi);
                            ensure_row_visible(pane, *tab, vi);
                            pending_select_name_.clear();
                            break;
                        }
                    }
                }

                // 若开启异步文件夹大小计算，立即启动低阻塞后台统计
                if (folder_sizes_enabled_) {
                    async_compute_folder_sizes(p->pane_idx, tab->id);
                }
            } else {
                tab->load_failed = true;
                tab->error_msg = p->result.error;
                tab->entries.clear();
                tab->visible_indices.clear();
                tab->selected_entries.clear();
                tab->folder_count = 0;
                tab->file_count = 0;
                tab->total_size = 0;
            }
            invalidate();
            return 0;
        }

        case WM_APP_FOLDER_SIZE: {
            std::unique_ptr<FolderSizePayload> p(reinterpret_cast<FolderSizePayload*>(lp));
            if (!p || p->pane_idx < 0 || p->pane_idx > 1) return 0;
            if (p->gen != folder_size_gen_[p->pane_idx].load(std::memory_order_relaxed)) return 0;
            TabState* tab = nullptr;
            for (auto& tb : panes_[p->pane_idx].tabs) {
                if (tb.id == p->tab_id) { tab = &tb; break; }
            }
            if (!tab) return 0;

            bool any_changed = false;
            for (const auto& u : p->updates) {
                std::wstring key = to_lower_copy(u.full_path);
                uint64_t entry_mtime = 0;
                bool matched = false;
                for (auto& e : tab->entries) {
                    if (e.is_dir && to_lower_copy(entry_full_path(tab->path, e)) == key) {
                        e.size = u.bytes;
                        e.folder_size_ready = true;
                        e.folder_size_pending = false;
                        entry_mtime = e.mtime;
                        matched = true;
                        any_changed = true;
                        break;
                    }
                }
                if (matched) {
                    folder_size_cache_.put(u.full_path, u.bytes, entry_mtime);
                }
            }
            if (any_changed) {
                // 重新计算最大项体积，确保文件夹变小后占比条也同步收缩
                tab->recompute_max_size();
                // 同步更新目录快照缓存，避免后退/前进读到旧体积
                std::wstring ck = to_lower_copy(tab->path) + (show_hidden_ ? L"|1" : L"|0");
                auto dit = dir_cache_.find(ck);
                if (dit != dir_cache_.end()) {
                    dit->second.entries = tab->entries;
                }
            }
            if (p->finished) {
                for (auto& e : tab->entries) e.folder_size_pending = false;
                if (tab->sort_spec.column == SortColumn::Size) {
                    async_sort_tab(p->pane_idx, tab->id);
                }
            } else if (any_changed && tab->sort_spec.column == SortColumn::Size && tab->entries.size() < 2000) {
                tab->rebuild_visible();
            }
            if (any_changed || p->finished) invalidate();
            return 0;
        }

        case WM_APP_DIR_CHANGED: {
            std::unique_ptr<DirChangedPayload> p(reinterpret_cast<DirChangedPayload*>(lp));
            if (!p || p->pane_idx < 0 || p->pane_idx > 1) return 0;
            auto* t = panes_[p->pane_idx].current();
            if (!t || to_lower_copy(t->path) != to_lower_copy(p->ev.watched_path)) return 0;

            if (p->ev.root_changed) {
                invalidate_caches_for_path(p->ev.watched_path);
                navigate_pane(p->pane_idx, t->path, false, true);
            } else if (!p->ev.changed_subdirs.empty()) {
                for (const auto& sub : p->ev.changed_subdirs) {
                    invalidate_caches_for_path(sub);
                }
                // 仅重算发生内部变动的子文件夹体积，不重载整列表、不丢选中项
                recalc_specific_subdirs(p->pane_idx, p->ev.changed_subdirs);
            }
            return 0;
        }

        case WM_APP_SORT_DONE: {
            std::unique_ptr<SortDonePayload> p(reinterpret_cast<SortDonePayload*>(lp));
            if (!p || p->pane_idx < 0 || p->pane_idx > 1) return 0;
            auto& pane = panes_[p->pane_idx];
            if (p->gen != pane.load_gen.load(std::memory_order_relaxed)) return 0;
            for (auto& tb : pane.tabs) {
                if (tb.id == p->tab_id) {
                    tb.visible_indices = std::move(p->sorted_indices);
                    tb.loading = false;
                    invalidate();
                    break;
                }
            }
            return 0;
        }

        case WM_APP_DRIVES_READY: {
            std::unique_ptr<std::vector<DriveInfo>> d(reinterpret_cast<std::vector<DriveInfo>*>(lp));
            if (d) {
                drives_ = std::move(*d);
                invalidate();
            }
            return 0;
        }

        case WM_APP_INDEX_DONE: {
            std::unique_ptr<SearchIndexStats> st(reinterpret_cast<SearchIndexStats*>(lp));
            if (st) {
                index_stats_ = *st;
                invalidate();
            }
            return 0;
        }

        case WM_APP_TREE_EXPANDED: {
            std::unique_ptr<TreeExpandedPayload> p(reinterpret_cast<TreeExpandedPayload*>(lp));
            if (!p || p->pane_idx < 0 || p->pane_idx > 1) return 0;
            auto& pane = panes_[p->pane_idx];
            if (p->gen != pane.load_gen.load(std::memory_order_relaxed)) return 0;
            TabState* tab = nullptr;
            for (auto& tb : pane.tabs) {
                if (tb.id == p->tab_id) { tab = &tb; break; }
            }
            if (!tab) return 0;

            // 定位父节点在 visible_indices 与 entries 中的位置
            int parent_vrow = -1;
            uint32_t parent_entry_idx = UINT32_MAX;
            std::wstring target_lower = to_lower_copy(p->parent_full_path);
            for (int i = 0; i < static_cast<int>(tab->visible_indices.size()); ++i) {
                uint32_t eidx = tab->visible_indices[i];
                if (to_lower_copy(entry_full_path(tab->path, tab->entries[eidx])) == target_lower) {
                    parent_vrow = i;
                    parent_entry_idx = eidx;
                    break;
                }
            }
            if (parent_vrow < 0 || parent_entry_idx >= tab->entries.size()) return 0;

            tab->entries[parent_entry_idx].tree_expanding = false;
            if (p->children.empty()) {
                tab->entries[parent_entry_idx].tree_expanded = true;
                invalidate();
                return 0;
            }

            // 排序子项并追加到 entries 末尾，然后插入 visible_indices
            std::vector<uint32_t> child_vis;
            child_vis.reserve(p->children.size());
            uint32_t base_idx = static_cast<uint32_t>(tab->entries.size());
            for (size_t i = 0; i < p->children.size(); ++i) {
                tab->entries.push_back(std::move(p->children[i]));
                child_vis.push_back(base_idx + static_cast<uint32_t>(i));
            }
            sort_entry_indices(tab->entries, child_vis, tab->sort_spec);
            tab->entries[parent_entry_idx].tree_expanded = true;
            tab->visible_indices.insert(tab->visible_indices.begin() + parent_vrow + 1,
                                        child_vis.begin(), child_vis.end());
            invalidate();
            return 0;
        }

        case WM_APP_SEARCH_DONE: {
            std::unique_ptr<SearchDonePayload> p(reinterpret_cast<SearchDonePayload*>(lp));
            if (!p || p->gen != search_gen_.load(std::memory_order_relaxed)) return 0;
            search_busy_ = false;
            search_hits_ = std::move(p->hits);
            search_ms_ = p->elapsed_ms;
            search_engine_label_ = p->engine_label;
            search_selected_ = 0;
            invalidate();
            return 0;
        }

        case WM_APP_ICON_READY: {
            std::unique_ptr<DecodedIcon> ic(reinterpret_cast<DecodedIcon*>(lp));
            if (!ic) return 0;
            icon_inflight_.erase(ic->cache_key);
            if (ic->bgra.empty() || ic->width == 0 || ic->height == 0) return 0;
            if (!ensure_render_target()) return 0;

            D2D1_BITMAP_PROPERTIES bprops{};
            bprops.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
            bprops.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
            bprops.dpiX = 96.0f;
            bprops.dpiY = 96.0f;

            ID2D1Bitmap* bmp = nullptr;
            if (SUCCEEDED(rt_->CreateBitmap(D2D1_SIZE_U{ ic->width, ic->height },
                                            ic->bgra.data(), ic->width * 4, &bprops, &bmp)) && bmp) {
                if (icon_cache_.size() >= kMaxIcons) {
                    auto it = icon_cache_.begin();
                    safe_release(it->second);
                    icon_cache_.erase(it);
                }
                icon_cache_[ic->cache_key] = bmp;
                invalidate();
            }
            return 0;
        }

        case WM_APP_THUMB_READY: {
            std::unique_ptr<DecodedThumb> th(reinterpret_cast<DecodedThumb*>(lp));
            if (!th) return 0;
            thumb_inflight_.erase(th->path);
            if (th->bgra.empty() || th->width == 0 || th->height == 0) return 0;
            if (!ensure_render_target()) return 0;

            D2D1_BITMAP_PROPERTIES bprops{};
            bprops.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
            bprops.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
            bprops.dpiX = 96.0f;
            bprops.dpiY = 96.0f;

            ID2D1Bitmap* bmp = nullptr;
            if (SUCCEEDED(rt_->CreateBitmap(D2D1_SIZE_U{ th->width, th->height },
                                            th->bgra.data(), th->width * 4, &bprops, &bmp)) && bmp) {
                // LRU 淘汰
                while (thumb_cache_.size() >= kMaxThumbs && !thumb_lru_.empty()) {
                    auto old_key = thumb_lru_.back();
                    thumb_lru_.pop_back();
                    auto it = thumb_cache_.find(old_key);
                    if (it != thumb_cache_.end()) {
                        safe_release(it->second.bitmap);
                        thumb_cache_.erase(it);
                    }
                }
                thumb_lru_.push_front(th->path);
                thumb_cache_[th->path] = ThumbEntry{ bmp, thumb_lru_.begin() };
                invalidate();
            }
            return 0;
        }

        case WM_APP_PREVIEW_READY: {
            std::unique_ptr<PreviewData> pd(reinterpret_cast<PreviewData*>(lp));
            if (!pd || pd->request_gen != preview_gen_.load(std::memory_order_relaxed)) return 0;
            preview_data_ = std::move(*pd);
            preview_scroll_y_ = 0.0f;
            safe_release(preview_bitmap_);
            if (preview_data_.kind == PreviewKind::Image && !preview_data_.image_bgra.empty() && ensure_render_target()) {
                D2D1_BITMAP_PROPERTIES bprops{};
                bprops.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
                bprops.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
                bprops.dpiX = 96.0f;
                bprops.dpiY = 96.0f;
                rt_->CreateBitmap(D2D1_SIZE_U{ preview_data_.image_w, preview_data_.image_h },
                                  preview_data_.image_bgra.data(), preview_data_.image_w * 4,
                                  &bprops, &preview_bitmap_);
            }
            invalidate();
            return 0;
        }

        case WM_APP_OP_PROGRESS: {
            std::unique_ptr<OpTaskStatus> st(reinterpret_cast<OpTaskStatus*>(lp));
            if (!st) return 0;
            bool found = false;
            for (auto& t : op_tasks_) {
                if (t.id == st->id) {
                    t.completed = st->completed;
                    t.total = st->total;
                    t.detail = st->detail;
                    found = true;
                    break;
                }
            }
            if (!found) op_tasks_.push_back(*st);
            invalidate();
            return 0;
        }

        case WM_APP_OP_DONE: {
            std::unique_ptr<OpTaskStatus> st(reinterpret_cast<OpTaskStatus*>(lp));
            if (!st) return 0;
            for (auto& t : op_tasks_) {
                if (t.id == st->id) {
                    t = *st;
                    break;
                }
            }
            active_op_cancel_.reset();
            if (st->failed) {
                KillTimer(hwnd_, kOpsHideTimerId);
                show_toast(st->detail.empty() ? L"操作失败" : st->detail, true);
            } else if (st->cancelled) {
                show_toast(L"已取消操作");
                SetTimer(hwnd_, kOpsHideTimerId, 1600, nullptr);
            } else {
                show_toast(st->summary + L" 已完成");
                SetTimer(hwnd_, kOpsHideTimerId, 2000, nullptr);
            }
            // 精准失效本次操作涉及的所有源/目标路径及其祖先目录的体积与快照缓存
            for (const auto& ap : st->affected_paths) {
                invalidate_caches_for_path(ap);
            }
            refresh_active_pane();
            if (dual_pane_) {
                int other = 1 - active_pane_;
                if (auto* ot = panes_[other].current()) {
                    invalidate_caches_for_path(ot->path);
                    navigate_pane(other, ot->path, false, true);
                }
            }
            invalidate();
            return 0;
        }

        case WM_DESTROY:
            persist_session();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

// ============================================================================
// 导航与标签管理
// ============================================================================

void CppepApp::open_new_tab(int pane_idx, const std::wstring& path) {
    if (pane_idx < 0 || pane_idx > 1) return;
    auto& pane = panes_[pane_idx];
    TabState tab;
    tab.id = next_tab_id_++;
    tab.path = normalize_path(path);
    tab.title = path_leaf_name(tab.path);
    pane.tabs.push_back(std::move(tab));
    pane.active_tab = static_cast<int>(pane.tabs.size()) - 1;
    navigate_pane(pane_idx, path, true, true);
}

void CppepApp::close_tab(int pane_idx, int tab_idx) {
    if (pane_idx < 0 || pane_idx > 1) return;
    auto& pane = panes_[pane_idx];
    if (pane.tabs.size() <= 1 || tab_idx < 0 || tab_idx >= static_cast<int>(pane.tabs.size())) return;
    pane.tabs.erase(pane.tabs.begin() + tab_idx);
    if (pane.active_tab >= static_cast<int>(pane.tabs.size())) {
        pane.active_tab = static_cast<int>(pane.tabs.size()) - 1;
    }
    if (auto* t = pane.current()) {
        navigate_pane(pane_idx, t->path, false, true);
    }
    invalidate();
}

void CppepApp::switch_tab(int pane_idx, int tab_idx) {
    if (pane_idx < 0 || pane_idx > 1) return;
    auto& pane = panes_[pane_idx];
    if (tab_idx < 0 || tab_idx >= static_cast<int>(pane.tabs.size())) return;
    active_pane_ = pane_idx;
    pane.active_tab = tab_idx;
    start_watch_active();
    invalidate();
}

void CppepApp::navigate_pane(int pane_idx, const std::wstring& raw_path, bool record_history, bool force_reload) {
    if (pane_idx < 0 || pane_idx > 1) return;
    std::wstring path = normalize_path(raw_path);
    auto& pane = panes_[pane_idx];
    TabState* tab = pane.current();
    if (!tab) return;

    if (!force_reload && to_lower_copy(tab->path) == to_lower_copy(path) && !tab->entries.empty()) {
        return;
    }

    tab->path = path;
    tab->title = path_leaf_name(path);
    if (record_history) {
        tab->history.push(path);
    }
    tab->load_failed = false;
    tab->scroll_y = 0.0f;

    // 先取消上一个目录残留的文件夹体积计算
    ++folder_size_gen_[pane_idx];

    // 若命中目录快照缓存且非强制刷新，0ms 立即展示，同时后台静默校对
    if (!force_reload) {
        std::wstring ck = to_lower_copy(path) + (show_hidden_ ? L"|1" : L"|0");
        auto dit = dir_cache_.find(ck);
        if (dit != dir_cache_.end()) {
            dir_cache_lru_.splice(dir_cache_lru_.begin(), dir_cache_lru_, dit->second.lru_it);
            tab->entries = dit->second.entries;
            tab->folder_count = dit->second.folder_count;
            tab->file_count = dit->second.file_count;
            tab->total_size = dit->second.total_size;
            tab->recompute_max_size();
            tab->rebuild_visible();
            tab->loading = false;
            tab->load_ms = 0.0;
            invalidate();
        } else {
            tab->loading = true;
        }
    } else {
        tab->loading = true;
    }

    uint64_t my_gen = ++pane.load_gen;
    uint64_t tab_id = tab->id;
    SortSpec spec = tab->sort_spec;
    bool show_hidden = show_hidden_;
    HWND hwnd = hwnd_;

    // 更新目录变更监听
    DirWatcher& watcher = (pane_idx == 0) ? watcher_left_ : watcher_right_;
    if (to_lower_copy(pane.watched_path) != to_lower_copy(path)) {
        pane.watched_path = path;
        watcher.watch(path, [hwnd, pane_idx](const DirChangeEvent& ev) {
            auto* payload = new DirChangedPayload{ pane_idx, ev };
            PostMessageW(hwnd, WM_APP_DIR_CHANGED, 0, reinterpret_cast<LPARAM>(payload));
        });
    }

    pool_.enqueue([this, hwnd, pane_idx, tab_id, my_gen, path, spec, show_hidden]() {
        EnumResult res = enumerate_directory(path, show_hidden, &panes_[pane_idx].load_gen, my_gen);
        if (res.cancelled) return;

        std::vector<uint32_t> indices;
        if (res.ok) {
            indices.resize(res.entries.size());
            for (uint32_t i = 0; i < static_cast<uint32_t>(res.entries.size()); ++i) {
                indices[i] = i;
            }
            sort_entry_indices(res.entries, indices, spec);
        }

        auto* payload = new DirLoadedPayload{ pane_idx, tab_id, my_gen, std::move(res), std::move(indices) };
        PostMessageW(hwnd, WM_APP_DIR_LOADED, 0, reinterpret_cast<LPARAM>(payload));
    });

    invalidate();
}

void CppepApp::start_watch_active() {
    if (auto* t = panes_[active_pane_].current()) {
        DirWatcher& w = (active_pane_ == 0) ? watcher_left_ : watcher_right_;
        HWND hwnd = hwnd_;
        int pidx = active_pane_;
        if (to_lower_copy(panes_[pidx].watched_path) != to_lower_copy(t->path)) {
            panes_[pidx].watched_path = t->path;
            w.watch(t->path, [hwnd, pidx](const DirChangeEvent& ev) {
                PostMessageW(hwnd, WM_APP_DIR_CHANGED, 0, reinterpret_cast<LPARAM>(new DirChangedPayload{ pidx, ev }));
            });
        }
    }
}

void CppepApp::refresh_active_pane() {
    if (auto* t = panes_[active_pane_].current()) {
        // 手动刷新（F5/刷新按钮）强制清除当前目录及祖先/子孙的体积与快照缓存
        invalidate_caches_for_path(t->path);
        navigate_pane(active_pane_, t->path, false, true);
    }
}

void CppepApp::go_back(int pane_idx) {
    if (auto* t = panes_[pane_idx].current()) {
        if (t->history.can_back()) {
            t->history.cursor--;
            navigate_pane(pane_idx, t->history.stack[t->history.cursor], false, true);
        }
    }
}

void CppepApp::go_forward(int pane_idx) {
    if (auto* t = panes_[pane_idx].current()) {
        if (t->history.can_forward()) {
            t->history.cursor++;
            navigate_pane(pane_idx, t->history.stack[t->history.cursor], false, true);
        }
    }
}

void CppepApp::go_up(int pane_idx) {
    if (auto* t = panes_[pane_idx].current()) {
        std::wstring parent = parent_path(t->path);
        if (to_lower_copy(parent) != to_lower_copy(t->path)) {
            navigate_pane(pane_idx, parent, true, true);
        }
    }
}

void CppepApp::toggle_dual_pane() {
    dual_pane_ = !dual_pane_;
    if (dual_pane_) {
        if (auto* t0 = panes_[0].current()) {
            if (auto* t1 = panes_[1].current()) {
                if (t1->entries.empty()) {
                    navigate_pane(1, t0->path, false, true);
                }
            }
        }
    } else {
        active_pane_ = 0;
    }
    invalidate();
}

void CppepApp::toggle_view_mode() {
    if (auto* t = panes_[active_pane_].current()) {
        t->view_mode = (t->view_mode == ViewMode::Details) ? ViewMode::Grid : ViewMode::Details;
        t->scroll_y = 0.0f;
        invalidate();
    }
}

void CppepApp::toggle_hidden() {
    show_hidden_ = !show_hidden_;
    refresh_active_pane();
    if (dual_pane_) {
        int other = 1 - active_pane_;
        if (auto* ot = panes_[other].current()) {
            navigate_pane(other, ot->path, false, true);
        }
    }
    show_toast(show_hidden_ ? L"已显示隐藏文件" : L"已隐藏隐藏文件");
}

void CppepApp::toggle_theme() {
    theme_ = theme_.dark ? Theme::make_light() : Theme::make_dark();
    apply_dwm_dark_mode();
    invalidate();
}

void CppepApp::toggle_folder_sizes() {
    folder_sizes_enabled_ = !folder_sizes_enabled_;
    if (folder_sizes_enabled_) {
        if (auto* t = panes_[active_pane_].current()) {
            async_compute_folder_sizes(active_pane_, t->id);
        }
        show_toast(L"已开启异步文件夹大小计算");
    } else {
        ++folder_size_gen_[0];
        ++folder_size_gen_[1];
        for (int p = 0; p < 2; ++p) {
            if (auto* t = panes_[p].current()) {
                for (auto& e : t->entries) e.folder_size_pending = false;
            }
        }
        show_toast(L"已暂停文件夹大小计算");
    }
    invalidate();
}

void CppepApp::invalidate_caches_for_path(const std::wstring& raw_path) {
    if (raw_path.empty()) return;
    folder_size_cache_.invalidate_path_and_ancestors(raw_path);

    // 同步清理 dir_cache_ 中该路径及其子孙、祖先的快照，避免前进/后退读到旧体积
    std::wstring norm = normalize_path(raw_path);
    std::wstring lower = to_lower_copy(norm);
    std::wstring prefix = lower;
    if (!prefix.empty() && prefix.back() != L'\\') prefix.push_back(L'\\');

    for (auto it = dir_cache_.begin(); it != dir_cache_.end(); ) {
        size_t sep = it->first.find(L'|');
        std::wstring dpath = (sep == std::wstring::npos) ? it->first : it->first.substr(0, sep);
        if (dpath == lower || (dpath.size() > prefix.size() && dpath.compare(0, prefix.size(), prefix) == 0)) {
            dir_cache_lru_.erase(it->second.lru_it);
            it = dir_cache_.erase(it);
        } else {
            ++it;
        }
    }

    std::wstring cur = norm;
    for (int depth = 0; depth < 64; ++depth) {
        std::wstring cl = to_lower_copy(cur);
        for (const wchar_t* suf : { L"|0", L"|1" }) {
            auto dit = dir_cache_.find(cl + suf);
            if (dit != dir_cache_.end()) {
                dir_cache_lru_.erase(dit->second.lru_it);
                dir_cache_.erase(dit);
            }
        }
        std::wstring p = parent_path(cur);
        if (to_lower_copy(p) == cl) break;
        cur = p;
    }
}

void CppepApp::recalc_specific_subdirs(int pane_idx, const std::vector<std::wstring>& subdirs) {
    if (!folder_sizes_enabled_ || pane_idx < 0 || pane_idx > 1 || subdirs.empty()) return;
    TabState* tab = panes_[pane_idx].current();
    if (!tab) return;

    std::vector<std::wstring> matched_dirs;
    for (const auto& sub : subdirs) {
        std::wstring sub_low = to_lower_copy(normalize_path(sub));
        for (auto& e : tab->entries) {
            if (!e.is_dir || e.is_symlink) continue;
            std::wstring full = entry_full_path(tab->path, e);
            if (to_lower_copy(full) == sub_low) {
                e.folder_size_pending = true;
                matched_dirs.push_back(std::move(full));
                break;
            }
        }
    }
    if (matched_dirs.empty()) return;

    // 复用当前 folder_size_gen_，不递增以免误杀正在计算的其它文件夹
    uint64_t my_gen = folder_size_gen_[pane_idx].load(std::memory_order_relaxed);
    uint64_t tab_id = tab->id;
    HWND hwnd = hwnd_;
    pool_.enqueue([this, hwnd, pane_idx, tab_id, my_gen, matched_dirs = std::move(matched_dirs)]() {
        std::vector<FolderSizeUpdate> updates;
        updates.reserve(matched_dirs.size());
        for (const auto& dir : matched_dirs) {
            if (folder_size_gen_[pane_idx].load(std::memory_order_relaxed) != my_gen) return;
            bool cancelled = false;
            uint64_t bytes = compute_folder_size_fast(dir, &folder_size_gen_[pane_idx], my_gen, cancelled);
            if (cancelled) return;
            updates.push_back({ dir, bytes });
        }
        auto* payload = new FolderSizePayload{ pane_idx, tab_id, my_gen, std::move(updates), true };
        PostMessageW(hwnd, WM_APP_FOLDER_SIZE, 0, reinterpret_cast<LPARAM>(payload));
    });
    invalidate();
}

void CppepApp::async_compute_folder_sizes(int pane_idx, uint64_t tab_id) {
    if (!folder_sizes_enabled_ || pane_idx < 0 || pane_idx > 1) return;
    TabState* tab = nullptr;
    for (auto& tb : panes_[pane_idx].tabs) {
        if (tb.id == tab_id) { tab = &tb; break; }
    }
    if (!tab) return;

    std::vector<std::wstring> folders;
    for (auto& e : tab->entries) {
        if (!e.is_dir || e.is_symlink) continue;
        std::wstring full = entry_full_path(tab->path, e);
        uint64_t cached_bytes = 0;
        if (folder_size_cache_.lookup(full, e.mtime, cached_bytes)) {
            e.size = cached_bytes;
            e.folder_size_ready = true;
            e.folder_size_pending = false;
        } else {
            e.folder_size_ready = false;
            e.folder_size_pending = true;
            folders.push_back(std::move(full));
        }
    }
    if (folders.empty()) return;

    uint64_t my_gen = ++folder_size_gen_[pane_idx];
    HWND hwnd = hwnd_;
    pool_.enqueue([this, hwnd, pane_idx, tab_id, my_gen, folders = std::move(folders)]() {
        std::vector<FolderSizeUpdate> batch;
        batch.reserve(16);
        auto last_flush = std::chrono::steady_clock::now();

        for (const auto& dir : folders) {
            if (folder_size_gen_[pane_idx].load(std::memory_order_relaxed) != my_gen) return;
            bool cancelled = false;
            uint64_t bytes = compute_folder_size_fast(dir, &folder_size_gen_[pane_idx], my_gen, cancelled);
            if (cancelled) return;
            batch.push_back({ dir, bytes });

            auto now = std::chrono::steady_clock::now();
            if (batch.size() >= 8 || std::chrono::duration_cast<std::chrono::milliseconds>(now - last_flush).count() >= 110) {
                auto* payload = new FolderSizePayload{ pane_idx, tab_id, my_gen, std::move(batch), false };
                PostMessageW(hwnd, WM_APP_FOLDER_SIZE, 0, reinterpret_cast<LPARAM>(payload));
                batch.clear();
                last_flush = now;
            }
        }
        auto* payload = new FolderSizePayload{ pane_idx, tab_id, my_gen, std::move(batch), true };
        PostMessageW(hwnd, WM_APP_FOLDER_SIZE, 0, reinterpret_cast<LPARAM>(payload));
    });
}

// ============================================================================
// 后台任务：驱动器 / 排序 / 索引 / 搜索 / 缩略图 / Quick Look
// ============================================================================

void CppepApp::async_load_drives() {
    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd]() {
        auto* list = new std::vector<DriveInfo>(get_drives());
        PostMessageW(hwnd, WM_APP_DRIVES_READY, 0, reinterpret_cast<LPARAM>(list));
    });
}

void CppepApp::async_sort_tab(int pane_idx, uint64_t tab_id) {
    auto& pane = panes_[pane_idx];
    TabState* tab = nullptr;
    for (auto& tb : pane.tabs) {
        if (tb.id == tab_id) { tab = &tb; break; }
    }
    if (!tab) return;

    // 超过 8000 条放到后台线程排序，保证 UI 绝不掉帧
    if (tab->entries.size() < 8000) {
        tab->rebuild_visible();
        invalidate();
        return;
    }

    tab->loading = true;
    uint64_t my_gen = ++pane.load_gen;
    auto entries_copy = tab->entries;
    auto spec = tab->sort_spec;
    auto filter = tab->filter_text;
    HWND hwnd = hwnd_;

    pool_.enqueue([this, hwnd, pane_idx, tab_id, my_gen, entries_copy = std::move(entries_copy), spec, filter]() {
        std::vector<uint32_t> vis;
        auto tokens = split_query_tokens(filter);
        vis.reserve(entries_copy.size());
        for (uint32_t i = 0; i < static_cast<uint32_t>(entries_copy.size()); ++i) {
            if (tokens.empty() || match_query_tokens(entries_copy[i].name, tokens) > 0) {
                vis.push_back(i);
            }
        }
        sort_entry_indices(entries_copy, vis, spec);
        if (panes_[pane_idx].load_gen.load(std::memory_order_relaxed) == my_gen) {
            auto* payload = new SortDonePayload{ pane_idx, tab_id, my_gen, std::move(vis) };
            PostMessageW(hwnd, WM_APP_SORT_DONE, 0, reinterpret_cast<LPARAM>(payload));
        }
    });
    invalidate();
}

void CppepApp::async_build_index(const std::wstring& root_path) {
    index_stats_.indexing = true;
    index_stats_.root_label = root_path;
    HWND hwnd = hwnd_;
    // 若管理员权限则自动直读整个卷的 NTFS MFT，否则索引当前工作目录根
    std::wstring index_root = is_process_elevated() && root_path.size() >= 3 ? root_path.substr(0, 3) : root_path;
    search_index_.build_async(index_root, 350000, [hwnd](const SearchIndexStats& st) {
        PostMessageW(hwnd, WM_APP_INDEX_DONE, 0, reinterpret_cast<LPARAM>(new SearchIndexStats(st)));
    });
}

void CppepApp::async_run_search(const std::wstring& query) {
    uint64_t my_gen = ++search_gen_;
    if (query.empty()) {
        search_busy_ = false;
        search_hits_.clear();
        search_ms_ = 0.0;
        invalidate();
        return;
    }

    search_busy_ = true;
    std::wstring cur_dir;
    if (auto* t = panes_[active_pane_].current()) cur_dir = t->path;
    HWND hwnd = hwnd_;

    pool_.enqueue([this, hwnd, my_gen, query, cur_dir]() {
        auto t0 = std::chrono::steady_clock::now();
        std::vector<SearchHit> hits;
        std::wstring engine;

        // 优先级 1：免提权 Everything IPC（全盘毫秒级即时搜索）
        if (everything_is_available() && everything_query(query, 120, hits, 900)) {
            engine = L"Everything IPC";
        }
        // 优先级 2：本程序 NTFS MFT / BFS 内存索引
        if (engine.empty() && search_index_.covers_root(cur_dir)) {
            hits = search_index_.query(query, 120, &search_gen_, my_gen);
            engine = search_index_.stats().used_mft ? L"NTFS MFT" : L"内存索引";
        }
        // 优先级 3：实时高速子树扫描回退
        if (hits.empty() && engine != L"Everything IPC" && !cur_dir.empty() &&
            search_gen_.load(std::memory_order_relaxed) == my_gen) {
            hits = search_index_.scan_subtree(cur_dir, query, 120, 40000, &search_gen_, my_gen);
            if (engine.empty()) engine = L"实时扫描";
        }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (search_gen_.load(std::memory_order_relaxed) == my_gen) {
            auto* payload = new SearchDonePayload{ my_gen, std::move(hits), ms, engine };
            PostMessageW(hwnd, WM_APP_SEARCH_DONE, 0, reinterpret_cast<LPARAM>(payload));
        }
    });
    invalidate();
}

void CppepApp::request_shell_icon(const std::wstring& cache_key,
                                    const std::wstring& query_path,
                                    bool is_dir,
                                    bool use_file_attributes,
                                    bool large_icon) {
    if (icon_cache_.find(cache_key) != icon_cache_.end()) return;
    if (icon_inflight_.find(cache_key) != icon_inflight_.end()) return;
    if (icon_inflight_.size() > 64) return; // 控制并发提取数，滚动丝滑

    icon_inflight_.insert(cache_key);
    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd, cache_key, query_path, is_dir, use_file_attributes, large_icon]() {
        auto* out = new DecodedIcon();
        out->cache_key = cache_key;
        extract_shell_icon_bgra(query_path, is_dir, use_file_attributes, large_icon,
                                out->bgra, out->width, out->height);
        PostMessageW(hwnd, WM_APP_ICON_READY, 0, reinterpret_cast<LPARAM>(out));
    });
}

ID2D1Bitmap* CppepApp::lookup_or_request_icon(const std::wstring& root_dir, const FileEntry& e, bool large_icon) {
    std::wstring prefix = large_icon ? L"L:" : L"S:";
    std::wstring key;
    std::wstring query_path;
    bool use_attrs = true;

    if (e.is_dir) {
        key = prefix + L"<DIR>";
        query_path = L"folder";
        use_attrs = true;
    } else if (has_per_file_icon(e.ext)) {
        std::wstring full = entry_full_path(root_dir, e);
        key = prefix + to_lower_copy(full);
        query_path = full;
        use_attrs = false;
    } else if (!e.ext.empty()) {
        key = prefix + L"." + e.ext;
        query_path = L"file." + e.ext;
        use_attrs = true;
    } else {
        key = prefix + L"<FILE>";
        query_path = L"file";
        use_attrs = true;
    }

    auto it = icon_cache_.find(key);
    if (it != icon_cache_.end()) return it->second;
    request_shell_icon(key, query_path, e.is_dir, use_attrs, large_icon);
    return nullptr;
}

void CppepApp::request_thumbnail(const std::wstring& path) {
    if (thumb_cache_.find(path) != thumb_cache_.end()) return;
    if (thumb_inflight_.find(path) != thumb_inflight_.end()) return;
    if (thumb_inflight_.size() > 24) return; // 控制并发解码数量，优先保证滚动流畅

    thumb_inflight_.insert(path);
    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd, path]() {
        auto* th = new DecodedThumb();
        th->path = path;
        uint32_t ow = 0, oh = 0;
        decode_image_wic(path, 192, th->bgra, th->width, th->height, ow, oh);
        PostMessageW(hwnd, WM_APP_THUMB_READY, 0, reinterpret_cast<LPARAM>(th));
    });
}

void CppepApp::open_quick_look(const std::wstring& path) {
    preview_open_ = true;
    preview_scroll_y_ = 0.0f;
    safe_release(preview_bitmap_);
    uint64_t my_gen = ++preview_gen_;
    preview_data_ = PreviewData{};
    preview_data_.kind = PreviewKind::Loading;
    preview_data_.path = path;
    preview_data_.title = path_leaf_name(path);
    preview_data_.request_gen = my_gen;

    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd, path, my_gen]() {
        auto* pd = new PreviewData(load_quick_look(path, my_gen));
        PostMessageW(hwnd, WM_APP_PREVIEW_READY, 0, reinterpret_cast<LPARAM>(pd));
    });
    invalidate();
}

void CppepApp::close_quick_look() {
    preview_open_ = false;
    ++preview_gen_;
    safe_release(preview_bitmap_);
    invalidate();
}

void CppepApp::toggle_tree_expand(int pane_idx, int vrow) {
    if (pane_idx < 0 || pane_idx > 1) return;
    auto& pane = panes_[pane_idx];
    TabState* tab = pane.current();
    if (!tab || tab->view_mode != ViewMode::Details) return;
    if (vrow < 0 || vrow >= static_cast<int>(tab->visible_indices.size())) return;

    uint32_t eidx = tab->visible_indices[vrow];
    FileEntry& fe = tab->entries[eidx];
    if (!fe.is_dir || fe.tree_expanding) return;

    if (fe.tree_expanded) {
        // 折叠：移除紧随其后所有深度 > fe.tree_depth 的后代行
        uint16_t base_depth = fe.tree_depth;
        size_t end = static_cast<size_t>(vrow) + 1;
        while (end < tab->visible_indices.size() &&
               tab->entries[tab->visible_indices[end]].tree_depth > base_depth) {
            uint32_t child_idx = tab->visible_indices[end];
            tab->entries[child_idx].tree_expanded = false;
            tab->entries[child_idx].tree_expanding = false;
            tab->selected_entries.erase(child_idx);
            ++end;
        }
        tab->visible_indices.erase(tab->visible_indices.begin() + vrow + 1,
                                   tab->visible_indices.begin() + static_cast<ptrdiff_t>(end));
        fe.tree_expanded = false;
        invalidate();
        return;
    }

    // 展开：异步枚举子目录并回传拼接（绝不阻塞 UI 线程）
    if (fe.tree_depth >= 8) return;
    fe.tree_expanding = true;
    std::wstring parent_full = entry_full_path(tab->path, fe);
    uint16_t child_depth = static_cast<uint16_t>(fe.tree_depth + 1);
    uint64_t tab_id = tab->id;
    uint64_t my_gen = pane.load_gen.load(std::memory_order_relaxed);
    bool show_hidden = show_hidden_;
    HWND hwnd = hwnd_;

    pool_.enqueue([this, hwnd, pane_idx, tab_id, my_gen, parent_full, child_depth, show_hidden]() {
        EnumResult res = enumerate_directory(parent_full, show_hidden, &panes_[pane_idx].load_gen, my_gen);
        if (res.cancelled) return;
        std::vector<FileEntry> children;
        if (res.ok) {
            children = std::move(res.entries);
            for (auto& c : children) {
                c.tree_depth = child_depth;
                c.full_path = join_path(parent_full, c.name);
            }
        }
        auto* payload = new TreeExpandedPayload{ pane_idx, tab_id, my_gen, parent_full,
                                                 static_cast<uint16_t>(child_depth - 1), std::move(children) };
        PostMessageW(hwnd, WM_APP_TREE_EXPANDED, 0, reinterpret_cast<LPARAM>(payload));
    });
    invalidate();
}

void CppepApp::apply_workspace(int ws_idx) {
    if (ws_idx < 0 || ws_idx >= static_cast<int>(workspaces_.size())) return;
    const auto& ws = workspaces_[ws_idx];
    if (ws.paths.empty()) return;
    auto& pane = panes_[active_pane_];
    pane.tabs.clear();
    for (const auto& p : ws.paths) {
        open_new_tab(active_pane_, p);
    }
    pane.active_tab = 0;
    show_toast(L"已切换工作区: " + ws.name);
    invalidate();
}

void CppepApp::persist_session() {
    AppSettings s;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (hwnd_ && GetWindowPlacement(hwnd_, &wp)) {
        s.maximized = (wp.showCmd == SW_SHOWMAXIMIZED);
        s.win_x = wp.rcNormalPosition.left;
        s.win_y = wp.rcNormalPosition.top;
        s.win_w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        s.win_h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    }
    s.dark_theme = theme_.dark;
    s.dual_pane = dual_pane_;
    s.split_ratio = split_ratio_;
    s.show_hidden = show_hidden_;
    s.folder_sizes = folder_sizes_enabled_;
    s.grid_card_w = grid_card_target_w_;
    s.col_w_modified = col_w_modified_;
    s.col_w_type = col_w_type_;
    s.col_w_size = col_w_size_;
    s.left_active = panes_[0].active_tab;
    s.right_active = panes_[1].active_tab;
    for (const auto& t : panes_[0].tabs) {
        s.left_tabs.push_back({ t.path, static_cast<uint8_t>(t.sort_spec.column), t.sort_spec.ascending, static_cast<uint8_t>(t.view_mode) });
    }
    for (const auto& t : panes_[1].tabs) {
        s.right_tabs.push_back({ t.path, static_cast<uint8_t>(t.sort_spec.column), t.sort_spec.ascending, static_cast<uint8_t>(t.view_mode) });
    }
    s.workspaces = workspaces_;
    save_settings(s);
}

void CppepApp::refresh_quick_look_for_focus() {
    if (!preview_open_) return;
    if (auto* t = panes_[active_pane_].current()) {
        int idx = t->focused_entry_idx();
        if (idx >= 0 && idx < static_cast<int>(t->entries.size())) {
            open_quick_look(entry_full_path(t->path, t->entries[idx]));
        }
    }
}

// ============================================================================
// 文件操作中心（异步执行 + 进度反馈 + 取消）
// ============================================================================

void CppepApp::start_copy_or_move_op(const std::vector<std::wstring>& sources, const std::wstring& dest_dir, bool is_move) {
    if (sources.empty()) return;
    uint64_t op_id = next_op_id_++;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    active_op_cancel_ = cancel;

    OpTaskStatus task;
    task.id = op_id;
    task.kind = is_move ? OpKind::Move : OpKind::Copy;
    task.summary = (is_move ? L"移动 " : L"复制 ") + std::to_wstring(sources.size()) + L" 个项目";
    task.total = sources.size();
    op_tasks_.push_back(task);
    ops_drawer_open_ = true;
    KillTimer(hwnd_, kOpsHideTimerId);

    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd, op_id, sources, dest_dir, is_move, cancel, summary = task.summary]() {
        std::wstring err;
        auto on_prog = [hwnd, op_id, summary](uint64_t done, uint64_t total, const std::wstring& cur) {
            auto* st = new OpTaskStatus{};
            st->id = op_id;
            st->summary = summary;
            st->completed = done;
            st->total = total;
            st->detail = cur;
            PostMessageW(hwnd, WM_APP_OP_PROGRESS, 0, reinterpret_cast<LPARAM>(st));
        };
        bool ok = execute_copy_or_move(sources, dest_dir, is_move, *cancel, on_prog, err);
        auto* done_st = new OpTaskStatus{};
        done_st->id = op_id;
        done_st->kind = is_move ? OpKind::Move : OpKind::Copy;
        done_st->summary = summary;
        done_st->detail = err;
        done_st->done = true;
        done_st->cancelled = cancel->load(std::memory_order_relaxed);
        done_st->failed = !ok && !done_st->cancelled;
        done_st->affected_paths = sources;
        done_st->affected_paths.push_back(dest_dir);
        PostMessageW(hwnd, WM_APP_OP_DONE, 0, reinterpret_cast<LPARAM>(done_st));
    });
    invalidate();
}

void CppepApp::start_delete_op(const std::vector<std::wstring>& targets, bool to_recycle_bin) {
    if (targets.empty()) return;
    uint64_t op_id = next_op_id_++;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    active_op_cancel_ = cancel;

    OpTaskStatus task;
    task.id = op_id;
    task.kind = to_recycle_bin ? OpKind::DeleteRecycle : OpKind::DeletePermanent;
    task.summary = (to_recycle_bin ? L"回收 " : L"永久删除 ") + std::to_wstring(targets.size()) + L" 个项目";
    task.total = targets.size();
    op_tasks_.push_back(task);
    ops_drawer_open_ = true;
    KillTimer(hwnd_, kOpsHideTimerId);

    HWND hwnd = hwnd_;
    pool_.enqueue([hwnd, op_id, targets, to_recycle_bin, cancel, summary = task.summary]() {
        std::wstring err;
        auto on_prog = [hwnd, op_id, summary](uint64_t done, uint64_t total, const std::wstring& cur) {
            auto* st = new OpTaskStatus{};
            st->id = op_id;
            st->summary = summary;
            st->completed = done;
            st->total = total;
            st->detail = cur;
            PostMessageW(hwnd, WM_APP_OP_PROGRESS, 0, reinterpret_cast<LPARAM>(st));
        };
        bool ok = execute_delete(targets, to_recycle_bin, *cancel, on_prog, err);
        auto* done_st = new OpTaskStatus{};
        done_st->id = op_id;
        done_st->kind = to_recycle_bin ? OpKind::DeleteRecycle : OpKind::DeletePermanent;
        done_st->summary = summary;
        done_st->detail = err;
        done_st->done = true;
        done_st->cancelled = cancel->load(std::memory_order_relaxed);
        done_st->failed = !ok && !done_st->cancelled;
        done_st->affected_paths = targets;
        PostMessageW(hwnd, WM_APP_OP_DONE, 0, reinterpret_cast<LPARAM>(done_st));
    });
    invalidate();
}

void CppepApp::cancel_active_op() {
    if (active_op_cancel_) {
        active_op_cancel_->store(true, std::memory_order_relaxed);
    }
}

void CppepApp::handle_clipboard_copy(bool is_cut) {
    if (auto* t = panes_[active_pane_].current()) {
        auto paths = t->get_selected_paths();
        if (paths.empty()) return;
        if (clipboard_set_files(hwnd_, paths, is_cut)) {
            show_toast((is_cut ? L"已剪切 " : L"已复制 ") + std::to_wstring(paths.size()) + L" 个项目");
        }
    }
}

void CppepApp::handle_clipboard_paste() {
    auto* t = panes_[active_pane_].current();
    if (!t) return;
    std::vector<std::wstring> paths;
    bool is_cut = false;
    if (clipboard_get_files(hwnd_, paths, is_cut)) {
        start_copy_or_move_op(paths, t->path, is_cut);
    }
}

void CppepApp::trigger_open_focused() {
    auto* t = panes_[active_pane_].current();
    if (!t) return;
    int idx = t->focused_entry_idx();
    if (idx < 0 || idx >= static_cast<int>(t->entries.size())) return;
    const auto& entry = t->entries[idx];
    std::wstring full = entry_full_path(t->path, entry);
    if (entry.is_dir) {
        navigate_pane(active_pane_, full, true, true);
    } else {
        open_path_default(hwnd_, full);
    }
}

void CppepApp::ensure_row_visible(PaneState& pane, TabState& tab, int vrow) {
    if (vrow < 0) return;
    float list_h = pane.list_rect.bottom - pane.list_rect.top;
    if (list_h <= 0.0f) return;

    if (tab.view_mode == ViewMode::Details) {
        float top = vrow * kRowH;
        float bot = top + kRowH;
        if (top < tab.scroll_y) tab.scroll_y = top;
        else if (bot > tab.scroll_y + list_h) tab.scroll_y = bot - list_h;
    } else {
        int cols = std::max(1, pane.grid_cols);
        int grow = vrow / cols;
        float top = grow * pane.grid_cell_h;
        float bot = top + pane.grid_cell_h;
        if (top < tab.scroll_y) tab.scroll_y = top;
        else if (bot > tab.scroll_y + list_h) tab.scroll_y = bot - list_h;
    }
    tab.scroll_y = std::clamp(tab.scroll_y, 0.0f, tab.max_scroll_y);
}

// ============================================================================
// 内联输入框管理
// ============================================================================

void CppepApp::begin_inline_edit(InlineEditMode mode, const std::wstring& initial_text, const D2D1_RECT_F& dip_rect) {
    edit_mode_ = mode;
    edit_dip_rect_ = dip_rect;
    edit_pane_idx_ = active_pane_;
    SetWindowTextW(edit_hwnd_, initial_text.c_str());
    position_inline_edit();
    ShowWindow(edit_hwnd_, SW_SHOW);
    SetFocus(edit_hwnd_);
    SendMessageW(edit_hwnd_, EM_SETSEL, 0, -1);
    invalidate();
}

void CppepApp::position_inline_edit() {
    if (edit_mode_ == InlineEditMode::None || !edit_hwnd_) return;
    MoveWindow(edit_hwnd_,
               to_px(edit_dip_rect_.left + 6.0f),
               to_px(edit_dip_rect_.top + 5.0f),
               std::max(20, to_px(edit_dip_rect_.right - edit_dip_rect_.left - 12.0f)),
               std::max(18, to_px(edit_dip_rect_.bottom - edit_dip_rect_.top - 10.0f)),
               TRUE);
}

void CppepApp::commit_inline_edit() {
    if (edit_mode_ == InlineEditMode::None) return;
    int len = GetWindowTextLengthW(edit_hwnd_);
    std::wstring text(static_cast<size_t>(len), L'\0');
    if (len > 0) GetWindowTextW(edit_hwnd_, text.data(), len + 1);

    InlineEditMode mode = edit_mode_;
    std::wstring target = edit_target_path_;
    int pidx = edit_pane_idx_;
    cancel_inline_edit();

    if (mode == InlineEditMode::AddressBar) {
        if (!text.empty()) {
            std::wstring p = normalize_path(text);
            if (path_is_directory(p)) {
                navigate_pane(pidx, p, true, true);
            } else if (path_exists(p)) {
                navigate_pane(pidx, parent_path(p), true, true);
                open_path_default(hwnd_, p);
            } else {
                show_toast(L"路径不存在: " + p, true);
            }
        }
    } else if (mode == InlineEditMode::Rename) {
        std::wstring new_path, err;
        if (!text.empty()) {
            if (execute_rename(target, text, new_path, err)) {
                invalidate_caches_for_path(target);
                invalidate_caches_for_path(new_path);
                refresh_active_pane();
                show_toast(L"已重命名为 " + text);
            } else {
                show_toast(err, true);
            }
        }
    } else if (mode == InlineEditMode::NewFolder) {
        if (auto* t = panes_[pidx].current()) {
            std::wstring created, err;
            std::wstring nm = text.empty() ? L"新建文件夹" : text;
            if (execute_create_folder(t->path, nm, created, err)) {
                invalidate_caches_for_path(created);
                refresh_active_pane();
                show_toast(L"已创建文件夹 " + path_leaf_name(created));
            } else {
                show_toast(err, true);
            }
        }
    } else if (mode == InlineEditMode::NewFile) {
        if (auto* t = panes_[pidx].current()) {
            std::wstring created, err;
            std::wstring nm = text.empty() ? L"新建文件.txt" : text;
            if (execute_create_file(t->path, nm, created, err)) {
                invalidate_caches_for_path(created);
                refresh_active_pane();
                show_toast(L"已创建文件 " + path_leaf_name(created));
            } else {
                show_toast(err, true);
            }
        }
    } else if (mode == InlineEditMode::SaveWorkspaceName) {
        if (!text.empty()) {
            SavedWorkspace ws;
            ws.name = text;
            for (const auto& t : panes_[pidx].tabs) ws.paths.push_back(t.path);
            if (!ws.paths.empty()) {
                workspaces_.push_back(std::move(ws));
                persist_session();
                show_toast(L"已保存工作区: " + text);
            }
        }
    }
}

void CppepApp::cancel_inline_edit() {
    if (edit_mode_ == InlineEditMode::None) return;
    edit_mode_ = InlineEditMode::None;
    ShowWindow(edit_hwnd_, SW_HIDE);
    SetFocus(hwnd_);
    invalidate();
}

// ============================================================================
// 命中测试与输入交互
// ============================================================================

HitTarget CppepApp::hit_test(float x, float y) const {
    // 浮层优先命中
    if (search_open_) {
        for (auto it = hit_rects_.rbegin(); it != hit_rects_.rend(); ++it) {
            if (it->target.kind == HitKind::SearchHitRow && pt_in_rect(x, y, it->rect)) {
                return it->target;
            }
        }
        return {};
    }
    if (preview_open_) {
        if (pt_in_rect(x, y, preview_close_rect_)) {
            return { HitKind::PreviewClose };
        }
        if (!pt_in_rect(x, y, preview_card_rect_)) {
            return { HitKind::PreviewClose }; // 点击遮罩空白关闭
        }
        return {};
    }

    for (auto it = hit_rects_.rbegin(); it != hit_rects_.rend(); ++it) {
        if (pt_in_rect(x, y, it->rect)) {
            return it->target;
        }
    }

    if (dual_pane_ && pt_in_rect(x, y, divider_rect_)) {
        return { HitKind::PaneDivider };
    }
    return {};
}

void CppepApp::on_mouse_move(float x, float y) {
    if (marquee_pending_ || marquee_active_) {
        float dx = x - marquee_start_x_;
        float dy = y - marquee_start_y_;
        if (!marquee_active_ && dx * dx + dy * dy >= 16.0f) {
            marquee_active_ = true;
            marquee_pending_ = false;
        }
        if (marquee_active_) {
            auto& pane = panes_[marquee_pane_idx_];
            if (auto* t = pane.current()) {
                // 拖到视口上下边缘时自动微幅滚动，方便跨屏框选
                if (y < pane.list_rect.top + 12.0f && t->scroll_y > 0.0f) {
                    t->scroll_y = std::max(0.0f, t->scroll_y - 18.0f);
                } else if (y > pane.list_rect.bottom - 12.0f && t->scroll_y < t->max_scroll_y) {
                    t->scroll_y = std::min(t->max_scroll_y, t->scroll_y + 18.0f);
                }

                // 转换为内容坐标系（考虑 scroll_y 偏移）
                marquee_cur_x_ = std::clamp(x, pane.list_rect.left, pane.list_rect.right);
                marquee_cur_y_ = std::clamp(y, pane.list_rect.top, pane.list_rect.bottom) + t->scroll_y;

                float sel_l = std::min(marquee_start_x_, marquee_cur_x_);
                float sel_r = std::max(marquee_start_x_, marquee_cur_x_);
                float sel_t = std::min(marquee_start_y_, marquee_cur_y_);
                float sel_b = std::max(marquee_start_y_, marquee_cur_y_);

                t->selected_entries = marquee_additive_ ? marquee_base_sel_ : std::unordered_set<uint32_t>{};

                size_t total = t->visible_indices.size();
                if (t->view_mode == ViewMode::Details) {
                    int first = std::max(0, static_cast<int>((sel_t - pane.list_rect.top) / kRowH));
                    int last = std::min(static_cast<int>(total) - 1,
                                        static_cast<int>((sel_b - pane.list_rect.top) / kRowH));
                    for (int vr = first; vr <= last; ++vr) {
                        float ry_t = pane.list_rect.top + static_cast<float>(vr) * kRowH;
                        float ry_b = ry_t + kRowH;
                        if (ry_b >= sel_t && ry_t <= sel_b && sel_r >= pane.list_rect.left) {
                            t->selected_entries.insert(t->visible_indices[vr]);
                            t->focus_visible_row = vr;
                        }
                    }
                } else {
                    int cols = std::max(1, pane.grid_cols);
                    float cell_w = pane.grid_cell_w;
                    float cell_h = pane.grid_cell_h;
                    size_t rows = (total + cols - 1) / cols;
                    int r_first = std::max(0, static_cast<int>((sel_t - pane.list_rect.top - 8.0f) / cell_h));
                    int r_last = std::min(static_cast<int>(rows) - 1,
                                          static_cast<int>((sel_b - pane.list_rect.top - 8.0f) / cell_h));
                    for (int r = r_first; r <= r_last; ++r) {
                        for (int c = 0; c < cols; ++c) {
                            size_t vr = static_cast<size_t>(r) * cols + c;
                            if (vr >= total) break;
                            float cx = pane.list_rect.left + 8.0f + c * cell_w;
                            float cy = pane.list_rect.top + 8.0f + r * cell_h;
                            float card_l = cx + 4.0f, card_t = cy + 4.0f;
                            float card_r = cx + cell_w - 4.0f, card_b = cy + cell_h - 4.0f;
                            if (card_r >= sel_l && card_l <= sel_r && card_b >= sel_t && card_t <= sel_b) {
                                t->selected_entries.insert(t->visible_indices[vr]);
                                t->focus_visible_row = static_cast<int>(vr);
                            }
                        }
                    }
                }
                invalidate();
            }
        }
        return;
    }

    if (dragging_col_ > 0) {
        float delta = x - drag_col_start_x_;
        if (dragging_col_ == 1) col_w_modified_ = std::clamp(drag_col_start_w_ - delta, 96.0f, 280.0f);
        else if (dragging_col_ == 2) col_w_type_ = std::clamp(drag_col_start_w_ - delta, 60.0f, 200.0f);
        else if (dragging_col_ == 3) col_w_size_ = std::clamp(drag_col_start_w_ - delta, 76.0f, 220.0f);
        invalidate();
        return;
    }

    if (pending_file_drag_) {
        float dx = x - drag_start_x_;
        float dy = y - drag_start_y_;
        if (dx * dx + dy * dy >= 36.0f) {
            pending_file_drag_ = false;
            if (auto* t = panes_[drag_pane_idx_].current()) {
                auto paths = t->get_selected_paths();
                if (!paths.empty()) {
                    DWORD eff = start_external_file_drag(paths);
                    if (eff == DROPEFFECT_MOVE) {
                        for (const auto& mp : paths) {
                            invalidate_caches_for_path(mp);
                        }
                        refresh_active_pane();
                    }
                    return;
                }
            }
        }
    }

    if (dragging_split_ && dual_pane_) {
        float avail = std::max(100.0f, client_w_ - kSidebarW);
        split_ratio_ = std::clamp((x - kSidebarW) / avail, 0.25f, 0.75f);
        invalidate();
        return;
    }

    if (dragging_scroll_ && drag_scroll_pane_ >= 0 && drag_scroll_pane_ <= 1) {
        auto& pane = panes_[drag_scroll_pane_];
        if (auto* t = pane.current()) {
            float track_h = std::max(1.0f, pane.scrollbar_rect.bottom - pane.scrollbar_rect.top);
            float view_h = pane.list_rect.bottom - pane.list_rect.top;
            float content_h = view_h + t->max_scroll_y;
            float ratio = std::clamp((y - pane.scrollbar_rect.top - drag_scroll_offset_) / track_h, 0.0f, 1.0f);
            t->scroll_y = std::clamp(ratio * content_h, 0.0f, t->max_scroll_y);
            invalidate();
        }
        return;
    }

    HitTarget h = hit_test(x, y);
    bool changed = (h.kind != hover_target_.kind || h.pane_idx != hover_target_.pane_idx || h.index != hover_target_.index);
    hover_target_ = h;

    if (h.kind == HitKind::PaneDivider || h.kind == HitKind::PaneColDivider) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
    } else if (h.kind == HitKind::BtnBack || h.kind == HitKind::BtnForward || h.kind == HitKind::BtnUp ||
               h.kind == HitKind::BtnRefresh || h.kind == HitKind::BtnNewTab || h.kind == HitKind::BtnToggleDual ||
               h.kind == HitKind::BtnToggleView || h.kind == HitKind::BtnToggleHidden || h.kind == HitKind::BtnToggleTheme ||
               h.kind == HitKind::BtnToggleFolderSizes || h.kind == HitKind::BtnSaveWorkspace ||
               h.kind == HitKind::BtnOpenSearch || h.kind == HitKind::BtnToggleOps || h.kind == HitKind::BtnCancelOp ||
               h.kind == HitKind::BtnVersionMenu ||
               h.kind == HitKind::SidebarTab || h.kind == HitKind::SidebarTabClose || h.kind == HitKind::SidebarQuickLink ||
               h.kind == HitKind::SidebarDrive || h.kind == HitKind::SidebarWorkspace ||
               h.kind == HitKind::BreadcrumbSeg || h.kind == HitKind::PaneHeaderCol || h.kind == HitKind::PaneTreeChevron ||
               h.kind == HitKind::SearchHitRow || h.kind == HitKind::PreviewClose) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
    } else {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }

    // 同步行悬停态
    for (int p = 0; p < (dual_pane_ ? 2 : 1); ++p) {
        if (auto* t = panes_[p].current()) {
            int new_hover = (h.kind == HitKind::PaneRow && h.pane_idx == p) ? h.index : -1;
            if (t->hover_visible_row != new_hover) {
                t->hover_visible_row = new_hover;
                changed = true;
            }
        }
    }

    if (changed) invalidate();
}

void CppepApp::on_lbutton_down(float x, float y, bool double_click, WPARAM mods) {
    // 滚动条拖动检查
    if (!search_open_ && !preview_open_) {
        for (int p = 0; p < (dual_pane_ ? 2 : 1); ++p) {
            auto& pane = panes_[p];
            if (auto* t = pane.current()) {
                if (t->max_scroll_y > 0.0f && pt_in_rect(x, y, pane.scrollbar_rect)) {
                    dragging_scroll_ = true;
                    drag_scroll_pane_ = p;
                    drag_scroll_offset_ = 0.0f;
                    SetCapture(hwnd_);
                    float track_h = std::max(1.0f, pane.scrollbar_rect.bottom - pane.scrollbar_rect.top);
                    float ratio = std::clamp((y - pane.scrollbar_rect.top) / track_h, 0.0f, 1.0f);
                    t->scroll_y = ratio * t->max_scroll_y;
                    invalidate();
                    return;
                }
            }
        }
    }

    HitTarget h = hit_test(x, y);

    if (search_open_) {
        if (h.kind == HitKind::SearchHitRow && h.index >= 0 && h.index < static_cast<int>(search_hits_.size())) {
            const auto hit = search_hits_[h.index];
            cancel_inline_edit();
            search_open_ = false;
            if (hit.is_dir) {
                navigate_pane(active_pane_, hit.full_path, true, true);
            } else {
                navigate_pane(active_pane_, hit.parent_dir, true, true);
                open_path_default(hwnd_, hit.full_path);
            }
            invalidate();
        } else if (!pt_in_rect(x, y, search_card_rect_)) {
            cancel_inline_edit();
            search_open_ = false;
            invalidate();
        }
        return;
    }

    switch (h.kind) {
        case HitKind::PreviewClose:
            close_quick_look();
            break;
        case HitKind::PaneDivider:
            dragging_split_ = true;
            SetCapture(hwnd_);
            break;
        case HitKind::BtnBack:       go_back(active_pane_); break;
        case HitKind::BtnForward:    go_forward(active_pane_); break;
        case HitKind::BtnUp:         go_up(active_pane_); break;
        case HitKind::BtnRefresh:    refresh_active_pane(); break;
        case HitKind::BtnToggleDual: toggle_dual_pane(); break;
        case HitKind::BtnToggleView: toggle_view_mode(); break;
        case HitKind::BtnToggleHidden: toggle_hidden(); break;
        case HitKind::BtnToggleTheme:  toggle_theme(); break;
        case HitKind::BtnToggleFolderSizes: toggle_folder_sizes(); break;
        case HitKind::BtnToggleOps:
            ops_drawer_open_ = !ops_drawer_open_;
            invalidate();
            break;
        case HitKind::BtnCancelOp:
            cancel_active_op();
            break;
        case HitKind::BtnVersionMenu: {
            POINT pt{ to_px(x), to_px(y) };
            ClientToScreen(hwnd_, &pt);
            show_version_menu(pt);
            break;
        }
        case HitKind::BtnNewTab:
            if (auto* t = panes_[active_pane_].current()) {
                open_new_tab(active_pane_, t->path);
            }
            break;
        case HitKind::BtnOpenSearch:
            search_open_ = true;
            compute_layout(client_w_, client_h_);
            begin_inline_edit(InlineEditMode::SearchPalette, search_query_, search_input_rect_);
            if (!search_query_.empty()) async_run_search(search_query_);
            break;
        case HitKind::AddressBar:
            if (auto* t = panes_[active_pane_].current()) {
                begin_inline_edit(InlineEditMode::AddressBar, t->path, addr_bar_rect_);
            }
            break;
        case HitKind::BreadcrumbSeg:
            navigate_pane(active_pane_, h.path, true, true);
            break;
        case HitKind::SidebarTab:
            switch_tab(h.pane_idx, h.index);
            break;
        case HitKind::SidebarTabClose:
            close_tab(h.pane_idx, h.index);
            break;
        case HitKind::SidebarQuickLink:
        case HitKind::SidebarDrive:
            navigate_pane(active_pane_, h.path, true, true);
            break;
        case HitKind::SidebarWorkspace:
            apply_workspace(h.index);
            break;
        case HitKind::BtnSaveWorkspace:
            begin_inline_edit(InlineEditMode::SaveWorkspaceName, L"工作区",
                              mk_rect(14.0f, 52.0f, kSidebarW - 14.0f, 84.0f));
            break;
        case HitKind::PaneColDivider:
            dragging_col_ = h.index;
            drag_col_start_x_ = x;
            drag_col_start_w_ = (h.index == 1) ? col_w_modified_ : (h.index == 2 ? col_w_type_ : col_w_size_);
            SetCapture(hwnd_);
            break;
        case HitKind::PaneTreeChevron:
            active_pane_ = h.pane_idx;
            toggle_tree_expand(h.pane_idx, h.index);
            break;
        case HitKind::PaneHeaderCol: {
            active_pane_ = h.pane_idx;
            if (auto* t = panes_[h.pane_idx].current()) {
                auto col = static_cast<SortColumn>(h.index);
                if (t->sort_spec.column == col) {
                    t->sort_spec.ascending = !t->sort_spec.ascending;
                } else {
                    t->sort_spec.column = col;
                    t->sort_spec.ascending = (col != SortColumn::Modified && col != SortColumn::Size);
                }
                async_sort_tab(h.pane_idx, t->id);
            }
            break;
        }
        case HitKind::PaneRow: {
            active_pane_ = h.pane_idx;
            auto* t = panes_[h.pane_idx].current();
            if (!t) break;
            if (mods & MK_SHIFT) {
                t->select_range_visible(h.index);
            } else if (mods & MK_CONTROL) {
                t->toggle_select_visible(h.index);
            } else {
                t->select_single_visible(h.index);
            }
            if (double_click) {
                pending_file_drag_ = false;
                trigger_open_focused();
            } else if (!(mods & (MK_SHIFT | MK_CONTROL)) && t->view_mode == ViewMode::Details &&
                       x > panes_[h.pane_idx].col_x_modified + 16.0f &&
                       t->selected_entries.size() <= 1) {
                // 在详情视图右侧列空白处按住拖动时直接发起框选（轻点则正常选中该行，手感对齐 Explorer）
                pending_file_drag_ = false;
                marquee_pending_ = true;
                marquee_active_ = false;
                marquee_pane_idx_ = h.pane_idx;
                marquee_additive_ = false;
                marquee_base_sel_.clear();
                marquee_start_x_ = x;
                marquee_start_y_ = y + t->scroll_y;
                marquee_cur_x_ = x;
                marquee_cur_y_ = y + t->scroll_y;
                SetCapture(hwnd_);
            } else {
                pending_file_drag_ = true;
                drag_start_x_ = x;
                drag_start_y_ = y;
                drag_pane_idx_ = h.pane_idx;
                if (preview_open_) refresh_quick_look_for_focus();
            }
            invalidate();
            break;
        }
        case HitKind::PaneEmpty: {
            active_pane_ = h.pane_idx;
            if (auto* t = panes_[h.pane_idx].current()) {
                bool additive = (mods & (MK_CONTROL | MK_SHIFT)) != 0;
                marquee_pending_ = true;
                marquee_active_ = false;
                marquee_pane_idx_ = h.pane_idx;
                marquee_additive_ = additive;
                marquee_base_sel_ = additive ? t->selected_entries : std::unordered_set<uint32_t>{};
                marquee_start_x_ = x;
                marquee_start_y_ = y + t->scroll_y;
                marquee_cur_x_ = x;
                marquee_cur_y_ = y + t->scroll_y;
                if (!additive) t->select_single_visible(-1);
                SetCapture(hwnd_);
                invalidate();
            }
            break;
        }
        default:
            break;
    }
}

void CppepApp::on_lbutton_up(float, float) {
    pending_file_drag_ = false;
    if (marquee_pending_ || marquee_active_) {
        marquee_pending_ = false;
        marquee_active_ = false;
        marquee_base_sel_.clear();
        ReleaseCapture();
        invalidate();
    }
    if (dragging_col_ > 0) {
        dragging_col_ = -1;
        ReleaseCapture();
        persist_session();
    }
    if (dragging_split_) {
        dragging_split_ = false;
        ReleaseCapture();
    }
    if (dragging_scroll_) {
        dragging_scroll_ = false;
        drag_scroll_pane_ = -1;
        ReleaseCapture();
    }
}

void CppepApp::on_rbutton_up(float x, float y) {
    HitTarget h = hit_test(x, y);
    if (search_open_) {
        if (h.kind == HitKind::SearchHitRow && h.index >= 0 && h.index < static_cast<int>(search_hits_.size())) {
            search_selected_ = h.index;
            POINT pt{ to_px(x), to_px(y) };
            ClientToScreen(hwnd_, &pt);
            show_search_hit_menu(pt, h.index);
            invalidate();
        }
        return;
    }
    if (h.kind == HitKind::PaneRow || h.kind == HitKind::PaneEmpty) {
        active_pane_ = h.pane_idx;
        int clicked_vrow = (h.kind == HitKind::PaneRow) ? h.index : -1;
        if (auto* t = panes_[active_pane_].current()) {
            if (clicked_vrow >= 0 && clicked_vrow < static_cast<int>(t->visible_indices.size())) {
                uint32_t entry_idx = t->visible_indices[clicked_vrow];
                if (t->selected_entries.find(entry_idx) == t->selected_entries.end()) {
                    t->select_single_visible(clicked_vrow);
                }
            }
        }
        POINT pt{ to_px(x), to_px(y) };
        ClientToScreen(hwnd_, &pt);
        show_context_menu(pt, active_pane_, clicked_vrow);
        invalidate();
    }
}

void CppepApp::on_mbutton_up(float x, float y) {
    HitTarget h = hit_test(x, y);
    if (h.kind == HitKind::SidebarTab) {
        close_tab(h.pane_idx, h.index);
    } else if (h.kind == HitKind::PaneRow) {
        auto* t = panes_[h.pane_idx].current();
        if (t && h.index >= 0 && h.index < static_cast<int>(t->visible_indices.size())) {
            const auto& e = t->entries[t->visible_indices[h.index]];
            if (e.is_dir) {
                open_new_tab(h.pane_idx, join_path(t->path, e.name));
            }
        }
    }
}

void CppepApp::on_mouse_wheel(float x, float y, int delta, WPARAM mods) {
    if (preview_open_) {
        preview_scroll_y_ = std::max(0.0f, preview_scroll_y_ - (delta / 120.0f) * 60.0f);
        invalidate();
        return;
    }
    if (search_open_) return;

    int target_pane = active_pane_;
    if (dual_pane_ && pt_in_rect(x, y, panes_[1].rect)) target_pane = 1;
    else if (pt_in_rect(x, y, panes_[0].rect)) target_pane = 0;

    if (auto* t = panes_[target_pane].current()) {
        // Ctrl + 滚轮：动态缩放网格视图缩略图尺寸（96px ~ 256px）
        if ((mods & MK_CONTROL) && t->view_mode == ViewMode::Grid) {
            float step = (delta > 0) ? 18.0f : -18.0f;
            grid_card_target_w_ = std::clamp(grid_card_target_w_ + step, 96.0f, 256.0f);
            invalidate();
            return;
        }
        float step = (t->view_mode == ViewMode::Details) ? (kRowH * 3.0f) : 110.0f;
        t->scroll_y = std::clamp(t->scroll_y - (delta / 120.0f) * step, 0.0f, t->max_scroll_y);
        invalidate();
    }
}

void CppepApp::on_key_down(WPARAM vk) {
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;

    // 浮层快捷键
    if (vk == VK_ESCAPE) {
        if (preview_open_) { close_quick_look(); return; }
        if (search_open_) { cancel_inline_edit(); search_open_ = false; invalidate(); return; }
        if (ops_drawer_open_) { ops_drawer_open_ = false; invalidate(); return; }
    }

    if (ctrl && vk == 'K') {
        search_open_ = true;
        compute_layout(client_w_, client_h_);
        begin_inline_edit(InlineEditMode::SearchPalette, search_query_, search_input_rect_);
        return;
    }
    if (ctrl && vk == 'L') {
        if (auto* t = panes_[active_pane_].current()) {
            begin_inline_edit(InlineEditMode::AddressBar, t->path, addr_bar_rect_);
        }
        return;
    }
    if (ctrl && vk == 'F') {
        if (auto* t = panes_[active_pane_].current()) {
            D2D1_RECT_F fr = mk_rect(client_w_ - 340.0f, 8.0f, client_w_ - 170.0f, 40.0f);
            begin_inline_edit(InlineEditMode::FilterBar, t->filter_text, fr);
        }
        return;
    }
    if (ctrl && vk == 'T') {
        if (auto* t = panes_[active_pane_].current()) open_new_tab(active_pane_, t->path);
        return;
    }
    if (ctrl && vk == 'W') {
        close_tab(active_pane_, panes_[active_pane_].active_tab);
        return;
    }
    if (ctrl && vk == 'H') {
        toggle_hidden();
        return;
    }
    if (ctrl && shift && vk == 'D') {
        toggle_dual_pane();
        return;
    }
    if (ctrl && shift && vk == 'L') {
        toggle_theme();
        return;
    }
    if (ctrl && shift && vk == 'S') {
        toggle_folder_sizes();
        return;
    }
    if (ctrl && shift && vk == 'B') {
        begin_inline_edit(InlineEditMode::SaveWorkspaceName, L"工作区",
                          mk_rect(14.0f, 52.0f, kSidebarW - 14.0f, 84.0f));
        return;
    }
    if (ctrl && shift && vk == 'N') {
        D2D1_RECT_F r = mk_rect(kSidebarW + 40.0f, kToolbarH + 50.0f, kSidebarW + 340.0f, kToolbarH + 84.0f);
        begin_inline_edit(InlineEditMode::NewFolder, L"新建文件夹", r);
        return;
    }
    if (ctrl && vk == 'C') { handle_clipboard_copy(false); return; }
    if (ctrl && vk == 'X') { handle_clipboard_copy(true); return; }
    if (ctrl && vk == 'V') { handle_clipboard_paste(); return; }
    if (ctrl && vk == 'A') {
        if (auto* t = panes_[active_pane_].current()) {
            t->selected_entries.clear();
            for (uint32_t idx : t->visible_indices) t->selected_entries.insert(idx);
            invalidate();
        }
        return;
    }

    if (vk == VK_F5) { refresh_active_pane(); return; }
    if (vk == VK_F2) {
        if (auto* t = panes_[active_pane_].current()) {
            int idx = t->focused_entry_idx();
            if (idx >= 0 && idx < static_cast<int>(t->entries.size())) {
                edit_target_path_ = join_path(t->path, t->entries[idx].name);
                D2D1_RECT_F r = mk_rect(panes_[active_pane_].rect.left + 40.0f, kToolbarH + 40.0f,
                                        panes_[active_pane_].rect.left + 380.0f, kToolbarH + 74.0f);
                begin_inline_edit(InlineEditMode::Rename, t->entries[idx].name, r);
            }
        }
        return;
    }
    if (vk == VK_DELETE) {
        if (auto* t = panes_[active_pane_].current()) {
            auto paths = t->get_selected_paths();
            if (!paths.empty()) {
                if (shift) {
                    int rc = MessageBoxW(hwnd_, L"确定要永久删除选中项目吗？此操作无法撤销。", L"永久删除",
                                         MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                    if (rc == IDYES) start_delete_op(paths, false);
                } else {
                    start_delete_op(paths, true);
                }
            }
        }
        return;
    }
    if (vk == VK_SPACE) {
        if (preview_open_) {
            close_quick_look();
        } else if (auto* t = panes_[active_pane_].current()) {
            int idx = t->focused_entry_idx();
            if (idx >= 0 && idx < static_cast<int>(t->entries.size())) {
                open_quick_look(entry_full_path(t->path, t->entries[idx]));
            }
        }
        return;
    }
    if (vk == VK_BACK) { go_up(active_pane_); return; }
    if (alt && vk == VK_LEFT) { go_back(active_pane_); return; }
    if (alt && vk == VK_RIGHT) { go_forward(active_pane_); return; }
    if (alt && vk == VK_UP) { go_up(active_pane_); return; }
    if (alt && vk == VK_RETURN) {
        if (auto* t = panes_[active_pane_].current()) {
            int idx = t->focused_entry_idx();
            std::wstring p = (idx >= 0 && idx < static_cast<int>(t->entries.size()))
                                 ? entry_full_path(t->path, t->entries[idx])
                                 : t->path;
            open_properties_dialog(hwnd_, p);
        }
        return;
    }
    if (vk == VK_RETURN) { trigger_open_focused(); return; }
    if (vk == VK_TAB && dual_pane_) {
        active_pane_ = 1 - active_pane_;
        invalidate();
        return;
    }

    // 方向键导航（详情视图中 → / ← 可原地展开/折叠子文件夹）
    auto* t = panes_[active_pane_].current();
    if (!t || t->visible_indices.empty()) return;
    if (t->view_mode == ViewMode::Details && (vk == VK_RIGHT || vk == VK_LEFT) && !alt) {
        int cur = t->focus_visible_row;
        if (cur >= 0 && cur < static_cast<int>(t->visible_indices.size())) {
            const auto& fe = t->entries[t->visible_indices[cur]];
            if (fe.is_dir && ((vk == VK_RIGHT && !fe.tree_expanded) || (vk == VK_LEFT && fe.tree_expanded))) {
                toggle_tree_expand(active_pane_, cur);
                return;
            }
        }
    }
    int count = static_cast<int>(t->visible_indices.size());
    int step = 0;
    if (vk == VK_DOWN) step = (t->view_mode == ViewMode::Grid) ? panes_[active_pane_].grid_cols : 1;
    else if (vk == VK_UP) step = (t->view_mode == ViewMode::Grid) ? -panes_[active_pane_].grid_cols : -1;
    else if (vk == VK_RIGHT && t->view_mode == ViewMode::Grid) step = 1;
    else if (vk == VK_LEFT && t->view_mode == ViewMode::Grid) step = -1;
    else if (vk == VK_HOME) step = -count;
    else if (vk == VK_END) step = count;
    else if (vk == VK_NEXT) step = 15;
    else if (vk == VK_PRIOR) step = -15;

    if (step != 0) {
        int cur = (t->focus_visible_row < 0) ? 0 : t->focus_visible_row;
        int next = std::clamp(cur + step, 0, count - 1);
        if (shift) t->select_range_visible(next);
        else t->select_single_visible(next);
        ensure_row_visible(panes_[active_pane_], *t, next);
        if (preview_open_) refresh_quick_look_for_focus();
        invalidate();
    }
}

void CppepApp::show_version_menu(const POINT& screen_pt) {
    std::wstring ver = app_version_wide();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, (L"当前版本: " + ver).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_OPEN_REPO, L"打开 GitHub 项目主页");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_RELEASES, L"检查更新 / Releases 页面");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_COPY_VERSION, L"复制版本号");

    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case CMD_OPEN_REPO:
            ShellExecuteW(hwnd_, L"open", L"https://github.com/jjoji9600-lang/cppep", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case CMD_OPEN_RELEASES:
            ShellExecuteW(hwnd_, L"open", L"https://github.com/jjoji9600-lang/cppep/releases", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case CMD_COPY_VERSION:
            clipboard_set_text(hwnd_, ver);
            show_toast(L"已复制版本号: " + ver);
            break;
        default:
            break;
    }
}

void CppepApp::show_search_hit_menu(const POINT& screen_pt, int hit_idx) {
    if (hit_idx < 0 || hit_idx >= static_cast<int>(search_hits_.size())) return;
    const SearchHit hit = search_hits_[hit_idx];

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_OPEN, L"打开");
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_OPEN_PARENT, L"打开所在文件夹");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_COPY_FULL_PATH, L"复制完整路径");
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_COPY_DIR_PATH, L"复制文件所在路径");
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_COPY_FILE, hit.is_dir ? L"复制文件夹" : L"复制文件");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_REVEAL, L"在系统资源管理器中定位");
    AppendMenuW(menu, MF_STRING, CMD_SEARCH_PROPS, L"属性");

    // 暂时不让 Edit 失去焦点导致状态混乱；命令执行完仍保留搜索结果便于继续复制
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case CMD_SEARCH_OPEN:
            cancel_inline_edit();
            search_open_ = false;
            if (hit.is_dir) {
                navigate_pane(active_pane_, hit.full_path, true, true);
            } else {
                navigate_pane(active_pane_, hit.parent_dir, true, true);
                open_path_default(hwnd_, hit.full_path);
            }
            break;
        case CMD_SEARCH_OPEN_PARENT:
            cancel_inline_edit();
            search_open_ = false;
            pending_select_name_ = hit.name;
            navigate_pane(active_pane_, hit.parent_dir, true, true);
            break;
        case CMD_SEARCH_COPY_FULL_PATH:
            clipboard_set_text(hwnd_, hit.full_path);
            show_toast(L"已复制完整路径");
            break;
        case CMD_SEARCH_COPY_DIR_PATH:
            clipboard_set_text(hwnd_, hit.parent_dir);
            show_toast(L"已复制文件所在路径");
            break;
        case CMD_SEARCH_COPY_FILE:
            clipboard_set_files(hwnd_, { hit.full_path }, false);
            show_toast(hit.is_dir ? L"已复制文件夹" : L"已复制文件");
            break;
        case CMD_SEARCH_REVEAL:
            reveal_in_windows_explorer(hit.full_path);
            break;
        case CMD_SEARCH_PROPS:
            open_properties_dialog(hwnd_, hit.full_path);
            break;
        default:
            break;
    }
    if (search_open_ && edit_hwnd_) {
        SetFocus(edit_hwnd_);
    }
}

void CppepApp::show_context_menu(const POINT& screen_pt, int pane_idx, int clicked_vrow) {
    auto* t = panes_[pane_idx].current();
    if (!t) return;

    HMENU menu = CreatePopupMenu();
    bool has_sel = !t->selected_entries.empty();
    int focus_idx = t->focused_entry_idx();
    bool focus_is_dir = (focus_idx >= 0 && focus_idx < static_cast<int>(t->entries.size()) && t->entries[focus_idx].is_dir);

    if (clicked_vrow >= 0 && has_sel) {
        AppendMenuW(menu, MF_STRING, CMD_OPEN, L"打开\tEnter");
        if (focus_is_dir) {
            AppendMenuW(menu, MF_STRING, CMD_OPEN_NEW_TAB, L"在新标签页中打开");
            if (dual_pane_) {
                AppendMenuW(menu, MF_STRING, CMD_OPEN_OTHER_PANE, L"在另一栏中打开");
            }
        }
        AppendMenuW(menu, MF_STRING, CMD_QUICK_LOOK, L"快速预览\tSpace");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_COPY, L"复制\tCtrl+C");
        AppendMenuW(menu, MF_STRING, CMD_CUT, L"剪切\tCtrl+X");
        AppendMenuW(menu, MF_STRING, CMD_COPY_PATH, L"复制完整路径");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_RENAME, L"重命名\tF2");
        AppendMenuW(menu, MF_STRING, CMD_DELETE_RECYCLE, L"移至回收站\tDelete");
        AppendMenuW(menu, MF_STRING, CMD_DELETE_PERM, L"永久删除\tShift+Del");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_REVEAL, L"在系统资源管理器中定位");
        AppendMenuW(menu, MF_STRING, CMD_SHELL_MENU_ISOLATED, L"系统右键菜单 (隔离进程)...");
        AppendMenuW(menu, MF_STRING, CMD_PROPERTIES, L"属性\tAlt+Enter");
    } else {
        AppendMenuW(menu, MF_STRING, CMD_SELECT_ALL, L"全选\tCtrl+A");
        AppendMenuW(menu, MF_STRING, CMD_REFRESH, L"刷新\tF5");
        AppendMenuW(menu, MF_STRING, CMD_PASTE, L"粘贴\tCtrl+V");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_NEW_FOLDER, L"新建文件夹\tCtrl+Shift+N");
        AppendMenuW(menu, MF_STRING, CMD_NEW_FILE, L"新建文本文件");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, CMD_TERMINAL, L"在此处打开终端");
        AppendMenuW(menu, MF_STRING, CMD_TERMINAL_ADMIN, L"在此处打开终端 (管理员)");
        if (!is_process_elevated()) {
            AppendMenuW(menu, MF_STRING, CMD_RESTART_ADMIN, L"以管理员身份重启 cppep");
        }
        AppendMenuW(menu, MF_STRING, CMD_PROPERTIES, L"文件夹属性\tAlt+Enter");
    }

    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    auto sel_paths = t->get_selected_paths();
    // 确定「属性」目标：右键选中项时看该项，空白处右键时看当前文件夹
    std::wstring focus_path = (clicked_vrow >= 0 && focus_idx >= 0 && focus_idx < static_cast<int>(t->entries.size()))
                                  ? entry_full_path(t->path, t->entries[focus_idx])
                                  : t->path;

    switch (cmd) {
        case CMD_OPEN: trigger_open_focused(); break;
        case CMD_OPEN_NEW_TAB: open_new_tab(pane_idx, focus_path); break;
        case CMD_OPEN_OTHER_PANE: navigate_pane(1 - pane_idx, focus_path, true, true); break;
        case CMD_QUICK_LOOK: open_quick_look(focus_path); break;
        case CMD_COPY: handle_clipboard_copy(false); break;
        case CMD_CUT: handle_clipboard_copy(true); break;
        case CMD_PASTE: handle_clipboard_paste(); break;
        case CMD_COPY_PATH:
            clipboard_set_text(hwnd_, focus_path);
            show_toast(L"已复制路径");
            break;
        case CMD_NEW_FOLDER:
            begin_inline_edit(InlineEditMode::NewFolder, L"新建文件夹",
                              mk_rect(kSidebarW + 40.0f, kToolbarH + 50.0f, kSidebarW + 340.0f, kToolbarH + 84.0f));
            break;
        case CMD_NEW_FILE:
            begin_inline_edit(InlineEditMode::NewFile, L"新建文件.txt",
                              mk_rect(kSidebarW + 40.0f, kToolbarH + 50.0f, kSidebarW + 340.0f, kToolbarH + 84.0f));
            break;
        case CMD_RENAME:
            if (focus_idx >= 0) {
                edit_target_path_ = focus_path;
                begin_inline_edit(InlineEditMode::Rename, t->entries[focus_idx].name,
                                  mk_rect(panes_[pane_idx].rect.left + 40.0f, kToolbarH + 40.0f,
                                          panes_[pane_idx].rect.left + 380.0f, kToolbarH + 74.0f));
            }
            break;
        case CMD_DELETE_RECYCLE: start_delete_op(sel_paths, true); break;
        case CMD_DELETE_PERM:
            if (MessageBoxW(hwnd_, L"确定要永久删除选中项目吗？", L"永久删除", MB_YESNO | MB_ICONWARNING) == IDYES) {
                start_delete_op(sel_paths, false);
            }
            break;
        case CMD_TERMINAL: open_in_terminal(t->path, false); break;
        case CMD_TERMINAL_ADMIN: open_in_terminal(t->path, true); break;
        case CMD_RESTART_ADMIN: {
            wchar_t self_exe[MAX_PATH] = {};
            if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH)) {
                std::wstring arg = L"\"" + t->path + L"\"";
                HINSTANCE h = ShellExecuteW(hwnd_, L"runas", self_exe, arg.c_str(), t->path.c_str(), SW_SHOWNORMAL);
                if (reinterpret_cast<uintptr_t>(h) > 32) {
                    PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                }
            }
            break;
        }
        case CMD_REVEAL: reveal_in_windows_explorer(focus_path); break;
        case CMD_SHELL_MENU_ISOLATED:
            if (!launch_isolated_shell_menu(screen_pt, sel_paths.empty() ? std::vector<std::wstring>{ focus_path } : sel_paths)) {
                show_toast(L"未找到隔离宿主 cppep_shell_host.exe", true);
            }
            break;
        case CMD_PROPERTIES: open_properties_dialog(hwnd_, focus_path); break;
        case CMD_REFRESH: refresh_active_pane(); break;
        case CMD_SELECT_ALL:
            t->selected_entries.clear();
            for (uint32_t idx : t->visible_indices) t->selected_entries.insert(idx);
            break;
        default: break;
    }
}

void CppepApp::show_toast(const std::wstring& msg, bool is_error) {
    toast_text_ = msg;
    toast_is_error_ = is_error;
    toast_expire_tick_ = GetTickCount64() + 2600;
    SetTimer(hwnd_, kToastTimerId, 2650, nullptr);
    invalidate();
}

// ============================================================================
// 布局计算
// ============================================================================

void CppepApp::compute_layout(float w, float h) {
    float main_x = kSidebarW;
    float main_w = std::max(100.0f, w - kSidebarW);
    float main_y = kToolbarH;
    float main_h = std::max(100.0f, h - kToolbarH - kStatusH);

    if (dual_pane_) {
        float left_w = std::floor(main_w * split_ratio_);
        panes_[0].rect = mk_rect(main_x, main_y, main_x + left_w - 2.0f, main_y + main_h);
        divider_rect_ = mk_rect(main_x + left_w - 3.0f, main_y, main_x + left_w + 3.0f, main_y + main_h);
        panes_[1].rect = mk_rect(main_x + left_w + 2.0f, main_y, main_x + main_w, main_y + main_h);
    } else {
        panes_[0].rect = mk_rect(main_x, main_y, main_x + main_w, main_y + main_h);
        panes_[1].rect = mk_rect(0, 0, 0, 0);
        divider_rect_ = mk_rect(0, 0, 0, 0);
    }

    // 搜索面板居中尺寸
    float sw = std::min(680.0f, w - 80.0f);
    float sh = std::min(460.0f, h - 100.0f);
    float sx = (w - sw) * 0.5f;
    float sy = std::max(60.0f, (h - sh) * 0.35f);
    search_card_rect_ = mk_rect(sx, sy, sx + sw, sy + sh);
    search_input_rect_ = mk_rect(sx + 16.0f, sy + 14.0f, sx + sw - 16.0f, sy + 52.0f);

    // Quick Look 卡片居中尺寸
    float pw = std::min(880.0f, w - 96.0f);
    float ph = std::min(600.0f, h - 96.0f);
    float px = (w - pw) * 0.5f;
    float py = (h - ph) * 0.5f;
    preview_card_rect_ = mk_rect(px, py, px + pw, py + ph);
    preview_close_rect_ = mk_rect(px + pw - 42.0f, py + 12.0f, px + pw - 12.0f, py + 42.0f);
}

// ============================================================================
// Direct2D 渲染管线
// ============================================================================

void CppepApp::render() {
    if (!ensure_render_target()) return;

    float w = client_w_;
    float h = client_h_;
    compute_layout(w, h);
    hit_rects_.clear();

    rt_->BeginDraw();
    rt_->Clear(theme_.bg_window);

    render_sidebar(h);
    render_toolbar(w);

    render_pane(panes_[0], 0);
    if (dual_pane_) {
        // 中间分割线
        rt_->FillRectangle(mk_rect(divider_rect_.left + 2.0f, divider_rect_.top,
                                   divider_rect_.left + 3.0f, divider_rect_.bottom),
                           brush(theme_.border));
        render_pane(panes_[1], 1);
    }

    render_status_bar(w, h);
    if (ops_drawer_open_ && !op_tasks_.empty()) {
        render_ops_drawer(w, h);
    }
    if (preview_open_) {
        render_quick_look(w, h);
    }
    if (search_open_) {
        render_search_palette(w, h);
    }
    if (!toast_text_.empty()) {
        render_toast(w, h);
    }

    HRESULT hr = rt_->EndDraw();
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        discard_render_target();
    }
}

void CppepApp::draw_text_line(const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
                             const D2D1_COLOR_F& col, DWRITE_TEXT_ALIGNMENT halign) {
    if (!fmt || txt.empty() || r.right <= r.left || r.bottom <= r.top) return;
    fmt->SetTextAlignment(halign);
    rt_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), fmt, r, brush(col),
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void CppepApp::draw_category_icon(FileCategory cat, float x, float y, float sz) {
    D2D1_COLOR_F col = theme_.cat_color(cat);
    if (cat == FileCategory::Folder) {
        // 简约几何文件夹图标
        rt_->FillRoundedRectangle(mk_rrect(x, y + sz * 0.14f, x + sz * 0.44f, y + sz * 0.42f, 2.0f), brush(col));
        rt_->FillRoundedRectangle(mk_rrect(x, y + sz * 0.28f, x + sz, y + sz * 0.90f, 3.0f), brush(col));
        // 内部高光线条
        rt_->FillRoundedRectangle(mk_rrect(x + 2.0f, y + sz * 0.44f, x + sz - 2.0f, y + sz * 0.86f, 2.0f),
                                  brush(D2D1_COLOR_F{ 1.0f, 1.0f, 1.0f, 0.10f }));
    } else {
        // 圆角文档底卡 + 类别色条
        D2D1_COLOR_F bg = col;
        bg.a = theme_.dark ? 0.18f : 0.14f;
        rt_->FillRoundedRectangle(mk_rrect(x + 1.5f, y + 1.0f, x + sz - 1.5f, y + sz - 1.0f, 3.0f), brush(bg));
        rt_->DrawRoundedRectangle(mk_rrect(x + 1.5f, y + 1.0f, x + sz - 1.5f, y + sz - 1.0f, 3.0f), brush(col), 1.2f);
        // 底部色标
        float bar_y = y + sz * 0.62f;
        rt_->FillRoundedRectangle(mk_rrect(x + 4.0f, bar_y, x + sz - 4.0f, bar_y + 2.5f, 1.2f), brush(col));
    }
}

void CppepApp::draw_quick_icon(int kind, float x, float y, float sz, const D2D1_COLOR_F& col) {
    float cx = x + sz * 0.5f;
    float cy = y + sz * 0.5f;
    switch (kind) {
        case 0: // 主目录
            rt_->DrawLine(D2D1_POINT_2F{ x + 2, cy }, D2D1_POINT_2F{ cx, y + 2 }, brush(col), 1.4f);
            rt_->DrawLine(D2D1_POINT_2F{ cx, y + 2 }, D2D1_POINT_2F{ x + sz - 2, cy }, brush(col), 1.4f);
            rt_->DrawRectangle(mk_rect(x + 4, cy, x + sz - 4, y + sz - 2), brush(col), 1.3f);
            break;
        case 1: // 桌面
            rt_->DrawRoundedRectangle(mk_rrect(x + 1, y + 2, x + sz - 1, y + sz - 4, 2.0f), brush(col), 1.3f);
            rt_->DrawLine(D2D1_POINT_2F{ cx - 4, y + sz - 1.5f }, D2D1_POINT_2F{ cx + 4, y + sz - 1.5f }, brush(col), 1.5f);
            break;
        case 2: // 文档
            rt_->DrawRoundedRectangle(mk_rrect(x + 2.5f, y + 1.5f, x + sz - 2.5f, y + sz - 1.5f, 2.0f), brush(col), 1.3f);
            rt_->DrawLine(D2D1_POINT_2F{ x + 5, y + 6 }, D2D1_POINT_2F{ x + sz - 5, y + 6 }, brush(col), 1.1f);
            rt_->DrawLine(D2D1_POINT_2F{ x + 5, y + 9.5f }, D2D1_POINT_2F{ x + sz - 5, y + 9.5f }, brush(col), 1.1f);
            break;
        case 3: // 下载
            rt_->DrawLine(D2D1_POINT_2F{ cx, y + 2 }, D2D1_POINT_2F{ cx, y + sz - 5 }, brush(col), 1.4f);
            rt_->DrawLine(D2D1_POINT_2F{ cx - 4, y + sz - 8 }, D2D1_POINT_2F{ cx, y + sz - 4 }, brush(col), 1.4f);
            rt_->DrawLine(D2D1_POINT_2F{ cx + 4, y + sz - 8 }, D2D1_POINT_2F{ cx, y + sz - 4 }, brush(col), 1.4f);
            rt_->DrawLine(D2D1_POINT_2F{ x + 2, y + sz - 1.5f }, D2D1_POINT_2F{ x + sz - 2, y + sz - 1.5f }, brush(col), 1.4f);
            break;
        default: // 图片
            rt_->DrawRoundedRectangle(mk_rrect(x + 1.5f, y + 2.5f, x + sz - 1.5f, y + sz - 2.5f, 2.0f), brush(col), 1.3f);
            rt_->FillEllipse(D2D1_ELLIPSE{ D2D1_POINT_2F{ x + 5.5f, y + 6.5f }, 1.5f, 1.5f }, brush(col));
            rt_->DrawLine(D2D1_POINT_2F{ x + 3, y + sz - 4 }, D2D1_POINT_2F{ cx + 1, y + sz * 0.52f }, brush(col), 1.2f);
            rt_->DrawLine(D2D1_POINT_2F{ cx + 1, y + sz * 0.52f }, D2D1_POINT_2F{ x + sz - 3, y + sz - 4 }, brush(col), 1.2f);
            break;
    }
}

void CppepApp::draw_toolbar_glyph(HitKind kind, float cx, float cy, const D2D1_COLOR_F& col) {
    switch (kind) {
        case HitKind::BtnBack:
            rt_->DrawLine(D2D1_POINT_2F{ cx + 5, cy }, D2D1_POINT_2F{ cx - 5, cy }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx - 5, cy }, D2D1_POINT_2F{ cx - 0.5f, cy - 4.5f }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx - 5, cy }, D2D1_POINT_2F{ cx - 0.5f, cy + 4.5f }, brush(col), 1.6f);
            break;
        case HitKind::BtnForward:
            rt_->DrawLine(D2D1_POINT_2F{ cx - 5, cy }, D2D1_POINT_2F{ cx + 5, cy }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx + 5, cy }, D2D1_POINT_2F{ cx + 0.5f, cy - 4.5f }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx + 5, cy }, D2D1_POINT_2F{ cx + 0.5f, cy + 4.5f }, brush(col), 1.6f);
            break;
        case HitKind::BtnUp:
            rt_->DrawLine(D2D1_POINT_2F{ cx, cy + 5 }, D2D1_POINT_2F{ cx, cy - 5 }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx, cy - 5 }, D2D1_POINT_2F{ cx - 4.5f, cy - 0.5f }, brush(col), 1.6f);
            rt_->DrawLine(D2D1_POINT_2F{ cx, cy - 5 }, D2D1_POINT_2F{ cx + 4.5f, cy - 0.5f }, brush(col), 1.6f);
            break;
        case HitKind::BtnRefresh:
            rt_->DrawEllipse(D2D1_ELLIPSE{ D2D1_POINT_2F{ cx, cy }, 5.5f, 5.5f }, brush(col), 1.5f);
            rt_->FillRectangle(mk_rect(cx, cy - 7, cx + 7, cy - 1), brush(theme_.bg_toolbar));
            rt_->DrawLine(D2D1_POINT_2F{ cx + 3.5f, cy - 4.5f }, D2D1_POINT_2F{ cx + 6.5f, cy - 1.5f }, brush(col), 1.5f);
            break;
        default:
            break;
    }
}

void CppepApp::render_sidebar(float h) {
    rt_->FillRectangle(mk_rect(0, 0, kSidebarW, h - kStatusH), brush(theme_.bg_sidebar));
    rt_->DrawLine(D2D1_POINT_2F{ kSidebarW, 0 }, D2D1_POINT_2F{ kSidebarW, h - kStatusH }, brush(theme_.border), 1.0f);

    // 顶部 cppep 品牌徽标（深蓝圆角底座 + 文件夹轮廓 + 极速闪电）
    rt_->FillRoundedRectangle(mk_rrect(14, 12, 36, 34, 6.0f), brush(hex_color(0x1E293B)));
    rt_->DrawRoundedRectangle(mk_rrect(14, 12, 36, 34, 6.0f), brush(hex_color(0x38BDF8, 0.55f)), 1.0f);
    rt_->FillRoundedRectangle(mk_rrect(18, 17, 25, 21, 1.5f), brush(hex_color(0x2563EB)));
    rt_->FillRoundedRectangle(mk_rrect(17, 19.5f, 33, 29.5f, 2.5f), brush(theme_.accent));
    rt_->DrawLine(D2D1_POINT_2F{ 26.2f, 21.0f }, D2D1_POINT_2F{ 23.0f, 25.0f }, brush(hex_color(0xFFFFFF)), 1.5f);
    rt_->DrawLine(D2D1_POINT_2F{ 23.0f, 25.0f }, D2D1_POINT_2F{ 27.0f, 25.0f }, brush(hex_color(0xFFFFFF)), 1.5f);
    rt_->DrawLine(D2D1_POINT_2F{ 27.0f, 25.0f }, D2D1_POINT_2F{ 23.8f, 28.4f }, brush(hex_color(0xFFFFFF)), 1.5f);
    draw_text_line(L"cppep", fmt_title_, mk_rect(44, 12, 102, 34), theme_.text_primary);
    // 版本号徽标（随 GitHub Release 标签自动注入，点击可跳转项目主页 / Releases）
    D2D1_RECT_F ver_r = mk_rect(98, 15, 178, 32);
    bool ver_hov = (hover_target_.kind == HitKind::BtnVersionMenu);
    rt_->FillRoundedRectangle(mk_rrect(ver_r.left, ver_r.top, ver_r.right, ver_r.bottom, 4.0f),
                              brush(ver_hov ? theme_.bg_hover : theme_.accent_soft));
    if (ver_hov) {
        rt_->DrawRoundedRectangle(mk_rrect(ver_r.left, ver_r.top, ver_r.right, ver_r.bottom, 4.0f),
                                  brush(theme_.accent), 1.0f);
    }
    draw_text_line(app_version_wide(), fmt_ui_sm_, ver_r, theme_.text_accent, DWRITE_TEXT_ALIGNMENT_CENTER);
    hit_rects_.push_back({ ver_r, { HitKind::BtnVersionMenu } });

    // 新建标签按钮
    D2D1_RECT_F new_tab_r = mk_rect(kSidebarW - 38, 12, kSidebarW - 14, 34);
    if (hover_target_.kind == HitKind::BtnNewTab) {
        rt_->FillRoundedRectangle(mk_rrect(new_tab_r.left, new_tab_r.top, new_tab_r.right, new_tab_r.bottom, 5.0f), brush(theme_.bg_hover));
    }
    draw_text_line(L"+", fmt_title_, new_tab_r, theme_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    hit_rects_.push_back({ new_tab_r, { HitKind::BtnNewTab } });

    float y = 52.0f;

    // 垂直标签页区域
    draw_text_line(L"标签页", fmt_ui_sm_, mk_rect(16, y, 120, y + 20), theme_.text_muted);
    y += 22.0f;

    auto& ap = panes_[active_pane_];
    for (int i = 0; i < static_cast<int>(ap.tabs.size()) && y < 250.0f; ++i) {
        bool is_cur = (i == ap.active_tab);
        bool is_hov = (hover_target_.kind == HitKind::SidebarTab && hover_target_.index == i);
        D2D1_RECT_F tr = mk_rect(10, y, kSidebarW - 10, y + 28);
        if (is_cur) {
            rt_->FillRoundedRectangle(mk_rrect(tr.left, tr.top, tr.right, tr.bottom, 6.0f), brush(theme_.accent_soft));
            rt_->FillRoundedRectangle(mk_rrect(tr.left + 2, tr.top + 6, tr.left + 5, tr.bottom - 6, 1.5f), brush(theme_.accent));
        } else if (is_hov) {
            rt_->FillRoundedRectangle(mk_rrect(tr.left, tr.top, tr.right, tr.bottom, 6.0f), brush(theme_.bg_hover));
        }
        draw_category_icon(FileCategory::Folder, 20, y + 7, 14);
        draw_text_line(ap.tabs[i].title, is_cur ? fmt_ui_bold_ : fmt_ui_,
                       mk_rect(40, y, kSidebarW - 36, y + 28),
                       is_cur ? theme_.text_primary : theme_.text_secondary);

        hit_rects_.push_back({ tr, { HitKind::SidebarTab, active_pane_, i } });
        if (ap.tabs.size() > 1) {
            D2D1_RECT_F cr = mk_rect(kSidebarW - 34, y + 4, kSidebarW - 14, y + 24);
            bool chov = (hover_target_.kind == HitKind::SidebarTabClose && hover_target_.index == i);
            draw_text_line(L"×", fmt_ui_, cr, chov ? theme_.danger : theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
            hit_rects_.push_back({ cr, { HitKind::SidebarTabClose, active_pane_, i } });
        }
        y += 30.0f;
    }

    y += 12.0f;
    rt_->DrawLine(D2D1_POINT_2F{ 14, y }, D2D1_POINT_2F{ kSidebarW - 14, y }, brush(theme_.border_subtle), 1.0f);
    y += 10.0f;

    // 快速访问
    draw_text_line(L"快速访问", fmt_ui_sm_, mk_rect(16, y, 120, y + 20), theme_.text_muted);
    y += 22.0f;
    std::wstring cur_lower = ap.current() ? to_lower_copy(ap.current()->path) : L"";
    for (int i = 0; i < static_cast<int>(quick_links_.size()); ++i) {
        const auto& ql = quick_links_[i];
        bool is_cur = (to_lower_copy(ql.path) == cur_lower);
        bool is_hov = (hover_target_.kind == HitKind::SidebarQuickLink && hover_target_.index == i);
        D2D1_RECT_F qr = mk_rect(10, y, kSidebarW - 10, y + 28);
        if (is_cur) {
            rt_->FillRoundedRectangle(mk_rrect(qr.left, qr.top, qr.right, qr.bottom, 6.0f), brush(theme_.bg_hover));
        } else if (is_hov) {
            rt_->FillRoundedRectangle(mk_rrect(qr.left, qr.top, qr.right, qr.bottom, 6.0f), brush(theme_.bg_hover));
        }
        draw_quick_icon(ql.icon_kind, 20, y + 7, 14, is_cur ? theme_.accent : theme_.text_secondary);
        draw_text_line(ql.name, fmt_ui_, mk_rect(42, y, kSidebarW - 18, y + 28),
                       is_cur ? theme_.text_primary : theme_.text_secondary);
        hit_rects_.push_back({ qr, { HitKind::SidebarQuickLink, active_pane_, i, ql.path } });
        y += 29.0f;
    }

    y += 10.0f;
    rt_->DrawLine(D2D1_POINT_2F{ 14, y }, D2D1_POINT_2F{ kSidebarW - 14, y }, brush(theme_.border_subtle), 1.0f);
    y += 8.0f;

    // 工作区（一键切换一组标签页）
    draw_text_line(L"工作区", fmt_ui_sm_, mk_rect(16, y, 120, y + 20), theme_.text_muted);
    D2D1_RECT_F save_ws_r = mk_rect(kSidebarW - 36, y, kSidebarW - 14, y + 20);
    draw_text_line(L"+", fmt_ui_bold_, save_ws_r,
                   hover_target_.kind == HitKind::BtnSaveWorkspace ? theme_.accent : theme_.text_muted,
                   DWRITE_TEXT_ALIGNMENT_CENTER);
    hit_rects_.push_back({ save_ws_r, { HitKind::BtnSaveWorkspace } });
    y += 22.0f;
    for (int i = 0; i < static_cast<int>(workspaces_.size()) && y + 26.0f < h - kStatusH - 120.0f; ++i) {
        D2D1_RECT_F wr = mk_rect(10, y, kSidebarW - 10, y + 24);
        if (hover_target_.kind == HitKind::SidebarWorkspace && hover_target_.index == i) {
            rt_->FillRoundedRectangle(mk_rrect(wr.left, wr.top, wr.right, wr.bottom, 5.0f), brush(theme_.bg_hover));
        }
        draw_text_line(L"▪ " + workspaces_[i].name, fmt_ui_sm_, mk_rect(20, y, kSidebarW - 16, y + 24), theme_.text_secondary);
        hit_rects_.push_back({ wr, { HitKind::SidebarWorkspace, active_pane_, i } });
        y += 25.0f;
    }

    y += 8.0f;
    rt_->DrawLine(D2D1_POINT_2F{ 14, y }, D2D1_POINT_2F{ kSidebarW - 14, y }, brush(theme_.border_subtle), 1.0f);
    y += 8.0f;

    // 驱动器与容量条
    draw_text_line(L"驱动器", fmt_ui_sm_, mk_rect(16, y, 120, y + 20), theme_.text_muted);
    y += 22.0f;
    for (int i = 0; i < static_cast<int>(drives_.size()) && y + 40.0f < h - kStatusH; ++i) {
        const auto& d = drives_[i];
        bool is_hov = (hover_target_.kind == HitKind::SidebarDrive && hover_target_.index == i);
        D2D1_RECT_F dr = mk_rect(10, y, kSidebarW - 10, y + 40);
        if (is_hov) {
            rt_->FillRoundedRectangle(mk_rrect(dr.left, dr.top, dr.right, dr.bottom, 6.0f), brush(theme_.bg_hover));
        }
        std::wstring title = d.label + L" (" + d.root.substr(0, 2) + L")";
        draw_text_line(title, fmt_ui_, mk_rect(20, y + 2, kSidebarW - 18, y + 22), theme_.text_primary);

        if (d.ready && d.total_bytes > 0) {
            float used = static_cast<float>(d.total_bytes - d.free_bytes) / static_cast<float>(d.total_bytes);
            float bar_l = 20.0f, bar_r = kSidebarW - 22.0f;
            rt_->FillRoundedRectangle(mk_rrect(bar_l, y + 26, bar_r, y + 30, 2.0f), brush(theme_.border));
            D2D1_COLOR_F fill_col = (used > 0.90f) ? theme_.danger : theme_.accent;
            rt_->FillRoundedRectangle(mk_rrect(bar_l, y + 26, bar_l + (bar_r - bar_l) * std::clamp(used, 0.02f, 1.0f), y + 30, 2.0f), brush(fill_col));
        } else {
            draw_text_line(d.drive_type == DRIVE_REMOTE ? L"网络盘（已防卡死跳过）" : L"未就绪",
                           fmt_ui_sm_, mk_rect(20, y + 20, kSidebarW - 18, y + 36), theme_.text_muted);
        }
        hit_rects_.push_back({ dr, { HitKind::SidebarDrive, active_pane_, i, d.root } });
        y += 42.0f;
    }
}

void CppepApp::render_toolbar(float w) {
    rt_->FillRectangle(mk_rect(kSidebarW, 0, w, kToolbarH), brush(theme_.bg_toolbar));
    rt_->DrawLine(D2D1_POINT_2F{ kSidebarW, kToolbarH }, D2D1_POINT_2F{ w, kToolbarH }, brush(theme_.border), 1.0f);

    auto draw_icon_btn = [&](float bx, HitKind kind, bool enabled) {
        D2D1_RECT_F r = mk_rect(bx, 9, bx + 30, 39);
        bool hov = enabled && (hover_target_.kind == kind);
        if (hov) {
            rt_->FillRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.bg_hover));
        }
        draw_toolbar_glyph(kind, bx + 15.0f, 24.0f, enabled ? theme_.text_primary : theme_.text_muted);
        if (enabled) hit_rects_.push_back({ r, { kind } });
    };

    TabState* tab = panes_[active_pane_].current();
    float bx = kSidebarW + 10.0f;
    draw_icon_btn(bx, HitKind::BtnBack, tab && tab->history.can_back()); bx += 32.0f;
    draw_icon_btn(bx, HitKind::BtnForward, tab && tab->history.can_forward()); bx += 32.0f;
    draw_icon_btn(bx, HitKind::BtnUp, tab && parent_path(tab->path) != tab->path); bx += 32.0f;
    draw_icon_btn(bx, HitKind::BtnRefresh, true); bx += 38.0f;

    // 右侧工具按钮组
    float rx = w - 12.0f;
    auto draw_pill_btn = [&](const wchar_t* label, float btn_w, HitKind kind, bool active) {
        rx -= btn_w;
        D2D1_RECT_F r = mk_rect(rx, 10, rx + btn_w, 38);
        bool hov = (hover_target_.kind == kind);
        if (active) {
            rt_->FillRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.accent_soft));
            rt_->DrawRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.accent), 1.0f);
        } else if (hov) {
            rt_->FillRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.bg_hover));
            rt_->DrawRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.border), 1.0f);
        } else {
            rt_->DrawRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 6.0f), brush(theme_.border_subtle), 1.0f);
        }
        draw_text_line(label, fmt_ui_sm_, r, active ? theme_.text_accent : theme_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        hit_rects_.push_back({ r, { kind } });
        rx -= 6.0f;
    };

    draw_pill_btn(theme_.dark ? L"浅色" : L"深色", 46.0f, HitKind::BtnToggleTheme, false);
    draw_pill_btn(L"隐藏", 46.0f, HitKind::BtnToggleHidden, show_hidden_);
    draw_pill_btn(L"体积", 46.0f, HitKind::BtnToggleFolderSizes, folder_sizes_enabled_);
    draw_pill_btn(tab && tab->view_mode == ViewMode::Grid ? L"列表" : L"网格", 46.0f, HitKind::BtnToggleView,
                  tab && tab->view_mode == ViewMode::Grid);
    draw_pill_btn(L"双栏", 46.0f, HitKind::BtnToggleDual, dual_pane_);
    draw_pill_btn(L"搜索 Ctrl+K", 96.0f, HitKind::BtnOpenSearch, search_open_);

    // 面包屑地址栏
    addr_bar_rect_ = mk_rect(bx, 8, std::max(bx + 120.0f, rx - 8.0f), 40);
    rt_->FillRoundedRectangle(mk_rrect(addr_bar_rect_.left, addr_bar_rect_.top, addr_bar_rect_.right, addr_bar_rect_.bottom, 7.0f),
                              brush(theme_.bg_input));
    rt_->DrawRoundedRectangle(mk_rrect(addr_bar_rect_.left, addr_bar_rect_.top, addr_bar_rect_.right, addr_bar_rect_.bottom, 7.0f),
                              brush(edit_mode_ == InlineEditMode::AddressBar ? theme_.border_focus : theme_.border), 1.0f);
    hit_rects_.push_back({ addr_bar_rect_, { HitKind::AddressBar } });

    if (tab && edit_mode_ != InlineEditMode::AddressBar) {
        auto segs = build_breadcrumbs(tab->path);
        float cx = addr_bar_rect_.left + 10.0f;
        for (int i = 0; i < static_cast<int>(segs.size()); ++i) {
            float seg_w = std::min(160.0f, std::max(28.0f, static_cast<float>(segs[i].label.size()) * 11.0f + 16.0f));
            if (cx + seg_w > addr_bar_rect_.right - 12.0f) break;
            D2D1_RECT_F sr = mk_rect(cx, addr_bar_rect_.top + 4, cx + seg_w, addr_bar_rect_.bottom - 4);
            bool shov = (hover_target_.kind == HitKind::BreadcrumbSeg && hover_target_.index == i);
            if (shov) {
                rt_->FillRoundedRectangle(mk_rrect(sr.left, sr.top, sr.right, sr.bottom, 4.0f), brush(theme_.bg_hover));
            }
            bool last = (i + 1 == static_cast<int>(segs.size()));
            draw_text_line(segs[i].label, last ? fmt_ui_bold_ : fmt_ui_, sr,
                           last ? theme_.text_primary : theme_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
            hit_rects_.push_back({ sr, { HitKind::BreadcrumbSeg, active_pane_, i, segs[i].full_path } });
            cx += seg_w;
            if (!last && cx + 14.0f < addr_bar_rect_.right - 10.0f) {
                draw_text_line(L"›", fmt_ui_, mk_rect(cx - 2, addr_bar_rect_.top, cx + 12, addr_bar_rect_.bottom),
                               theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
                cx += 10.0f;
            }
        }
    }
}

void CppepApp::render_pane(PaneState& pane, int pane_idx) {
    TabState* tab = pane.current();
    if (!tab) return;

    bool is_active_pane = (!dual_pane_ || active_pane_ == pane_idx);
    const auto& pr = pane.rect;
    float pw = pr.right - pr.left;

    // 窗格底色
    rt_->FillRectangle(pr, brush(theme_.bg_window));

    // 双栏模式下绘制顶部激活指示细条与路径标签
    float top_y = pr.top;
    if (dual_pane_) {
        float bar_h = 24.0f;
        rt_->FillRectangle(mk_rect(pr.left, top_y, pr.right, top_y + bar_h), brush(theme_.bg_header));
        if (is_active_pane) {
            rt_->FillRectangle(mk_rect(pr.left, top_y, pr.right, top_y + 2.0f), brush(theme_.accent));
        }
        draw_text_line(tab->path, fmt_ui_sm_, mk_rect(pr.left + 10, top_y, pr.right - 10, top_y + bar_h),
                       is_active_pane ? theme_.text_primary : theme_.text_muted);
        top_y += bar_h;
    }

    // 列头（Details 模式）
    pane.header_rect = mk_rect(pr.left, top_y, pr.right, top_y + (tab->view_mode == ViewMode::Details ? kHeaderH : 0.0f));
    pane.list_rect = mk_rect(pr.left, pane.header_rect.bottom, pr.right - 10.0f, pr.bottom);
    pane.scrollbar_rect = mk_rect(pr.right - 10.0f, pane.header_rect.bottom + 2.0f, pr.right - 2.0f, pr.bottom - 2.0f);

    // 计算列位置（使用用户自定义并持久化的列宽）
    float size_w = col_w_size_;
    float type_w = col_w_type_;
    float mod_w = col_w_modified_;
    if (pw < 520.0f) {
        mod_w = std::min(mod_w, 112.0f);
        type_w = std::min(type_w, 72.0f);
        size_w = std::min(size_w, 82.0f);
    }
    pane.col_x_size = pane.list_rect.right - size_w;
    pane.col_x_type = pane.col_x_size - type_w;
    pane.col_x_modified = pane.col_x_type - mod_w;

    if (tab->loading && tab->entries.empty()) {
        draw_text_line(L"正在高速读取目录...", fmt_ui_, pane.list_rect, theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }
    if (tab->load_failed) {
        draw_text_line(L"无法打开目录: " + tab->error_msg, fmt_ui_, pane.list_rect, theme_.danger, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }

    if (tab->view_mode == ViewMode::Details) {
        render_details_view(pane, *tab, is_active_pane);
    } else {
        render_grid_view(pane, *tab, is_active_pane);
    }

    // 绘制鼠标框选矩形（Rubber-band Selection）
    if (marquee_active_ && marquee_pane_idx_ == pane_idx) {
        float l = std::min(marquee_start_x_, marquee_cur_x_);
        float r = std::max(marquee_start_x_, marquee_cur_x_);
        float t_y = std::min(marquee_start_y_, marquee_cur_y_) - tab->scroll_y;
        float b_y = std::max(marquee_start_y_, marquee_cur_y_) - tab->scroll_y;
        l = std::max(l, pane.list_rect.left);
        r = std::min(r, pane.list_rect.right);
        t_y = std::max(t_y, pane.list_rect.top);
        b_y = std::min(b_y, pane.list_rect.bottom);
        if (r > l && b_y > t_y) {
            D2D1_COLOR_F fill = theme_.accent;
            fill.a = theme_.dark ? 0.18f : 0.14f;
            D2D1_COLOR_F stroke = theme_.accent;
            stroke.a = 0.85f;
            rt_->FillRectangle(mk_rect(l, t_y, r, b_y), brush(fill));
            rt_->DrawRectangle(mk_rect(l, t_y, r, b_y), brush(stroke), 1.0f);
        }
    }

    // 绘制虚拟滚动条
    float view_h = pane.list_rect.bottom - pane.list_rect.top;
    if (tab->max_scroll_y > 0.0f && view_h > 20.0f) {
        float content_h = view_h + tab->max_scroll_y;
        float track_h = pane.scrollbar_rect.bottom - pane.scrollbar_rect.top;
        float thumb_h = std::max(28.0f, track_h * (view_h / content_h));
        float ratio = tab->scroll_y / tab->max_scroll_y;
        float thumb_y = pane.scrollbar_rect.top + (track_h - thumb_h) * ratio;
        rt_->FillRoundedRectangle(
            mk_rrect(pane.scrollbar_rect.left + 1.0f, thumb_y, pane.scrollbar_rect.right - 1.0f, thumb_y + thumb_h, 3.5f),
            brush(theme_.scrollbar_thumb));
    }
}

void CppepApp::render_details_view(PaneState& pane, TabState& tab, bool is_active_pane) {
    int pane_idx = (&pane == &panes_[0]) ? 0 : 1;

    // 粘性列头
    rt_->FillRectangle(pane.header_rect, brush(theme_.bg_header));
    rt_->DrawLine(D2D1_POINT_2F{ pane.header_rect.left, pane.header_rect.bottom },
                  D2D1_POINT_2F{ pane.header_rect.right, pane.header_rect.bottom },
                  brush(theme_.border), 1.0f);

    auto draw_col = [&](float l, float r, const wchar_t* title, SortColumn col, DWRITE_TEXT_ALIGNMENT align) {
        D2D1_RECT_F cr = mk_rect(l, pane.header_rect.top, r, pane.header_rect.bottom);
        bool active_sort = (tab.sort_spec.column == col);
        bool hov = (hover_target_.kind == HitKind::PaneHeaderCol && hover_target_.pane_idx == pane_idx &&
                    hover_target_.index == static_cast<int>(col));
        if (hov) rt_->FillRectangle(cr, brush(theme_.bg_hover));
        std::wstring label = title;
        if (active_sort) label += tab.sort_spec.ascending ? L" ↑" : L" ↓";
        draw_text_line(label, fmt_ui_sm_, mk_rect(l + 8, cr.top, r - 8, cr.bottom),
                       active_sort ? theme_.text_accent : theme_.text_secondary, align);
        hit_rects_.push_back({ cr, { HitKind::PaneHeaderCol, pane_idx, static_cast<int>(col) } });
    };

    draw_col(pane.header_rect.left + 4, pane.col_x_modified, L"名称", SortColumn::Name, DWRITE_TEXT_ALIGNMENT_LEADING);
    draw_col(pane.col_x_modified, pane.col_x_type, L"修改日期", SortColumn::Modified, DWRITE_TEXT_ALIGNMENT_LEADING);
    draw_col(pane.col_x_type, pane.col_x_size, L"类型", SortColumn::Type, DWRITE_TEXT_ALIGNMENT_LEADING);
    draw_col(pane.col_x_size, pane.list_rect.right, L"大小", SortColumn::Size, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // 可拖拽列分割热区（修改日期/类型/大小）
    auto add_col_div = [&](float x, int col_id) {
        D2D1_RECT_F dr = mk_rect(x - 4.0f, pane.header_rect.top, x + 4.0f, pane.header_rect.bottom);
        rt_->DrawLine(D2D1_POINT_2F{ x, pane.header_rect.top + 6.0f },
                      D2D1_POINT_2F{ x, pane.header_rect.bottom - 6.0f },
                      brush(theme_.border_subtle), 1.0f);
        hit_rects_.push_back({ dr, { HitKind::PaneColDivider, pane_idx, col_id } });
    };
    add_col_div(pane.col_x_modified, 1);
    add_col_div(pane.col_x_type, 2);
    add_col_div(pane.col_x_size, 3);

    // 虚拟化行渲染：仅绘制视口内的可见行，轻松扛住十万级文件 60/120 FPS
    size_t total = tab.visible_indices.size();
    float view_h = pane.list_rect.bottom - pane.list_rect.top;
    float content_h = static_cast<float>(total) * kRowH + 12.0f;
    tab.max_scroll_y = std::max(0.0f, content_h - view_h);
    tab.scroll_y = std::clamp(tab.scroll_y, 0.0f, tab.max_scroll_y);

    // 空白区域命中（右键新建/粘贴/刷新）
    hit_rects_.push_back({ pane.list_rect, { HitKind::PaneEmpty, pane_idx, -1 } });

    if (total == 0) {
        draw_text_line(tab.filter_text.empty() ? L"此文件夹为空" : L"没有匹配过滤条件的项目",
                       fmt_ui_, pane.list_rect, theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }

    rt_->PushAxisAlignedClip(pane.list_rect, D2D1_ANTIALIAS_MODE_ALIASED);

    size_t first = static_cast<size_t>(std::max(0.0f, tab.scroll_y / kRowH));
    size_t last = std::min(total, first + static_cast<size_t>(view_h / kRowH) + 3);

    for (size_t vrow = first; vrow < last; ++vrow) {
        uint32_t entry_idx = tab.visible_indices[vrow];
        const auto& e = tab.entries[entry_idx];
        float ry = pane.list_rect.top + static_cast<float>(vrow) * kRowH - tab.scroll_y;
        D2D1_RECT_F rr = mk_rect(pane.list_rect.left + 4.0f, ry + 1.0f, pane.list_rect.right - 2.0f, ry + kRowH - 1.0f);

        bool sel = (tab.selected_entries.find(entry_idx) != tab.selected_entries.end());
        bool hov = (tab.hover_visible_row == static_cast<int>(vrow));

        if (sel) {
            rt_->FillRoundedRectangle(mk_rrect(rr.left, rr.top, rr.right, rr.bottom, 5.0f),
                                      brush(is_active_pane ? theme_.bg_selected : theme_.bg_selected_inactive));
            if (is_active_pane && tab.focus_visible_row == static_cast<int>(vrow)) {
                rt_->DrawRoundedRectangle(mk_rrect(rr.left, rr.top, rr.right, rr.bottom, 5.0f),
                                          brush(D2D1_COLOR_F{ theme_.accent.r, theme_.accent.g, theme_.accent.b, 0.55f }), 1.0f);
            }
        } else if (hov) {
            rt_->FillRoundedRectangle(mk_rrect(rr.left, rr.top, rr.right, rr.bottom, 5.0f), brush(theme_.bg_hover));
        }

        // Tree-in-Details 树形缩进 + 展开/折叠箭头（▸ / ▾）
        float indent = static_cast<float>(e.tree_depth) * 18.0f;
        float chevron_x = rr.left + 6.0f + indent;
        D2D1_RECT_F ch_r = mk_rect(chevron_x, ry + 5.0f, chevron_x + 18.0f, ry + kRowH - 5.0f);
        if (e.is_dir) {
            bool ch_hov = (hover_target_.kind == HitKind::PaneTreeChevron && hover_target_.pane_idx == pane_idx &&
                           hover_target_.index == static_cast<int>(vrow));
            const wchar_t* glyph = e.tree_expanding ? L"⋯" : (e.tree_expanded ? L"▾" : L"▸");
            draw_text_line(glyph, fmt_ui_sm_, ch_r, ch_hov ? theme_.accent : theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 真实 Windows 文件/程序/文件夹图标（后台异步提取并缓存，加载前用矢量图标平滑兜底）
        float icon_x = chevron_x + 20.0f;
        if (ID2D1Bitmap* ic_bmp = lookup_or_request_icon(tab.path, e, false)) {
            rt_->DrawBitmap(ic_bmp, mk_rect(icon_x, ry + 7.0f, icon_x + 16.0f, ry + 23.0f),
                            1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            draw_category_icon(e.category, icon_x, ry + 7.0f, 16.0f);
        }

        D2D1_COLOR_F name_col = e.is_hidden ? theme_.text_muted : theme_.text_primary;
        draw_text_line(e.name, fmt_ui_, mk_rect(icon_x + 24.0f, ry, pane.col_x_modified - 6.0f, ry + kRowH), name_col);
        draw_text_line(format_filetime(e.mtime), fmt_ui_sm_,
                       mk_rect(pane.col_x_modified + 8.0f, ry, pane.col_x_type - 4.0f, ry + kRowH), theme_.text_secondary);
        draw_text_line(e.type_label, fmt_ui_sm_,
                       mk_rect(pane.col_x_type + 8.0f, ry, pane.col_x_size - 4.0f, ry + kRowH), theme_.text_muted);
        // 体积占比条 + 大小列（文件与文件夹统一展示，直观洞察大目录）
        bool has_size = (!e.is_dir) || e.folder_size_ready;
        if (has_size && tab.max_item_size > 0 && e.size > 0) {
            float bar_max_w = (pane.list_rect.right - pane.col_x_size) - 12.0f;
            float frac = std::clamp(static_cast<float>(e.size) / static_cast<float>(tab.max_item_size), 0.03f, 1.0f);
            float bw = bar_max_w * frac;
            D2D1_COLOR_F bcol = e.is_dir ? theme_.cat_color(FileCategory::Folder) : theme_.accent;
            bcol.a = theme_.dark ? 0.22f : 0.16f;
            rt_->FillRoundedRectangle(mk_rrect(pane.list_rect.right - 10.0f - bw, ry + 7.0f,
                                               pane.list_rect.right - 10.0f, ry + kRowH - 7.0f, 3.0f),
                                      brush(bcol));
        }
        if (has_size) {
            draw_text_line(format_bytes(e.size), fmt_ui_sm_,
                           mk_rect(pane.col_x_size + 4.0f, ry, pane.list_rect.right - 12.0f, ry + kRowH),
                           e.is_dir ? theme_.text_primary : theme_.text_secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else if (e.folder_size_pending) {
            draw_text_line(L"⋯", fmt_ui_sm_,
                           mk_rect(pane.col_x_size + 4.0f, ry, pane.list_rect.right - 12.0f, ry + kRowH),
                           theme_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        hit_rects_.push_back({ mk_rect(rr.left, std::max(ry, pane.list_rect.top), rr.right, std::min(ry + kRowH, pane.list_rect.bottom)),
                               { HitKind::PaneRow, pane_idx, static_cast<int>(vrow) } });
        if (e.is_dir) {
            // 后入栈保证反向命中测试时展开箭头优先于整行
            hit_rects_.push_back({ ch_r, { HitKind::PaneTreeChevron, pane_idx, static_cast<int>(vrow) } });
        }
    }

    rt_->PopAxisAlignedClip();
}

void CppepApp::render_grid_view(PaneState& pane, TabState& tab, bool is_active_pane) {
    int pane_idx = (&pane == &panes_[0]) ? 0 : 1;
    float list_w = pane.list_rect.right - pane.list_rect.left - 16.0f;
    float view_h = pane.list_rect.bottom - pane.list_rect.top;

    int cols = std::max(1, static_cast<int>(list_w / grid_card_target_w_));
    float cell_w = list_w / static_cast<float>(cols);
    float cell_h = grid_card_target_w_ + 8.0f;
    pane.grid_cols = cols;
    pane.grid_cell_w = cell_w;
    pane.grid_cell_h = cell_h;

    size_t total = tab.visible_indices.size();
    size_t rows = (total + cols - 1) / cols;
    float content_h = static_cast<float>(rows) * cell_h + 16.0f;
    tab.max_scroll_y = std::max(0.0f, content_h - view_h);
    tab.scroll_y = std::clamp(tab.scroll_y, 0.0f, tab.max_scroll_y);

    hit_rects_.push_back({ pane.list_rect, { HitKind::PaneEmpty, pane_idx, -1 } });
    if (total == 0) {
        draw_text_line(L"此文件夹为空", fmt_ui_, pane.list_rect, theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }

    rt_->PushAxisAlignedClip(pane.list_rect, D2D1_ANTIALIAS_MODE_ALIASED);

    size_t first_row = static_cast<size_t>(std::max(0.0f, tab.scroll_y / cell_h));
    size_t last_row = std::min(rows, first_row + static_cast<size_t>(view_h / cell_h) + 2);

    for (size_t r = first_row; r < last_row; ++r) {
        for (int c = 0; c < cols; ++c) {
            size_t vrow = r * cols + c;
            if (vrow >= total) break;
            uint32_t entry_idx = tab.visible_indices[vrow];
            const auto& e = tab.entries[entry_idx];

            float cx = pane.list_rect.left + 8.0f + c * cell_w;
            float cy = pane.list_rect.top + 8.0f + r * cell_h - tab.scroll_y;
            D2D1_RECT_F card = mk_rect(cx + 4, cy + 4, cx + cell_w - 4, cy + cell_h - 4);

            bool sel = (tab.selected_entries.find(entry_idx) != tab.selected_entries.end());
            bool hov = (tab.hover_visible_row == static_cast<int>(vrow));

            if (sel) {
                rt_->FillRoundedRectangle(mk_rrect(card.left, card.top, card.right, card.bottom, 8.0f),
                                          brush(is_active_pane ? theme_.bg_selected : theme_.bg_selected_inactive));
                rt_->DrawRoundedRectangle(mk_rrect(card.left, card.top, card.right, card.bottom, 8.0f),
                                          brush(theme_.accent), 1.2f);
            } else if (hov) {
                rt_->FillRoundedRectangle(mk_rrect(card.left, card.top, card.right, card.bottom, 8.0f), brush(theme_.bg_hover));
            }

            // 缩略图区域（图片异步 WIC 解码并 LRU 缓存）
            float thumb_box_h = std::max(54.0f, cell_h - 56.0f);
            D2D1_RECT_F tb = mk_rect(card.left + 10, card.top + 10, card.right - 10, card.top + 10 + thumb_box_h);
            bool drew_thumb = false;
            if (!e.is_dir && is_wic_image_ext(e.ext)) {
                std::wstring full = join_path(tab.path, e.name);
                auto it = thumb_cache_.find(full);
                if (it != thumb_cache_.end() && it->second.bitmap) {
                    // LRU 提到队首
                    thumb_lru_.splice(thumb_lru_.begin(), thumb_lru_, it->second.lru_it);
                    D2D1_SIZE_F bsz = it->second.bitmap->GetSize();
                    float bw = tb.right - tb.left;
                    float bh = tb.bottom - tb.top;
                    float scale = std::min(bw / bsz.width, bh / bsz.height);
                    float dw = bsz.width * scale;
                    float dh = bsz.height * scale;
                    float dx = tb.left + (bw - dw) * 0.5f;
                    float dy = tb.top + (bh - dh) * 0.5f;
                    rt_->DrawBitmap(it->second.bitmap, mk_rect(dx, dy, dx + dw, dy + dh), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    drew_thumb = true;
                } else {
                    request_thumbnail(full);
                }
            }
            if (!drew_thumb) {
                float ic_sz = 44.0f;
                float ix = (tb.left + tb.right - ic_sz) * 0.5f;
                float iy = (tb.top + tb.bottom - ic_sz) * 0.5f;
                if (ID2D1Bitmap* ic_bmp = lookup_or_request_icon(tab.path, e, true)) {
                    rt_->DrawBitmap(ic_bmp, mk_rect(ix, iy, ix + ic_sz, iy + ic_sz),
                                    1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    draw_category_icon(e.category, ix, iy, ic_sz);
                }
            }

            draw_text_line(e.name, fmt_ui_sm_, mk_rect(card.left + 6, tb.bottom + 6, card.right - 6, card.bottom - 6),
                           e.is_hidden ? theme_.text_muted : theme_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);

            hit_rects_.push_back({ card, { HitKind::PaneRow, pane_idx, static_cast<int>(vrow) } });
        }
    }

    rt_->PopAxisAlignedClip();
}

void CppepApp::render_status_bar(float w, float h) {
    float y = h - kStatusH;
    rt_->FillRectangle(mk_rect(0, y, w, h), brush(theme_.bg_status));
    rt_->DrawLine(D2D1_POINT_2F{ 0, y }, D2D1_POINT_2F{ w, y }, brush(theme_.border), 1.0f);

    TabState* t = panes_[active_pane_].current();
    std::wstring left_info;
    if (t) {
        left_info = std::to_wstring(t->visible_indices.size()) + L" 项  (" +
                    std::to_wstring(t->folder_count) + L" 文件夹 / " +
                    std::to_wstring(t->file_count) + L" 文件)";
        size_t sc = 0;
        uint64_t sb = 0;
        t->get_selection_stats(sc, sb);
        if (sc > 0) {
            left_info += L"   ·   已选 " + std::to_wstring(sc) + L" 项";
            if (sb > 0) left_info += L" (" + format_bytes(sb) + L")";
        }
        wchar_t msbuf[48];
        std::swprintf(msbuf, 48, L"   ·   加载 %.1f ms", t->load_ms);
        left_info += msbuf;
    }
    draw_text_line(left_info, fmt_ui_sm_, mk_rect(14, y, w - 340, h), theme_.text_secondary);

    // 右侧索引状态与操作中心按钮
    std::wstring idx_txt;
    if (index_stats_.indexing) {
        idx_txt = L"正在建立索引...";
    } else if (index_stats_.indexed_count > 0) {
        idx_txt = (index_stats_.used_mft ? L"MFT " : L"索引 ") + std::to_wstring(index_stats_.indexed_count) + L" 项";
    }
    draw_text_line(idx_txt, fmt_ui_sm_, mk_rect(w - 320, y, w - 110, h),
                   index_stats_.used_mft ? theme_.success : theme_.text_muted, DWRITE_TEXT_ALIGNMENT_TRAILING);

    // 操作中心开关
    D2D1_RECT_F ops_r = mk_rect(w - 102, y + 3, w - 10, h - 3);
    bool running = (active_op_cancel_ != nullptr);
    if (running || hover_target_.kind == HitKind::BtnToggleOps) {
        rt_->FillRoundedRectangle(mk_rrect(ops_r.left, ops_r.top, ops_r.right, ops_r.bottom, 4.0f),
                                  brush(running ? theme_.accent_soft : theme_.bg_hover));
    }
    std::wstring ops_lbl = running ? L"任务进行中..." : (L"任务 (" + std::to_wstring(op_tasks_.size()) + L")");
    draw_text_line(ops_lbl, fmt_ui_sm_, ops_r, running ? theme_.text_accent : theme_.text_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
    hit_rects_.push_back({ ops_r, { HitKind::BtnToggleOps } });
}

void CppepApp::render_ops_drawer(float w, float h) {
    float dw = 340.0f;
    float show_n = static_cast<float>(std::min<size_t>(op_tasks_.size(), 4));
    float dh = 36.0f + show_n * 54.0f;
    float dx = w - dw - 12.0f;
    float dy = h - kStatusH - dh - 8.0f;

    rt_->FillRoundedRectangle(mk_rrect(dx, dy, dx + dw, dy + dh, 10.0f), brush(theme_.bg_surface));
    rt_->DrawRoundedRectangle(mk_rrect(dx, dy, dx + dw, dy + dh, 10.0f), brush(theme_.border), 1.0f);
    draw_text_line(L"操作中心", fmt_ui_bold_, mk_rect(dx + 14, dy + 6, dx + 140, dy + 30), theme_.text_primary);

    float ry = dy + 34.0f;
    size_t start = op_tasks_.size() > 4 ? op_tasks_.size() - 4 : 0;
    for (size_t i = op_tasks_.size(); i > start; --i) {
        const auto& t = op_tasks_[i - 1];
        draw_text_line(t.summary, fmt_ui_sm_, mk_rect(dx + 14, ry, dx + dw - 62, ry + 20), theme_.text_primary);
        if (!t.done && active_op_cancel_) {
            D2D1_RECT_F cr = mk_rect(dx + dw - 56, ry + 2, dx + dw - 14, ry + 22);
            draw_text_line(L"取消", fmt_ui_sm_, cr, theme_.danger, DWRITE_TEXT_ALIGNMENT_CENTER);
            hit_rects_.push_back({ cr, { HitKind::BtnCancelOp } });
        } else {
            draw_text_line(t.failed ? L"失败" : (t.cancelled ? L"已取消" : L"完成"), fmt_ui_sm_,
                           mk_rect(dx + dw - 60, ry, dx + dw - 14, ry + 20),
                           t.failed ? theme_.danger : (t.cancelled ? theme_.warning : theme_.success),
                           DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        draw_text_line(t.detail, fmt_ui_sm_, mk_rect(dx + 14, ry + 18, dx + dw - 14, ry + 36), theme_.text_muted);

        float pct = t.done ? 1.0f : (t.total > 0 ? static_cast<float>(t.completed) / static_cast<float>(t.total) : 0.1f);
        rt_->FillRoundedRectangle(mk_rrect(dx + 14, ry + 40, dx + dw - 14, ry + 44, 2.0f), brush(theme_.border));
        rt_->FillRoundedRectangle(mk_rrect(dx + 14, ry + 40, dx + 14 + (dw - 28) * std::clamp(pct, 0.0f, 1.0f), ry + 44, 2.0f),
                                  brush(t.failed ? theme_.danger : theme_.accent));
        ry += 54.0f;
    }
}

void CppepApp::render_quick_look(float w, float h) {
    rt_->FillRectangle(mk_rect(0, 0, w, h), brush(hex_color(0x000000, 0.56f)));
    const auto& r = preview_card_rect_;
    rt_->FillRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 12.0f), brush(theme_.bg_surface));
    rt_->DrawRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 12.0f), brush(theme_.border), 1.2f);

    // 标题栏
    draw_text_line(preview_data_.title, fmt_title_, mk_rect(r.left + 18, r.top + 10, r.right - 54, r.top + 36), theme_.text_primary);
    draw_text_line(preview_data_.meta_line, fmt_ui_sm_, mk_rect(r.left + 18, r.top + 34, r.right - 54, r.top + 54), theme_.text_secondary);
    draw_text_line(L"×", fmt_title_, preview_close_rect_,
                   hover_target_.kind == HitKind::PreviewClose ? theme_.danger : theme_.text_secondary,
                   DWRITE_TEXT_ALIGNMENT_CENTER);
    rt_->DrawLine(D2D1_POINT_2F{ r.left, r.top + 60 }, D2D1_POINT_2F{ r.right, r.top + 60 }, brush(theme_.border), 1.0f);

    D2D1_RECT_F body = mk_rect(r.left + 18, r.top + 72, r.right - 18, r.bottom - 18);
    if (preview_data_.kind == PreviewKind::Loading) {
        draw_text_line(L"正在加载预览...", fmt_ui_, body, theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (preview_data_.kind == PreviewKind::Image && preview_bitmap_) {
        D2D1_SIZE_F bsz = preview_bitmap_->GetSize();
        float bw = body.right - body.left;
        float bh = body.bottom - body.top;
        float scale = std::min(bw / bsz.width, bh / bsz.height);
        float dw = bsz.width * scale;
        float dh = bsz.height * scale;
        float dx = body.left + (bw - dw) * 0.5f;
        float dy = body.top + (bh - dh) * 0.5f;
        rt_->DrawBitmap(preview_bitmap_, mk_rect(dx, dy, dx + dw, dy + dh), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else if (!preview_data_.text_content.empty()) {
        rt_->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_ALIASED);
        D2D1_RECT_F tr = mk_rect(body.left, body.top - preview_scroll_y_, body.right, body.bottom + 8000.0f);
        draw_text_line(preview_data_.text_content, fmt_mono_, tr, theme_.text_primary);
        rt_->PopAxisAlignedClip();
    } else {
        draw_text_line(L"暂不支持此文件类型的快速预览", fmt_ui_, body, theme_.text_muted, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void CppepApp::render_search_palette(float w, float h) {
    rt_->FillRectangle(mk_rect(0, 0, w, h), brush(hex_color(0x000000, 0.52f)));
    const auto& r = search_card_rect_;
    rt_->FillRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 12.0f), brush(theme_.bg_surface));
    rt_->DrawRoundedRectangle(mk_rrect(r.left, r.top, r.right, r.bottom, 12.0f), brush(theme_.border), 1.2f);

    // 输入框底槽
    rt_->FillRoundedRectangle(mk_rrect(search_input_rect_.left, search_input_rect_.top,
                                       search_input_rect_.right, search_input_rect_.bottom, 8.0f),
                              brush(theme_.bg_input));
    rt_->DrawRoundedRectangle(mk_rrect(search_input_rect_.left, search_input_rect_.top,
                                       search_input_rect_.right, search_input_rect_.bottom, 8.0f),
                              brush(theme_.border_focus), 1.2f);

    // 状态提示条
    std::wstring info;
    if (search_busy_) {
        info = L"正在搜索...";
    } else if (search_query_.empty()) {
        info = L"支持多关键字与 ext:cpp 过滤  ·  ↑/↓ 选择  ·  Enter 打开  ·  右键复制路径  ·  Esc 关闭";
    } else {
        wchar_t buf[128];
        std::wstring eng = search_engine_label_.empty() ? L"" : (L"  ·  " + search_engine_label_);
        std::swprintf(buf, 128, L"找到 %zu 条结果  (%.1f ms)%ls",
                      search_hits_.size(), search_ms_, eng.c_str());
        info = buf;
    }
    draw_text_line(info, fmt_ui_sm_, mk_rect(r.left + 18, search_input_rect_.bottom + 6, r.right - 18, search_input_rect_.bottom + 28),
                   theme_.text_muted);

    float ry = search_input_rect_.bottom + 34.0f;
    float max_y = r.bottom - 12.0f;
    for (int i = 0; i < static_cast<int>(search_hits_.size()) && ry + 42.0f <= max_y; ++i) {
        const auto& hit = search_hits_[i];
        D2D1_RECT_F hr = mk_rect(r.left + 12, ry, r.right - 12, ry + 40);
        bool sel = (i == search_selected_);
        bool hov = (hover_target_.kind == HitKind::SearchHitRow && hover_target_.index == i);
        if (sel) {
            rt_->FillRoundedRectangle(mk_rrect(hr.left, hr.top, hr.right, hr.bottom, 6.0f), brush(theme_.bg_selected));
        } else if (hov) {
            rt_->FillRoundedRectangle(mk_rrect(hr.left, hr.top, hr.right, hr.bottom, 6.0f), brush(theme_.bg_hover));
        }
        FileEntry fake;
        fake.name = hit.name;
        fake.is_dir = hit.is_dir;
        fake.full_path = hit.full_path;
        if (!hit.is_dir) {
            size_t dot = hit.name.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0 && dot + 1 < hit.name.size()) {
                fake.ext = to_lower_copy(hit.name.substr(dot + 1));
            }
        }
        if (ID2D1Bitmap* ic_bmp = lookup_or_request_icon(hit.parent_dir, fake, false)) {
            rt_->DrawBitmap(ic_bmp, mk_rect(hr.left + 10, ry + 12, hr.left + 26, ry + 28),
                            1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            draw_category_icon(hit.is_dir ? FileCategory::Folder : FileCategory::Other, hr.left + 10, ry + 12, 16);
        }
        draw_text_line(hit.name, fmt_ui_bold_, mk_rect(hr.left + 34, ry + 2, hr.right - 12, ry + 21), theme_.text_primary);
        draw_text_line(hit.parent_dir, fmt_ui_sm_, mk_rect(hr.left + 34, ry + 20, hr.right - 12, ry + 38), theme_.text_muted);
        hit_rects_.push_back({ hr, { HitKind::SearchHitRow, 0, i } });
        ry += 42.0f;
    }
}

void CppepApp::render_toast(float w, float h) {
    float tw = std::min(460.0f, std::max(180.0f, static_cast<float>(toast_text_.size()) * 14.0f + 40.0f));
    float th = 36.0f;
    float tx = (w - tw) * 0.5f;
    float ty = h - kStatusH - th - 16.0f;
    rt_->FillRoundedRectangle(mk_rrect(tx, ty, tx + tw, ty + th, 8.0f), brush(theme_.bg_surface));
    rt_->DrawRoundedRectangle(mk_rrect(tx, ty, tx + tw, ty + th, 8.0f),
                              brush(toast_is_error_ ? theme_.danger : theme_.accent), 1.2f);
    draw_text_line(toast_text_, fmt_ui_, mk_rect(tx + 12, ty, tx + tw - 12, ty + th),
                   toast_is_error_ ? theme_.danger : theme_.text_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
}

} // namespace cppep
