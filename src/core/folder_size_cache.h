#pragma once

#include "format.h"
#include <cstdint>
#include <string>
#include <unordered_map>

namespace cppep {

struct FolderSizeCacheEntry {
    uint64_t bytes = 0;
    uint64_t mtime = 0;
};

// 目录体积缓存：按规范化小写路径索引，结合 mtime 校验与祖先/子孙级联失效
class FolderSizeCache {
public:
    static constexpr size_t kMaxEntries = 8192;

    // 仅当路径存在且目录 mtime 未变化时命中（外部修改子目录时自动失效）
    bool lookup(const std::wstring& path, uint64_t expected_mtime, uint64_t& out_bytes) const {
        auto it = map_.find(make_key(path));
        if (it == map_.end() || it->second.mtime != expected_mtime) {
            return false;
        }
        out_bytes = it->second.bytes;
        return true;
    }

    // 写入目录体积缓存（超出上限时清空防止内存无限增长）
    void put(const std::wstring& path, uint64_t bytes, uint64_t mtime) {
        if (map_.size() >= kMaxEntries) {
            map_.clear();
        }
        map_[make_key(path)] = FolderSizeCacheEntry{ bytes, mtime };
    }

    // 清除指定路径自身、其所有子孙目录以及沿父链向上的所有祖先目录缓存
    void invalidate_path_and_ancestors(const std::wstring& raw_path) {
        if (raw_path.empty()) return;
        std::wstring norm = normalize_path(raw_path);
        std::wstring lower = to_lower_copy(norm);
        std::wstring prefix = lower;
        // 盘符根目录如 d:\ 末尾已有反斜杠，避免拼出双反斜杠
        if (!prefix.empty() && prefix.back() != L'\\') {
            prefix.push_back(L'\\');
        }

        // 1. 清除自身及所有子孙目录
        for (auto it = map_.begin(); it != map_.end(); ) {
            if (it->first == lower ||
                (it->first.size() > prefix.size() && it->first.compare(0, prefix.size(), prefix) == 0)) {
                it = map_.erase(it);
            } else {
                ++it;
            }
        }

        // 2. 沿父目录链向上清除所有祖先目录缓存
        std::wstring cur = norm;
        for (int depth = 0; depth < 64; ++depth) {
            std::wstring cl = to_lower_copy(cur);
            map_.erase(cl);
            std::wstring p = parent_path(cur);
            if (to_lower_copy(p) == cl) break;
            cur = p;
        }
    }

    size_t size() const { return map_.size(); }
    void clear() { map_.clear(); }

private:
    static std::wstring make_key(const std::wstring& path) {
        return to_lower_copy(normalize_path(path));
    }

    std::unordered_map<std::wstring, FolderSizeCacheEntry> map_;
};

} // namespace cppep
