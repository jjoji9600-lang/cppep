#pragma once

#include "types.h"
#include <string>
#include <vector>

namespace cppep {

struct SavedTab {
    std::wstring path;
    uint8_t sort_col = 0;
    bool sort_asc = true;
    uint8_t view_mode = 0;
};

struct SavedWorkspace {
    std::wstring name;
    std::vector<std::wstring> paths;
};

// 持久化应用会话与布局状态（保存至 %LOCALAPPDATA%\cppep\session.json）
struct AppSettings {
    int win_x = -1;
    int win_y = -1;
    int win_w = 1280;
    int win_h = 780;
    bool maximized = false;

    bool dark_theme = true;
    bool dual_pane = false;
    float split_ratio = 0.5f;
    bool show_hidden = false;
    bool folder_sizes = true;
    float grid_card_w = 146.0f;

    // 详情视图用户自定义列宽（DIP）
    float col_w_modified = 138.0f;
    float col_w_type = 96.0f;
    float col_w_size = 104.0f;

    // 左右窗格标签页会话
    std::vector<SavedTab> left_tabs;
    int left_active = 0;
    std::vector<SavedTab> right_tabs;
    int right_active = 0;

    // 已保存的工作区（快速一键切换一组目录标签）
    std::vector<SavedWorkspace> workspaces;
};

// 获取配置文件路径
std::wstring get_settings_path();

// 读取/保存配置（失败时静默保持默认值，绝不影响启动）
bool load_settings(AppSettings& out);
bool save_settings(const AppSettings& s);

} // namespace cppep
