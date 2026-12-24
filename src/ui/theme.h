#pragma once

#include "../core/types.h"
#include <d2d1.h>
#include <cstdint>

namespace cppep {

// 颜色辅助函数（0xRRGGBB + alpha）
inline D2D1_COLOR_F hex_color(uint32_t rgb, float alpha = 1.0f) {
    return D2D1_COLOR_F{
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alpha
    };
}

inline D2D1_RECT_F mk_rect(float l, float t, float r, float b) {
    return D2D1_RECT_F{ l, t, r, b };
}

inline D2D1_ROUNDED_RECT mk_rrect(float l, float t, float r, float b, float rad) {
    return D2D1_ROUNDED_RECT{ D2D1_RECT_F{ l, t, r, b }, rad, rad };
}

inline bool pt_in_rect(float x, float y, const D2D1_RECT_F& r) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// cppep 风格视觉主题（深色 Slate / 浅色 Paper）
struct Theme {
    bool dark = true;

    D2D1_COLOR_F bg_window;       // 主内容底色
    D2D1_COLOR_F bg_sidebar;      // 侧边栏底色
    D2D1_COLOR_F bg_toolbar;      // 工具栏底色
    D2D1_COLOR_F bg_status;       // 状态栏底色
    D2D1_COLOR_F bg_surface;      // 卡片/浮层底色
    D2D1_COLOR_F bg_input;        // 输入框底色
    D2D1_COLOR_F bg_hover;        // 悬停背景
    D2D1_COLOR_F bg_selected;     // 选中背景
    D2D1_COLOR_F bg_selected_inactive; // 非活动栏选中背景
    D2D1_COLOR_F bg_header;       // 列头背景

    D2D1_COLOR_F border;          // 主分割线
    D2D1_COLOR_F border_subtle;   // 次要分割线
    D2D1_COLOR_F border_focus;    // 聚焦/激活边

    D2D1_COLOR_F text_primary;    // 主文本
    D2D1_COLOR_F text_secondary;  // 次文本
    D2D1_COLOR_F text_muted;      // 弱提示文本
    D2D1_COLOR_F text_accent;     // 强调色文本

    D2D1_COLOR_F accent;          // 主题强调色
    D2D1_COLOR_F accent_soft;     // 强调色浅底
    D2D1_COLOR_F danger;          // 错误/危险色
    D2D1_COLOR_F success;         // 成功/就绪色
    D2D1_COLOR_F warning;         // 警告/进行中

    D2D1_COLOR_F scrollbar_track;
    D2D1_COLOR_F scrollbar_thumb;

    // 文件类别专属色调（简洁清晰）
    D2D1_COLOR_F cat_color(FileCategory c) const {
        switch (c) {
            case FileCategory::Folder:     return hex_color(dark ? 0xF5B942 : 0xD99016);
            case FileCategory::Image:      return hex_color(dark ? 0x4ECDC4 : 0x1E9C94);
            case FileCategory::Video:      return hex_color(dark ? 0xA78BFA : 0x7C3AED);
            case FileCategory::Audio:      return hex_color(dark ? 0xF472B6 : 0xDB2777);
            case FileCategory::Code:       return hex_color(dark ? 0x60A5FA : 0x2563EB);
            case FileCategory::Document:   return hex_color(dark ? 0x94A3B8 : 0x475569);
            case FileCategory::Pdf:        return hex_color(dark ? 0xF87171 : 0xDC2626);
            case FileCategory::Archive:    return hex_color(dark ? 0xFB923C : 0xEA580C);
            case FileCategory::Executable: return hex_color(dark ? 0x34D399 : 0x059669);
            case FileCategory::Other:
            default:                       return hex_color(dark ? 0x64748B : 0x94A3B8);
        }
    }

    static Theme make_dark() {
        Theme t;
        t.dark = true;
        t.bg_window            = hex_color(0x0F1218);
        t.bg_sidebar           = hex_color(0x131720);
        t.bg_toolbar           = hex_color(0x131720);
        t.bg_status            = hex_color(0x11151D);
        t.bg_surface           = hex_color(0x1A1F2B);
        t.bg_input             = hex_color(0x0D1016);
        t.bg_hover             = hex_color(0x1F2635);
        t.bg_selected          = hex_color(0x4F8CFF, 0.22f);
        t.bg_selected_inactive = hex_color(0x64748B, 0.20f);
        t.bg_header            = hex_color(0x12161F);

        t.border               = hex_color(0x252C3B);
        t.border_subtle        = hex_color(0x1D2330);
        t.border_focus         = hex_color(0x4F8CFF);

        t.text_primary         = hex_color(0xE8EDF5);
        t.text_secondary       = hex_color(0x9AA6BC);
        t.text_muted           = hex_color(0x647087);
        t.text_accent          = hex_color(0x74A6FF);

        t.accent               = hex_color(0x4F8CFF);
        t.accent_soft          = hex_color(0x4F8CFF, 0.14f);
        t.danger               = hex_color(0xF87171);
        t.success              = hex_color(0x34D399);
        t.warning              = hex_color(0xFBBF24);

        t.scrollbar_track      = hex_color(0x000000, 0.0f);
        t.scrollbar_thumb      = hex_color(0x475569, 0.55f);
        return t;
    }

    static Theme make_light() {
        Theme t;
        t.dark = false;
        t.bg_window            = hex_color(0xFFFFFF);
        t.bg_sidebar           = hex_color(0xF4F6FA);
        t.bg_toolbar           = hex_color(0xF8FAFC);
        t.bg_status            = hex_color(0xF1F5F9);
        t.bg_surface           = hex_color(0xFFFFFF);
        t.bg_input             = hex_color(0xFFFFFF);
        t.bg_hover             = hex_color(0xEDF2F7);
        t.bg_selected          = hex_color(0x2563EB, 0.14f);
        t.bg_selected_inactive = hex_color(0x64748B, 0.12f);
        t.bg_header            = hex_color(0xF8FAFC);

        t.border               = hex_color(0xDDE3EC);
        t.border_subtle        = hex_color(0xEBEEF5);
        t.border_focus         = hex_color(0x2563EB);

        t.text_primary         = hex_color(0x0F172A);
        t.text_secondary       = hex_color(0x475569);
        t.text_muted           = hex_color(0x8896AB);
        t.text_accent          = hex_color(0x2563EB);

        t.accent               = hex_color(0x2563EB);
        t.accent_soft          = hex_color(0x2563EB, 0.10f);
        t.danger               = hex_color(0xDC2626);
        t.success              = hex_color(0x059669);
        t.warning              = hex_color(0xD97706);

        t.scrollbar_track      = hex_color(0x000000, 0.0f);
        t.scrollbar_thumb      = hex_color(0x94A3B8, 0.55f);
        return t;
    }
};

} // namespace cppep
