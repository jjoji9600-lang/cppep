# cppep (C++20 + Direct2D) 一键构建脚本
# 使用 MinGW-w64 g++ 13+ 与 windres 编译，零外部依赖
param(
    [switch]$Debug,
    [switch]$Test,
    [string]$OutName = "cppep.exe",
    [string]$Version = "v1.1.5"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $Root "build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

# 生成编译期版本头文件（零命令行引号转义风险，兼容本地与 GitHub Actions）
$VerHeader = Join-Path $BuildDir "version.h"
$SafeVer = $Version -replace '["\\]', ''
[System.IO.File]::WriteAllText($VerHeader, "#pragma once`n#define CPPEP_VERSION `"$SafeVer`"`n", (New-Object System.Text.UTF8Encoding($false)))

$CommonFlags = @(
    "-std=c++20",
    "-DUNICODE", "-D_UNICODE", "-DNOMINMAX", "-D_WIN32_WINNT=0x0A00",
    "-I$BuildDir",
    "-Wall", "-Wextra", "-Wno-missing-field-initializers"
)
if ($Debug) {
    $CommonFlags += @("-O0", "-g")
} else {
    $CommonFlags += @("-O2", "-DNDEBUG", "-s")
}

# 编译应用图标与版本资源（resources\cppep.rc -> build\cppep_res.o）
$ResObj = Join-Path $BuildDir "cppep_res.o"
Write-Host "正在编译资源图标 -> $ResObj" -ForegroundColor Cyan
& windres -I "$Root\resources" "$Root\resources\cppep.rc" -O coff -o $ResObj
if ($LASTEXITCODE -ne 0) { throw "编译图标资源失败" }

$Sources = @(
    "$Root\src\main.cpp",
    "$Root\src\core\settings.cpp",
    "$Root\src\platform\win_fs.cpp",
    "$Root\src\platform\search_index.cpp",
    "$Root\src\platform\wic_preview.cpp",
    "$Root\src\platform\drag_drop.cpp",
    "$Root\src\platform\everything_ipc.cpp",
    "$Root\src\ui\app.cpp",
    $ResObj
)

$Libs = @(
    "-ld2d1", "-ldwrite", "-lwindowscodecs",
    "-lole32", "-loleaut32", "-luuid",
    "-lshell32", "-lshlwapi", "-ldwmapi",
    "-lcomctl32", "-lgdi32", "-luser32", "-ladvapi32",
    "-static", "-static-libgcc", "-static-libstdc++"
)

$OutExe = Join-Path $BuildDir $OutName
Write-Host "正在编译 cppep -> $OutExe" -ForegroundColor Cyan
& g++ @CommonFlags "-municode" "-mwindows" @Sources -o $OutExe @Libs
if ($LASTEXITCODE -ne 0) { throw "编译 cppep 失败" }

$SizeKB = [math]::Round((Get-Item $OutExe).Length / 1KB, 1)
# 确保在本地普通权限构建时写入 Medium 完整性标签，避免双击触发发布者安全警告
if (-not $env:GITHUB_ACTIONS) {
    & icacls $OutExe /setintegritylevel Medium | Out-Null
}
Write-Host "编译成功！体积: $SizeKB KB" -ForegroundColor Green

# 编译独立的第三方右键菜单隔离宿主进程（防扩展崩溃拖死主窗口）
$HostExe = Join-Path $BuildDir "cppep_shell_host.exe"
Write-Host "正在编译隔离右键宿主 -> $HostExe" -ForegroundColor Cyan
& g++ @CommonFlags "-municode" "-mwindows" "$Root\src\shell_host\shell_host_main.cpp" $ResObj -o $HostExe `
    -lole32 -luuid -lshell32 -lshlwapi -luser32 -static -static-libgcc -static-libstdc++
if ($LASTEXITCODE -ne 0) { throw "编译 cppep_shell_host.exe 失败" }
if (-not $env:GITHUB_ACTIONS) {
    & icacls $HostExe /setintegritylevel Medium | Out-Null
}
$HostKB = [math]::Round((Get-Item $HostExe).Length / 1KB, 1)
Write-Host "隔离宿主编译成功！体积: $HostKB KB" -ForegroundColor Green

if ($Test) {
    $BenchExe = Join-Path $BuildDir "cppep_bench.exe"
    Write-Host "正在编译核心引擎基准与单元测试 -> $BenchExe" -ForegroundColor Cyan
    $BenchSrc = @(
        "$Root\tests\bench_core.cpp",
        "$Root\src\core\settings.cpp",
        "$Root\src\platform\win_fs.cpp",
        "$Root\src\platform\search_index.cpp",
        "$Root\src\platform\everything_ipc.cpp"
    )
    & g++ @CommonFlags @BenchSrc -o $BenchExe -lole32 -loleaut32 -luuid -lshell32 -lshlwapi -ladvapi32 -luser32 -static -static-libgcc -static-libstdc++
    if ($LASTEXITCODE -ne 0) { throw "编译测试失败" }
    & $BenchExe
    if ($LASTEXITCODE -ne 0) { throw "测试运行失败" }
}
