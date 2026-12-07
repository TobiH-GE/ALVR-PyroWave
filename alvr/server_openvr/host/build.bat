@echo off
rem ALVR-Host (alvr_host.exe): runs the driver without SteamVR. %1: the driver's bin\win64 folder
rem (default: the streamer build).
setlocal
set HERE=%~dp0
set OUT=%~1
if "%OUT%"=="" set OUT=%HERE%..\..\..\build\alvr_streamer_windows\bin\win64
set VCAUX=
for %%v in (BuildTools Community Professional Enterprise) do (
    if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\%%v\VC\Auxiliary\Build\vcvarsall.bat" set "VCAUX=C:\Program Files (x86)\Microsoft Visual Studio\2022\%%v\VC\Auxiliary\Build"
    if exist "C:\Program Files\Microsoft Visual Studio\2022\%%v\VC\Auxiliary\Build\vcvarsall.bat" set "VCAUX=C:\Program Files\Microsoft Visual Studio\2022\%%v\VC\Auxiliary\Build"
)
if "%VCAUX%"=="" (
    echo No Visual Studio 2022 found
    exit /b 1
)
call "%VCAUX%\vcvarsall.bat" x64 >nul
if not exist "%HERE%obj" mkdir "%HERE%obj"
rem jsoncpp (ALVR Home's game database) comes with the OpenVR SDK's sources.
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /I"%HERE%..\..\..\openvr\headers" /I"%HERE%..\..\..\openvr\src" ^
    /Fo"%HERE%obj\\" /Fe"%OUT%\alvr_host.exe" "%HERE%alvr_host.cpp" "%HERE%home.cpp" "%HERE%home_library.cpp" "%HERE%home_profiles.cpp" "%HERE%home_desktop.cpp" "%HERE%home_text.cpp" ^
    "%HERE%..\..\..\openvr\src\jsoncpp.cpp" ^
    /link d3d11.lib dxgi.lib d3dcompiler.lib d2d1.lib dwrite.lib windowscodecs.lib ole32.lib advapi32.lib
if errorlevel 1 exit /b 1
rem alvr_home_scan.exe: Home's game searches for the dashboard's Games tab (same code).
if not exist "%HERE%obj\scan" mkdir "%HERE%obj\scan"
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /I"%HERE%..\..\..\openvr\headers" /I"%HERE%..\..\..\openvr\src" ^
    /Fo"%HERE%obj\scan\\" /Fe"%OUT%\alvr_home_scan.exe" "%HERE%home_scan.cpp" "%HERE%home_library.cpp" ^
    "%HERE%..\..\..\openvr\src\jsoncpp.cpp" ^
    /link windowscodecs.lib ole32.lib advapi32.lib shell32.lib
exit /b %ERRORLEVEL%
