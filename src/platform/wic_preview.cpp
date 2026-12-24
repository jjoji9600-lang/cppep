#include "wic_preview.h"
#include "win_fs.h"
#include "../core/format.h"
#include <windows.h>
#include <shellapi.h>
#include <wincodec.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace cppep {

namespace {

// 自动初始化当前线程 COM（供后台工作线程调用 WIC）
struct ScopedCom {
    bool initialized = false;
    ScopedCom() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~ScopedCom() {
        if (initialized) CoUninitialize();
    }
};

std::wstring decode_text_buffer(const std::string& bytes, std::wstring& out_encoding) {
    if (bytes.empty()) {
        out_encoding = L"UTF-8";
        return L"(空文件)";
    }
    // 检测 UTF-16 LE BOM
    if (bytes.size() >= 2 && static_cast<uint8_t>(bytes[0]) == 0xFF && static_cast<uint8_t>(bytes[1]) == 0xFE) {
        out_encoding = L"UTF-16 LE";
        size_t chars = (bytes.size() - 2) / 2;
        std::wstring ws(chars, L'\0');
        std::memcpy(ws.data(), bytes.data() + 2, chars * 2);
        return ws;
    }
    // 检测 UTF-8 BOM
    size_t offset = 0;
    if (bytes.size() >= 3 && static_cast<uint8_t>(bytes[0]) == 0xEF &&
        static_cast<uint8_t>(bytes[1]) == 0xBB && static_cast<uint8_t>(bytes[2]) == 0xBF) {
        offset = 3;
    }
    // 严格尝试 UTF-8
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                  bytes.data() + offset, static_cast<int>(bytes.size() - offset),
                                  nullptr, 0);
    if (len > 0) {
        out_encoding = (offset == 3) ? L"UTF-8 BOM" : L"UTF-8";
        std::wstring ws(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            bytes.data() + offset, static_cast<int>(bytes.size() - offset),
                            ws.data(), len);
        return ws;
    }
    // 回退系统 ANSI/GBK 代码页
    len = MultiByteToWideChar(CP_ACP, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    out_encoding = L"ANSI/GBK";
    if (len <= 0) return L"";
    std::wstring ws(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_ACP, 0, bytes.data(), static_cast<int>(bytes.size()), ws.data(), len);
    return ws;
}

bool looks_like_binary(const std::string& bytes) {
    size_t check = std::min<size_t>(bytes.size(), 4096);
    for (size_t i = 0; i < check; ++i) {
        if (bytes[i] == '\0') return true;
    }
    return false;
}

} // namespace

bool decode_image_wic(const std::wstring& path,
                      uint32_t max_edge,
                      std::vector<uint8_t>& out_bgra,
                      uint32_t& out_w,
                      uint32_t& out_h,
                      uint32_t& out_orig_w,
                      uint32_t& out_orig_h) {
    ScopedCom com;
    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWICImagingFactory, reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) return false;

    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;

    hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                            WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr) && decoder) {
        hr = decoder->GetFrame(0, &frame);
    }
    if (SUCCEEDED(hr) && frame) {
        UINT w = 0, h = 0;
        hr = frame->GetSize(&w, &h);
        if (SUCCEEDED(hr) && w > 0 && h > 0) {
            out_orig_w = w;
            out_orig_h = h;
            UINT tw = w, th = h;
            if (max_edge > 0 && (w > max_edge || h > max_edge)) {
                if (w >= h) {
                    tw = max_edge;
                    th = std::max<UINT>(1, static_cast<UINT>((static_cast<uint64_t>(h) * max_edge) / w));
                } else {
                    th = max_edge;
                    tw = std::max<UINT>(1, static_cast<UINT>((static_cast<uint64_t>(w) * max_edge) / h));
                }
            }

            IWICBitmapSource* source = frame;
            if (tw != w || th != h) {
                if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
                    SUCCEEDED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeFant))) {
                    source = scaler;
                } else {
                    tw = w;
                    th = h;
                }
            }

            if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                SUCCEEDED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                                WICBitmapPaletteTypeCustom))) {
                UINT stride = tw * 4;
                out_bgra.resize(static_cast<size_t>(stride) * th);
                if (SUCCEEDED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
                    out_w = tw;
                    out_h = th;
                    ok = true;
                }
            }
        }
    }

    if (converter) converter->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    factory->Release();
    return ok;
}

