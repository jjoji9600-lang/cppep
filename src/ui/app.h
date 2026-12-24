#pragma once

#include "../core/types.h"
#include "../core/folder_size_cache.h"
#include "../core/settings.h"
#include "../core/thread_pool.h"
#include "../platform/win_fs.h"
#include "../platform/search_index.h"
#include "theme.h"
#include "pane.h"

#include <d2d1.h>
#include <dwrite.h>
#include <list>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <windows.h>

namespace cppep {

// 自定义异步消息 ID（所有后台线程仅 PostMessage 回 UI 线程，绝不跨线程操作 D2D/UI）
enum AppMsg : UINT {
    WM_APP_DIR_LOADED     = WM_APP + 101,
    WM_APP_DIR_CHANGED    = WM_APP + 102,
    WM_APP_INDEX_DONE     = WM_APP + 103,
    WM_APP_SEARCH_DONE    = WM_APP + 104,
    WM_APP_THUMB_READY    = WM_APP + 105,
    WM_APP_PREVIEW_READY  = WM_APP + 106,
    WM_APP_OP_PROGRESS    = WM_APP + 107,
    WM_APP_OP_DONE        = WM_APP + 108,
    WM_APP_SORT_DONE      = WM_APP + 109,
    WM_APP_DRIVES_READY   = WM_APP + 110,
    WM_APP_FOLDER_SIZE    = WM_APP + 111,
    WM_APP_TREE_EXPANDED  = WM_APP + 112,
    WM_APP_ICON_READY     = WM_APP + 113,
};

// 命中测试按钮 ID
enum class HitKind : uint8_t {
    None = 0,
    BtnBack,
    BtnForward,
    BtnUp,
    BtnRefresh,
    BtnNewTab,
    BtnToggleDual,
    BtnToggleView,
    BtnToggleHidden,
    BtnToggleTheme,
    BtnToggleFolderSizes,
    BtnOpenSearch,
    BtnToggleOps,
    BtnCancelOp,
    BtnVersionMenu,
    AddressBar,
    BreadcrumbSeg,
    SidebarTab,
    SidebarTabClose,
    SidebarQuickLink,
    SidebarDrive,
    SidebarWorkspace,
    BtnSaveWorkspace,
    PaneHeaderCol,
    PaneColDivider,
    PaneTreeChevron,
    PaneRow,
    PaneEmpty,
    PaneDivider,
    SearchHitRow,
    PreviewClose,
};

struct HitTarget {
    HitKind kind = HitKind::None;
    int pane_idx = -1;
    int index = -1;
    std::wstring path;
};

// 浮动编辑框用途
enum class InlineEditMode : uint8_t {
    None = 0,
    AddressBar,
    FilterBar,
    SearchPalette,
    Rename,
    NewFolder,
    NewFile,
    SaveWorkspaceName
};

// 缩略图 GPU 缓存项（LRU）
struct ThumbEntry {
    ID2D1Bitmap* bitmap = nullptr;
    std::list<std::wstring>::iterator lru_it;
};

// 主应用程序控制器：负责 Win32 窗口、Direct2D 渲染循环、交互、后台任务编排
class CppepApp {
public:
    explicit CppepApp(HINSTANCE hinst);
    ~CppepApp();

    CppepApp(const CppepApp&) = delete;
    CppepApp& operator=(const CppepApp&) = delete;

    // 初始化窗口与 Direct2D，若 initial_dir 非空则直接打开；支持 select_name 自动高亮定位
    bool init(const std::wstring& initial_dir, int nCmdShow, const std::wstring& select_name = L"");

    // 运行消息循环
    int run();

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK EditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR data);
    LRESULT handle_message(UINT msg, WPARAM wp, LPARAM lp);

    // Direct2D / DirectWrite 资源管理
    bool init_d2d_factories();
    bool ensure_render_target();
    void discard_render_target();
    void release_thumb_cache();
    ID2D1SolidColorBrush* brush(const D2D1_COLOR_F& c);

    // 布局计算（DIP 单位）
    void compute_layout(float w, float h);
    float dpi_scale() const { return dpi_ / 96.0f; }
    int to_px(float dip) const { return static_cast<int>(dip * dpi_scale() + 0.5f); }
    float to_dip(int px) const { return static_cast<float>(px) / dpi_scale(); }

    // 核心导航与标签管理
    void navigate_pane(int pane_idx, const std::wstring& path, bool record_history = true, bool force_reload = false);
    void open_new_tab(int pane_idx, const std::wstring& path);
    void close_tab(int pane_idx, int tab_idx);
    void switch_tab(int pane_idx, int tab_idx);
    void refresh_active_pane();
    void go_back(int pane_idx);
    void go_forward(int pane_idx);
    void go_up(int pane_idx);
    void toggle_dual_pane();
    void toggle_view_mode();
    void toggle_hidden();
    void toggle_theme();
    void toggle_folder_sizes();
    void apply_dwm_dark_mode();
    void start_watch_active();

