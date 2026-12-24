#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_set>
#include <atomic>
#include <memory>

namespace cppep {

// 排序字段枚举
enum class SortColumn : uint8_t {
    Name = 0,
    Modified,
    Type,
    Size
};

// 视图显示模式
enum class ViewMode : uint8_t {
    Details = 0,   // 详情列表视图（支持海量文件虚拟化）
    Grid           // 网格/缩略图视图（类似 cppep Photos/Icons 视图）
};

// 文件类别，用于矢量图标渲染和类型分组
enum class FileCategory : uint8_t {
    Folder = 0,
    Image,
    Video,
    Audio,
    Code,
    Document,
    Archive,
    Executable,
    Pdf,
    Other
};

// 排序配置
struct SortSpec {
    SortColumn column = SortColumn::Name;
    bool ascending = true;
    bool folders_first = true;
};

// 单个目录项数据结构（保持紧凑以支持十万级文件低内存占用）
struct FileEntry {
    std::wstring name;           // 文件或文件夹名
    std::wstring ext;            // 小写扩展名（不含点，例如 L"cpp"）
    std::wstring type_label;     // 类型展示文本
    uint64_t size = 0;           // 字节大小
    uint64_t mtime = 0;          // FILETIME 64位整数（100ns 间隔）
    uint32_t attributes = 0;     // Windows FILE_ATTRIBUTE_*
    FileCategory category = FileCategory::Other;
    bool is_dir = false;
    bool is_hidden = false;
    bool is_system = false;
    bool is_symlink = false;
    bool folder_size_ready = false;   // 文件夹异步体积计算是否完成
    bool folder_size_pending = false; // 是否正在后台统计中

    // Tree-in-Details 原地展开子文件夹状态（树根层级为 0，仅子项填充 full_path 以保持零开销）
    uint16_t tree_depth = 0;
    bool tree_expanded = false;
    bool tree_expanding = false;
    std::wstring full_path;
};

// 侧边栏驱动器条目
struct DriveInfo {
    std::wstring root;           // 例如 L"C:\\"
    std::wstring label;          // 卷标，如 L"系统" 或 L"本地磁盘"
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    uint32_t drive_type = 0;     // DRIVE_FIXED / DRIVE_REMOVABLE / DRIVE_REMOTE 等
    bool ready = false;
};

// 侧边栏快速访问项
struct QuickLink {
    std::wstring name;
    std::wstring path;
    int icon_kind = 0;           // 0:主页 1:桌面 2:文档 3:下载 4:图片 5:收藏
};

// 导航历史记录
struct NavHistory {
    std::vector<std::wstring> stack;
    int cursor = -1;

    bool can_back() const { return cursor > 0; }
    bool can_forward() const { return cursor >= 0 && cursor + 1 < static_cast<int>(stack.size()); }

    void push(const std::wstring& path) {
        if (cursor >= 0 && cursor < static_cast<int>(stack.size()) && stack[cursor] == path) {
            return;
        }
        if (cursor + 1 < static_cast<int>(stack.size())) {
            stack.erase(stack.begin() + cursor + 1, stack.end());
        }
        stack.push_back(path);
        cursor = static_cast<int>(stack.size()) - 1;
        // 限制历史深度，避免无限增长
        if (stack.size() > 128) {
            stack.erase(stack.begin());
            cursor--;
        }
    }
};

// 异步文件操作任务状态（对应 cppep Operations Center）
enum class OpKind : uint8_t {
    Copy,
    Move,
    DeleteRecycle,
    DeletePermanent,
    CreateFolder,
    CreateFile,
    Rename
};

struct OpTaskStatus {
    uint64_t id = 0;
    OpKind kind = OpKind::Copy;
    std::wstring summary;        // 例如 "正在复制 12 个项目..."
    std::wstring detail;         // 当前处理文件名或错误信息
    uint64_t completed = 0;
    uint64_t total = 0;
    bool done = false;
    bool failed = false;
    bool cancelled = false;
    std::vector<std::wstring> affected_paths; // 操作涉及的源/目标路径，用于完成后精准失效目录体积缓存
};

// 递归/MFT 搜索命中项
struct SearchHit {
    std::wstring full_path;
    std::wstring parent_dir;
    std::wstring name;
    uint64_t size = 0;
    uint64_t mtime = 0;
    bool is_dir = false;
    int score = 0;
};

// Quick Look 空格键预览状态
enum class PreviewKind : uint8_t {
    None = 0,
    Loading,
    Text,
    Image,
    Folder,
    BinaryInfo,
    Error
};

struct PreviewData {
    PreviewKind kind = PreviewKind::None;
    std::wstring path;
    std::wstring title;
    std::wstring meta_line;      // 尺寸/大小/修改时间/编码等信息
    std::wstring text_content;   // 文本/代码预览内容
    // 解码后的 BGRA 图像像素（供 UI 线程创建 ID2D1Bitmap）
    std::vector<uint8_t> image_bgra;
    uint32_t image_w = 0;
    uint32_t image_h = 0;
    uint64_t request_gen = 0;
};

// 缩略图解码结果（后台 WIC 线程 -> UI 线程 GPU 上传）
struct DecodedThumb {
    std::wstring path;
    std::vector<uint8_t> bgra;
    uint32_t width = 0;
    uint32_t height = 0;
};

} // namespace cppep
