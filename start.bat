@echo off
setlocal
chcp 65001 >nul

set "REPO_DIR=%~dp0"
set "PS=powershell.exe -NoProfile -ExecutionPolicy Bypass"
set "MODE=run"
set "TOOLCHAIN=auto"

:parse
if "%~1"=="" goto dispatch
if /I "%~1"=="--help" goto usage
if /I "%~1"=="-h" goto usage
if /I "%~1"=="--doctor" set "MODE=doctor" & shift & goto parse
if /I "%~1"=="--check" set "MODE=doctor" & shift & goto parse
if /I "%~1"=="--rebuild" set "MODE=rebuild" & shift & goto parse
if /I "%~1"=="--test" set "MODE=test" & shift & goto parse
if /I "%~1"=="--package" set "MODE=package" & shift & goto parse
if /I "%~1"=="--msvc" set "TOOLCHAIN=msvc" & shift & goto parse
if /I "%~1"=="--mingw" set "TOOLCHAIN=mingw" & shift & goto parse
echo Unknown option: %~1
goto usage

:dispatch
if "%MODE%"=="doctor" (
    %PS% -File "%REPO_DIR%scripts\doctor.ps1"
    goto finish
)
if "%MODE%"=="test" (
    %PS% -File "%REPO_DIR%scripts\test.ps1" -Toolchain %TOOLCHAIN%
    goto finish
)
if "%MODE%"=="package" (
    %PS% -File "%REPO_DIR%scripts\package.ps1" -Toolchain %TOOLCHAIN%
    goto finish
)
if "%MODE%"=="rebuild" (
    %PS% -File "%REPO_DIR%scripts\build.ps1" -Toolchain %TOOLCHAIN% -AppOnly -Clean -Run
    goto finish
)

rem Default mode: launch existing build immediately if present; otherwise auto-build & launch.
if exist "%REPO_DIR%EmbeddedDebugTerminal.exe" if exist "%REPO_DIR%web\index.html" (
    start "" /D "%REPO_DIR%" "%REPO_DIR%EmbeddedDebugTerminal.exe"
    exit /b 0
)
if exist "%REPO_DIR%build\mingw\EmbeddedDebugTerminal.exe" if exist "%REPO_DIR%build\mingw\web\index.html" (
    start "" /D "%REPO_DIR%build\mingw" "%REPO_DIR%build\mingw\EmbeddedDebugTerminal.exe"
    exit /b 0
)
if exist "%REPO_DIR%build\msvc\Release\EmbeddedDebugTerminal.exe" if exist "%REPO_DIR%build\msvc\Release\web\index.html" (
    start "" /D "%REPO_DIR%build\msvc\Release" "%REPO_DIR%build\msvc\Release\EmbeddedDebugTerminal.exe"
    exit /b 0
)
if exist "%REPO_DIR%build\mingw-make\EmbeddedDebugTerminal.exe" if exist "%REPO_DIR%build\mingw-make\web\index.html" (
    start "" /D "%REPO_DIR%build\mingw-make" "%REPO_DIR%build\mingw-make\EmbeddedDebugTerminal.exe"
    exit /b 0
)

echo [LinkScope] First run detected - auto-detecting toolchain and building...
%PS% -File "%REPO_DIR%scripts\build.ps1" -Toolchain %TOOLCHAIN% -AppOnly -Run
goto finish

:usage
echo LinkScope one-click launcher / builder (Windows 10/11 x64)
echo.
echo Usage:
echo   start.bat              Launch LinkScope (auto-builds on first run)
echo   start.bat --rebuild    Clean rebuild and launch
echo   start.bat --doctor     Check local build/runtime environment
echo   start.bat --test       Build and run full C++ and Node test suites
echo   start.bat --package    Build, test, and create portable ZIP package
echo   start.bat --msvc       Force Visual Studio (MSVC) toolchain
echo   start.bat --mingw      Force MinGW-w64 toolchain
exit /b 0

:finish
set "EXIT_CODE=%ERRORLEVEL%"
if not "%EXIT_CODE%"=="0" (
    echo.
    echo [LinkScope] Command failed with exit code %EXIT_CODE%.
    echo %CMDCMDLINE% | find /I "/c" >nul && pause
)
exit /b %EXIT_CODE%
