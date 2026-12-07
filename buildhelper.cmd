@echo off
rem Build steps BuildHelper runs for MorasBlackBook (Mora's Black Book).
rem Uses MSVC toolset 14.44, like MaxCarnageNullGuard: newer MSVC 14.5x breaks fmt 9.1.0 from this vcpkg baseline.
set "VSROOT=C:\Program Files\Microsoft Visual Studio\2022\Community"
if not exist "%VSROOT%\VC\Tools\MSVC\14.44.35207" (echo MSVC 14.44.35207 toolset not installed & exit /b 1)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 || exit /b 1
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%PATH%"
cd /d "%~dp0" || exit /b 1
if not exist build\release-msvc\build.ninja (
	cmake --preset build-release-msvc || exit /b 1
)
cmake --build build/release-msvc || exit /b 1
echo DLL: %~dp0build\release-msvc\MorasBlackBook.dll
exit /b 0
