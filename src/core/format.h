#pragma once

#include "types.h"
#include <windows.h>
#include <algorithm>
#include <cwctype>
#include <cstdio>
#include <sstream>
#include <iomanip>

namespace cppep {

// 宽字符转小写（ASCII 快速路径，非 ASCII 走 towlower）
inline wchar_t fast_tolower(wchar_t c) {
    if (c >= L'A' && c <= L'Z') return static_cast<wchar_t>(c + (L'a' - L'A'));
    if (c < 128) return c;
    return static_cast<wchar_t>(std::towlower(c));
}

inline std::wstring to_lower_copy(const std::wstring& s) {
    std::wstring out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = fast_tolower(s[i]);
    }
    return out;
}

// UTF-8 <-> UTF-16 转换工具
inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

// 高性能零分配自然排序比较器（类似 StrCmpLogicalW，但在十万文件排序中更快、无 COM/Locale 开销）
inline int natural_compare_icase(const std::wstring& a, const std::wstring& b) {
    size_t ia = 0, ib = 0;
    const size_t na = a.size(), nb = b.size();

    while (ia < na && ib < nb) {
        wchar_t ca = a[ia];
        wchar_t cb = b[ib];
        bool da = (ca >= L'0' && ca <= L'9');
        bool db = (cb >= L'0' && cb <= L'9');

        if (da && db) {
            // 跳过前导零并记录位数，按数值大小比较
            size_t za = ia, zb = ib;
            while (ia < na && a[ia] == L'0') ++ia;
            while (ib < nb && b[ib] == L'0') ++ib;

            size_t sa = ia, sb = ib;
            while (ia < na && a[ia] >= L'0' && a[ia] <= L'9') ++ia;
            while (ib < nb && b[ib] >= L'0' && b[ib] <= L'9') ++ib;

            size_t la = ia - sa;
            size_t lb = ib - sb;
            if (la != lb) return (la < lb) ? -1 : 1;

            for (size_t k = 0; k < la; ++k) {
                if (a[sa + k] != b[sb + k]) {
                    return (a[sa + k] < b[sb + k]) ? -1 : 1;
                }
            }
            // 数值相等时，前导零少的排前面，保证严格弱序
            size_t lead_a = sa - za;
            size_t lead_b = sb - zb;
            if (lead_a != lead_b) return (lead_a < lead_b) ? -1 : 1;
        } else {
            wchar_t la = fast_tolower(ca);
            wchar_t lb = fast_tolower(cb);
            if (la != lb) return (la < lb) ? -1 : 1;
            ++ia;
            ++ib;
        }
    }
    if (ia == na && ib == nb) return 0;
    return (ia < na) ? 1 : -1;
}

// 格式化字节大小，例如 "1.24 GB"
inline std::wstring format_bytes(uint64_t bytes) {
    static const wchar_t* units[] = { L"B", L"KB", L"MB", L"GB", L"TB", L"PB" };
    double val = static_cast<double>(bytes);
    int unit = 0;
    while (val >= 1024.0 && unit < 5) {
        val /= 1024.0;
        ++unit;
    }
    wchar_t buf[64];
    if (unit == 0) {
        std::swprintf(buf, 64, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (val >= 100.0) {
        std::swprintf(buf, 64, L"%.0f %ls", val, units[unit]);
    } else if (val >= 10.0) {
        std::swprintf(buf, 64, L"%.1f %ls", val, units[unit]);
    } else {
        std::swprintf(buf, 64, L"%.2f %ls", val, units[unit]);
    }
    return buf;
}

// 格式化 FILETIME 为本地时间 "YYYY-MM-DD HH:MM"
inline std::wstring format_filetime(uint64_t ft64) {
    if (ft64 == 0) return L"—";
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(ft64 & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((ft64 >> 32) & 0xFFFFFFFFULL);
    FILETIME local_ft;
    SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&ft, &local_ft) || !FileTimeToSystemTime(&local_ft, &st)) {
        return L"—";
    }
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%04u-%02u-%02u %02u:%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

// 规范化路径（统一反斜杠，保留盘符根反斜杠，去除非根尾部反斜杠）
inline std::wstring normalize_path(std::wstring path) {
    for (auto& ch : path) {
        if (ch == L'/') ch = L'\\';
    }
    // 合并多余反斜杠（保留 UNC 前缀 \\）
    std::wstring clean;
    clean.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == L'\\' && i > 0 && path[i - 1] == L'\\') {
            if (i == 1) clean.push_back(L'\\');
            continue;
        }
        clean.push_back(path[i]);
    }
    // 去掉尾部反斜杠，但 "C:\" 保持不变
    while (clean.size() > 3 && clean.back() == L'\\') {
        clean.pop_back();
    }
    if (clean.size() == 2 && clean[1] == L':') {
        clean.push_back(L'\\');
    }
    return clean;
}

