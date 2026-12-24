<div align="center">
  <img src="assets/cppep.png" width="112" height="112" alt="cppep logo" />
  <h1>cppep</h1>
  <p><strong>告别 Windows 资源管理器卡顿 · 原生 C++20 / Direct2D 极速文件管理器</strong></p>
  <p><strong>Stop waiting on File Explorer · A blazing-fast, zero-bloat native C++20 / Direct2D file explorer for Windows</strong></p>
  <p>
    <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus" alt="C++20" />
    <img src="https://img.shields.io/badge/Platform-Windows%2010%2F11-0078D4?style=flat-square&logo=windows" alt="Windows" />
    <img src="https://img.shields.io/badge/Renderer-Direct2D%20%2F%20DirectWrite-38BDF8?style=flat-square" alt="Direct2D" />
    <img src="https://img.shields.io/badge/License-MIT-22C55E?style=flat-square" alt="MIT License" />
    <img src="https://img.shields.io/badge/Binary-~1.6%20MB-0EA5E9?style=flat-square" alt="Binary size" />
  </p>
  <p><a href="#中文介绍">中文</a> · <a href="#english">English</a></p>
</div>

---

<a id="中文介绍"></a>

## 为什么选择 cppep？

受够了 Windows `explorer.exe` 打开大文件夹白屏“正在处理...”、NAS 休眠卡死半分钟、查文件夹大小还要右键等属性、坏掉的网盘右键扩展拖崩整个桌面？

**cppep** 用纯 **C++20 + Win32 + Direct2D / DirectWrite / WIC** 从零打造，主程序约 **1.6 MB**，零第三方依赖、零遥测、零广告，专注解决一件事：**让 Windows 文件浏览重新快如闪电、永不卡死。**

### 核心卖点

- **零 UI 线程阻塞，十万文件也丝滑**：目录枚举（`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH`）、自然排序、搜索索引、WIC 缩略图、Quick Look 预览、批量复制/移动/删除全部在后台线程池执行，配合原子代际取消机制，切换目录瞬间丢弃过期任务；GPU 加速虚拟化列表只绘制视口可见行。
- **异步文件夹大小 + 体积占比条 (`Ctrl+Shift+S`)**：直接读取目录项元数据统计文件夹总大小（**不打开文件内容，不触发杀毒软件实时扫描**），带缓存与背景占比条，文件夹可直接参与“按大小排序”。
- **休眠 NAS / 网络盘防卡死**：侧边栏自动跳过 `DRIVE_REMOTE` 阻塞查询；访问 UNC/网络路径前先执行 **2.5s 异步超时探测**，离线共享再也不会让窗口卡死 20~60 秒。
- **三层混合瞬时搜索 (`Ctrl+K`)**：
  1. 自动探测并免提权接入 **Everything IPC**（无需 SDK DLL，原生 `WM_COPYDATA`）
  2. 管理员模式下直读 **NTFS MFT** 紧凑内存索引
  3. 回退内置高速 **BFS 内存索引 + 子树扫描**，支持多关键字与 `ext:cpp` 语法
- **详情视图原地展开子文件夹 (`Tree-in-Details`)**：点击目录左侧 `▸` / `▾` 或按 `→` / `←`，在详情视图中异步展开/折叠任意层级子目录，浏览多层工程不丢上下文；展开后的子项同样支持预览、复制、重命名、删除与拖出。
- **第三方右键菜单独立进程隔离 (`cppep_shell_host.exe`)**：右键 →「系统右键菜单 (隔离进程)...」，用约 251 KB 的独立宿主进程加载 `IContextMenu2/3`。就算某个网盘或压缩软件扩展卡死/崩溃，主窗口依然稳如磐石。
- **真正可日常替代的效率功能**：
  - 左侧**垂直标签页** + **双栏对比视图** (`Ctrl+Shift+D`) + **工作区保存与一键切换** (`Ctrl+Shift+B`)
  - **目录快照 LRU 缓存**：前进 / 后退 / 重访 **0 ms 秒开**，后台静默校对变更
  - **原生 OLE 拖出文件**：可直接把文件拖进微信、VS Code、浏览器、桌面或系统资源管理器（同时支持拖入接收）
  - **Quick Look 空格快速预览** (`Space`)：WIC 图片预览、UTF-8/UTF-16/GBK 代码文本预览、文件夹内容摘要、二进制 Hex 视图；网格视图支持 **`Ctrl + 滚轮`** 自由缩放
  - **会话与列宽自动持久化**：保存窗口位置、主题、双栏比例、自定义列宽、打开的标签页与工作区至 `%LOCALAPPDATA%\cppep\session.json`
  - **深色 / 浅色双主题** (`Ctrl+Shift+L`)，同步适配 Windows DWM 标题栏

### 实测基准

基于 MinGW-w64 GCC 13.2.0 (`-O2 -s`) 静态链接实测（`build.ps1 -Test`，**40 / 40 项检查全部通过**）：

