#include "win_fs.h"
#include "../core/format.h"
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>

namespace cppep {

namespace {

inline uint64_t filetime_to_u64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

inline uint64_t size_from_find(const WIN32_FIND_DATAW& fd) {
    return (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | static_cast<uint64_t>(fd.nFileSizeLow);
}

inline std::wstring extract_lower_ext(const std::wstring& name, bool is_dir) {
    if (is_dir) return {};
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size()) {
        return {};
    }
    std::wstring ext;
    ext.reserve(name.size() - dot - 1);
    for (size_t i = dot + 1; i < name.size(); ++i) {
        ext.push_back(fast_tolower(name[i]));
    }
    return ext;
}

inline std::wstring format_win_error(DWORD err) {
    if (err == 0) return L"";
    wchar_t* buf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring msg;
    if (len > 0 && buf) {
        msg.assign(buf, len);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
        LocalFree(buf);
    } else {
        msg = L"错误代码 " + std::to_wstring(err);
    }
    return msg;
}

// 构造双空结尾的宽字符列表，供 SHFileOperationW 使用
std::vector<wchar_t> build_double_null_list(const std::vector<std::wstring>& paths) {
    std::vector<wchar_t> buf;
    size_t total = 1;
    for (const auto& p : paths) total += p.size() + 1;
    buf.reserve(total);
    for (const auto& p : paths) {
        std::wstring norm = normalize_path(p);
        buf.insert(buf.end(), norm.begin(), norm.end());
        buf.push_back(L'\0');
    }
    buf.push_back(L'\0');
    return buf;
}

// 递归统计文件总数（用于复制/删除进度条）
uint64_t count_items_recursive(const std::wstring& path, const std::atomic<bool>& cancel_flag, uint64_t limit = 50000) {
    if (cancel_flag.load(std::memory_order_relaxed)) return 0;
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return 1;
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return 1; // 不穿透符号链接

    uint64_t count = 1;
    std::vector<std::wstring> stack;
    stack.push_back(path);

    while (!stack.empty() && count < limit) {
        if (cancel_flag.load(std::memory_order_relaxed)) break;
        std::wstring cur = std::move(stack.back());
        stack.pop_back();

        std::wstring pattern = join_path(cur, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            ++count;
            if (count >= limit) break;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                stack.push_back(join_path(cur, fd.cFileName));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return count;
}

// 递归复制单个目录或文件，支持即时取消与进度汇报
bool copy_item_recursive(const std::wstring& src,
                         const std::wstring& dst,
                         const std::atomic<bool>& cancel_flag,
                         uint64_t& completed,
                         uint64_t total,
                         const OpProgressCallback& on_progress,
                         std::wstring& out_error) {
    if (cancel_flag.load(std::memory_order_relaxed)) {
        out_error = L"操作已取消";
        return false;
    }

    DWORD attr = GetFileAttributesW(src.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        out_error = L"无法访问: " + src + L" (" + format_win_error(GetLastError()) + L")";
        return false;
    }

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        // 避免将目录复制到自身子目录
        std::wstring nsrc = to_lower_copy(normalize_path(src));
        std::wstring ndst = to_lower_copy(normalize_path(dst));
        if (ndst == nsrc || (ndst.size() > nsrc.size() && ndst.compare(0, nsrc.size(), nsrc) == 0 && ndst[nsrc.size()] == L'\\')) {
            out_error = L"不能将文件夹复制到其自身子目录中";
            return false;
        }

        if (!CreateDirectoryW(dst.c_str(), nullptr)) {
            DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS) {
                out_error = L"创建目录失败: " + dst + L" (" + format_win_error(err) + L")";
                return false;
            }
        }
        ++completed;
        if (on_progress) on_progress(completed, total, path_leaf_name(src));

        std::wstring pattern = join_path(src, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) {
            return true;
        }
        bool ok = true;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            std::wstring child_src = join_path(src, fd.cFileName);
            std::wstring child_dst = join_path(dst, fd.cFileName);
            if (!copy_item_recursive(child_src, child_dst, cancel_flag, completed, total, on_progress, out_error)) {
                ok = false;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return ok;
    } else {
        if (on_progress) on_progress(completed, total, path_leaf_name(src));
        BOOL cancel_win = FALSE;
        // 使用 CopyFileExW，以便大文件传输也能响应状态检查
        struct Ctx { const std::atomic<bool>* flag; };
        Ctx ctx{ &cancel_flag };
        auto progress_fn = [](LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
                              DWORD, DWORD, HANDLE, HANDLE, LPVOID data) -> DWORD {
            auto* c = static_cast<Ctx*>(data);
            return c->flag->load(std::memory_order_relaxed) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
        };
        if (!CopyFileExW(src.c_str(), dst.c_str(), progress_fn, &ctx, &cancel_win, 0)) {
            DWORD err = GetLastError();
            if (err == ERROR_REQUEST_ABORTED || cancel_flag.load(std::memory_order_relaxed)) {
                out_error = L"操作已取消";
            } else {
                out_error = L"复制失败: " + path_leaf_name(src) + L" (" + format_win_error(err) + L")";
            }
            return false;
        }
        ++completed;
        if (on_progress) on_progress(completed, total, path_leaf_name(src));
        return true;
    }
}

// 递归永久删除单个文件或目录
bool delete_item_permanent_recursive(const std::wstring& path,
                                     const std::atomic<bool>& cancel_flag,
                                     uint64_t& completed,
                                     uint64_t total,
                                     const OpProgressCallback& on_progress,
                                     std::wstring& out_error) {
    if (cancel_flag.load(std::memory_order_relaxed)) {
        out_error = L"操作已取消";
        return false;
    }
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        return true; // 已不存在视为成功
    }
    if (attr & FILE_ATTRIBUTE_READONLY) {
        SetFileAttributesW(path.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
    }

    if ((attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::wstring pattern = join_path(path, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            bool ok = true;
            do {
                if (fd.cFileName[0] == L'.' &&
                    (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                    continue;
                }
                if (!delete_item_permanent_recursive(join_path(path, fd.cFileName),
                                                     cancel_flag, completed, total, on_progress, out_error)) {
                    ok = false;
                    break;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            if (!ok) return false;
        }
        if (!RemoveDirectoryW(path.c_str())) {
            out_error = L"删除目录失败: " + path_leaf_name(path) + L" (" + format_win_error(GetLastError()) + L")";
            return false;
        }
    } else if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        // 符号链接目录直接 RemoveDirectoryW，避免误删目标内容
        if (!RemoveDirectoryW(path.c_str())) {
            out_error = L"删除链接失败: " + path_leaf_name(path) + L" (" + format_win_error(GetLastError()) + L")";
            return false;
        }
    } else {
        if (!DeleteFileW(path.c_str())) {
            out_error = L"删除文件失败: " + path_leaf_name(path) + L" (" + format_win_error(GetLastError()) + L")";
            return false;
        }
    }
    ++completed;
    if (on_progress && (completed % 8 == 0 || completed == total)) {
        on_progress(completed, total, path_leaf_name(path));
    }
    return true;
}

} // namespace

EnumResult enumerate_directory(const std::wstring& dir_path,
                               bool show_hidden,
                               const std::atomic<uint64_t>* active_gen,
                               uint64_t my_gen) {
    EnumResult res;
    res.path = normalize_path(dir_path);

    auto t0 = std::chrono::steady_clock::now();

    // 对网络路径先执行 2.5s 异步超时探测，防止休眠 NAS 让枚举线程无限卡死
    if (is_network_path(res.path)) {
        bool exists = false, is_dir = false;
        if (!probe_path_with_timeout(res.path, 2500, exists, is_dir)) {
            res.ok = false;
            res.error = L"网络路径响应超时（已跳过防卡死）";
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }
        if (!exists || !is_dir) {
            res.ok = false;
            res.error = L"网络路径不存在或无法访问";
            auto t1 = std::chrono::steady_clock::now();
            res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }
    }

    std::wstring pattern = join_path(res.path, L"*");
    WIN32_FIND_DATAW fd{};
    // FindExInfoBasic 跳过 8.3 短文件名填充，FIND_FIRST_EX_LARGE_FETCH 使用大内核缓冲区
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
            res.ok = true;
        } else {
            res.ok = false;
            res.error = format_win_error(err);
        }
        auto t1 = std::chrono::steady_clock::now();
        res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return res;
    }

    res.entries.reserve(256);
    uint32_t iter = 0;
    do {
        if (active_gen && (iter & 511) == 0 && active_gen->load(std::memory_order_relaxed) != my_gen) {
            res.cancelled = true;
            FindClose(h);
            return res;
        }
        ++iter;

        const wchar_t* fn = fd.cFileName;
        if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
            continue;
        }

        const DWORD attrs = fd.dwFileAttributes;
        const bool is_hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
        const bool is_system = (attrs & FILE_ATTRIBUTE_SYSTEM) != 0;
        if (!show_hidden && is_hidden) {
            continue;
        }

        FileEntry e;
        e.name = fn;
        e.attributes = attrs;
        e.is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.is_hidden = is_hidden;
        e.is_system = is_system;
        e.is_symlink = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        e.mtime = filetime_to_u64(fd.ftLastWriteTime);
        e.size = e.is_dir ? 0 : size_from_find(fd);
        e.ext = extract_lower_ext(e.name, e.is_dir);
        e.category = classify_extension(e.ext, e.is_dir, e.type_label);

        if (e.is_dir) {
            ++res.folder_count;
        } else {
            ++res.file_count;
            res.total_size += e.size;
        }
        res.entries.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.ok = true;
    return res;
}

uint64_t compute_folder_size_fast(const std::wstring& dir_path,
                                  const std::atomic<uint64_t>* active_gen,
                                  uint64_t my_gen,
                                  bool& out_cancelled,
                                  uint64_t* out_file_count,
                                  uint64_t* out_dir_count) {
    out_cancelled = false;
    uint64_t total_bytes = 0;
    uint64_t files = 0;
    uint64_t dirs = 0;
    std::vector<std::wstring> stack;
    stack.reserve(64);
    stack.push_back(normalize_path(dir_path));

    uint32_t ticks = 0;
    while (!stack.empty()) {
        if (active_gen && (ticks & 63) == 0 && active_gen->load(std::memory_order_relaxed) != my_gen) {
            out_cancelled = true;
            return total_bytes;
        }
        ++ticks;

        std::wstring cur = std::move(stack.back());
        stack.pop_back();

        std::wstring pattern = join_path(cur, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        do {
            if (active_gen && (ticks & 511) == 0 && active_gen->load(std::memory_order_relaxed) != my_gen) {
                FindClose(h);
                out_cancelled = true;
                return total_bytes;
            }
            ++ticks;

            const wchar_t* fn = fd.cFileName;
            if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
                continue;
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // 跳过符号链接/联接点，防止无限循环与重复统计
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    ++dirs;
                    stack.push_back(join_path(cur, fn));
                }
            } else {
                ++files;
                total_bytes += size_from_find(fd);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    if (out_file_count) *out_file_count = files;
    if (out_dir_count) *out_dir_count = dirs;
    return total_bytes;
}

std::vector<DriveInfo> get_drives() {
    std::vector<DriveInfo> out;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        DriveInfo di;
        wchar_t letter = static_cast<wchar_t>(L'A' + i);
        di.root = { letter, L':', L'\\', L'\0' };
        di.root.resize(3);
        di.drive_type = GetDriveTypeW(di.root.c_str());

        // 对网络驱动器谨慎处理，避免休眠 NAS 造成 SMB 超时卡死
        if (di.drive_type == DRIVE_REMOTE) {
            di.label = L"网络盘";
            di.ready = false;
            out.push_back(std::move(di));
            continue;
        }

        // 跳过没有介质的软驱/光驱阻塞
        UINT old_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
        wchar_t vol_name[MAX_PATH] = {};
        BOOL vol_ok = GetVolumeInformationW(di.root.c_str(), vol_name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0);
        if (vol_ok) {
            di.label = vol_name[0] ? vol_name : (di.drive_type == DRIVE_REMOVABLE ? L"可移动磁盘" : L"本地磁盘");
            ULARGE_INTEGER avail{}, total{}, free_b{};
            if (GetDiskFreeSpaceExW(di.root.c_str(), &avail, &total, &free_b)) {
                di.total_bytes = total.QuadPart;
                di.free_bytes = free_b.QuadPart;
                di.ready = true;
            }
        } else {
            di.label = (di.drive_type == DRIVE_CDROM) ? L"光驱" : L"未就绪";
            di.ready = false;
        }
        SetErrorMode(old_mode);
        out.push_back(std::move(di));
    }
    return out;
}

std::vector<QuickLink> get_quick_links() {
    std::vector<QuickLink> links;
    auto add_known = [&](REFKNOWNFOLDERID id, const wchar_t* name, int icon) {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)) && path) {
            if (path_is_directory(path)) {
                links.push_back({ name, normalize_path(path), icon });
            }
            CoTaskMemFree(path);
        }
    };

