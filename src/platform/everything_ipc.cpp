#include "everything_ipc.h"
#include "../core/format.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace cppep {

namespace {

// Everything 官方 IPC 常量（无需依赖第三方 SDK）
constexpr const wchar_t* kEverythingWndClass = L"EVERYTHING_TASKBAR_NOTIFICATION";
constexpr ULONG_PTR kEverythingQueryW = 2; // EVERYTHING_IPC_COPYDATAQUERYW
constexpr DWORD kEverythingReqFileName = 0x00000001;
constexpr DWORD kEverythingReqPath = 0x00000002;
constexpr DWORD kEverythingReqSize = 0x00000010;
constexpr DWORD kEverythingReqDateModified = 0x00000040;
constexpr DWORD kEverythingReqAttributes = 0x00000100;
constexpr DWORD kEverythingFolderAttr = 0x00000010;

#pragma pack(push, 1)
struct EverythingQueryHeaderW {
    DWORD reply_hwnd;
    DWORD reply_copydata_message;
    DWORD search_flags;
    DWORD offset;
    DWORD max_results;
    DWORD request_flags;
    DWORD sort_type;
    // 后跟以 \0 结尾的 UTF-16 查询字符串
};

struct EverythingItem2 {
    DWORD flags;
    DWORD filename_offset;
    DWORD path_offset;
    // request_flags 指定了 size/date_modified/attributes 时紧跟其后：
    // 由于使用 QUERY2 较复杂，这里采用兼容性极佳的 QUERYW (2) 协议
};

struct EverythingListW {
    DWORD totfolders;
    DWORD totfiles;
    DWORD totitems;
    DWORD numfolders;
    DWORD numfiles;
    DWORD numitems;
    DWORD offset;
    // 后跟 numitems 个 EverythingItemW
};

struct EverythingItemW {
    DWORD flags;
    DWORD filename_offset;
    DWORD path_offset;
};

struct EverythingQueryW {
    DWORD reply_hwnd;
    DWORD reply_copydata_message;
    DWORD search_flags;
    DWORD offset;
    DWORD max_results;
    // 后跟以 \0 结尾的 UTF-16 查询字符串
};
#pragma pack(pop)

// 接收 Everything WM_COPYDATA 响应的线程局部临时状态
struct ReplyCtx {
    bool received = false;
    std::vector<SearchHit> hits;
    size_t max_results = 120;
};

static std::mutex g_ev_mutex;
static ReplyCtx* g_ev_ctx = nullptr;

LRESULT CALLBACK EverythingReplyWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COPYDATA && g_ev_ctx) {
        auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
        if (cds && cds->dwData == kEverythingQueryW && cds->lpData && cds->cbData >= sizeof(EverythingListW)) {
            const auto* base = static_cast<const uint8_t*>(cds->lpData);
            const auto* list = reinterpret_cast<const EverythingListW*>(base);
            const size_t total_bytes = cds->cbData;
            const auto* items = reinterpret_cast<const EverythingItemW*>(base + sizeof(EverythingListW));
            const DWORD count = std::min<DWORD>(list->numitems, static_cast<DWORD>(g_ev_ctx->max_results));

            g_ev_ctx->hits.clear();
            g_ev_ctx->hits.reserve(count);

            for (DWORD i = 0; i < count; ++i) {
                const size_t item_end = sizeof(EverythingListW) + (static_cast<size_t>(i) + 1) * sizeof(EverythingItemW);
                if (item_end > total_bytes) break;
                const auto& it = items[i];
                if (it.filename_offset >= total_bytes || it.path_offset >= total_bytes) continue;

                const auto* fname = reinterpret_cast<const wchar_t*>(base + it.filename_offset);
                const auto* fpath = reinterpret_cast<const wchar_t*>(base + it.path_offset);
                size_t max_fn = (total_bytes - it.filename_offset) / sizeof(wchar_t);
                size_t max_fp = (total_bytes - it.path_offset) / sizeof(wchar_t);
                size_t fn_len = wcsnlen(fname, max_fn);
                size_t fp_len = wcsnlen(fpath, max_fp);

                SearchHit hit;
                hit.name.assign(fname, fn_len);
                hit.parent_dir.assign(fpath, fp_len);
                hit.full_path = join_path(hit.parent_dir, hit.name);
                hit.is_dir = (it.flags & kEverythingFolderAttr) != 0;
                hit.score = 100;
                g_ev_ctx->hits.push_back(std::move(hit));
            }
            g_ev_ctx->received = true;
            return TRUE;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 转换简易 ext:cpp 语法到 Everything 原生 *.cpp 语法
std::wstring translate_to_everything_syntax(const std::wstring& q) {
    auto tokens = split_query_tokens(q);
    std::wstring out;
    for (const auto& t : tokens) {
        if (!out.empty()) out.push_back(L' ');
        if (t.size() > 4 && t.compare(0, 4, L"ext:") == 0) {
            std::wstring ext = t.substr(4);
            if (!ext.empty() && ext[0] == L'.') ext.erase(0, 1);
            out += L"ext:" + ext;
        } else {
            out += t;
        }
    }
    return out;
}

} // namespace

bool everything_is_available() {
    return FindWindowW(kEverythingWndClass, nullptr) != nullptr;
}

bool everything_query(const std::wstring& query_text,
                      size_t max_results,
                      std::vector<SearchHit>& out_hits,
                      uint32_t timeout_ms) {
    HWND ev_hwnd = FindWindowW(kEverythingWndClass, nullptr);
    if (!ev_hwnd) return false;

    std::wstring ev_q = translate_to_everything_syntax(query_text);
    if (ev_q.empty()) return false;

    // 同一时刻仅允许一次 IPC 查询（使用轻量临时消息窗口，随查随销毁）
    std::lock_guard<std::mutex> lock(g_ev_mutex);

    static bool cls_registered = false;
    static const wchar_t* kReplyCls = L"CppepEverythingReplyWnd";
    if (!cls_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = EverythingReplyWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kReplyCls;
        RegisterClassExW(&wc);
        cls_registered = true;
    }

    HWND reply_hwnd = CreateWindowExW(0, kReplyCls, L"", 0, 0, 0, 0, 0,
                                      HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!reply_hwnd) return false;

    // 组装 WM_COPYDATA 缓冲区
    size_t q_bytes = (ev_q.size() + 1) * sizeof(wchar_t);
    std::vector<uint8_t> buf(sizeof(EverythingQueryW) + q_bytes, 0);
    auto* hdr = reinterpret_cast<EverythingQueryW*>(buf.data());
    hdr->reply_hwnd = static_cast<DWORD>(reinterpret_cast<uintptr_t>(reply_hwnd));
    hdr->reply_copydata_message = static_cast<DWORD>(kEverythingQueryW);
    hdr->search_flags = 0;
    hdr->offset = 0;
    hdr->max_results = static_cast<DWORD>(max_results);
    std::memcpy(buf.data() + sizeof(EverythingQueryW), ev_q.c_str(), q_bytes);

    ReplyCtx ctx;
    ctx.max_results = max_results;
    g_ev_ctx = &ctx;

    COPYDATASTRUCT cds{};
    cds.dwData = kEverythingQueryW;
    cds.cbData = static_cast<DWORD>(buf.size());
    cds.lpData = buf.data();

    DWORD_PTR send_res = 0;
    LRESULT ok = SendMessageTimeoutW(ev_hwnd, WM_COPYDATA,
                                     reinterpret_cast<WPARAM>(reply_hwnd),
                                     reinterpret_cast<LPARAM>(&cds),
                                     SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                     timeout_ms, &send_res);

    // 泵取可能尚未派发的回复消息
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (ok && !ctx.received && GetTickCount64() < deadline) {
        MSG msg{};
        if (PeekMessageW(&msg, reply_hwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else {
            Sleep(2);
        }
    }

    g_ev_ctx = nullptr;
    DestroyWindow(reply_hwnd);

    if (!ctx.received) return false;
    out_hits = std::move(ctx.hits);
    return true;
}

} // namespace cppep