| 指标 | 实测结果 |
| :--- | :--- |
| 单文件体积（静态链接运行时 + 嵌入多尺寸图标） | **~1.58 MB**（主程序） / **~251 KB**（隔离右键宿主） |
| 常规目录枚举 (`FindFirstFileExW`) | **0.22 ms** |
| 递归统计 `src/` 文件夹大小（21 文件 / 4 目录 / 287 KB） | **0.49 ms** |
| **100,000 条**零分配自然排序 | **143 ms**（后台线程执行） |
| 冷启动内存占用 | **~56 MB**（含 Direct2D 上下文 + 字体 + 线程池） |

### 快捷键一览

| 快捷键 | 功能 |
| :--- | :--- |
| `Ctrl+K` | 全局即时搜索（Everything IPC / NTFS MFT / 本地索引） |
| `Ctrl+L` / `Ctrl+F` | 编辑地址栏 / 当前目录实时过滤 |
| `Space` | Quick Look 快速预览（方向键实时切换） |
| `→` / `←` | 详情视图原地展开 / 折叠子文件夹 |
| `Ctrl+Shift+S` | 开关异步文件夹大小计算 |
| `Ctrl+Shift+B` | 保存当前标签页为工作区 |
| `Ctrl+Shift+D` | 切换双栏对比视图（`Tab` 切换活动栏） |
| `Ctrl+Shift+L` | 切换深色 / 浅色主题 |
| `Ctrl+T` / `Ctrl+W` | 新建 / 关闭标签页（中键点击目录可新开标签） |
| `Ctrl+Shift+N` / `F2` / `F5` | 新建文件夹 / 重命名 / 刷新 |
| `Ctrl+C` / `X` / `V` | 与 Windows 资源管理器互通剪贴板 |
| `Delete` / `Shift+Delete` | 分批移至回收站 / 永久删除 |
| `Alt+←` / `→` / `↑` | 后退 / 前进 / 上一级 |

### cppep.exe 与 cppep_shell_host.exe 的关系

两者是 **「主程序 + 隔离沙箱子进程」** 的关系，解压后请保持在同一目录：

- **`cppep.exe`**：主窗口程序，负责所有文件浏览、GPU 渲染、异步文件夹大小、搜索、预览与拖放操作。
- **`cppep_shell_host.exe`**：按需启动、用完即退的辅助进程，仅在你点击右键菜单中的 **「系统右键菜单 (隔离进程)...」** 时被拉起，用来单独加载第三方 Windows Shell 扩展（如网盘、压缩软件、Git 插件等）。即使某个坏扩展卡死或崩溃，主窗口 `cppep.exe` 依然不受影响。
- 若单独只放置 `cppep.exe` 也能正常使用，仅无法调用隔离的系统第三方右键菜单。

### 设为默认文件夹 / `Win+E` 管理器（可选，一键可还原）

`cppep.exe` 已支持 `/select,"文件路径"` 参数（自动打开父目录并高亮选中文件），遇到控制面板/回收站/`::{CLSID}`/`shell:` 等虚拟路径会自动回退给原生 `explorer.exe`。附带纯 `HKCU` 注册表脚本（无需管理员权限，自动备份旧值，不影响桌面和任务栏）：

```powershell
# 启用 cppep 接管双击文件夹 / 驱动器 / Win+E
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Enable

# 查看当前状态
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Status

# 一键无损还原 Windows 默认 explorer.exe
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Restore
```

> 说明：个别硬编码直接调用 `C:\Windows\explorer.exe /select,...` 的软件（包括部分浏览器行为）仍会打开系统资源管理器，这是 Windows 应用侧的硬编码限制。

### 从源码构建

环境要求：Windows 10/11 + MinGW-w64 (`g++` 13+ 与 `windres`)，**无需 CMake 或任何第三方库**。

```powershell
# 编译 Release（输出 build\cppep.exe 与 build\cppep_shell_host.exe）
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1

# 编译并运行单元测试与性能基准
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Test

# 启动并直接打开指定目录
.\build\cppep.exe D:\Projects
```

---

<a id="english"></a>

## English

Tired of Windows `explorer.exe` freezing on large folders, stalling 30+ seconds on a sleeping NAS, hiding folder sizes behind properties dialogs, or crashing because of a buggy third-party shell extension?

**cppep** is a lightweight, zero-bloat native Windows file explorer written from scratch in **C++20 + Win32 + Direct2D / DirectWrite / WIC**. It ships as a ~1.6 MB static executable with no third-party runtime dependencies, no telemetry, and no ads — built solely to make file browsing instant and unfreezable.

### Key Highlights

