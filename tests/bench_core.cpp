#include "../src/core/format.h"
#include "../src/core/folder_size_cache.h"
#include "../src/core/settings.h"
#include "../src/platform/win_fs.h"
#include "../src/platform/search_index.h"
#include "../src/platform/everything_ipc.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <iostream>

using namespace cppep;

static int g_passed = 0;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        std::exit(1);
    }
    ++g_passed;
    std::printf("[PASS] %s\n", msg);
}

int main() {
    std::printf("=== cppep 核心引擎单元测试与性能基准 ===\n");

    // 动态获取仓库根目录（兼容本地与 GitHub Actions Runner 等任意路径）
    wchar_t cwd_buf[MAX_PATH] = {};
    GetCurrentDirectoryW(MAX_PATH, cwd_buf);
    std::wstring repo_root = normalize_path(cwd_buf);
    if (!path_is_directory(join_path(repo_root, L"src"))) {
        wchar_t exe_buf[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        repo_root = parent_path(parent_path(exe_buf));
    }
    std::wstring src_dir = join_path(repo_root, L"src");
    std::wstring build_dir = join_path(repo_root, L"build");

    // 1. 自然排序测试
    check(natural_compare_icase(L"file2.txt", L"file10.txt") < 0, "natural_compare: file2 < file10");
    check(natural_compare_icase(L"IMG_10.png", L"img_2.png") > 0, "natural_compare: IMG_10 > img_2 (icase)");
    check(natural_compare_icase(L"abc", L"abc") == 0, "natural_compare: equal");
    check(natural_compare_icase(L"item01", L"item1") > 0, "natural_compare: leading zero strict weak order");

    // 2. 路径规范化测试
    check(normalize_path(L"D:/tmp//cppep\\") == L"D:\\tmp\\cppep", "normalize_path slashes and trailing");
    check(normalize_path(L"C:") == L"C:\\", "normalize_path drive root");
    check(parent_path(L"D:\\tmp\\cppep") == L"D:\\tmp", "parent_path regular");
    check(parent_path(L"C:\\Users") == L"C:\\", "parent_path root child");
    check(parent_path(L"C:\\") == L"C:\\", "parent_path root idempotent");
    check(path_leaf_name(L"D:\\tmp\\cppep\\main.cpp") == L"main.cpp", "path_leaf_name");
    check(join_path(L"C:\\", L"Windows") == L"C:\\Windows", "join_path root");

    // 3. 格式化与分类测试
    check(format_bytes(512) == L"512 B", "format_bytes B");
    check(format_bytes(1536) == L"1.50 KB", "format_bytes KB");
    std::wstring label;
    check(classify_extension(L"cpp", false, label) == FileCategory::Code && label == L"代码", "classify cpp");
    check(classify_extension(L"png", false, label) == FileCategory::Image && label == L"图像", "classify png");
    check(classify_extension(L"", true, label) == FileCategory::Folder && label == L"文件夹", "classify dir");

    // 4. 实测高速目录枚举 + 异步文件夹大小计算
    EnumResult er = enumerate_directory(repo_root, true);
    check(er.ok && er.entries.size() >= 3, "enumerate_directory repo_root");
    std::printf("       -> %zu 项, 耗时 %.2f ms\n", er.entries.size(), er.elapsed_ms);

    {
        bool cancelled = false;
        uint64_t fc = 0, dc = 0;
        std::atomic<uint64_t> gen{ 1 };
        auto t0 = std::chrono::steady_clock::now();
        uint64_t bytes = compute_folder_size_fast(src_dir, &gen, 1, cancelled, &fc, &dc);
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        check(!cancelled && bytes > 0 && fc > 0, "compute_folder_size_fast src");
        std::printf("       -> src 文件夹大小: %ls (%llu 文件, %llu 目录, %.2f ms)\n",
                    format_bytes(bytes).c_str(),
                    static_cast<unsigned long long>(fc),
                    static_cast<unsigned long long>(dc), ms);
    }

    // 5. 驱动器与已知目录枚举
    auto drives = get_drives();
    check(!drives.empty(), "get_drives non-empty");
    auto ql = get_quick_links();
    check(!ql.empty(), "get_quick_links non-empty");
    std::printf("       -> 检测到 %zu 个驱动器, %zu 个快速访问项\n", drives.size(), ql.size());

    // 6. 十万级合成自然排序基准
    {
        std::vector<FileEntry> synth;
        synth.reserve(100000);
        for (int i = 0; i < 100000; ++i) {
            FileEntry e;
            e.name = L"file_" + std::to_wstring((i * 7919) % 100000) + L".txt";
            e.is_dir = (i % 20 == 0);
            e.size = static_cast<uint64_t>(i) * 17;
            synth.push_back(std::move(e));
        }
        std::vector<uint32_t> idx(synth.size());
        for (uint32_t i = 0; i < static_cast<uint32_t>(synth.size()); ++i) idx[i] = i;
        auto t0 = std::chrono::steady_clock::now();
        sort_entry_indices(synth, idx, SortSpec{ SortColumn::Name, true, true });
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        check(idx.size() == 100000, "sort 100k entries");
        std::printf("       -> 100,000 条自然排序耗时 %.2f ms\n", ms);
    }

    // 7. SearchIndex 索引与查询测试
    {
        SearchIndex index;
        std::atomic<bool> done{ false };
        index.build_async(repo_root, 50000, [&](const SearchIndexStats&) {
            done.store(true);
        });
        while (!done.load()) {
            Sleep(10);
        }
        auto st = index.stats();
        check(st.indexed_count > 0, "SearchIndex built > 0 entries");
        auto hits = index.query(L"ext:cpp win_fs", 20);
        check(!hits.empty() && hits[0].name == L"win_fs.cpp", "SearchIndex query ext:cpp win_fs");
        std::printf("       -> 索引 %zu 项 (%.2f ms, MFT=%s), 命中 %zu 条\n",
                    st.indexed_count, st.build_ms, st.used_mft ? "true" : "false", hits.size());
    }

    // 8. 隔离目录文件操作闭环测试（创建 -> 重命名 -> 复制 -> 永久删除）
    {
        CreateDirectoryW(build_dir.c_str(), nullptr);
        std::wstring base = join_path(build_dir, L"_selftest_tmp");
        std::wstring err, created_dir, created_file, renamed_file;
        std::atomic<bool> cancel{ false };
        // 先清理可能残留
        execute_delete({ base }, false, cancel, nullptr, err);
        CreateDirectoryW(base.c_str(), nullptr);

        check(execute_create_folder(base, L"sub", created_dir, err), "create_folder");
        check(execute_create_file(base, L"hello.txt", created_file, err), "create_file");
        check(execute_rename(created_file, L"world.txt", renamed_file, err), "rename_file");
        check(execute_copy_or_move({ renamed_file }, created_dir, false, cancel, nullptr, err), "copy_file");
        check(path_exists(join_path(created_dir, L"world.txt")), "copied file exists");
        check(execute_delete({ base }, false, cancel, nullptr, err), "permanent delete cleanup");
        check(!path_exists(base), "cleanup verified");
    }

    // 9. 新模块验证：网络路径识别 / Tree full_path / Everything IPC 探测 / 会话配置读写
    {
        check(is_network_path(L"\\\\nas\\share\\docs"), "is_network_path UNC");
        check(!is_network_path(L"D:\\tmp\\cppep"), "is_network_path local");

        FileEntry root_e; root_e.name = L"a.txt";
        FileEntry tree_e; tree_e.name = L"b.txt"; tree_e.tree_depth = 1; tree_e.full_path = L"D:\\x\\sub\\b.txt";
        check(entry_full_path(L"D:\\root", root_e) == L"D:\\root\\a.txt", "entry_full_path root");
        check(entry_full_path(L"D:\\root", tree_e) == L"D:\\x\\sub\\b.txt", "entry_full_path nested");

        bool ev = everything_is_available();
        std::printf("       -> Everything IPC 可用: %s\n", ev ? "是" : "否 (自动回退内置索引)");
        check(true, "everything_is_available non-crashing");

        AppSettings orig;
        orig.dark_theme = false;
        orig.dual_pane = true;
        orig.col_w_modified = 162.0f;
        orig.left_tabs.push_back({ L"D:\\tmp\\cppep", 1, false, 0 });
        orig.workspaces.push_back({ L"开发", { L"D:\\tmp\\cppep", L"C:\\Windows" } });
        check(save_settings(orig), "save_settings");
        AppSettings loaded;
        check(load_settings(loaded), "load_settings");
        check(!loaded.dark_theme && loaded.dual_pane && loaded.col_w_modified == 162.0f, "settings scalar roundtrip");
        check(!loaded.left_tabs.empty() && loaded.left_tabs[0].path == L"D:\\tmp\\cppep", "settings tab roundtrip");
        check(!loaded.workspaces.empty() && loaded.workspaces[0].name == L"开发" && loaded.workspaces[0].paths.size() == 2, "settings workspace roundtrip");
        // 清理测试生成的 session.json，避免影响用户首次干净启动
        DeleteFileW(get_settings_path().c_str());
    }

    // 10. 启动参数解析测试（/select 定位 + 虚拟壳路径回退）
    {
        auto t1 = parse_launch_arg(L"/select,\"D:\\My Downloads\\report final.pdf\"");
        check(!t1.delegate_to_explorer && t1.dir_to_open == L"D:\\My Downloads" && t1.select_filename == L"report final.pdf",
              "parse_launch_arg /select quoted spaced path");

        auto t2 = parse_launch_arg(L"/select:C:\\Windows\\notepad.exe");
        check(!t2.delegate_to_explorer && t2.dir_to_open == L"C:\\Windows" && t2.select_filename == L"notepad.exe",
              "parse_launch_arg /select: colon syntax");

        auto t3 = parse_launch_arg(L"::{645FF040-5081-101B-9F08-00AA002F954E}");
        check(t3.delegate_to_explorer, "parse_launch_arg virtual CLSID delegates to explorer");

        auto t4 = parse_launch_arg(L"shell:RecycleBinFolder");
        check(t4.delegate_to_explorer, "parse_launch_arg shell: URI delegates to explorer");

        auto t5 = parse_launch_arg(L"\"D:\\Projects\\cppep\\\"");
        check(!t5.delegate_to_explorer && t5.dir_to_open == L"D:\\Projects\\cppep" && t5.select_filename.empty(),
              "parse_launch_arg plain quoted folder");

        // 终端启动目录参数转义（修复 C:\ 尾部反斜杠转义引号导致的 0x8007010b）
        check(format_wt_dir_arg(L"C:\\") == L"-d \"C:\\\\\"", "format_wt_dir_arg drive root C:\\");
        check(format_wt_dir_arg(L"D:\\My Docs\\sub") == L"-d \"D:\\My Docs\\sub\"", "format_wt_dir_arg spaced path");
        check(escape_ps_single_quoted(L"D:\\Bob's [Dir]") == L"D:\\Bob''s [Dir]", "escape_ps_single_quoted");
    }

    // 11. FolderSizeCache 回归测试（mtime 校验、深层删文件祖先级联失效、子孙清除、盘符根安全）
    {
        FolderSizeCache cache;
        uint64_t out = 0;

        cache.put(L"D:\\Work", 5000, 10);
        cache.put(L"D:\\Work\\A", 1024, 100);
        cache.put(L"D:\\Work\\A\\sub", 512, 10);
        cache.put(L"D:\\Other", 999, 10);

        check(cache.lookup(L"d:/work/a/", 100, out) && out == 1024, "FolderSizeCache hit normalized path");
        check(!cache.lookup(L"D:\\Work\\A", 200, out), "FolderSizeCache miss on mtime change");

        cache.invalidate_path_and_ancestors(L"D:\\Work\\A\\sub\\big.bin");
        check(!cache.lookup(L"D:\\Work\\A\\sub", 10, out), "FolderSizeCache invalidated parent subdir");
        check(!cache.lookup(L"D:\\Work\\A", 100, out), "FolderSizeCache invalidated grandparent");
        check(!cache.lookup(L"D:\\Work", 10, out), "FolderSizeCache invalidated ancestor");
        check(cache.lookup(L"D:\\Other", 10, out) && out == 999, "FolderSizeCache kept unrelated sibling");

        cache.put(L"D:\\Work", 5000, 10);
        cache.put(L"D:\\Work\\Child", 256, 10);
        cache.invalidate_path_and_ancestors(L"D:\\Work");
        check(!cache.lookup(L"D:\\Work", 10, out) && !cache.lookup(L"D:\\Work\\Child", 10, out),
              "FolderSizeCache invalidated self and descendants");

        cache.put(L"D:\\", 9000, 1);
        cache.put(L"D:\\Work\\RootTest", 123, 1);
        cache.invalidate_path_and_ancestors(L"D:\\");
        check(!cache.lookup(L"D:\\", 1, out) && !cache.lookup(L"D:\\Work\\RootTest", 1, out),
              "FolderSizeCache drive root invalidation handles single trailing backslash");
    }

    // 12. 端到端回归测试：子目录删文件后体积归零 + DirWatcher 子目录变更实时回调
    {
        CreateDirectoryW(build_dir.c_str(), nullptr);
        std::wstring base = join_path(build_dir, L"_selftest_watch");
        std::wstring child = join_path(base, L"child");
        std::wstring data_file = join_path(child, L"data.bin");
        std::wstring err;
        std::atomic<bool> cancel{ false };
        execute_delete({ base }, false, cancel, nullptr, err);
        CreateDirectoryW(base.c_str(), nullptr);
        CreateDirectoryW(child.c_str(), nullptr);

        HANDLE hf = CreateFileW(data_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(hf != INVALID_HANDLE_VALUE, "watch test create data.bin");
        const char payload[1024] = "cppep-folder-size-regression";
        DWORD wr = 0;
        WriteFile(hf, payload, sizeof(payload), &wr, nullptr);
        CloseHandle(hf);

        bool c1 = false, c2 = false;
        std::atomic<uint64_t> g{ 1 };
        uint64_t before_sz = compute_folder_size_fast(child, &g, 1, c1);
        check(!c1 && before_sz == 1024, "compute_folder_size_fast reflects 1024 B file");

        std::mutex ev_mtx;
        bool got_event = false;
        bool matched_child = false;
        DirWatcher watcher;
        watcher.watch(base, [&](const DirChangeEvent& ev) {
            std::lock_guard<std::mutex> lk(ev_mtx);
            got_event = true;
            if (ev.root_changed) {
                matched_child = true;
            }
            std::wstring want = to_lower_copy(normalize_path(child));
            for (const auto& s : ev.changed_subdirs) {
                if (to_lower_copy(normalize_path(s)) == want) {
                    matched_child = true;
                    break;
                }
            }
        });
        Sleep(80); // 确保 ReadDirectoryChangesW 已挂起监听

        check(execute_delete({ data_file }, false, cancel, nullptr, err), "delete nested data.bin");

        for (int i = 0; i < 40; ++i) {
            {
                std::lock_guard<std::mutex> lk(ev_mtx);
                if (got_event && matched_child) break;
            }
            Sleep(50);
        }
        watcher.stop();

        {
            std::lock_guard<std::mutex> lk(ev_mtx);
            check(got_event && matched_child, "DirWatcher detected nested subdir deletion");
        }

        uint64_t after_sz = compute_folder_size_fast(child, &g, 1, c2);
        check(!c2 && after_sz == 0, "compute_folder_size_fast drops to 0 after deletion");
        check(execute_delete({ base }, false, cancel, nullptr, err), "watch test cleanup");
    }

    std::printf("=== 全部通过: %d 项检查 ===\n", g_passed);
    return 0;
}
