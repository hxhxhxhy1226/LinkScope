# Shared cross-machine toolchain discovery helpers for LinkScope scripts.
# Compatible with Windows PowerShell 5.1 and PowerShell 7+.

function Get-RepoRoot {
    return (Split-Path -Parent $PSScriptRoot)
}

function Get-ProjectVersion {
    $cmakeFile = Join-Path (Get-RepoRoot) "CMakeLists.txt"
    $content = Get-Content -LiteralPath $cmakeFile -Raw -Encoding UTF8
    if ($content -match 'project\s*\(\s*EmbeddedDebugTerminal\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
        return $Matches[1]
    }
    return "0.0.0"
}

function Find-VisualStudio {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }

    $raw = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -format json 2>$null
    if (-not $raw) { return $null }

    try {
        $items = $raw | ConvertFrom-Json
        if ($items -is [System.Array]) { $vs = $items[0] } else { $vs = $items }
        if (-not $vs -or -not $vs.installationPath) { return $null }

        $verStr = [string]$vs.installationVersion
        $major = 0
        if ($verStr -match '^(\d+)\.') { $major = [int]$Matches[1] }

        $generator = switch ($major) {
            18 { "Visual Studio 18 2026" }
            17 { "Visual Studio 17 2022" }
            16 { "Visual Studio 16 2019" }
            default { $null }
        }
        if (-not $generator) { return $null }

        return [PSCustomObject]@{
            Name             = [string]$vs.displayName
            Version          = $verStr
            Major            = $major
            Generator        = $generator
            InstallationPath = [string]$vs.installationPath
        }
    } catch {
        return $null
    }
}

function Find-CMakeTool {
    param([object]$VsInfo = $null)

    $candidates = New-Object System.Collections.Generic.List[string]
    $inPath = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($inPath) { $candidates.Add($inPath.Source) }

    if ($VsInfo -and $VsInfo.InstallationPath) {
        $candidates.Add((Join-Path $VsInfo.InstallationPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"))
    }
    foreach ($base in @($env:ProgramFiles, ${env:ProgramFiles(x86)}, $env:LOCALAPPDATA)) {
        if ($base) { $candidates.Add((Join-Path $base "CMake\bin\cmake.exe")) }
    }
    foreach ($p in @(
        "C:\msys64\ucrt64\bin\cmake.exe",
        "C:\msys64\mingw64\bin\cmake.exe"
    )) {
        $candidates.Add($p)
    }

    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) {
            $dir = Split-Path -Parent $c
            $verLine = (& $c --version 2>$null | Select-Object -First 1)
            return [PSCustomObject]@{
                CMake   = $c
                CTest   = (Join-Path $dir "ctest.exe")
                CPack   = (Join-Path $dir "cpack.exe")
                Version = ($verLine -replace '^cmake version\s*', '').Trim()
            }
        }
    }
    return $null
}

function Find-NinjaTool {
    param([object]$VsInfo = $null)

    $candidates = New-Object System.Collections.Generic.List[string]
    $inPath = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($inPath) { $candidates.Add($inPath.Source) }

    if ($VsInfo -and $VsInfo.InstallationPath) {
        $candidates.Add((Join-Path $VsInfo.InstallationPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"))
    }
    foreach ($p in @(
        "C:\msys64\ucrt64\bin\ninja.exe",
        "C:\msys64\mingw64\bin\ninja.exe"
    )) {
        $candidates.Add($p)
    }

    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) { return $c }
    }
    return $null
}

function Find-MinGW64 {
    $candidates = New-Object System.Collections.Generic.List[string]
    $inPath = Get-Command g++.exe -ErrorAction SilentlyContinue
    if ($inPath) { $candidates.Add($inPath.Source) }

    foreach ($p in @(
        "C:\msys64\ucrt64\bin\g++.exe",
        "C:\msys64\mingw64\bin\g++.exe",
        "C:\mingw64\bin\g++.exe",
        "C:\winlibs\mingw64\bin\g++.exe",
        (Join-Path $env:USERPROFILE "scoop\apps\mingw\current\bin\g++.exe"),
        (Join-Path $env:USERPROFILE "scoop\apps\gcc\current\bin\g++.exe"),
        "C:\ProgramData\chocolatey\lib\mingw\tools\install\mingw64\bin\g++.exe"
    )) {
        if ($p) { $candidates.Add($p) }
    }

    $seen = @{}
    foreach ($gxx in $candidates) {
        if (-not $gxx -or -not (Test-Path -LiteralPath $gxx)) { continue }
        $key = $gxx.ToLowerInvariant()
        if ($seen.ContainsKey($key)) { continue }
        $seen[$key] = $true

        $machine = (& $gxx -dumpmachine 2>$null | Select-Object -First 1)
        if ($machine -notmatch 'x86_64|amd64') { continue }

        $ver = (& $gxx -dumpversion 2>$null | Select-Object -First 1)
        $binDir = Split-Path -Parent $gxx
        $makeExe = Join-Path $binDir "mingw32-make.exe"
        $objdumpExe = Join-Path $binDir "objdump.exe"
        return [PSCustomObject]@{
            Gxx        = $gxx
            BinDir     = $binDir
            Target     = $machine.Trim()
            Version    = ($ver | Out-String).Trim()
            MakeExe    = $(if (Test-Path -LiteralPath $makeExe) { $makeExe } else { $null })
            ObjdumpExe = $(if (Test-Path -LiteralPath $objdumpExe) { $objdumpExe } else { $null })
            InPath     = ($null -ne $inPath -and $inPath.Source.ToLowerInvariant() -eq $key)
        }
    }
    return $null
}

