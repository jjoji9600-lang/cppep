#include "ui/app.h"
#include <shellapi.h>
#include <windows.h>

// Windows GUI 入口点（支持传入初始打开目录，例如 cppep.exe D:\Projects）
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    std::wstring initial_dir;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2) {
        initial_dir = argv[1];
    }
    if (argv) LocalFree(argv);

    cppep::CppepApp app(hInstance);
    if (!app.init(initial_dir, nCmdShow)) {
        CoUninitialize();
        return 1;
    }

    int code = app.run();
    CoUninitialize();
    return code;
}
