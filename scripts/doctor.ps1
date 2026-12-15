# Environment self-check for LinkScope (Windows 10/11 x64).
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

$repo = Get-RepoRoot
$ver = Get-ProjectVersion
$is64 = [Environment]::Is64BitOperatingSystem
$vs = Find-VisualStudio
$cmake = Find-CMakeTool -VsInfo $vs
$ninja = Find-NinjaTool -VsInfo $vs
$mingw = Find-MinGW64
$node = Get-Command node.exe -ErrorAction SilentlyContinue
$browser = Find-BrowserExe
$jlink = Find-JLinkExe
$existingExe = Find-ExistingAppExe -RepoRoot $repo
$resolved = Resolve-BuildToolchain -Preferred auto

Write-Host "============================================================" -ForegroundColor Cyan
Write-Host " LinkScope v$ver 环境适配自检 (Environment Doctor)" -ForegroundColor Cyan
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host ("  操作系统架构   : {0}" -f $(if ($is64) { "Windows x64 [OK]" } else { "非 64 位系统 [不支持]" }))
Write-Host ("  源码目录       : {0}" -f $repo)
Write-Host ("  已有可执行程序 : {0}" -f $(if ($existingExe) { "$existingExe [可直接启动]" } else { "尚未编译" }))
Write-Host ("  CMake          : {0}" -f $(if ($cmake) { "$($cmake.Version) ($($cmake.CMake)) [OK]" } else { "未找到" }))
Write-Host ("  Visual Studio  : {0}" -f $(if ($vs) { "$($vs.Name) / $($vs.Generator) [OK]" } else { "未安装或未含 C++ x64 组件" }))
Write-Host ("  MinGW-w64 x64  : {0}" -f $(if ($mingw) { "GCC $($mingw.Version) ($($mingw.Gxx)) [OK]" } else { "未找到" }))
Write-Host ("  Ninja          : {0}" -f $(if ($ninja) { "$ninja [OK]" } else { "未找到（可选）" }))
Write-Host ("  Node.js (单测) : {0}" -f $(if ($node) { "$(& $node.Source -v) ($($node.Source)) [OK]" } else { "未安装（仅前端单元测试需要，运行软件不需要）" }))
Write-Host ("  默认浏览器     : {0}" -f $(if ($browser) { "$browser [OK]" } else { "未检测到 Chrome/Edge（运行时将调用系统默认浏览器）" }))
Write-Host ("  SEGGER J-Link  : {0}" -f $(if ($jlink) { "$jlink [OK]" } else { "未安装（仅 J-Link RTT USB 直连需要）" }))
Write-Host "------------------------------------------------------------"

if (-not $is64) {
    Write-Host "[ERROR] LinkScope 仅支持 64 位 Windows 10/11。" -ForegroundColor Red
    exit 1
}

if ($resolved.Ok) {
    Write-Host ("[READY] 默认构建工具链: {0}" -f $resolved.DisplayName) -ForegroundColor Green
    Write-Host "        运行 .\start.bat 或 .\scripts\build.ps1 -Run 即可立即构建并启动。" -ForegroundColor Green
    exit 0
} elseif ($existingExe) {
    Write-Host "[READY] 未检测到 C++ 编译器，但已有可运行的便携程序，可直接双击启动。" -ForegroundColor Yellow
    exit 0
} else {
    Write-Host ("[MISSING] {0}" -f $resolved.Reason) -ForegroundColor Red
    foreach ($line in $resolved.HelpText) {
        Write-Host ("  {0}" -f $line) -ForegroundColor Yellow
    }
    exit 1
}
