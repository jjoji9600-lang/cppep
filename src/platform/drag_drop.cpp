#include "drag_drop.h"
#include "../core/format.h"
#include <ole2.h>
#include <shlobj.h>
#include <atomic>
#include <cstring>

namespace cppep {

namespace {

// 生成双空结尾 UTF-16 文件路径列表的 HGLOBAL (CF_HDROP)
HGLOBAL build_hdrop_global(const std::vector<std::wstring>& paths) {
    size_t chars = 1;
    for (const auto& p : paths) chars += normalize_path(p).size() + 1;
    size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);

    HGLOBAL hGlobal = GlobalAlloc(GHND, bytes);
    if (!hGlobal) return nullptr;

    auto* df = static_cast<DROPFILES*>(GlobalLock(hGlobal));
    if (!df) {
        GlobalFree(hGlobal);
        return nullptr;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::wstring norm = normalize_path(p);
        std::memcpy(dst, norm.c_str(), norm.size() * sizeof(wchar_t));
        dst += norm.size();
        *dst++ = L'\0';
    }
    *dst = L'\0';
    GlobalUnlock(hGlobal);
    return hGlobal;
}

// 轻量 COM EnumFORMATETC（仅暴露 CF_HDROP）
class SimpleEnumFormatEtc final : public IEnumFORMATETC {
public:
    SimpleEnumFormatEtc() {
        fmt_.cfFormat = CF_HDROP;
        fmt_.ptd = nullptr;
        fmt_.dwAspect = DVASPECT_CONTENT;
        fmt_.lindex = -1;
        fmt_.tymed = TYMED_HGLOBAL;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppv = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, FORMATETC* rgelt, ULONG* fetched) override {
        if (!rgelt) return E_POINTER;
        ULONG count = 0;
        if (idx_ == 0 && celt > 0) {
            rgelt[0] = fmt_;
            idx_ = 1;
            count = 1;
        }
        if (fetched) *fetched = count;
        return (count == celt) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        idx_ = std::min<ULONG>(1, idx_ + celt);
        return (idx_ == 1 && celt > 0) ? S_FALSE : S_OK;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        idx_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        auto* c = new SimpleEnumFormatEtc();
        c->idx_ = idx_;
        *ppenum = c;
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{ 1 };
    ULONG idx_ = 0;
    FORMATETC fmt_{};
};

// 轻量 COM IDataObject（仅承载 CF_HDROP，兼容微信 / VS Code / Explorer / 浏览器）
class FileDropDataObject final : public IDataObject {
public:
    explicit FileDropDataObject(std::vector<std::wstring> paths) : paths_(std::move(paths)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fmt, STGMEDIUM* med) override {
        if (!fmt || !med) return E_POINTER;
        if (fmt->cfFormat != CF_HDROP || !(fmt->tymed & TYMED_HGLOBAL)) {
            return DV_E_FORMATETC;
        }
        HGLOBAL hg = build_hdrop_global(paths_);
        if (!hg) return E_OUTOFMEMORY;
        med->tymed = TYMED_HGLOBAL;
        med->hGlobal = hg;
        med->pUnkForRelease = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fmt) override {
        if (!fmt) return E_POINTER;
        if (fmt->cfFormat == CF_HDROP && (fmt->tymed & TYMED_HGLOBAL) && fmt->dwAspect == DVASPECT_CONTENT) {
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** ppenum) override {
        if (!ppenum) return E_POINTER;
        if (dir == DATADIR_GET) {
            *ppenum = new SimpleEnumFormatEtc();
            return S_OK;
        }
        *ppenum = nullptr;
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    std::atomic<ULONG> ref_{ 1 };
    std::vector<std::wstring> paths_;
};

// 轻量 COM IDropSource
class FileDropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc_pressed, DWORD key_state) override {
        if (esc_pressed) return DRAGDROP_S_CANCEL;
        if (!(key_state & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    std::atomic<ULONG> ref_{ 1 };
};

} // namespace

DWORD start_external_file_drag(const std::vector<std::wstring>& paths, DWORD allowed_effects) {
    if (paths.empty()) return DROPEFFECT_NONE;

    // 必须使用 OLE 初始化才能正常启动 DoDragDrop
    static thread_local bool ole_ready = false;
    if (!ole_ready) {
        if (SUCCEEDED(OleInitialize(nullptr))) {
            ole_ready = true;
        }
    }

    auto* data_obj = new FileDropDataObject(paths);
    auto* drop_src = new FileDropSource();
    DWORD effect = DROPEFFECT_NONE;
    DoDragDrop(data_obj, drop_src, allowed_effects, &effect);
    data_obj->Release();
    drop_src->Release();
    return effect;
}

} // namespace cppep