    add_known(FOLDERID_Profile, L"主目录", 0);
    add_known(FOLDERID_Desktop, L"桌面", 1);
    add_known(FOLDERID_Documents, L"文档", 2);
    add_known(FOLDERID_Downloads, L"下载", 3);
    add_known(FOLDERID_Pictures, L"图片", 4);
    return links;
}

bool is_network_path(const std::wstring& path) {
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') {
        return true; // UNC 路径 \\server\share
    }
    if (path.size() >= 2 && path[1] == L':') {
        std::wstring root = { path[0], L':', L'\\' };
        root.resize(3);
        return GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
    }
    return false;
}

bool probe_path_with_timeout(const std::wstring& path, uint32_t timeout_ms, bool& out_exists, bool& out_is_dir) {
    out_exists = false;
    out_is_dir = false;
    if (!is_network_path(path)) {
        DWORD attr = GetFileAttributesW(path.c_str());
        out_exists = (attr != INVALID_FILE_ATTRIBUTES);
        out_is_dir = out_exists && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        return true;
    }

    // 针对网络路径使用独立分离线程 + 条件变量限时等待，彻底杜绝 SMB 20~60s 阻塞
    struct State {
        std::mutex mtx;
        std::condition_variable cv;
        bool finished = false;
        bool exists = false;
        bool is_dir = false;
    };
    auto st = std::make_shared<State>();
    std::thread([st, path]() {
        DWORD attr = GetFileAttributesW(path.c_str());
        {
            std::lock_guard<std::mutex> lock(st->mtx);
            st->exists = (attr != INVALID_FILE_ATTRIBUTES);
            st->is_dir = st->exists && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            st->finished = true;
        }
        st->cv.notify_all();
    }).detach();

    std::unique_lock<std::mutex> lock(st->mtx);
    bool ok = st->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() { return st->finished; });
    if (!ok) {
        return false; // 超时
    }
    out_exists = st->exists;
    out_is_dir = st->is_dir;
    return true;
}

