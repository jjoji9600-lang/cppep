#pragma once

#include "../core/types.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace cppep {

// 高速目录枚举结果
struct EnumResult {
    std::wstring path;
    std::vector<FileEntry> entries;
    uint64_t total_size = 0;
    uint32_t folder_count = 0;
    uint32_t file_count = 0;
    double elapsed_ms = 0.0;
    bool cancelled = false;
    bool ok = false;
    std::wstring error;
};

// 高速目录枚举：FindFirstFileExW + FindExInfoBasic + FIND_FIRST_EX_LARGE_FETCH
// 支持通过 generation 原子变量即时取消过期请求
EnumResult enumerate_directory(const std::wstring& dir_path,
                               bool show_hidden,
                               const std::atomic<uint64_t>* active_gen = nullptr,
                               uint64_t my_gen = 0);

// 高速非阻塞迭代计算单个文件夹总大小（绝不打开文件内容，避免触发杀毒实时扫描）
uint64_t compute_folder_size_fast(const std::wstring& dir_path,
                                  const std::atomic<uint64_t>* active_gen,
                                  uint64_t my_gen,
                                  bool& out_cancelled,
                                  uint64_t* out_file_count = nullptr,
                                  uint64_t* out_dir_count = nullptr);

// 获取本地/可移动/网络驱动器列表（对可能休眠的 DRIVE_REMOTE 做防卡死处理）
std::vector<DriveInfo> get_drives();

// 获取系统快速访问目录（主页/桌面/文档/下载/图片）
std::vector<QuickLink> get_quick_links();

// 检测路径是否为网络路径（UNC 或 DRIVE_REMOTE）
bool is_network_path(const std::wstring& path);

// 带超时的路径可达性异步探测，避免休眠 NAS / 离线 SMB 卡死 20~60 秒
bool probe_path_with_timeout(const std::wstring& path, uint32_t timeout_ms, bool& out_exists, bool& out_is_dir);

// 检测路径是否为目录且存在
bool path_is_directory(const std::wstring& path);
bool path_exists(const std::wstring& path);

// 启动隔离的第三方系统右键菜单宿主进程（cppep_shell_host.exe），防扩展崩溃拖死主窗口
bool launch_isolated_shell_menu(const POINT& screen_pt, const std::vector<std::wstring>& paths);

// 打开文件/目录/终端/属性/定位到系统资源管理器
bool open_path_default(HWND hwnd, const std::wstring& path);
bool open_in_terminal(const std::wstring& dir_path, bool as_admin = false);
bool open_properties_dialog(HWND hwnd, const std::wstring& path);
bool reveal_in_windows_explorer(const std::wstring& path);

// 剪贴板互操作（支持与 Windows 资源管理器互通 Ctrl+C / Ctrl+X / Ctrl+V）
bool clipboard_set_files(HWND hwnd, const std::vector<std::wstring>& paths, bool is_cut);
bool clipboard_get_files(HWND hwnd, std::vector<std::wstring>& out_paths, bool& out_is_cut);
bool clipboard_set_text(HWND hwnd, const std::wstring& text);

// 执行文件操作（在后台线程调用），支持进度回调和取消令牌
using OpProgressCallback = std::function<void(uint64_t completed, uint64_t total, const std::wstring& current_item)>;

bool execute_copy_or_move(const std::vector<std::wstring>& sources,
                          const std::wstring& dest_dir,
                          bool is_move,
                          const std::atomic<bool>& cancel_flag,
                          const OpProgressCallback& on_progress,
                          std::wstring& out_error);

bool execute_delete(const std::vector<std::wstring>& targets,
                    bool to_recycle_bin,
                    const std::atomic<bool>& cancel_flag,
                    const OpProgressCallback& on_progress,
                    std::wstring& out_error);

bool execute_create_folder(const std::wstring& parent_dir,
                           const std::wstring& name,
                           std::wstring& out_created_path,
                           std::wstring& out_error);

bool execute_create_file(const std::wstring& parent_dir,
                         const std::wstring& name,
                         std::wstring& out_created_path,
                         std::wstring& out_error);

bool execute_rename(const std::wstring& full_path,
                    const std::wstring& new_name,
                    std::wstring& out_new_path,
                    std::wstring& out_error);

// 为重名文件生成唯一名称，例如 "file (2).txt"
std::wstring make_unique_dest_path(const std::wstring& dest_dir, const std::wstring& base_name, bool is_dir);

// 目录变更事件（区分根目录直接子项变动与子文件夹内部变动）
struct DirChangeEvent {
    std::wstring watched_path;
    bool root_changed = false;                 // 直接子项发生增删改重命名（或缓冲溢出）
    std::vector<std::wstring> changed_subdirs; // 发生内部变动的直接子文件夹完整路径（去重）
};

// 目录变更监听器：后台 Overlapped ReadDirectoryChangesW，切换目录时瞬间停表不泄漏线程
class DirWatcher {
public:
    using Callback = std::function<void(const DirChangeEvent& ev)>;

    DirWatcher();
    ~DirWatcher();

    DirWatcher(const DirWatcher&) = delete;
    DirWatcher& operator=(const DirWatcher&) = delete;

    // 开始监听指定目录（自动停止上一个目录监听）
    void watch(const std::wstring& path, Callback cb);
    // 停止监听
    void stop();

private:
    void worker_proc(std::wstring path, Callback cb, HANDLE stop_event);

    std::mutex mutex_;
    std::thread thread_;
    HANDLE stop_event_ = nullptr;
};

// 判断当前进程是否以管理员权限运行（用于决定是否启用 NTFS MFT 直读）
bool is_process_elevated();

} // namespace cppep
