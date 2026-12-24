#include "search_index.h"
#include "win_fs.h"
#include "../core/format.h"
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <cstring>

namespace cppep {

SearchIndex::~SearchIndex() {
    cancel_build();
    if (build_thread_.joinable()) {
        build_thread_.join();
    }
}

void SearchIndex::cancel_build() {
    cancel_flag_.store(true, std::memory_order_relaxed);
}

void SearchIndex::build_async(const std::wstring& root_path,
                              size_t max_entries,
                              std::function<void(const SearchIndexStats&)> on_done) {
    cancel_build();
    if (build_thread_.joinable()) {
        build_thread_.join();
    }
    cancel_flag_.store(false, std::memory_order_relaxed);
    building_.store(true, std::memory_order_relaxed);

    std::wstring norm = normalize_path(root_path);
    build_thread_ = std::thread([this, norm, max_entries, on_done = std::move(on_done)]() {
        auto t0 = std::chrono::steady_clock::now();
        std::vector<IndexNode> new_nodes;
        std::vector<wchar_t> new_pool;
        std::vector<std::wstring> new_volumes;
        bool mft_ok = false;

        if (norm.size() >= 2 && norm[1] == L':' && is_process_elevated()) {
            mft_ok = try_build_mft_ntfs(norm[0], new_nodes, new_pool, new_volumes, cancel_flag_);
        }
        if (!mft_ok && !cancel_flag_.load(std::memory_order_relaxed)) {
            build_bfs(norm, max_entries, new_nodes, new_pool, new_volumes, cancel_flag_);
        }

        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (!cancel_flag_.load(std::memory_order_relaxed)) {
            std::unique_lock<std::shared_mutex> lock(rw_mutex_);
            nodes_ = std::move(new_nodes);
            name_pool_ = std::move(new_pool);
            volumes_ = std::move(new_volumes);
            indexed_root_ = mft_ok ? (std::wstring{ norm[0], L':', L'\\' }) : norm;
            used_mft_ = mft_ok;
            build_ms_ = ms;
        }
        building_.store(false, std::memory_order_relaxed);

        if (on_done) {
            on_done(stats());
        }
    });
}

// NTFS MFT 快速枚举：FSCTL_ENUM_USN_DATA（需要管理员权限，失败时静默返回 false 降级为 BFS）
bool SearchIndex::try_build_mft_ntfs(wchar_t drive_letter,
                                     std::vector<IndexNode>& out_nodes,
                                     std::vector<wchar_t>& out_pool,
                                     std::vector<std::wstring>& out_volumes,
                                     const std::atomic<bool>& cancel_flag) {
    wchar_t vol_path[16];
    std::swprintf(vol_path, 16, L"\\\\.\\%lc:", drive_letter);

    HANDLE hVol = CreateFileW(vol_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false;
    }

    USN_JOURNAL_DATA journal{};
    DWORD returned = 0;
    if (!DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                         &journal, sizeof(journal), &returned, nullptr)) {
        CloseHandle(hVol);
        return false;
    }

    std::wstring root_str = { drive_letter, L':', L'\\' };
    root_str.resize(3);
    out_volumes.clear();
    out_volumes.push_back(root_str);

    // 临时映射 FileReferenceNumber -> node index
    struct RawRef {
        uint64_t frn;
        uint64_t parent_frn;
        uint32_t name_off;
        uint16_t name_len;
        uint8_t is_dir;
    };
    std::vector<RawRef> raws;
    raws.reserve(200000);
    std::unordered_map<uint64_t, uint32_t> frn_to_idx;
    frn_to_idx.reserve(250000);

    out_pool.reserve(4 * 1024 * 1024);

    MFT_ENUM_DATA med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = journal.NextUsn;