bool path_is_directory(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool path_exists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool launch_isolated_shell_menu(const POINT& screen_pt, const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    wchar_t exe_path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe_path, MAX_PATH)) return false;
    std::wstring host_exe = join_path(parent_path(exe_path), L"cppep_shell_host.exe");
    if (!path_exists(host_exe)) return false;

    std::wstring cmd = L"\"" + host_exe + L"\" " +
                       std::to_wstring(screen_pt.x) + L" " +
                       std::to_wstring(screen_pt.y);
    for (const auto& p : paths) {
        cmd += L" \"" + normalize_path(p) + L"\"";
    }
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(host_exe.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool open_path_default(HWND hwnd, const std::wstring& path) {
    HINSTANCE inst = ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<uintptr_t>(inst) > 32;
}

bool open_in_terminal(const std::wstring& dir_path, bool as_admin) {
    std::wstring norm = normalize_path(dir_path);
    const wchar_t* verb = as_admin ? L"runas" : L"open";
    std::wstring wt_args = format_wt_dir_arg(norm);
    // Windows Terminal 在管理员模式下同样支持 -d 参数（已安全转义 C:\ 尾部反斜杠）
    HINSTANCE inst = ShellExecuteW(nullptr, verb, L"wt.exe", wt_args.c_str(), norm.c_str(), SW_SHOWNORMAL);
    if (reinterpret_cast<uintptr_t>(inst) > 32) return true;

    // 若未安装 Windows Terminal 或启动失败，回退至 PowerShell，并用 -LiteralPath 避免路径转义/空格问题
    std::wstring ps_args = L"-NoExit -Command \"Set-Location -LiteralPath '" + escape_ps_single_quoted(norm) + L"'\"";
    inst = ShellExecuteW(nullptr, verb, L"powershell.exe", ps_args.c_str(), norm.c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<uintptr_t>(inst) > 32;
}

bool open_properties_dialog(HWND hwnd, const std::wstring& path) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_INVOKEIDLIST;
    sei.hwnd = hwnd;
    sei.lpVerb = L"properties";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOW;
    return ShellExecuteExW(&sei) != FALSE;
}

bool reveal_in_windows_explorer(const std::wstring& path) {
    std::wstring args = L"/select,\"" + normalize_path(path) + L"\"";
    HINSTANCE inst = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<uintptr_t>(inst) > 32;
}

bool clipboard_set_files(HWND hwnd, const std::vector<std::wstring>& paths, bool is_cut) {
    if (paths.empty()) return false;
    if (!OpenClipboard(hwnd)) return false;
    EmptyClipboard();

    auto list = build_double_null_list(paths);
    size_t mem_bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
    HGLOBAL hDrop = GlobalAlloc(GHND, mem_bytes);
    if (!hDrop) {
        CloseClipboard();
        return false;
    }
    auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    std::memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
    GlobalUnlock(hDrop);
    SetClipboardData(CF_HDROP, hDrop);

    UINT effect_fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    HGLOBAL hEff = GlobalAlloc(GHND, sizeof(DWORD));
    if (hEff) {
        auto* eff = static_cast<DWORD*>(GlobalLock(hEff));
        *eff = is_cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(hEff);
        SetClipboardData(effect_fmt, hEff);
    }

    CloseClipboard();
    return true;
}

bool clipboard_get_files(HWND hwnd, std::vector<std::wstring>& out_paths, bool& out_is_cut) {
    out_paths.clear();
    out_is_cut = false;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    if (!OpenClipboard(hwnd)) return false;

    HANDLE hData = GetClipboardData(CF_HDROP);
    if (hData) {
        auto hDrop = static_cast<HDROP>(hData);
        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        out_paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
            std::wstring p(len, L'\0');
            DragQueryFileW(hDrop, i, p.data(), len + 1);
            out_paths.push_back(normalize_path(p));
        }
    }

    UINT effect_fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (IsClipboardFormatAvailable(effect_fmt)) {
        HANDLE hEff = GetClipboardData(effect_fmt);
        if (hEff) {
            auto* eff = static_cast<const DWORD*>(GlobalLock(hEff));
            if (eff) {
                out_is_cut = ((*eff & DROPEFFECT_MOVE) != 0);
                GlobalUnlock(hEff);
            }
        }
    }

    CloseClipboard();
    return !out_paths.empty();
}

