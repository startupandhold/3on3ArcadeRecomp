@echo off
rem Build the ReXGlue SDK (v0.14.0) from source on Windows, Release config,
rem matching the upstream CI (.github/workflows/_build-platform.yaml):
rem   cmake --preset win-amd64   (clang, Ninja Multi-Config, -march=x86-64-v2,
rem                               Tracy only in non-Release configs)
rem Usage: build_sdk_win.bat [SDK_SOURCE_DIR] [TARGETS...]
rem   SDK_SOURCE_DIR defaults to C:\dev\rexglue-sdk-0.14.0 (submodules must be
rem   fetched: git submodule update --init --recursive --depth 1).
rem   NOTE: libmspack/o1heap submodules contain git symlinks; on Windows without
rem   core.symlinks they check out as text stubs. Replace each stub with a copy of
rem   its target (git ls-files -s, mode 120000) before building.
rem   TARGETS defaults to "rexruntime rexgpu-xenos". Pass "all" to build everything.
rem Output DLLs: SDK_SOURCE_DIR\out\win-amd64\Release\ (rexruntime.dll, rexgpu-xenos.dll)
setlocal
set "SRC=%~1"
if "%SRC%"=="" set "SRC=C:\dev\rexglue-sdk-0.14.0"
shift
set "TARGETS="
:argloop
if "%~1"=="" goto argdone
set "TARGETS=%TARGETS% %~1"
shift
goto argloop
:argdone
if "%TARGETS%"=="" set "TARGETS=rexruntime rexgpu-xenos"

call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=C:\Program Files\LLVM\bin;%PATH%"
set "VULKAN_SDK=C:\VulkanSDK\1.4.363.0"
cd /d "%SRC%" || exit /b 1

if not exist out\build\win-amd64\build-Release.ninja (
  cmake --preset win-amd64 || exit /b 1
)
if /i "%TARGETS%"==" all" (
  cmake --build out\build\win-amd64 --config Release || exit /b 1
) else (
  cmake --build out\build\win-amd64 --config Release --target %TARGETS% || exit /b 1
)
dir "%SRC%\out\win-amd64\Release\rex*.dll"
