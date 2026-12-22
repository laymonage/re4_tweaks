@echo off
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul || exit /b 1
if not exist Release mkdir Release
msbuild ..\..\external\openxr_loader\openxr_loader.vcxproj /nologo /v:minimal /p:Configuration=Release /p:Platform=Win32 /p:PostBuildEventUseInBuild=false "/p:OutDir=%~dp0Release\\" || exit /b 1
cl /nologo /std:c++17 /EHsc /O2 /MT /W3 /I..\..\external\OpenXR-SDK\include /FoRelease\ /FeRelease\xr_bridge_test.exe main.cpp /link /LARGEADDRESSAWARE d3d9.lib d3d11.lib d3d12.lib dxgi.lib user32.lib Release\openxr_loader.lib || exit /b 1
