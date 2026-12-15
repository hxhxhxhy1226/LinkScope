param(
    [ValidateSet("auto", "msvc", "mingw")]
    [string]$Toolchain = "auto",
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [string]$BuildDir = "",
    [switch]$SkipBuild,
    [switch]$SkipNode,
    [switch]$RequireNode
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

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

if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot "build.ps1") -Toolchain $tc.Kind -Config $Config -BuildDir $BuildDir -IncludeTools
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "`n[1/2] 运行 C++ 单元与集成测试 (CTest)..." -ForegroundColor Cyan
$ctestArgs = @("--test-dir", $BuildDir, "--output-on-failure", "--no-tests=error", "--parallel", "4")
if ($tc.IsMultiConfig) {
    $ctestArgs += @("-C", $Config)
}
& $tc.CMake.CTest @ctestArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if (-not $SkipNode) {
    $node = Get-Command node.exe -ErrorAction SilentlyContinue
    if (-not $node) {
        if ($RequireNode) {
            Write-Host "[ERROR] 未找到 Node.js，无法执行前端测试。" -ForegroundColor Red
            exit 1
        }
        Write-Host "`n[2/2] 未检测到 Node.js，跳过前端单元测试（安装 Node.js >= 20 后可运行）。" -ForegroundColor Yellow
    } else {
        Write-Host "`n[2/2] 运行前端语法检查与 Node 单元测试..." -ForegroundColor Cyan
        $webJsFiles = Get-ChildItem -LiteralPath (Join-Path $repo "web") -Filter "*.js" | Sort-Object Name
        foreach ($f in $webJsFiles) {
            & $node.Source --check $f.FullName
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
        $testFiles = Get-ChildItem -LiteralPath (Join-Path $repo "tests") -Filter "test_*.mjs" |
            Sort-Object Name | ForEach-Object { $_.FullName }
        & $node.Source --test @testFiles
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
}

Write-Host "`n[ALL PASSED] 全量自动化测试通过。" -ForegroundColor Green
