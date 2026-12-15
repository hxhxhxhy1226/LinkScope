param(
    [ValidateSet("auto", "msvc", "mingw")]
    [string]$Toolchain = "auto",
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [string]$BuildDir = "",
    [switch]$Clean,
    [switch]$AppOnly,
    [switch]$IncludeTools,
    [switch]$Run
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

if (-not [Environment]::Is64BitOperatingSystem) {
    throw "LinkScope 仅支持 64 位 Windows 10/11。"
}

$repo = Get-RepoRoot
$tc = Resolve-BuildToolchain -Preferred $Toolchain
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

if ($Clean -and (Test-Path -LiteralPath $BuildDir)) {
    Write-Host "[Clean] Removing $BuildDir ..."
    Remove-Item -LiteralPath $BuildDir -Recurse -Force
}

$savedPath = $env:PATH
try {
    if ($tc.ExtraPathDir -and ($env:PATH -notlike "*$($tc.ExtraPathDir)*")) {
        $env:PATH = "$($tc.ExtraPathDir);$env:PATH"
    }

    Write-Host "[Toolchain] $($tc.DisplayName)" -ForegroundColor Cyan
    Write-Host "[BuildDir ] $BuildDir" -ForegroundColor Cyan

    $cfgArgs = New-Object System.Collections.Generic.List[string]
    $cfgArgs.Add("-S"); $cfgArgs.Add($repo)
    $cfgArgs.Add("-B"); $cfgArgs.Add($BuildDir)
    foreach ($a in $tc.ConfigureArgs) { $cfgArgs.Add($a) }
    if (-not $tc.IsMultiConfig) {
        $cfgArgs.Add("-DCMAKE_BUILD_TYPE=$Config")
    }

    & $tc.CMake.CMake @($cfgArgs.ToArray())
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $jobs = [Math]::Max(2, [Environment]::ProcessorCount)
    $buildArgs = New-Object System.Collections.Generic.List[string]
    $buildArgs.Add("--build"); $buildArgs.Add($BuildDir)
    $buildArgs.Add("--parallel"); $buildArgs.Add("$jobs")
    if ($tc.IsMultiConfig) {
        $buildArgs.Add("--config"); $buildArgs.Add($Config)
    }

    if ($AppOnly) {
        $buildArgs.Add("--target"); $buildArgs.Add("EmbeddedDebugTerminal"); $buildArgs.Add("edt_web_assets")
    } elseif ($IncludeTools) {
        $allTarget = if ($tc.IsMultiConfig) { "ALL_BUILD" } else { "all" }
        $buildArgs.Add("--target"); $buildArgs.Add($allTarget); $buildArgs.Add("edt_dev_server"); $buildArgs.Add("edt_canfd_probe")
    }

    & $tc.CMake.CMake @($buildArgs.ToArray())
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $binDir = Get-BuiltBinaryDir -BuildDir $BuildDir -IsMultiConfig $tc.IsMultiConfig -Config $Config
    $exePath = Join-Path $binDir "EmbeddedDebugTerminal.exe"
    if (-not (Test-Path -LiteralPath $exePath)) {
        throw "构建完成但未找到可执行文件：$exePath"
    }

    Write-Host "[OK] 构建成功: $exePath" -ForegroundColor Green

    if ($Run) {
        Write-Host "[Launch] 正在启动 LinkScope，浏览器将自动打开调试工作台..." -ForegroundColor Green
        Start-Process -FilePath $exePath -WorkingDirectory $binDir
    }
} finally {
    $env:PATH = $savedPath
}