bool clipboard_set_text(HWND hwnd, const std::wstring& text) {
    if (!OpenClipboard(hwnd)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* ptr = GlobalLock(hMem);
    std::memcpy(ptr, text.c_str(), bytes);
    GlobalUnlock(hMem);
    SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    return true;
}

std::wstring make_unique_dest_path(const std::wstring& dest_dir, const std::wstring& base_name, bool is_dir) {
    std::wstring candidate = join_path(dest_dir, base_name);
    if (!path_exists(candidate)) return candidate;

    std::wstring stem = base_name;
    std::wstring ext;
    if (!is_dir) {
        size_t dot = base_name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) {
            stem = base_name.substr(0, dot);
            ext = base_name.substr(dot);
        }
    }

    for (int i = 2; i < 10000; ++i) {
        std::wstring try_name = stem + L" (" + std::to_wstring(i) + L")" + ext;
        std::wstring try_path = join_path(dest_dir, try_name);
        if (!path_exists(try_path)) return try_path;
    }
    return candidate;
}

bool execute_copy_or_move(const std::vector<std::wstring>& sources,
                          const std::wstring& dest_dir,
                          bool is_move,
                          const std::atomic<bool>& cancel_flag,
                          const OpProgressCallback& on_progress,
                          std::wstring& out_error) {
    if (sources.empty()) return true;
    std::wstring norm_dest = normalize_path(dest_dir);
    if (!path_is_directory(norm_dest)) {
        out_error = L"目标目录不存在: " + norm_dest;
        return false;
    }

    uint64_t total = 0;
    for (const auto& s : sources) {
        total += is_move ? 1 : count_items_recursive(s, cancel_flag);
    }
    if (total == 0) total = sources.size();
    uint64_t completed = 0;

    for (const auto& raw_src : sources) {
        if (cancel_flag.load(std::memory_order_relaxed)) {
            out_error = L"操作已取消";
            return false;
        }
        std::wstring src = normalize_path(raw_src);
        bool is_dir = path_is_directory(src);
        std::wstring leaf = path_leaf_name(src);
        std::wstring dst = join_path(norm_dest, leaf);

        // 同目录复制自动重命名，同目录剪切直接跳过
        if (to_lower_copy(src) == to_lower_copy(dst)) {
            if (is_move) {
                ++completed;
                continue;
            }
            dst = make_unique_dest_path(norm_dest, leaf, is_dir);
        } else if (path_exists(dst)) {
            dst = make_unique_dest_path(norm_dest, leaf, is_dir);
        }

        if (is_move) {
            if (on_progress) on_progress(completed, total, leaf);
            // 同卷移动使用 MoveFileExW 零拷贝瞬间完成；跨卷自动降级到复制+删除
            if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED)) {
                ++completed;
                if (on_progress) on_progress(completed, total, leaf);
            } else {
                DWORD err = GetLastError();
                out_error = L"移动失败: " + leaf + L" (" + format_win_error(err) + L")";
                return false;
            }
        } else {
            if (!copy_item_recursive(src, dst, cancel_flag, completed, total, on_progress, out_error)) {
                return false;
            }
        }
    }
    return true;
}

