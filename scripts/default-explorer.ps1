# cppep 默认文件管理器切换 / 一键还原脚本（纯 HKCU，无需管理员权限）
#
# 用法：
#   .\default-explorer.ps1 -Enable              # 接管双击文件夹 / 驱动器 / Win+E
#   .\default-explorer.ps1 -Restore             # 一键还原 Windows 默认 explorer.exe
#   .\default-explorer.ps1 -Status              # 查看当前注册状态
#   .\default-explorer.ps1 -Enable -ExePath "D:\Apps\cppep\cppep.exe"
#
# 安全说明：
# - 绝不替换系统 explorer.exe（桌面与任务栏不受任何影响）
# - 仅写入 HKCU\Software\Classes 覆盖项，开启前自动备份旧值到 %LOCALAPPDATA%\cppep\explorer_backup.json
# - 控制面板、回收站、此电脑等 ::{CLSID} 虚拟路径会由 cppep 自动回退给原生 explorer.exe

param(
    [switch]$Enable,
    [switch]$Restore,
    [switch]$Status,
    [string]$ExePath = ""
)

$ErrorActionPreference = "Stop"

$BackupDir = Join-Path $env:LOCALAPPDATA "cppep"
$BackupFile = Join-Path $BackupDir "explorer_backup.json"

# 需要接管的 HKCU 注册表命令路径（最后一个为 Win+E 快捷键）
$TargetKeys = @(
    "HKCU:\Software\Classes\Directory\shell\open\command",
    "HKCU:\Software\Classes\Drive\shell\open\command",
    "HKCU:\Software\Classes\Folder\shell\open\command",
    "HKCU:\Software\Classes\Folder\shell\explore\command",
    "HKCU:\Software\Classes\CLSID\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\shell\opennewwindow\command"
)

function Resolve-CppepExe {
    param([string]$Explicit)
    if ($Explicit) {
        if (-not (Test-Path $Explicit)) { throw "找不到指定的可执行文件: $Explicit" }
        return (Resolve-Path $Explicit).Path
    }
    $ScriptDir = Split-Path -Parent $MyInvocation.ScriptName
    $Candidates = @(
        (Join-Path $ScriptDir "cppep.exe"),
        (Join-Path (Split-Path -Parent $ScriptDir) "cppep.exe"),
        (Join-Path (Split-Path -Parent $ScriptDir) "build\cppep.exe")
    )
    foreach ($c in $Candidates) {
        if (Test-Path $c) { return (Resolve-Path $c).Path }
    }
    throw "未自动找到 cppep.exe，请使用 -ExePath 参数指定路径。"
}

function Show-Status {
    Write-Host "=== cppep 默认文件管理器状态 (HKCU) ===" -ForegroundColor Cyan
    foreach ($k in $TargetKeys) {
        if (Test-Path $k) {
            $props = Get-ItemProperty -Path $k -ErrorAction SilentlyContinue
            $cmd = $props.'(default)'
            Write-Host "  [已覆盖] $k" -ForegroundColor Green
            Write-Host "           -> $cmd"
        } else {
            Write-Host "  [默认]   $k (交由 Windows explorer.exe)" -ForegroundColor DarkGray
        }
    }
    if (Test-Path $BackupFile) {
        Write-Host "备份文件: $BackupFile" -ForegroundColor Cyan
    }
}

if ($Status -or (-not $Enable -and -not $Restore)) {
    Show-Status
    exit 0
}

if ($Enable -and $Restore) {
    throw "请勿同时指定 -Enable 与 -Restore。"
}

if ($Enable) {
    $Exe = Resolve-CppepExe -Explicit $ExePath
    New-Item -ItemType Directory -Force -Path $BackupDir | Out-Null

    # 首次启用时备份原 HKCU 值（若已存在备份则保留最初状态）
    if (-not (Test-Path $BackupFile)) {
        $backup = @{}
        foreach ($k in $TargetKeys) {
            if (Test-Path $k) {
                $item = Get-Item -Path $k
                $backup[$k] = @{
                    exists = $true
                    default = $item.GetValue("", $null)
                    has_delegate = ($item.GetValueNames() -contains "DelegateExecute")
                    delegate = $item.GetValue("DelegateExecute", $null)
                }
            } else {
                $backup[$k] = @{ exists = $false }
            }
        }
        $backup | ConvertTo-Json -Depth 4 | Set-Content -Path $BackupFile -Encoding UTF8
        Write-Host "已备份原 HKCU 设置到 $BackupFile" -ForegroundColor Cyan
    }

    $OpenCmd = "`"$Exe`" `"%1`""
    foreach ($k in $TargetKeys) {
        New-Item -Path $k -Force | Out-Null
        Set-ItemProperty -Path $k -Name "(default)" -Value $OpenCmd
        # 清空 HKCU 覆盖项中的 DelegateExecute，确保系统走 command 而非绕回 Explorer COM
        Set-ItemProperty -Path $k -Name "DelegateExecute" -Value ""
    }

    # 为 Directory\shell 设置默认动词为 open
    $dirShell = "HKCU:\Software\Classes\Directory\shell"
    New-Item -Path $dirShell -Force | Out-Null
    Set-ItemProperty -Path $dirShell -Name "(default)" -Value "open"

    Write-Host "已启用 cppep 作为默认文件夹与 Win+E 管理器: $Exe" -ForegroundColor Green
    Write-Host "提示：如需还原，随时运行 .\default-explorer.ps1 -Restore" -ForegroundColor Yellow
    Write-Host "说明：个别硬编码调用 C:\Windows\explorer.exe 的软件仍会打开系统资源管理器。" -ForegroundColor DarkGray
    exit 0
}

if ($Restore) {
    if (Test-Path $BackupFile) {
        $backup = Get-Content -Path $BackupFile -Raw | ConvertFrom-Json
        foreach ($k in $TargetKeys) {
            $entry = $backup.$k
            if ($null -eq $entry -or -not $entry.exists) {
                if (Test-Path $k) { Remove-Item -Path $k -Recurse -Force }
            } else {
                New-Item -Path $k -Force | Out-Null
                if ($null -ne $entry.default) {
                    Set-ItemProperty -Path $k -Name "(default)" -Value $entry.default
                }
                if ($entry.has_delegate) {
                    Set-ItemProperty -Path $k -Name "DelegateExecute" -Value $entry.delegate
                } else {
                    Remove-ItemProperty -Path $k -Name "DelegateExecute" -ErrorAction SilentlyContinue
                }
            }
        }
        Remove-Item -Path $BackupFile -Force
        Write-Host "已按备份无损还原为 Windows 默认 explorer.exe。" -ForegroundColor Green
    } else {
        foreach ($k in $TargetKeys) {
            if (Test-Path $k) { Remove-Item -Path $k -Recurse -Force }
        }
        Write-Host "已清理 cppep HKCU 覆盖项，恢复为 Windows 默认 explorer.exe。" -ForegroundColor Green
    }
    exit 0
}