- **Off-UI-Thread Everything + GPU Virtualized Views**: Directory enumeration (`FindFirstFileExW` + `FIND_FIRST_EX_LARGE_FETCH`), natural sorting, indexing, WIC thumbnails, Quick Look previews, and bulk file operations all run off the UI thread with atomic generation cancellation. Only visible rows are rendered via Direct2D.
- **Async Folder Sizes with Proportional Bars (`Ctrl+Shift+S`)**: Computes folder sizes purely from directory metadata (**never opens files, avoiding real-time AV scan storms**), with caching, instant cancellation on navigation, visual volume bars, and direct sorting alongside files.
- **Sleeping NAS / Network Timeout Protection**: Skips blocking `DRIVE_REMOTE` queries in the sidebar and probes UNC/remote paths asynchronously with a **2.5s timeout** so offline shares never lock up the UI.
- **3-Tier Instant Search (`Ctrl+K`)**:
  1. Zero-DLL **Everything IPC** (`WM_COPYDATA`) — no UAC prompt required
  2. Direct **NTFS MFT** compact in-memory index when running elevated
  3. Fast **BFS index + live subtree scan** fallback with multi-token & `ext:` filtering
- **Tree-in-Details Inline Expansion**: Click `▸` / `▾` or press `→` / `←` to asynchronously expand/collapse nested subfolders right inside the Details view without losing context.
- **Out-of-Process Context Menu Isolation (`cppep_shell_host.exe`)**: Launches third-party `IContextMenu2/3` shell extensions in a tiny ~251 KB helper process so a misbehaving extension can never hang or crash `cppep.exe`.
- **Daily-Driver Essentials**: Vertical sidebar tabs, dual-pane comparison (`Ctrl+Shift+D`), saved workspaces (`Ctrl+Shift+B`), 0 ms Back/Forward directory snapshot LRU cache, native OLE drag-out (`IDropSource`/`IDataObject`) to VS Code/browsers/chat apps, Quick Look (`Space`) for images/text/folders/hex, `Ctrl + Wheel` grid scaling, persistent JSON session & column widths (`%LOCALAPPDATA%\cppep\session.json`), and dark/light themes synced with DWM.

### Relationship between `cppep.exe` and `cppep_shell_host.exe`

They work as a **main process + isolated helper process** pair — keep both files in the same folder:

- **`cppep.exe`**: The main file explorer window handling browsing, GPU rendering, async folder sizes, search, Quick Look, tabs, and drag-and-drop.
- **`cppep_shell_host.exe`**: A tiny on-demand helper launched only when you choose **"系统右键菜单 (隔离进程)..."** (isolated system context menu). It hosts third-party Windows shell extensions (`IContextMenu2/3`) in a separate process and exits right after you pick an action or dismiss the menu — so a buggy or frozen extension can never hang or crash `cppep.exe`.
- Running `cppep.exe` alone still works for everyday browsing; only the isolated third-party shell menu will be unavailable.

### Set as Default Folder / `Win+E` Handler (Optional & Reversible)

`cppep.exe` supports `/select,"<file>"` (automatically opens the parent folder and selects the target file) and transparently delegates virtual shell URIs (`::{CLSID}`, `shell:`) back to Windows `explorer.exe`. A per-user (`HKCU`) helper script is included — no admin rights needed, backs up existing values first, and never replaces system `explorer.exe`:

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Enable
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Status
pwsh -NoProfile -ExecutionPolicy Bypass -File .\scripts\default-explorer.ps1 -Restore
```

> Note: Apps that hardcode invoking `C:\Windows\explorer.exe /select,...` directly will still launch File Explorer.

### Build & Test

Requires Windows 10/11 and MinGW-w64 (`g++` 13+ and `windres`). No CMake or external libraries needed.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Test
```

### Benchmarks

Measured with MinGW-w64 GCC 13.2.0 (`-O2 -s`, **40/40 automated checks passed**):
- **Binary size**: ~1.58 MB (`cppep.exe`, static runtime + embedded multi-res icon) / ~251 KB (`cppep_shell_host.exe`)
- **Directory enumeration**: 0.22 ms
- **Folder size walk (`src/`, 21 files, 4 dirs, 287 KB)**: 0.49 ms
- **100,000-entry natural sort**: 143 ms (background thread)
- **Cold startup RAM**: ~56 MB (including Direct2D context, fonts, and thread pool)

---

## Project Structure / 项目结构

```text
cppep/
├── assets/          # Logo (SVG / PNG)
├── resources/       # Windows multi-res .ico & version resource (.rc)
├── src/
│   ├── core/        # Data types, natural sort/format helpers, thread pool, JSON settings
│   ├── platform/    # Fast Win32 FS, timeout probe, DirWatcher, MFT/BFS index, Everything IPC, WIC, OLE drag-out
│   ├── shell_host/  # Isolated out-of-process IContextMenu2/3 host (cppep_shell_host.exe)
│   ├── ui/          # Direct2D/DirectWrite renderer, themes, panes, keyboard/mouse controller
│   └── main.cpp     # wWinMain entry point
├── tests/           # Unit tests & 100k sort benchmark
├── build.ps1        # One-command MinGW-w64 build & test script
└── LICENSE          # MIT License
```

## License

Released under the [MIT License](LICENSE).
