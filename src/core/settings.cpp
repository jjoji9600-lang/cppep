#include "settings.h"
#include "format.h"
#include <shlobj.h>
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace cppep {

namespace {

// 轻量 JSON 字符串转义（UTF-8）
std::string json_escape(const std::wstring& ws) {
    std::string s = wide_to_utf8(ws);
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

// 极简 JSON 键值行扫描辅助（无第三方依赖，够用、快速、稳定）
std::string json_unescape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char n = raw[++i];
            switch (n) {
                case '\"': out.push_back('\"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (i + 4 < raw.size()) {
                        unsigned code = 0;
                        if (std::sscanf(raw.c_str() + i + 1, "%4x", &code) == 1) {
                            if (code < 0x80) out.push_back(static_cast<char>(code));
                        }
                        i += 4;
                    }
                    break;
                default: out.push_back(n); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool parse_quoted(const std::string& line, size_t start_pos, std::string& out_val, size_t* out_end = nullptr) {
    size_t q1 = line.find('\"', start_pos);
    if (q1 == std::string::npos) return false;
    std::string raw;
    size_t i = q1 + 1;
    while (i < line.size()) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            raw.push_back(line[i]);
            raw.push_back(line[i + 1]);
            i += 2;
        } else if (line[i] == '\"') {
            out_val = json_unescape(raw);
            if (out_end) *out_end = i + 1;
            return true;
        } else {
            raw.push_back(line[i++]);
        }
    }
    return false;
}

bool extract_int_field(const std::string& line, const char* key, int& out_val) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = line.find(pat);
    if (p == std::string::npos) return false;
    size_t colon = line.find(':', p + pat.size());
    if (colon == std::string::npos) return false;
    out_val = std::atoi(line.c_str() + colon + 1);
    return true;
}

bool extract_float_field(const std::string& line, const char* key, float& out_val) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = line.find(pat);
    if (p == std::string::npos) return false;
    size_t colon = line.find(':', p + pat.size());
    if (colon == std::string::npos) return false;
    out_val = static_cast<float>(std::atof(line.c_str() + colon + 1));
    return true;
}

bool extract_bool_field(const std::string& line, const char* key, bool& out_val) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = line.find(pat);
    if (p == std::string::npos) return false;
    size_t colon = line.find(':', p + pat.size());
    if (colon == std::string::npos) return false;
    if (line.find("true", colon) != std::string::npos) out_val = true;
    else if (line.find("false", colon) != std::string::npos) out_val = false;
    return true;
}

bool extract_str_field(const std::string& line, const char* key, std::wstring& out_val) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = line.find(pat);
    if (p == std::string::npos) return false;
    size_t colon = line.find(':', p + pat.size());
    if (colon == std::string::npos) return false;
    std::string s;
    if (!parse_quoted(line, colon + 1, s)) return false;
    out_val = utf8_to_wide(s);
    return true;
}

} // namespace

std::wstring get_settings_path() {
    PWSTR appdata = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) && appdata) {
        dir = join_path(appdata, L"cppep");
        CoTaskMemFree(appdata);
    } else {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = parent_path(exe);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    return join_path(dir, L"session.json");
}

bool save_settings(const AppSettings& s) {
    std::wstring path = get_settings_path();
    std::string out;
    out.reserve(2048);
    auto append_f = [&](const char* k, float v) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "  \"%s\": %.2f,\n", k, v);
        out += buf;
    };
    auto append_i = [&](const char* k, int v) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "  \"%s\": %d,\n", k, v);
        out += buf;
    };
    auto append_b = [&](const char* k, bool v) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "  \"%s\": %s,\n", k, v ? "true" : "false");
        out += buf;
    };

    out += "{\n";
    append_i("win_x", s.win_x);
    append_i("win_y", s.win_y);
    append_i("win_w", s.win_w);
    append_i("win_h", s.win_h);
    append_b("maximized", s.maximized);
    append_b("dark_theme", s.dark_theme);
    append_b("dual_pane", s.dual_pane);
    append_f("split_ratio", s.split_ratio);
    append_b("show_hidden", s.show_hidden);
    append_b("folder_sizes", s.folder_sizes);
    append_f("grid_card_w", s.grid_card_w);
    append_f("col_w_modified", s.col_w_modified);
    append_f("col_w_type", s.col_w_type);
    append_f("col_w_size", s.col_w_size);
    append_i("left_active", s.left_active);
    append_i("right_active", s.right_active);

    auto write_tabs = [&](const char* key, const std::vector<SavedTab>& tabs) {
        out += std::string("  \"") + key + "\": [\n";
        for (size_t i = 0; i < tabs.size(); ++i) {
            char tail[96];
            std::snprintf(tail, sizeof(tail), ", \"sort_col\": %u, \"sort_asc\": %s, \"view_mode\": %u }%s\n",
                          tabs[i].sort_col, tabs[i].sort_asc ? "true" : "false", tabs[i].view_mode,
                          (i + 1 < tabs.size()) ? "," : "");
            out += "    { \"path\": \"" + json_escape(tabs[i].path) + "\"" + tail;
        }
        out += "  ],\n";
    };
    write_tabs("left_tabs", s.left_tabs);
    write_tabs("right_tabs", s.right_tabs);

    out += "  \"workspaces\": [\n";
    for (size_t i = 0; i < s.workspaces.size(); ++i) {
        out += "    { \"name\": \"" + json_escape(s.workspaces[i].name) + "\", \"paths\": [";
        for (size_t j = 0; j < s.workspaces[i].paths.size(); ++j) {
            if (j > 0) out += ", ";
            out += "\"" + json_escape(s.workspaces[i].paths[j]) + "\"";
        }
        out += std::string("] }") + ((i + 1 < s.workspaces.size()) ? "," : "") + "\n";
    }
    out += "  ]\n}\n";

    // 使用 Win32 宽路径写入 UTF-8 文件（避免 MinGW fstream 宽路径兼容问题）
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == out.size();
}