bool execute_delete(const std::vector<std::wstring>& targets,
                    bool to_recycle_bin,
                    const std::atomic<bool>& cancel_flag,
                    const OpProgressCallback& on_progress,
                    std::wstring& out_error) {
    if (targets.empty()) return true;

    if (to_recycle_bin) {
        // 分批调用 SHFileOperationW（避免超大批量一次性锁死，同时支持批间即时取消与进度更新）
        constexpr size_t kChunk = 256;
        uint64_t total = targets.size();
        uint64_t done = 0;
        for (size_t i = 0; i < targets.size(); i += kChunk) {
            if (cancel_flag.load(std::memory_order_relaxed)) {
                out_error = L"操作已取消";
                return false;
            }
            size_t end = std::min(targets.size(), i + kChunk);
            std::vector<std::wstring> chunk(targets.begin() + i, targets.begin() + end);
            if (on_progress) {
                on_progress(done, total, L"正在批量移至回收站 (" + std::to_wstring(end) + L"/" + std::to_wstring(total) + L")");
            }
            auto list = build_double_null_list(chunk);
            SHFILEOPSTRUCTW op{};
            op.wFunc = FO_DELETE;
            op.pFrom = list.data();
            op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
            int rc = SHFileOperationW(&op);
            if (rc != 0 || op.fAnyOperationsAborted) {
                out_error = op.fAnyOperationsAborted ? L"操作已取消" : (L"移至回收站失败 (代码 " + std::to_wstring(rc) + L")");
                return false;
            }
            done = end;
        }
        if (on_progress) on_progress(total, total, L"已完成");
        return true;
    }

    uint64_t total = 0;
    for (const auto& t : targets) total += count_items_recursive(t, cancel_flag);
    if (total == 0) total = targets.size();
    uint64_t completed = 0;

    for (const auto& t : targets) {
        if (!delete_item_permanent_recursive(normalize_path(t), cancel_flag, completed, total, on_progress, out_error)) {
            return false;
        }
    }
    return true;
}