PreviewData load_quick_look(const std::wstring& path, uint64_t request_gen) {
    PreviewData pd;
    pd.path = path;
    pd.title = path_leaf_name(path);
    pd.request_gen = request_gen;

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        pd.kind = PreviewKind::Error;
        pd.meta_line = L"无法读取文件信息";
        return pd;
    }

    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        pd.kind = PreviewKind::Folder;
        EnumResult er = enumerate_directory(path, true);
        if (er.ok) {
            pd.meta_line = std::to_wstring(er.folder_count) + L" 个文件夹  ·  " +
                           std::to_wstring(er.file_count) + L" 个文件  ·  直属大小 " +
                           format_bytes(er.total_size) + L"  ·  " + format_filetime(mtime);
            std::wstring list;
            size_t show = std::min<size_t>(er.entries.size(), 40);
            for (size_t i = 0; i < show; ++i) {
                const auto& e = er.entries[i];
                list += (e.is_dir ? L"[目录] " : L"       ") + e.name;
                if (!e.is_dir) list += L"  (" + format_bytes(e.size) + L")";
                list += L"\n";
            }
            if (er.entries.size() > show) {
                list += L"\n... 另有 " + std::to_wstring(er.entries.size() - show) + L" 个项目";
            }
            pd.text_content = list.empty() ? L"(空文件夹)" : std::move(list);
        } else {
            pd.meta_line = L"文件夹  ·  " + format_filetime(mtime);
            pd.text_content = L"无法列出内容: " + er.error;
        }
        return pd;
    }

    // 扩展名小写提取
    std::wstring ext;
    size_t dot = pd.title.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0 && dot + 1 < pd.title.size()) {
        ext = to_lower_copy(pd.title.substr(dot + 1));
    }

    if (is_wic_image_ext(ext)) {
        uint32_t orig_w = 0, orig_h = 0;
        if (decode_image_wic(path, 1200, pd.image_bgra, pd.image_w, pd.image_h, orig_w, orig_h)) {
            pd.kind = PreviewKind::Image;
            pd.meta_line = std::to_wstring(orig_w) + L" × " + std::to_wstring(orig_h) +
                           L"  ·  " + format_bytes(fsize) + L"  ·  " + format_filetime(mtime);
            return pd;
        }
    }

    // 打开文件读取最多 64KB 供文本或二进制头部预览
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        pd.kind = PreviewKind::Error;
        pd.meta_line = L"无法打开文件读取预览";
        return pd;
    }

    constexpr DWORD kMaxPreviewBytes = 64 * 1024;
    std::string buf(std::min<uint64_t>(fsize, kMaxPreviewBytes), '\0');
    DWORD read_bytes = 0;
    if (!buf.empty()) {
        ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read_bytes, nullptr);
        buf.resize(read_bytes);
    }
    CloseHandle(h);

    if (is_text_previewable(ext) || (!looks_like_binary(buf) && fsize > 0)) {
        std::wstring encoding;
        pd.kind = PreviewKind::Text;
        pd.text_content = decode_text_buffer(buf, encoding);
        // 统一 \r\n 为 \n，避免 DirectWrite 异常间距
        std::wstring clean;
        clean.reserve(pd.text_content.size());
        for (size_t i = 0; i < pd.text_content.size(); ++i) {
            if (pd.text_content[i] == L'\r') continue;
            clean.push_back(pd.text_content[i]);
        }
        pd.text_content = std::move(clean);
        if (fsize > kMaxPreviewBytes) {
            pd.text_content += L"\n\n... (预览已截断，仅显示前 64 KB)";
        }
        pd.meta_line = encoding + L"  ·  " + format_bytes(fsize) + L"  ·  " + format_filetime(mtime);
        return pd;
    }

    // 二进制文件摘要 + 头部十六进制预览
    pd.kind = PreviewKind::BinaryInfo;
    pd.meta_line = L"二进制文件  ·  " + format_bytes(fsize) + L"  ·  " + format_filetime(mtime);
    std::wstring hex;
    size_t lines = std::min<size_t>((buf.size() + 15) / 16, 16);
    wchar_t linebuf[128];
    for (size_t r = 0; r < lines; ++r) {
        int pos = std::swprintf(linebuf, 128, L"%04X: ", static_cast<unsigned>(r * 16));
        for (size_t c = 0; c < 16; ++c) {
            size_t idx = r * 16 + c;
            if (idx < buf.size()) {
                pos += std::swprintf(linebuf + pos, 128 - pos, L"%02X ", static_cast<uint8_t>(buf[idx]));
            } else {
                pos += std::swprintf(linebuf + pos, 128 - pos, L"   ");
            }
        }
        hex += linebuf;
        for (size_t c = 0; c < 16; ++c) {
            size_t idx = r * 16 + c;
            if (idx >= buf.size()) break;
            uint8_t ch = static_cast<uint8_t>(buf[idx]);
            hex.push_back((ch >= 32 && ch < 127) ? static_cast<wchar_t>(ch) : L'.');
        }
        hex.push_back(L'\n');
    }
    pd.text_content = std::move(hex);
    return pd;
}

