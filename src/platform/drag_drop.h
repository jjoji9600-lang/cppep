#pragma once

#include <string>
#include <vector>
#include <windows.h>

namespace cppep {

// 原生 OLE 拖出文件到外部软件（微信 / VS Code / 浏览器 / Windows 资源管理器 / 桌面）
// 返回最终拖放结果（DROPEFFECT_COPY / DROPEFFECT_MOVE / DROPEFFECT_NONE）
DWORD start_external_file_drag(const std::vector<std::wstring>& paths,
                               DWORD allowed_effects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

} // namespace cppep
