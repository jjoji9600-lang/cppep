#pragma once

#include "../core/types.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cppep {

// 紧凑型扁平文件索引节点（类似 Everything / cppep NTFS MFT 索引思路）
struct IndexNode {
    uint32_t parent_idx = UINT32_MAX;  // 父目录在 nodes_ 中的下标
    uint32_t name_offset = 0;          // UTF-16 名称在 name_pool_ 中的起始偏移
    uint16_t name_len = 0;             // 名称字符长度
    uint8_t is_dir = 0;                // 是否为目录
    uint8_t volume_idx = 0;            // 所属卷索引
};

struct SearchIndexStats {
    size_t indexed_count = 0;
    bool indexing = false;
    bool used_mft = false;
    std::wstring root_label;
    double build_ms = 0.0;
};

// 混合即时搜索引擎：
// 1. 若以管理员身份运行，优先通过 FSCTL_ENUM_USN_DATA 直读 NTFS MFT，秒级索引数百万文件
// 2. 非提权启动时（遵循 cppep 安全理念，启动不弹 UAC），对当前盘符/指定根执行高速 BFS 索引
// 3. 查询时支持多关键字、大小写不敏感、ext: 过滤及相关性打分，全程可被新查询即时取消
class SearchIndex {
public:
    SearchIndex() = default;
    ~SearchIndex();

    SearchIndex(const SearchIndex&) = delete;
    SearchIndex& operator=(const SearchIndex&) = delete;

    // 异步构建指定根目录/卷的索引（自动选择 MFT 或 BFS）
    void build_async(const std::wstring& root_path,
                     size_t max_entries = 400000,
                     std::function<void(const SearchIndexStats&)> on_done = nullptr);

    // 取消正在进行的索引构建
    void cancel_build();

    // 在内存索引中执行极速查询（返回 Top N）
    std::vector<SearchHit> query(const std::wstring& query_text,
                                 size_t max_results = 200,
                                 const std::atomic<uint64_t>* active_gen = nullptr,
                                 uint64_t my_gen = 0) const;

    // 实时回退搜索：当某目录尚未被索引时直接高速扫描指定子树
    std::vector<SearchHit> scan_subtree(const std::wstring& root_dir,
                                        const std::wstring& query_text,
                                        size_t max_results = 200,
                                        size_t max_visit = 50000,
                                        const std::atomic<uint64_t>* active_gen = nullptr,
                                        uint64_t my_gen = 0) const;

    SearchIndexStats stats() const;
    bool covers_root(const std::wstring& path) const;

private:
    bool try_build_mft_ntfs(wchar_t drive_letter,
                            std::vector<IndexNode>& out_nodes,
                            std::vector<wchar_t>& out_pool,
                            std::vector<std::wstring>& out_volumes,
                            const std::atomic<bool>& cancel_flag);

    void build_bfs(const std::wstring& root_path,
                   size_t max_entries,
                   std::vector<IndexNode>& out_nodes,
                   std::vector<wchar_t>& out_pool,
                   std::vector<std::wstring>& out_volumes,
                   const std::atomic<bool>& cancel_flag);

    static std::wstring reconstruct_path(const std::vector<IndexNode>& nodes,
                                         const std::vector<wchar_t>& pool,
                                         const std::vector<std::wstring>& volumes,
                                         uint32_t idx);

    mutable std::shared_mutex rw_mutex_;
    std::vector<IndexNode> nodes_;
    std::vector<wchar_t> name_pool_;
    std::vector<std::wstring> volumes_;
    std::wstring indexed_root_;
    bool used_mft_ = false;
    double build_ms_ = 0.0;

    std::atomic<bool> building_{ false };
    std::atomic<bool> cancel_flag_{ false };
    std::thread build_thread_;
};

} // namespace cppep