function Find-BrowserExe {
    foreach ($p in @(
        (Join-Path $env:ProgramFiles "Google\Chrome\Application\chrome.exe"),
        (Join-Path ${env:ProgramFiles(x86)} "Google\Chrome\Application\chrome.exe"),
        (Join-Path $env:LOCALAPPDATA "Google\Chrome\Application\chrome.exe"),
        (Join-Path ${env:ProgramFiles(x86)} "Microsoft\Edge\Application\msedge.exe"),
        (Join-Path $env:ProgramFiles "Microsoft\Edge\Application\msedge.exe")
    )) {
        if ($p -and (Test-Path -LiteralPath $p)) { return $p }
    }
    return $null
}

function Find-JLinkExe {
    foreach ($regPath in @(
        'HKLM:\SOFTWARE\SEGGER\J-Link',
        'HKLM:\SOFTWARE\WOW6432Node\SEGGER\J-Link',
        'HKCU:\SOFTWARE\SEGGER\J-Link'
    )) {
        try {
            $installPath = (Get-ItemProperty -Path $regPath -Name InstallPath -ErrorAction Stop).InstallPath
            if ($installPath) {
                $p = Join-Path $installPath "JLink.exe"
                if (Test-Path -LiteralPath $p) { return $p }
            }
        } catch {}
    }
    foreach ($base in @($env:ProgramW6432, $env:ProgramFiles, ${env:ProgramFiles(x86)})) {
        if (-not $base) { continue }
        $segger = Join-Path $base "SEGGER"
        if (-not (Test-Path -LiteralPath $segger)) { continue }
        $dirs = Get-ChildItem -LiteralPath $segger -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^J-?Link' } |
            Sort-Object Name -Descending
        foreach ($d in $dirs) {
            $p = Join-Path $d.FullName "JLink.exe"
            if (Test-Path -LiteralPath $p) { return $p }
        }
    }
    return $null
}