bool extract_shell_icon_bgra(const std::wstring& path_or_ext,
                             bool is_dir,
                             bool use_file_attributes,
                             bool large_icon,
                             std::vector<uint8_t>& out_bgra,
                             uint32_t& out_w,
                             uint32_t& out_h) {
    // SHGetFileInfoW 在 STA 下兼容性最好；若当前线程已以其他模式初始化则安全忽略
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool should_uninit = SUCCEEDED(com_hr);

    SHFILEINFOW sfi{};
    UINT flags = SHGFI_ICON | (large_icon ? SHGFI_LARGEICON : SHGFI_SMALLICON);
    DWORD attrs = 0;
    if (use_file_attributes) {
        flags |= SHGFI_USEFILEATTRIBUTES;
        attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    }

    DWORD_PTR res = SHGetFileInfoW(path_or_ext.c_str(), attrs, &sfi, sizeof(sfi), flags);
    if (!res || !sfi.hIcon) {
        if (should_uninit) CoUninitialize();
        return false;
    }

    bool ok = false;
    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IWICImagingFactory, reinterpret_cast<void**>(&factory))) && factory) {
        IWICBitmap* wic_bmp = nullptr;
        IWICFormatConverter* converter = nullptr;
        if (SUCCEEDED(factory->CreateBitmapFromHICON(sfi.hIcon, &wic_bmp)) && wic_bmp) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(wic_bmp->GetSize(&w, &h)) && w > 0 && h > 0) {
                if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                    SUCCEEDED(converter->Initialize(wic_bmp, GUID_WICPixelFormat32bppPBGRA,
                                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                                    WICBitmapPaletteTypeCustom))) {
                    UINT stride = w * 4;
                    out_bgra.resize(static_cast<size_t>(stride) * h);
                    if (SUCCEEDED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(out_bgra.size()), out_bgra.data()))) {
                        out_w = w;
                        out_h = h;
                        ok = true;
                    }
                }
            }
        }
        if (converter) converter->Release();
        if (wic_bmp) wic_bmp->Release();
        factory->Release();
    }

    DestroyIcon(sfi.hIcon);
    if (should_uninit) CoUninitialize();
    return ok;
}

} // namespace cppep