    // 异步数据任务
    void async_load_drives();
    void async_sort_tab(int pane_idx, uint64_t tab_id);
    void async_compute_folder_sizes(int pane_idx, uint64_t tab_id);
    void invalidate_caches_for_path(const std::wstring& path);
    void recalc_specific_subdirs(int pane_idx, const std::vector<std::wstring>& subdirs);
    void toggle_tree_expand(int pane_idx, int vrow);
    void apply_workspace(int ws_idx);
    void persist_session();
    void async_build_index(const std::wstring& root_path);
    void async_run_search(const std::wstring& query);
    void request_thumbnail(const std::wstring& path);
    void request_shell_icon(const std::wstring& cache_key, const std::wstring& query_path,
                            bool is_dir, bool use_file_attributes, bool large_icon);
    ID2D1Bitmap* lookup_or_request_icon(const std::wstring& root_dir, const FileEntry& e, bool large_icon);
    void release_icon_cache();
    void open_quick_look(const std::wstring& path);
    void close_quick_look();
    void refresh_quick_look_for_focus();

    // 文件操作中心
    void start_copy_or_move_op(const std::vector<std::wstring>& sources, const std::wstring& dest_dir, bool is_move);
    void start_delete_op(const std::vector<std::wstring>& targets, bool to_recycle_bin);
    void cancel_active_op();
    void handle_clipboard_copy(bool is_cut);
    void handle_clipboard_paste();
    void trigger_open_focused();
    void ensure_row_visible(PaneState& pane, TabState& tab, int vrow);

    // 内联输入框（地址栏 / 过滤 / 搜索面板 / 重命名 / 新建）
    void begin_inline_edit(InlineEditMode mode, const std::wstring& initial_text, const D2D1_RECT_F& dip_rect);
    void commit_inline_edit();
    void cancel_inline_edit();
    void position_inline_edit();

    // 命中测试与鼠标键盘交互
    HitTarget hit_test(float x, float y) const;
    void on_mouse_move(float x, float y);
    void on_lbutton_down(float x, float y, bool double_click, WPARAM mods);
    void on_lbutton_up(float x, float y);
    void on_rbutton_up(float x, float y);
    void on_mbutton_up(float x, float y);
    void on_mouse_wheel(float x, float y, int delta, WPARAM mods);
    void on_key_down(WPARAM vk);
    void show_context_menu(const POINT& screen_pt, int pane_idx, int clicked_vrow);
    void show_search_hit_menu(const POINT& screen_pt, int hit_idx);
    void show_version_menu(const POINT& screen_pt);

    // Direct2D 渲染流水线
    void render();
    void render_toolbar(float w);
    void render_sidebar(float h);
    void render_pane(PaneState& pane, int pane_idx);
    void render_details_view(PaneState& pane, TabState& tab, bool is_active_pane);
    void render_grid_view(PaneState& pane, TabState& tab, bool is_active_pane);
    void render_status_bar(float w, float h);
    void render_ops_drawer(float w, float h);
    void render_quick_look(float w, float h);
    void render_search_palette(float w, float h);
    void render_toast(float w, float h);

    // 矢量图标绘制（零图片依赖，任意 DPI 锐利）
    void draw_category_icon(FileCategory cat, float x, float y, float sz);
    void draw_quick_icon(int kind, float x, float y, float sz, const D2D1_COLOR_F& col);
    void draw_toolbar_glyph(HitKind kind, float cx, float cy, const D2D1_COLOR_F& col);
    void draw_text_line(const std::wstring& txt, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
                        const D2D1_COLOR_F& col, DWRITE_TEXT_ALIGNMENT halign = DWRITE_TEXT_ALIGNMENT_LEADING);

    void show_toast(const std::wstring& msg, bool is_error = false);
    void invalidate() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND edit_hwnd_ = nullptr;
    HFONT edit_font_ = nullptr;
    HBRUSH edit_bg_brush_ = nullptr;

    float dpi_ = 96.0f;
    float client_w_ = 1280.0f;
    float client_h_ = 780.0f;

    // 布局参数
    static constexpr float kSidebarW = 224.0f;
    static constexpr float kToolbarH = 48.0f;
    static constexpr float kStatusH = 28.0f;
    static constexpr float kHeaderH = 30.0f;
    static constexpr float kRowH = 30.0f;

    // Direct2D / DirectWrite 资源
    ID2D1Factory* d2d_factory_ = nullptr;
    IDWriteFactory* dw_factory_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* shared_brush_ = nullptr;

    IDWriteTextFormat* fmt_ui_ = nullptr;
    IDWriteTextFormat* fmt_ui_sm_ = nullptr;
    IDWriteTextFormat* fmt_ui_bold_ = nullptr;
    IDWriteTextFormat* fmt_title_ = nullptr;
    IDWriteTextFormat* fmt_mono_ = nullptr;
    IDWriteTextFormat* fmt_mono_sm_ = nullptr;

    Theme theme_ = Theme::make_dark();

    // 后台服务
    ThreadPool pool_{ 6 };
    SearchIndex search_index_;
    DirWatcher watcher_left_;
    DirWatcher watcher_right_;
    SearchIndexStats index_stats_;

    // 侧边栏数据
    std::vector<QuickLink> quick_links_;
    std::vector<DriveInfo> drives_;

