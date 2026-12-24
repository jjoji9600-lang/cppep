#pragma once

#include "../core/types.h"
#include <cstdint>
#include <string>

namespace cppep {

// 后台线程使用 WIC 解码图片并缩放为预乘 BGRA 像素（供 Direct2D 创建 GPU Bitmap）
bool decode_image_wic(const std::wstring& path,
                      uint32_t max_edge,
                      std::vector<uint8_t>& out_bgra,
                      uint32_t& out_w,
                      uint32_t& out_h,
                      uint32_t& out_orig_w,
                      uint32_t& out_orig_h);

// 后台线程加载 Quick Look 预览内容（图片/文本代码/文件夹统计/二进制信息）
PreviewData load_quick_look(const std::wstring& path, uint64_t request_gen);

} // namespace cppep