// 拼接路径
inline std::wstring join_path(const std::wstring& base, const std::wstring& child) {
    if (base.empty()) return child;
    if (child.empty()) return base;
    if (base.back() == L'\\' || base.back() == L'/') {
        return base + child;
    }
    return base + L"\\" + child;
}

// 获取 FileEntry 的完整路径（根项按需拼接零额外内存，Tree-in-Details 子项直接取 full_path）
inline std::wstring entry_full_path(const std::wstring& root_dir, const FileEntry& e) {
    return e.full_path.empty() ? join_path(root_dir, e.name) : e.full_path;
}

// 获取父目录
inline std::wstring parent_path(const std::wstring& path) {
    std::wstring p = normalize_path(path);
    if (p.size() <= 3 && p.size() >= 2 && p[1] == L':') {
        return p; // 已经是盘符根目录
    }
    size_t pos = p.find_last_of(L'\\');
    if (pos == std::wstring::npos) return p;
    if (pos == 2 && p[1] == L':') return p.substr(0, 3); // 返回 "C:\"
    if (pos == 0) return L"\\";
    return p.substr(0, pos);
}

// 获取路径最后一段名称（用于标签页标题）
inline std::wstring path_leaf_name(const std::wstring& path) {
    std::wstring p = normalize_path(path);
    if (p.size() <= 3 && p.size() >= 2 && p[1] == L':') {
        return p;
    }
    size_t pos = p.find_last_of(L'\\');
    if (pos == std::wstring::npos || pos + 1 >= p.size()) return p;
    return p.substr(pos + 1);
}

// 启动命令行参数解析结果（支持 /select,path、虚拟 shell 路径回退与普通路径）
struct LaunchTarget {
    std::wstring dir_to_open;          // 要在 cppep 中打开的目录
    std::wstring select_filename;      // 打开后自动高亮定位的文件/目录名
    bool delegate_to_explorer = false; // 遇到 ::{CLSID} / shell:... 虚拟路径时转交 explorer.exe
    std::wstring raw_arg;
};

inline bool is_virtual_shell_path(const std::wstring& s) {
    if (s.empty()) return false;
    if (s.rfind(L"::{", 0) == 0) return true;
    std::wstring low = to_lower_copy(s);
    return low.rfind(L"shell:", 0) == 0;
}

// 解析来自命令行、浏览器「在文件夹中显示」或注册表的启动参数
inline LaunchTarget parse_launch_arg(const std::wstring& raw_input) {
    LaunchTarget out;
    out.raw_arg = raw_input;
    std::wstring s = raw_input;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    if (s.size() >= 2 && s.front() == L'\"' && s.back() == L'\"') {
        s = s.substr(1, s.size() - 2);
    }
    if (s.empty()) return out;

    // 虚拟路径（控制面板 / 回收站 / 此电脑等）安全转交原生 explorer.exe
    if (is_virtual_shell_path(s)) {
        out.delegate_to_explorer = true;
        return out;
    }

    // 处理 /select,<path> 或 /select:<path>（浏览器「在文件夹中显示」常用参数）
    std::wstring low = to_lower_copy(s);
    if (low.rfind(L"/select,", 0) == 0 || low.rfind(L"/select:", 0) == 0) {
        std::wstring target = s.substr(8);
        while (!target.empty() && (target.front() == L' ' || target.front() == L'\t')) target.erase(target.begin());
        if (target.size() >= 2 && target.front() == L'\"' && target.back() == L'\"') {
            target = target.substr(1, target.size() - 2);
        }
        if (is_virtual_shell_path(target)) {
            out.delegate_to_explorer = true;
            return out;
        }
        target = normalize_path(target);
        out.dir_to_open = parent_path(target);
        std::wstring leaf = path_leaf_name(target);
        if (leaf != target) {
            out.select_filename = leaf;
        }
        return out;
    }

    out.dir_to_open = normalize_path(s);
    return out;
}