    std::vector<uint8_t> buf(256 * 1024);
    while (!cancel_flag.load(std::memory_order_relaxed)) {
        DWORD bytes = 0;
        if (!DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &med, sizeof(med),
                             buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
            break;
        }
        if (bytes <= sizeof(USN)) break;

        DWORD offset = sizeof(USN);
        while (offset < bytes) {
            auto* rec = reinterpret_cast<const USN_RECORD*>(buf.data() + offset);
            if (rec->RecordLength == 0) break;

            uint16_t chars = rec->FileNameLength / sizeof(wchar_t);
            if (chars > 0) {
                uint32_t pool_off = static_cast<uint32_t>(out_pool.size());
                const auto* name_ptr = reinterpret_cast<const wchar_t*>(
                    reinterpret_cast<const uint8_t*>(rec) + rec->FileNameOffset);
                out_pool.insert(out_pool.end(), name_ptr, name_ptr + chars);

                uint32_t idx = static_cast<uint32_t>(raws.size());
                RawRef rr{};
                rr.frn = static_cast<uint64_t>(rec->FileReferenceNumber) & 0x0000FFFFFFFFFFFFULL;
                rr.parent_frn = static_cast<uint64_t>(rec->ParentFileReferenceNumber) & 0x0000FFFFFFFFFFFFULL;
                rr.name_off = pool_off;
                rr.name_len = chars;
                rr.is_dir = (rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
                raws.push_back(rr);
                frn_to_idx[rr.frn] = idx;
            }
            offset += rec->RecordLength;
        }
        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
    }

    CloseHandle(hVol);
    if (raws.empty()) return false;

    out_nodes.resize(raws.size());
    for (size_t i = 0; i < raws.size(); ++i) {
        IndexNode node{};
        node.name_offset = raws[i].name_off;
        node.name_len = raws[i].name_len;
        node.is_dir = raws[i].is_dir;
        node.volume_idx = 0;
        auto it = frn_to_idx.find(raws[i].parent_frn);
        node.parent_idx = (it != frn_to_idx.end() && it->second != i) ? it->second : UINT32_MAX;
        out_nodes[i] = node;
    }
    return true;
}

// 非提权高速 BFS 目录索引构建（跳过常见系统黑洞目录如 $Recycle.Bin / System Volume Information）
void SearchIndex::build_bfs(const std::wstring& root_path,
                            size_t max_entries,
                            std::vector<IndexNode>& out_nodes,
                            std::vector<wchar_t>& out_pool,
                            std::vector<std::wstring>& out_volumes,
                            const std::atomic<bool>& cancel_flag) {
    out_volumes.clear();
    out_volumes.push_back(normalize_path(root_path));
    out_nodes.reserve(std::min<size_t>(max_entries, 100000));
    out_pool.reserve(2 * 1024 * 1024);

    struct QueueItem {
        std::wstring path;
        uint32_t parent_idx;
    };
    std::deque<QueueItem> queue;
    queue.push_back({ out_volumes[0], UINT32_MAX });

    while (!queue.empty() && out_nodes.size() < max_entries) {
        if (cancel_flag.load(std::memory_order_relaxed)) return;
        QueueItem cur = std::move(queue.front());
        queue.pop_front();

        std::wstring pattern = join_path(cur.path, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        do {
            const wchar_t* fn = fd.cFileName;
            if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
                continue;
            }
            size_t len = std::wcslen(fn);
            if (len == 0 || len > 65535) continue;

            uint32_t idx = static_cast<uint32_t>(out_nodes.size());
            uint32_t off = static_cast<uint32_t>(out_pool.size());
            out_pool.insert(out_pool.end(), fn, fn + len);

            IndexNode node{};
            node.parent_idx = cur.parent_idx;
            node.name_offset = off;
            node.name_len = static_cast<uint16_t>(len);
            node.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
            node.volume_idx = 0;
            out_nodes.push_back(node);

            if (node.is_dir && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                // 跳过回收站和系统卷信息
                if (_wcsicmp(fn, L"$Recycle.Bin") == 0 || _wcsicmp(fn, L"System Volume Information") == 0) {
                    continue;
                }
                queue.push_back({ join_path(cur.path, fn), idx });
            }
            if (out_nodes.size() >= max_entries) break;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

std::wstring SearchIndex::reconstruct_path(const std::vector<IndexNode>& nodes,
                                           const std::vector<wchar_t>& pool,
                                           const std::vector<std::wstring>& volumes,
                                           uint32_t idx) {
    std::vector<std::wstring> parts;
    parts.reserve(12);
    uint32_t cur = idx;
    uint8_t vol = 0;
    int depth_guard = 0;
    while (cur != UINT32_MAX && cur < nodes.size() && depth_guard++ < 64) {
        const auto& n = nodes[cur];
        vol = n.volume_idx;
        parts.emplace_back(pool.data() + n.name_offset, n.name_len);
        cur = n.parent_idx;
    }
    std::wstring path = (vol < volumes.size()) ? volumes[vol] : L"";
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        path = join_path(path, *it);
    }
    return path;
}

std::vector<SearchHit> SearchIndex::query(const std::wstring& query_text,
                                          size_t max_results,
                                          const std::atomic<uint64_t>* active_gen,
                                          uint64_t my_gen) const {
    auto tokens = split_query_tokens(query_text);
    if (tokens.empty()) return {};

    // 支持 ext:cpp 等扩展名过滤语法
    std::wstring ext_filter;
    std::vector<std::wstring> name_tokens;
    for (const auto& t : tokens) {
        if (t.size() > 4 && t.compare(0, 4, L"ext:") == 0) {
            ext_filter = t.substr(4);
            if (!ext_filter.empty() && ext_filter[0] == L'.') ext_filter.erase(0, 1);
        } else {
            name_tokens.push_back(t);
        }
    }

    std::shared_lock<std::shared_mutex> lock(rw_mutex_);
    if (nodes_.empty()) return {};

    std::vector<SearchHit> hits;
    hits.reserve(std::min<size_t>(max_results * 2, 512));

    std::wstring tmp_name;
    for (size_t i = 0; i < nodes_.size(); ++i) {
        if (active_gen && (i & 4095) == 0 && active_gen->load(std::memory_order_relaxed) != my_gen) {
            return {};
        }
        const auto& n = nodes_[i];
        tmp_name.assign(name_pool_.data() + n.name_offset, n.name_len);

        if (!ext_filter.empty()) {
            if (n.is_dir) continue;
            size_t dot = tmp_name.find_last_of(L'.');
            if (dot == std::wstring::npos) continue;
            std::wstring ext = to_lower_copy(tmp_name.substr(dot + 1));
            if (ext != ext_filter) continue;
        }

        int score = name_tokens.empty() ? 10 : match_query_tokens(tmp_name, name_tokens);
        if (score <= 0) continue;

        SearchHit h;
        h.full_path = reconstruct_path(nodes_, name_pool_, volumes_, static_cast<uint32_t>(i));
        h.parent_dir = parent_path(h.full_path);
        h.name = tmp_name;
        h.is_dir = (n.is_dir != 0);
        h.score = score;
        hits.push_back(std::move(h));

        if (hits.size() >= max_results * 4) break;
    }

    std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
        if (a.score != b.score) return a.score > b.score;
        return natural_compare_icase(a.name, b.name) < 0;
    });
    if (hits.size() > max_results) hits.resize(max_results);
    return hits;
}

std::vector<SearchHit> SearchIndex::scan_subtree(const std::wstring& root_dir,
                                                 const std::wstring& query_text,
                                                 size_t max_results,
                                                 size_t max_visit,
                                                 const std::atomic<uint64_t>* active_gen,
                                                 uint64_t my_gen) const {
    auto tokens = split_query_tokens(query_text);
    if (tokens.empty()) return {};

    std::wstring ext_filter;
    std::vector<std::wstring> name_tokens;
    for (const auto& t : tokens) {
        if (t.size() > 4 && t.compare(0, 4, L"ext:") == 0) {
            ext_filter = t.substr(4);
            if (!ext_filter.empty() && ext_filter[0] == L'.') ext_filter.erase(0, 1);
        } else {
            name_tokens.push_back(t);
        }
    }

    std::vector<SearchHit> hits;
    std::deque<std::wstring> queue;
    queue.push_back(normalize_path(root_dir));
    size_t visited = 0;

    while (!queue.empty() && visited < max_visit && hits.size() < max_results * 3) {
        if (active_gen && active_gen->load(std::memory_order_relaxed) != my_gen) {
            return {};
        }
        std::wstring cur = std::move(queue.front());
        queue.pop_front();

        std::wstring pattern = join_path(cur, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        do {
            const wchar_t* fn = fd.cFileName;
            if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
                continue;
            }
            ++visited;
            bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            std::wstring name = fn;

            bool ext_ok = true;
            if (!ext_filter.empty()) {
                if (is_dir) ext_ok = false;
                else {
                    size_t dot = name.find_last_of(L'.');
                    ext_ok = (dot != std::wstring::npos && to_lower_copy(name.substr(dot + 1)) == ext_filter);
                }
            }
            if (ext_ok) {
                int score = name_tokens.empty() ? 10 : match_query_tokens(name, name_tokens);
                if (score > 0) {
                    SearchHit hit;
                    hit.parent_dir = cur;
                    hit.full_path = join_path(cur, name);
                    hit.name = name;
                    hit.is_dir = is_dir;
                    hit.size = is_dir ? 0 : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
                    hit.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
                    hit.score = score;
                    hits.push_back(std::move(hit));
                }
            }

            if (is_dir && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                queue.push_back(join_path(cur, name));
            }
        } while (FindNextFileW(h, &fd) && visited < max_visit);
        FindClose(h);
    }

    std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
        if (a.score != b.score) return a.score > b.score;
        return natural_compare_icase(a.name, b.name) < 0;
    });
    if (hits.size() > max_results) hits.resize(max_results);
    return hits;
}

SearchIndexStats SearchIndex::stats() const {
    std::shared_lock<std::shared_mutex> lock(rw_mutex_);
    SearchIndexStats s;
    s.indexed_count = nodes_.size();
    s.indexing = building_.load(std::memory_order_relaxed);
    s.used_mft = used_mft_;
    s.root_label = indexed_root_;
    s.build_ms = build_ms_;
    return s;
}

bool SearchIndex::covers_root(const std::wstring& path) const {
    std::shared_lock<std::shared_mutex> lock(rw_mutex_);
    if (indexed_root_.empty() || nodes_.empty()) return false;
    std::wstring lp = to_lower_copy(normalize_path(path));
    std::wstring lr = to_lower_copy(indexed_root_);
    return lp.size() >= lr.size() && lp.compare(0, lr.size(), lr) == 0;
}

} // namespace cppep