    // 双窗格状态
    PaneState panes_[2];
    bool dual_pane_ = false;
    int active_pane_ = 0;
    float split_ratio_ = 0.5f;
    bool dragging_split_ = false;
    bool dragging_scroll_ = false;
    int drag_scroll_pane_ = -1;
    float drag_scroll_offset_ = 0.0f;

    // 详情视图可拖拽列宽（DIP，持久化到 session.json）
    float col_w_modified_ = 138.0f;
    float col_w_type_ = 96.0f;
    float col_w_size_ = 104.0f;
    int dragging_col_ = -1; // 1=Modified, 2=Type, 3=Size
    float drag_col_start_x_ = 0.0f;
    float drag_col_start_w_ = 0.0f;

    // 外部文件拖出（OLE DoDragDrop）检测
    bool pending_file_drag_ = false;
    float drag_start_x_ = 0.0f;
    float drag_start_y_ = 0.0f;
    int drag_pane_idx_ = 0;

    // 鼠标框选多选（Rubber-band / Marquee Selection）
    bool marquee_pending_ = false;
    bool marquee_active_ = false;
    int marquee_pane_idx_ = 0;
    float marquee_start_x_ = 0.0f;
    float marquee_start_y_ = 0.0f;
    float marquee_cur_x_ = 0.0f;
    float marquee_cur_y_ = 0.0f;
    bool marquee_additive_ = false;
    std::unordered_set<uint32_t> marquee_base_sel_;

    // 待自动定位高亮的文件名（来自 /select,<path> 启动参数）
    std::wstring pending_select_name_;

    // 工作区列表
    std::vector<SavedWorkspace> workspaces_;

    bool show_hidden_ = false;
    bool folder_sizes_enabled_ = true;       // 默认开启后台非阻塞文件夹大小计算
    float grid_card_target_w_ = 146.0f;      // Ctrl+滚轮缩放网格卡片宽度（96~256）
    std::atomic<uint64_t> folder_size_gen_[2];
    FolderSizeCache folder_size_cache_;

    // 目录快照 LRU 缓存（前进/后退/重访 0ms 秒开，后台静默核验）
    struct DirCacheEntry {
        std::vector<FileEntry> entries;
        uint32_t folder_count = 0;
        uint32_t file_count = 0;
        uint64_t total_size = 0;
        std::list<std::wstring>::iterator lru_it;
    };
    static constexpr size_t kMaxDirCache = 12;
    std::list<std::wstring> dir_cache_lru_;
    std::unordered_map<std::wstring, DirCacheEntry> dir_cache_;

    uint64_t next_tab_id_ = 1;

    // 交互命中缓存
    struct RectHit {
        D2D1_RECT_F rect;
        HitTarget target;
    };
    mutable std::vector<RectHit> hit_rects_;
    HitTarget hover_target_;
    D2D1_RECT_F addr_bar_rect_{};
    D2D1_RECT_F divider_rect_{};
    D2D1_RECT_F preview_card_rect_{};
    D2D1_RECT_F preview_close_rect_{};
    D2D1_RECT_F search_card_rect_{};
    D2D1_RECT_F search_input_rect_{};

    // 内联编辑
    InlineEditMode edit_mode_ = InlineEditMode::None;
    std::wstring edit_target_path_;
    int edit_pane_idx_ = 0;
    D2D1_RECT_F edit_dip_rect_{};

    // Quick Look 预览状态
    bool preview_open_ = false;
    std::atomic<uint64_t> preview_gen_{ 0 };
    PreviewData preview_data_;
    ID2D1Bitmap* preview_bitmap_ = nullptr;
    float preview_scroll_y_ = 0.0f;

    // 全局即时搜索面板（Ctrl+K）
    bool search_open_ = false;
    std::atomic<uint64_t> search_gen_{ 0 };
    std::wstring search_query_;
    std::vector<SearchHit> search_hits_;
    int search_selected_ = 0;
    bool search_busy_ = false;
    double search_ms_ = 0.0;
    std::wstring search_engine_label_;

    // WIC 缩略图 LRU 缓存
    static constexpr size_t kMaxThumbs = 220;
    std::list<std::wstring> thumb_lru_;
    std::unordered_map<std::wstring, ThumbEntry> thumb_cache_;
    std::unordered_set<std::wstring> thumb_inflight_;

    // Windows 真实文件/程序图标 GPU 缓存（按扩展名或 exe/lnk 路径缓存，零卡顿）
    static constexpr size_t kMaxIcons = 512;
    std::unordered_map<std::wstring, ID2D1Bitmap*> icon_cache_;
    std::unordered_set<std::wstring> icon_inflight_;

    // 操作中心（后台 Copy/Move/Delete）
    std::atomic<uint64_t> next_op_id_{ 1 };
    std::shared_ptr<std::atomic<bool>> active_op_cancel_;
    std::vector<OpTaskStatus> op_tasks_;
    bool ops_drawer_open_ = false;

    // 轻量提示 Toast
    std::wstring toast_text_;
    bool toast_is_error_ = false;
    ULONGLONG toast_expire_tick_ = 0;
};

} // namespace cppep
