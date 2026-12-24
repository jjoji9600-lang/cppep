#pragma once

#include "../core/types.h"
#include <string>
#include <vector>

namespace cppep {

// 零依赖 Everything IPC 客户端（通过官方 WM_COPYDATA 协议免提权毫秒级搜索全盘）
// 无需安装 Everything SDK DLL，只要系统运行着 Everything 即可自动接入
bool everything_is_available();

// 查询 Everything，返回 Top N 匹配项；若 Everything 未运行或超时则返回 false
bool everything_query(const std::wstring& query_text,
                      size_t max_results,
                      std::vector<SearchHit>& out_hits,
                      uint32_t timeout_ms = 1200);

} // namespace cppep