bool load_settings(AppSettings& out) {
    std::wstring path = get_settings_path();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    DWORD fsize = GetFileSize(h, nullptr);
    if (fsize == INVALID_FILE_SIZE || fsize == 0 || fsize > 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    std::string content(fsize, '\0');
    DWORD read = 0;
    ReadFile(h, content.data(), fsize, &read, nullptr);
    CloseHandle(h);
    content.resize(read);

    std::istringstream iss(content);
    std::string line;
    enum class Section { Root, LeftTabs, RightTabs, Workspaces };
    Section sec = Section::Root;

    while (std::getline(iss, line)) {
        if (line.find("\"left_tabs\"") != std::string::npos) { sec = Section::LeftTabs; continue; }
        if (line.find("\"right_tabs\"") != std::string::npos) { sec = Section::RightTabs; continue; }
        if (line.find("\"workspaces\"") != std::string::npos) { sec = Section::Workspaces; continue; }
        if (line.find("  ]") != std::string::npos && line.find("    ") != 0) { sec = Section::Root; continue; }

        if (sec == Section::Root) {
            extract_int_field(line, "win_x", out.win_x);
            extract_int_field(line, "win_y", out.win_y);
            extract_int_field(line, "win_w", out.win_w);
            extract_int_field(line, "win_h", out.win_h);
            extract_bool_field(line, "maximized", out.maximized);
            extract_bool_field(line, "dark_theme", out.dark_theme);
            extract_bool_field(line, "dual_pane", out.dual_pane);
            extract_float_field(line, "split_ratio", out.split_ratio);
            extract_bool_field(line, "show_hidden", out.show_hidden);
            extract_bool_field(line, "folder_sizes", out.folder_sizes);
            extract_float_field(line, "grid_card_w", out.grid_card_w);
            extract_float_field(line, "col_w_modified", out.col_w_modified);
            extract_float_field(line, "col_w_type", out.col_w_type);
            extract_float_field(line, "col_w_size", out.col_w_size);
            extract_int_field(line, "left_active", out.left_active);
            extract_int_field(line, "right_active", out.right_active);
        } else if (sec == Section::LeftTabs || sec == Section::RightTabs) {
            std::wstring p;
            if (extract_str_field(line, "path", p) && !p.empty()) {
                SavedTab tb;
                tb.path = p;
                int sc = 0, vm = 0;
                if (extract_int_field(line, "sort_col", sc)) tb.sort_col = static_cast<uint8_t>(sc);
                extract_bool_field(line, "sort_asc", tb.sort_asc);
                if (extract_int_field(line, "view_mode", vm)) tb.view_mode = static_cast<uint8_t>(vm);
                if (sec == Section::LeftTabs) out.left_tabs.push_back(std::move(tb));
                else out.right_tabs.push_back(std::move(tb));
            }
        } else if (sec == Section::Workspaces) {
            std::wstring nm;
            if (extract_str_field(line, "name", nm) && !nm.empty()) {
                SavedWorkspace ws;
                ws.name = nm;
                size_t arr = line.find("\"paths\"");
                if (arr != std::string::npos) {
                    size_t lb = line.find('[', arr);
                    size_t rb = line.find(']', arr);
                    if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
                        size_t cur = lb + 1;
                        while (cur < rb) {
                            std::string item;
                            size_t next_pos = 0;
                            if (!parse_quoted(line, cur, item, &next_pos) || next_pos > rb) break;
                            ws.paths.push_back(utf8_to_wide(item));
                            cur = next_pos;
                        }
                    }
                }
                if (!ws.paths.empty()) out.workspaces.push_back(std::move(ws));
            }
        }
    }

    // 安全边界钳制
    out.split_ratio = std::clamp(out.split_ratio, 0.25f, 0.75f);
    out.grid_card_w = std::clamp(out.grid_card_w, 96.0f, 256.0f);
    out.col_w_modified = std::clamp(out.col_w_modified, 90.0f, 280.0f);
    out.col_w_type = std::clamp(out.col_w_type, 56.0f, 200.0f);
    out.col_w_size = std::clamp(out.col_w_size, 72.0f, 220.0f);
    return true;
}

} // namespace cppep