// 为 Windows Terminal (-d "...") 安全转义目录参数，修复 C:\ 尾部反斜杠转义引号导致的 0x8007010b 错误
inline std::wstring format_wt_dir_arg(const std::wstring& dir_path) {
    std::wstring p = normalize_path(dir_path);
    size_t trailing_bs = 0;
    while (trailing_bs < p.size() && p[p.size() - 1 - trailing_bs] == L'\\') {
        ++trailing_bs;
    }
    // 闭合引号前若存在反斜杠，必须按 Win32 CRT 解析规则加倍转义
    std::wstring escaped = p + std::wstring(trailing_bs, L'\\');
    return L"-d \"" + escaped + L"\"";
}

// 为 PowerShell -LiteralPath '...' 单引号安全转义（兼容盘符根、空格、方括号与中文）
inline std::wstring escape_ps_single_quoted(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 4);
    for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out.push_back(c);
    }
    return out;
}

// 根据小写扩展名判定文件类别与可读类型名
inline FileCategory classify_extension(const std::wstring& ext, bool is_dir, std::wstring& type_label) {
    if (is_dir) {
        type_label = L"文件夹";
        return FileCategory::Folder;
    }
    if (ext.empty()) {
        type_label = L"文件";
        return FileCategory::Other;
    }
    auto in_list = [&](std::initializer_list<const wchar_t*> lst) {
        for (auto* item : lst) {
            if (ext == item) return true;
        }
        return false;
    };

    if (in_list({ L"png", L"jpg", L"jpeg", L"bmp", L"gif", L"webp", L"ico", L"tif", L"tiff", L"svg", L"heic", L"avif" })) {
        type_label = L"图像";
        return FileCategory::Image;
    }
    if (in_list({ L"mp4", L"mkv", L"avi", L"mov", L"wmv", L"flv", L"webm", L"m4v" })) {
        type_label = L"视频";
        return FileCategory::Video;
    }
    if (in_list({ L"mp3", L"wav", L"flac", L"aac", L"ogg", L"m4a", L"wma", L"opus" })) {
        type_label = L"音频";
        return FileCategory::Audio;
    }
    if (in_list({ L"c", L"cc", L"cpp", L"cxx", L"h", L"hpp", L"hxx", L"rs", L"py", L"js", L"ts", L"tsx", L"jsx",
                  L"go", L"java", L"cs", L"rb", L"php", L"lua", L"sh", L"ps1", L"bat", L"cmd", L"json", L"toml",
                  L"yaml", L"yml", L"xml", L"html", L"css", L"scss", L"sql", L"cmake", L"ini", L"cfg", L"conf" })) {
        type_label = L"代码";
        return FileCategory::Code;
    }
    if (ext == L"pdf") {
        type_label = L"PDF";
        return FileCategory::Pdf;
    }
    if (in_list({ L"txt", L"md", L"markdown", L"rst", L"log", L"csv", L"doc", L"docx", L"xls", L"xlsx", L"ppt", L"pptx", L"rtf" })) {
        type_label = L"文档";
        return FileCategory::Document;
    }
    if (in_list({ L"zip", L"7z", L"rar", L"tar", L"gz", L"bz2", L"xz", L"zst", L"iso", L"cab" })) {
        type_label = L"压缩包";
        return FileCategory::Archive;
    }
    if (in_list({ L"exe", L"msi", L"dll", L"sys", L"com", L"appx", L"msix", L"lnk" })) {
        type_label = L"程序";
        return FileCategory::Executable;
    }

    // 其它扩展名显示大写后缀
    type_label.reserve(ext.size() + 3);
    for (wchar_t c : ext) {
        type_label.push_back(static_cast<wchar_t>(std::towupper(c)));
    }
    type_label += L" 文件";
    return FileCategory::Other;
}

