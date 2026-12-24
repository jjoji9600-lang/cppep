#include "core/format.h"
#include "platform/win_fs.h"
#include "ui/app.h"
#include <shellapi.h>
#include <windows.h>

// Windows GUI 入口点
// 支持参数：
//   cppep.exe <目录路径>
//   cppep.exe /select,"<文件路径>"  （兼容浏览器「在文件夹中显示」与第三方程序定位）
//   cppep.exe ::{CLSID} / shell:... （虚拟壳路径自动安全回退给原生 explorer.exe）
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    std::wstring initial_dir;
    std::wstring select_name;

    // 读取原始命令行（去掉可执行文件名部分，完整保留 /select,"含空格路径" 结构）
    std::wstring cmdline = GetCommandLineW();
    std::wstring raw_arg;
    size_t pos = 0;
    if (!cmdline.empty()) {
        if (cmdline[0] == L'\"') {
            pos = cmdline.find(L'\"', 1);
            pos = (pos == std::wstring::npos) ? cmdline.size() : pos + 1;
        } else {
            pos = cmdline.find_first_of(L" \t");
            if (pos == std::wstring::npos) pos = cmdline.size();
        }
        while (pos < cmdline.size() && (cmdline[pos] == L' ' || cmdline[pos] == L'\t')) ++pos;
        if (pos < cmdline.size()) raw_arg = cmdline.substr(pos);
    }

    if (!raw_arg.empty()) {
        cppep::LaunchTarget target = cppep::parse_launch_arg(raw_arg);
        if (target.delegate_to_explorer) {
            ShellExecuteW(nullptr, L"open", L"C:\\Windows\\explorer.exe", raw_arg.c_str(), nullptr, SW_SHOWNORMAL);
            CoUninitialize();
            return 0;
        }
        if (!target.dir_to_open.empty()) {
            // 若直接传入的是一个普通文件路径，自动打开其父目录并高亮定位
            if (!target.select_filename.empty()) {
                initial_dir = target.dir_to_open;
                select_name = target.select_filename;
            } else if (cppep::path_exists(target.dir_to_open) && !cppep::path_is_directory(target.dir_to_open)) {
                initial_dir = cppep::parent_path(target.dir_to_open);
                select_name = cppep::path_leaf_name(target.dir_to_open);
            } else {
                initial_dir = target.dir_to_open;
            }
        }
    }

    cppep::CppepApp app(hInstance);
    if (!app.init(initial_dir, nCmdShow, select_name)) {
        CoUninitialize();
        return 1;
    }

    int code = app.run();
    CoUninitialize();
    return code;
}
