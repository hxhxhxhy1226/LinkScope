param(
    [ValidateSet("auto", "msvc", "mingw")]
    [string]$Toolchain = "auto",
    [string]$BuildDir = "",
    [string]$OutDir = "",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

$repo = Get-RepoRoot
$ver = Get-ProjectVersion

# Prefer MSVC when available in auto mode for the smallest self-contained Win32 binary.
$preferred = $Toolchain
if ($preferred -eq "auto") {
    $vsProbe = Resolve-BuildToolchain -Preferred "msvc"
    if ($vsProbe.Ok) { $preferred = "msvc" }
}
$tc = Resolve-BuildToolchain -Preferred $preferred
if (-not $tc.Ok) {
    Write-Host "[ERROR] $($tc.Reason)" -ForegroundColor Red
    foreach ($line in $tc.HelpText) { Write-Host "  $line" -ForegroundColor Yellow }
    exit 1
}

if (-not $BuildDir) {
    $BuildDir = Join-Path $repo $tc.DefaultDirName
} elseif (-not [System.IO.Path]::IsPathRooted($BuildDir)) {
    $BuildDir = Join-Path $repo $BuildDir
}
$BuildDir = [System.IO.Path]::GetFullPath($BuildDir)

if (-not $OutDir) {
    $OutDir = Join-Path $repo "dist"
} elseif (-not [System.IO.Path]::IsPathRooted($OutDir)) {
    $OutDir = Join-Path $repo $OutDir
}
$OutDir = [System.IO.Path]::GetFullPath($OutDir)

if ($SkipTests) {
    & (Join-Path $PSScriptRoot "build.ps1") -Toolchain $tc.Kind -Config Release -BuildDir $BuildDir
} else {
    & (Join-Path $PSScriptRoot "test.ps1") -Toolchain $tc.Kind -Config Release -BuildDir $BuildDir
}
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$pkgName = "EmbeddedDebugTerminal-$ver-win64"
$singleExeName = "LinkScope-$ver-win64.exe"
$installDir = Join-Path $OutDir $pkgName
$singleExePath = Join-Path $OutDir $singleExeName
$zipPath = Join-Path $OutDir "$pkgName.zip"
$shaPath = Join-Path $OutDir "SHA256SUMS-$ver.txt"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
if (Test-Path -LiteralPath $installDir) { Remove-Item -LiteralPath $installDir -Recurse -Force }
if (Test-Path -LiteralPath $singleExePath) { Remove-Item -LiteralPath $singleExePath -Force }
if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }

Write-Host "`n[Install] 安装单文件精简便携目录到 $installDir ..." -ForegroundColor Cyan
$installArgs = @("--install", $BuildDir, "--prefix", $installDir)
if ($tc.IsMultiConfig) { $installArgs += @("--config", "Release") }
& $tc.CMake.CMake @installArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exePath = Join-Path $installDir "EmbeddedDebugTerminal.exe"
$requiredFiles = @(
    "EmbeddedDebugTerminal.exe",
    "licenses\cpp-httplib-LICENSE.txt",
    "licenses\nlohmann-json-LICENSE.txt"
)
foreach ($rel in $requiredFiles) {
    if (-not (Test-Path -LiteralPath (Join-Path $installDir $rel))) {
        throw "便携包缺少必需文件：$rel"
    }
}

# Verify zero non-system runtime DLL dependencies on EmbeddedDebugTerminal.exe
$objdump = $null
if ($tc.MinGW -and $tc.MinGW.ObjdumpExe) { $objdump = $tc.MinGW.ObjdumpExe }
else {
    $cmd = Get-Command objdump.exe -ErrorAction SilentlyContinue
    if ($cmd) { $objdump = $cmd.Source }
}
if ($objdump) {
    $imports = & $objdump -p $exePath | Select-String "DLL Name:" | ForEach-Object {
        ($_ -replace '.*DLL Name:\s*', '').Trim()
    }
    $forbidden = $imports | Where-Object { $_ -match '^(libstdc\+\+|libgcc|libwinpthread|vcruntime|msvcp|msvcr|ucrtbased|qt\d)' }
    if ($forbidden) {
        throw "检测到非系统运行库依赖（跨机可能无法直接运行）：$($forbidden -join ', ')"
    }
    Write-Host ("[DLL Audit] 仅依赖 Windows 系统 DLL（{0} 项），跨机免运行库校验通过。" -f $imports.Count) -ForegroundColor Green
}

Write-Host "[SingleFile] 生成免解压单文件版 $singleExePath ..." -ForegroundColor Cyan
Copy-Item -LiteralPath $exePath -Destination $singleExePath -Force

Write-Host "[Zip] 生成便携压缩包 $zipPath ..." -ForegroundColor Cyan
Compress-Archive -Path $installDir -DestinationPath $zipPath -CompressionLevel Optimal -Force

Write-Host "[SHA256] 生成校验清单 $shaPath ..." -ForegroundColor Cyan
$hashLines = New-Object System.Collections.Generic.List[string]
$singleHash = (Get-FileHash -LiteralPath $singleExePath -Algorithm SHA256).Hash.ToLowerInvariant()
$hashLines.Add("$singleHash  $singleExeName")
$zipHash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
$hashLines.Add("$zipHash  $pkgName.zip")
Get-ChildItem -LiteralPath $installDir -Recurse -File | Sort-Object FullName | ForEach-Object {
    $rel = $_.FullName.Substring($installDir.Length + 1).Replace('\', '/')
    $h = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $hashLines.Add("$h  $pkgName/$rel")
}
Set-Content -LiteralPath $shaPath -Value $hashLines -Encoding ASCII

$exeSizeMB = [math]::Round((Get-Item -LiteralPath $singleExePath).Length / 1MB, 2)
$zipSizeMB = [math]::Round((Get-Item -LiteralPath $zipPath).Length / 1MB, 2)
Write-Host "`n[PACKAGED] 单文件与便携版已就绪：" -ForegroundColor Green
Write-Host "  单文件: $singleExePath ($exeSizeMB MiB，下载即双击运行)"
Write-Host "  便携包: $zipPath ($zipSizeMB MiB)"
Write-Host "  目录  : $installDir"
Write-Host "  校验和: $shaPath"