bool execute_create_folder(const std::wstring& parent_dir,
                           const std::wstring& name,
                           std::wstring& out_created_path,
                           std::wstring& out_error) {
    std::wstring target = make_unique_dest_path(normalize_path(parent_dir), name, true);
    if (!CreateDirectoryW(target.c_str(), nullptr)) {
        out_error = L"创建文件夹失败: " + format_win_error(GetLastError());
        return false;
    }
    out_created_path = target;
    return true;
}

bool execute_create_file(const std::wstring& parent_dir,
                         const std::wstring& name,
                         std::wstring& out_created_path,
                         std::wstring& out_error) {
    std::wstring target = make_unique_dest_path(normalize_path(parent_dir), name, false);
    HANDLE h = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out_error = L"创建文件失败: " + format_win_error(GetLastError());
        return false;
    }
    CloseHandle(h);
    out_created_path = target;
    return true;
}

bool execute_rename(const std::wstring& full_path,
                    const std::wstring& new_name,
                    std::wstring& out_new_path,
                    std::wstring& out_error) {
    if (new_name.empty() || new_name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
        out_error = L"文件名包含非法字符";
        return false;
    }
    std::wstring src = normalize_path(full_path);
    std::wstring dst = join_path(parent_path(src), new_name);
    if (src == dst) {
        out_new_path = dst;
        return true;
    }
    if (!MoveFileW(src.c_str(), dst.c_str())) {
        out_error = L"重命名失败: " + format_win_error(GetLastError());
        return false;
    }
    out_new_path = dst;
    return true;
}