function Resolve-BuildToolchain {
    param(
        [ValidateSet("auto", "msvc", "mingw")]
        [string]$Preferred = "auto"
    )

    $vs = Find-VisualStudio
    $cmake = Find-CMakeTool -VsInfo $vs
    $ninja = Find-NinjaTool -VsInfo $vs
    $mingw = Find-MinGW64

    if (-not $cmake) {
        return [PSCustomObject]@{
            Ok       = $false
            Reason   = "未找到 CMake（需要 >= 3.20）。"
            HelpText = @(
                "安装方式（任选一种）：",
                "  1) winget install Kitware.CMake",
                "  2) 安装 Visual Studio 2022（勾选「使用 C++ 的桌面开发」，内置 CMake 与编译器）",
                "  3) 若仅需直接运行软件，可从 GitHub Releases 下载免编译便携版 ZIP。"
            )
            CMake = $null; Vs = $vs; MinGW = $mingw; Ninja = $ninja
        }
    }

    $chosen = $null
    if ($Preferred -eq "msvc") {
        if ($vs) { $chosen = "msvc" }
        else {
            return [PSCustomObject]@{
                Ok       = $false
                Reason   = "指定了 -Toolchain msvc，但未检测到包含 C++ x64 工具集的 Visual Studio。"
                HelpText = @("请安装 Visual Studio 2022/2019（勾选「使用 C++ 的桌面开发」），或改用 -Toolchain auto / mingw。")
                CMake = $cmake; Vs = $null; MinGW = $mingw; Ninja = $ninja
            }
        }
    } elseif ($Preferred -eq "mingw") {
        if ($mingw) { $chosen = "mingw" }
        else {
            return [PSCustomObject]@{
                Ok       = $false
                Reason   = "指定了 -Toolchain mingw，但未检测到 64 位 MinGW-w64 g++。"
                HelpText = @("请安装 MSYS2 / WinLibs MinGW-w64 x64（如：winget install BrechtSanders.WinLibs.POSIX.UCRT），或改用 -Toolchain auto / msvc。")
                CMake = $cmake; Vs = $vs; MinGW = $null; Ninja = $ninja
            }
        }
    } else {
        # Auto: prefer MinGW+Ninja if g++ is already on PATH (fastest builds), else MSVC, else MinGW
        if ($mingw -and $mingw.InPath -and $ninja) {
            $chosen = "mingw"
        } elseif ($vs) {
            $chosen = "msvc"
        } elseif ($mingw) {
            $chosen = "mingw"
        }
    }

    if (-not $chosen) {
        return [PSCustomObject]@{
            Ok       = $false
            Reason   = "未检测到可用的 64 位 C++17 编译器（Visual Studio MSVC 或 MinGW-w64 x64）。"
            HelpText = @(
                "安装方式（任选一种，装完重开终端即可）：",
                "  1) Visual Studio 生成工具：winget install Microsoft.VisualStudio.2022.BuildTools --override `"--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended`"",
                "  2) 轻量 MinGW-w64（含 Ninja）：winget install BrechtSanders.WinLibs.POSIX.UCRT",
                "  3) 若仅需直接运行软件，可从 GitHub Releases 下载免编译便携版 ZIP。"
            )
            CMake = $cmake; Vs = $null; MinGW = $null; Ninja = $ninja
        }
    }

    if ($chosen -eq "msvc") {
        return [PSCustomObject]@{
            Ok             = $true
            Kind           = "msvc"
            DisplayName    = "$($vs.Name) ($($vs.Generator))"
            Generator      = $vs.Generator
            IsMultiConfig  = $true
            DefaultDirName = "build\msvc"
            CMake          = $cmake
            Vs             = $vs
            MinGW          = $mingw
            Ninja          = $ninja
            ExtraPathDir   = $null
            ConfigureArgs  = @("-G", $vs.Generator, "-A", "x64")
        }
    }

    # MinGW-w64
    $useNinja = ($null -ne $ninja)
    if (-not $useNinja -and -not $mingw.MakeExe) {
        return [PSCustomObject]@{
            Ok       = $false
            Reason   = "检测到 MinGW-w64 g++（$($mingw.Gxx)），但缺少 Ninja 和 mingw32-make。"
            HelpText = @("请安装 Ninja：winget install Ninja-build.Ninja")
            CMake = $cmake; Vs = $vs; MinGW = $mingw; Ninja = $null
        }
    }

    $cfgArgs = New-Object System.Collections.Generic.List[string]
    if ($useNinja) {
        $cfgArgs.Add("-G"); $cfgArgs.Add("Ninja")
        $cfgArgs.Add("-DCMAKE_MAKE_PROGRAM=$ninja")
    } else {
        $cfgArgs.Add("-G"); $cfgArgs.Add("MinGW Makefiles")
        $cfgArgs.Add("-DCMAKE_MAKE_PROGRAM=$($mingw.MakeExe)")
    }
    $cfgArgs.Add("-DCMAKE_CXX_COMPILER=$($mingw.Gxx)")

    return [PSCustomObject]@{
        Ok             = $true
        Kind           = "mingw"
        DisplayName    = "MinGW-w64 GCC $($mingw.Version) ($($mingw.Target)) + $(if ($useNinja) { 'Ninja' } else { 'MinGW Makefiles' })"
        Generator      = $(if ($useNinja) { "Ninja" } else { "MinGW Makefiles" })
        IsMultiConfig  = $false
        DefaultDirName = $(if ($useNinja) { "build\mingw" } else { "build\mingw-make" })
        CMake          = $cmake
        Vs             = $vs
        MinGW          = $mingw
        Ninja          = $ninja
        ExtraPathDir   = $mingw.BinDir
        ConfigureArgs  = $cfgArgs.ToArray()
    }
}

function Get-BuiltBinaryDir {
    param(
        [string]$BuildDir,
        [bool]$IsMultiConfig,
        [string]$Config = "Release"
    )
    if ($IsMultiConfig) {
        return (Join-Path $BuildDir $Config)
    }
    return $BuildDir
}

function Find-ExistingAppExe {
    param([string]$RepoRoot)
    foreach ($rel in @(
        "build\mingw\EmbeddedDebugTerminal.exe",
        "build\msvc\Release\EmbeddedDebugTerminal.exe",
        "build\mingw-make\EmbeddedDebugTerminal.exe",
        "build\Release\EmbeddedDebugTerminal.exe",
        "build\EmbeddedDebugTerminal.exe",
        "EmbeddedDebugTerminal.exe"
    )) {
        $exe = Join-Path $RepoRoot $rel
        $web = Join-Path (Split-Path -Parent $exe) "web\index.html"
        if ((Test-Path -LiteralPath $exe) -and (Test-Path -LiteralPath $web)) {
            return $exe
        }
    }
    return $null
}
