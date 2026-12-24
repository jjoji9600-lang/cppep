#pragma once

#include "../core/types.h"
#include "../core/format.h"
#include <atomic>
#include <unordered_set>
#include <vector>
#include <string>

namespace cppep {

// 单个标签页完整状态（独立目录、历史、排序、选择、滚动位置）
struct TabState {
    uint64_t id = 0;
    std::wstring path;
    std::wstring title;
    NavHistory history;

    std::vector<FileEntry> entries;
    std::vector<uint32_t> visible_indices; // 经过排序和即时过滤后的渲染索引

    SortSpec sort_spec;
    ViewMode view_mode = ViewMode::Details;
    std::wstring filter_text;

    std::unordered_set<uint32_t> selected_entries; // 存储 entries 中的真实下标
    int focus_visible_row = -1;                    // visible_indices 中的当前焦点行
    int anchor_visible_row = -1;                   // Shift 连选锚点
    int hover_visible_row = -1;

    float scroll_y = 0.0f;
    float max_scroll_y = 0.0f;

    bool loading = false;
    bool load_failed = false;
    std::wstring error_msg;
    double load_ms = 0.0;
    uint32_t folder_count = 0;
    uint32_t file_count = 0;
    uint64_t total_size = 0;
    uint64_t max_item_size = 0; // 当前目录单项最大字节数（用于绘制大小占比条）

    void recompute_max_size() {
        max_item_size = 0;
        for (const auto& e : entries) {
            if (e.size > max_item_size) max_item_size = e.size;
        }
    }

    // 重建过滤与排序视图（仅根层项参与重排，避免产生孤儿树子节点）
    void rebuild_visible() {
        // 清理临时展开的子节点状态，保证排序/过滤结果严格一致
        for (auto& e : entries) {
            e.tree_expanded = false;
            e.tree_expanding = false;
        }
        visible_indices.clear();
        auto tokens = split_query_tokens(filter_text);
        visible_indices.reserve(entries.size());

        for (uint32_t i = 0; i < static_cast<uint32_t>(entries.size()); ++i) {
            if (entries[i].tree_depth != 0) continue;
            if (tokens.empty() || match_query_tokens(entries[i].name, tokens) > 0) {
                visible_indices.push_back(i);
            }
        }
        sort_entry_indices(entries, visible_indices, sort_spec);

        // 修正焦点越界
        if (visible_indices.empty()) {
            focus_visible_row = -1;
            anchor_visible_row = -1;
        } else if (focus_visible_row >= static_cast<int>(visible_indices.size())) {
            focus_visible_row = static_cast<int>(visible_indices.size()) - 1;
        }
    }

    // 获取选中的完整路径列表（兼容 Tree-in-Details 嵌套子项）
    std::vector<std::wstring> get_selected_paths() const {
        std::vector<std::wstring> out;
        out.reserve(selected_entries.size());
        for (uint32_t idx : selected_entries) {
            if (idx < entries.size()) {
                out.push_back(entry_full_path(path, entries[idx]));
            }
        }
        return out;
    }

    // 计算选中总大小与数量
    void get_selection_stats(size_t& count, uint64_t& bytes) const {
        count = 0;
        bytes = 0;
        for (uint32_t idx : selected_entries) {
            if (idx < entries.size()) {
                ++count;
                if (!entries[idx].is_dir) bytes += entries[idx].size;
            }
        }
    }

    // 获取当前聚焦项的真实下标（若无则返回 -1）
    int focused_entry_idx() const {
        if (focus_visible_row < 0 || focus_visible_row >= static_cast<int>(visible_indices.size())) {
            return -1;
        }
        return static_cast<int>(visible_indices[focus_visible_row]);
    }

    // 单选某个可见行
    void select_single_visible(int vrow) {
        selected_entries.clear();
        if (vrow >= 0 && vrow < static_cast<int>(visible_indices.size())) {
            selected_entries.insert(visible_indices[vrow]);
            focus_visible_row = vrow;
            anchor_visible_row = vrow;
        } else {
            focus_visible_row = -1;
            anchor_visible_row = -1;
        }
    }

    // Shift 连选可见行区间
    void select_range_visible(int vrow) {
        if (vrow < 0 || vrow >= static_cast<int>(visible_indices.size())) return;
        if (anchor_visible_row < 0) anchor_visible_row = vrow;
        int lo = std::min(anchor_visible_row, vrow);
        int hi = std::max(anchor_visible_row, vrow);
        selected_entries.clear();
        for (int i = lo; i <= hi; ++i) {
            selected_entries.insert(visible_indices[i]);
        }
        focus_visible_row = vrow;
    }

    // Ctrl 切换单行选择
    void toggle_select_visible(int vrow) {
        if (vrow < 0 || vrow >= static_cast<int>(visible_indices.size())) return;
        uint32_t idx = visible_indices[vrow];
        auto it = selected_entries.find(idx);
        if (it != selected_entries.end()) {
            selected_entries.erase(it);
        } else {
            selected_entries.insert(idx);
        }
        focus_visible_row = vrow;
        anchor_visible_row = vrow;
    }
};

// 视图窗格（支持单栏 / 双栏对比视图）
struct PaneState {
    std::vector<TabState> tabs;
    int active_tab = 0;
    std::atomic<uint64_t> load_gen{ 0 };
    std::wstring watched_path;

    // 渲染期记录的几何区域（逻辑 DIP 坐标，用于命中测试）
    D2D1_RECT_F rect{};
    D2D1_RECT_F header_rect{};
    D2D1_RECT_F list_rect{};
    D2D1_RECT_F scrollbar_rect{};
    float col_x_modified = 0.0f;
    float col_x_type = 0.0f;
    float col_x_size = 0.0f;
    int grid_cols = 4;
    float grid_cell_w = 140.0f;
    float grid_cell_h = 148.0f;

    TabState* current() {
        if (tabs.empty() || active_tab < 0 || active_tab >= static_cast<int>(tabs.size())) {
            return nullptr;
        }
        return &tabs[active_tab];
    }

    const TabState* current() const {
        if (tabs.empty() || active_tab < 0 || active_tab >= static_cast<int>(tabs.size())) {
            return nullptr;
        }
        return &tabs[active_tab];
    }
};

} // namespace cppep