// ============================================================================
// DirWatcher 实现
// ============================================================================

DirWatcher::DirWatcher() = default;

DirWatcher::~DirWatcher() {
    stop();
}

void DirWatcher::watch(const std::wstring& path, Callback cb) {
    stop();
    std::lock_guard<std::mutex> lock(mutex_);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) return;
    HANDLE evt = stop_event_;
    thread_ = std::thread([this, path, cb = std::move(cb), evt]() {
        worker_proc(path, cb, evt);
    });
}

void DirWatcher::stop() {
    HANDLE evt = nullptr;
    std::thread t;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evt = stop_event_;
        stop_event_ = nullptr;
        t = std::move(thread_);
    }
    if (evt) {
        SetEvent(evt);
    }
    if (t.joinable()) {
        t.join();
    }
    if (evt) {
        CloseHandle(evt);
    }
}

void DirWatcher::worker_proc(std::wstring path, Callback cb, HANDLE stop_event) {
    HANDLE hDir = CreateFileW(
        path.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) return;

    HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!io_event) {
        CloseHandle(hDir);
        return;
    }

    alignas(DWORD) uint8_t buffer[16384];
    DWORD bytes = 0;
    std::wstring norm_root = normalize_path(path);
    // 盘符根目录（如 C:\）不递归监听子树，避免系统目录事件风暴；普通目录开启子树监听
    BOOL watch_subtree = (norm_root.size() > 3) ? TRUE : FALSE;

    while (true) {
        ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;

        BOOL ok = ReadDirectoryChangesW(
            hDir, buffer, sizeof(buffer), watch_subtree,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE,
            &bytes, &ov, nullptr);
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            break;
        }

        HANDLE waits[2] = { stop_event, io_event };
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (wr == WAIT_OBJECT_0) {
            CancelIo(hDir);
            break;
        }
        if (wr == WAIT_OBJECT_0 + 1) {
            DWORD transferred = 0;
            if (GetOverlappedResult(hDir, &ov, &transferred, FALSE)) {
                DirChangeEvent ev;
                ev.watched_path = norm_root;

                if (transferred == 0) {
                    // 内核缓冲溢出，保守视为根目录发生变动
                    ev.root_changed = true;
                } else {
                    DWORD offset = 0;
                    while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= transferred) {
                        auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer + offset);
                        size_t name_chars = fni->FileNameLength / sizeof(wchar_t);
                        std::wstring rel(fni->FileName, name_chars);
                        size_t sep = rel.find_first_of(L"\\/");
                        if (sep == std::wstring::npos) {
                            ev.root_changed = true;
                        } else {
                            std::wstring sub = rel.substr(0, sep);
                            if (!sub.empty()) {
                                std::wstring sub_full = join_path(norm_root, sub);
                                std::wstring sub_low = to_lower_copy(sub_full);
                                bool exists = false;
                                for (const auto& existing : ev.changed_subdirs) {
                                    if (to_lower_copy(existing) == sub_low) {
                                        exists = true;
                                        break;
                                    }
                                }
                                if (!exists) ev.changed_subdirs.push_back(std::move(sub_full));
                            }
                        }
                        if (fni->NextEntryOffset == 0) break;
                        offset += fni->NextEntryOffset;
                    }
                }

                if (ev.root_changed || !ev.changed_subdirs.empty()) {
                    // 轻量防抖：连续变更合并通知，避免拷贝海量文件时刷新风暴
                    DWORD debounce = WaitForSingleObject(stop_event, 150);
                    if (debounce == WAIT_OBJECT_0) break;
                    if (cb) cb(ev);
                }
            }
        } else {
            CancelIo(hDir);
            break;
        }
    }

    CloseHandle(io_event);
    CloseHandle(hDir);
}

bool is_process_elevated() {
    BOOL elevated = FALSE;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION te{};
        DWORD size = sizeof(te);
        if (GetTokenInformation(token, TokenElevation, &te, sizeof(te), &size)) {
            elevated = te.TokenIsElevated;
        }
        CloseHandle(token);
    }
    return elevated != FALSE;
}

} // namespace cppep