// 判断是否为支持文本快速预览的扩展名
inline bool is_text_previewable(const std::wstring& ext) {
    static const wchar_t* kExts[] = {
        L"txt", L"md", L"markdown", L"log", L"csv", L"json", L"xml", L"yaml", L"yml", L"toml",
        L"ini", L"cfg", L"conf", L"c", L"cc", L"cpp", L"cxx", L"h", L"hpp", L"rs", L"py",
        L"js", L"ts", L"tsx", L"jsx", L"html", L"htm", L"css", L"scss", L"go", L"java",
        L"cs", L"sh", L"ps1", L"bat", L"cmd", L"sql", L"cmake", L"gitignore", L"env", L"Makefile"
    };
    for (auto* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

// 判断是否为支持 WIC 解码的图片扩展名
inline bool is_wic_image_ext(const std::wstring& ext) {
    return ext == L"png" || ext == L"jpg" || ext == L"jpeg" || ext == L"bmp" ||
           ext == L"gif" || ext == L"ico" || ext == L"tif" || ext == L"tiff" || ext == L"webp";
}

// 多关键字大小写不敏感匹配与相关性打分（返回 0 表示不匹配）
inline int match_query_tokens(const std::wstring& name, const std::vector<std::wstring>& lower_tokens) {
    if (lower_tokens.empty()) return 1;
    std::wstring lower = to_lower_copy(name);
    int score = 0;
    for (const auto& tok : lower_tokens) {
        size_t pos = lower.find(tok);
        if (pos == std::wstring::npos) return 0;
        if (pos == 0) {
            score += 40; // 前缀匹配加高分
        } else if (lower[pos - 1] == L'_' || lower[pos - 1] == L'-' || lower[pos - 1] == L' ' || lower[pos - 1] == L'.') {
            score += 25; // 词边界匹配
        } else {
            score += 10;
        }
        if (lower == tok) score += 60; // 完全匹配
    }
    // 名称越短通常越相关
    int penalty = static_cast<int>(std::min<size_t>(lower.size(), 80)) / 4;
    return std::max(1, score - penalty);
}

// 将查询串按空格拆分为小写 token
inline std::vector<std::wstring> split_query_tokens(const std::wstring& query) {
    std::vector<std::wstring> tokens;
    std::wstring cur;
    for (wchar_t c : query) {
        if (c == L' ' || c == L'\t') {
            if (!cur.empty()) {
                tokens.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(fast_tolower(c));
        }
    }
    if (!cur.empty()) tokens.push_back(cur);
    return tokens;
}

// 文件列表排序器
inline void sort_entry_indices(const std::vector<FileEntry>& entries,
                               std::vector<uint32_t>& indices,
                               const SortSpec& spec) {
    std::sort(indices.begin(), indices.end(), [&](uint32_t ia, uint32_t ib) {
        const auto& a = entries[ia];
        const auto& b = entries[ib];

        if (spec.folders_first && a.is_dir != b.is_dir) {
            return a.is_dir > b.is_dir;
        }

        int cmp = 0;
        switch (spec.column) {
            case SortColumn::Name:
                cmp = natural_compare_icase(a.name, b.name);
                break;
            case SortColumn::Modified:
                if (a.mtime != b.mtime) cmp = (a.mtime < b.mtime) ? -1 : 1;
                else cmp = natural_compare_icase(a.name, b.name);
                break;
            case SortColumn::Type:
                cmp = natural_compare_icase(a.type_label, b.type_label);
                if (cmp == 0) cmp = natural_compare_icase(a.name, b.name);
                break;
            case SortColumn::Size:
                if (a.size != b.size) cmp = (a.size < b.size) ? -1 : 1;
                else cmp = natural_compare_icase(a.name, b.name);
                break;
        }
        return spec.ascending ? (cmp < 0) : (cmp > 0);
    });
}

} // namespace cppep
