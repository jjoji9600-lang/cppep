// 隔离的第三方系统右键菜单宿主进程（cppep_shell_host.exe）
// 将不可信或易卡死的网盘、压缩软件 Shell 扩展完全隔离在本进程中，
// 即使某个扩展卡死或崩溃，主资源管理器 cppep.exe 也绝不受影响！
//
// 调用方式：cppep_shell_host.exe <screen_x> <screen_y> <path1> [path2 ...]

#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

IContextMenu2* g_cm2 = nullptr;
IContextMenu3* g_cm3 = nullptr;

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_cm3) {
        LRESULT res = 0;
        if (msg == WM_MENUCHAR) {
            if (SUCCEEDED(g_cm3->HandleMenuMsg2(msg, wp, lp, &res))) return res;
        } else if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
            if (SUCCEEDED(g_cm3->HandleMenuMsg2(msg, wp, lp, &res))) return 0;
        }
    } else if (g_cm2) {
        if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
            if (SUCCEEDED(g_cm2->HandleMenuMsg(msg, wp, lp))) return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 4) {
        if (argv) LocalFree(argv);
        return 1;
    }

    int screen_x = _wtoi(argv[1]);
    int screen_y = _wtoi(argv[2]);
    std::vector<std::wstring> paths;
    for (int i = 3; i < argc; ++i) {
        paths.emplace_back(argv[i]);
    }
    LocalFree(argv);

    if (FAILED(OleInitialize(nullptr))) return 1;

    // 创建不可见宿主窗口用于承载 IContextMenu2/3 消息与置前焦点
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"CppepShellHostWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
                                screen_x, screen_y, 1, 1, nullptr, nullptr, hinst, nullptr);
    if (!hwnd) {
        OleUninitialize();
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWNA);
    SetForegroundWindow(hwnd);

    // 解析目标路径 PIDL（支持多选，以第一个项目的父目录为容器）
    std::vector<PIDLIST_ABSOLUTE> abs_pidls;
    std::vector<PCUITEMID_CHILD> child_pidls;
    IShellFolder* parent_folder = nullptr;

    for (size_t i = 0; i < paths.size(); ++i) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(SHParseDisplayName(paths[i].c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) {
            continue;
        }
        abs_pidls.push_back(pidl);
        if (i == 0) {
            PCUITEMID_CHILD child = nullptr;
            if (SUCCEEDED(SHBindToParent(pidl, IID_IShellFolder,
                                         reinterpret_cast<void**>(&parent_folder), &child)) && child) {
                child_pidls.push_back(child);
            }
        } else {
            child_pidls.push_back(ILFindLastID(pidl));
        }
    }

    int exit_code = 0;
    if (parent_folder && !child_pidls.empty()) {
        IContextMenu* cm = nullptr;
        HRESULT hr = parent_folder->GetUIObjectOf(
            hwnd, static_cast<UINT>(child_pidls.size()), child_pidls.data(),
            IID_IContextMenu, nullptr, reinterpret_cast<void**>(&cm));

        if (SUCCEEDED(hr) && cm) {
            cm->QueryInterface(IID_IContextMenu2, reinterpret_cast<void**>(&g_cm2));
            cm->QueryInterface(IID_IContextMenu3, reinterpret_cast<void**>(&g_cm3));

            HMENU menu = CreatePopupMenu();
            if (menu && SUCCEEDED(cm->QueryContextMenu(menu, 0, 1, 0x7FFF, CMF_NORMAL | CMF_EXPLORE))) {
                UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                            screen_x, screen_y, hwnd, nullptr);
                if (cmd > 0) {
                    CMINVOKECOMMANDINFOEX ici{};
                    ici.cbSize = sizeof(ici);
                    ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                    ici.hwnd = hwnd;
                    ici.lpVerb = MAKEINTRESOURCEA(cmd - 1);
                    ici.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
                    ici.nShow = SW_SHOWNORMAL;
                    ici.ptInvoke = POINT{ screen_x, screen_y };
                    cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
                }
            }
            if (menu) DestroyMenu(menu);
            if (g_cm3) { g_cm3->Release(); g_cm3 = nullptr; }
            if (g_cm2) { g_cm2->Release(); g_cm2 = nullptr; }
            cm->Release();
        }
    } else {
        exit_code = 2;
    }

    if (parent_folder) parent_folder->Release();
    for (auto p : abs_pidls) CoTaskMemFree(p);
    DestroyWindow(hwnd);
    OleUninitialize();
    return exit_code;
}
