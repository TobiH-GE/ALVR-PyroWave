@echo off
rem Builds alvr_foveation.dll (64 bit) and alvr_foveation32.dll (for 32-bit games) into the
rem streamer's bin\win64, next to the driver, which injects the one matching the game.
rem Needs the Visual Studio 2022 C++ build tools. Usage: build.bat [output directory]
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
    echo Visual Studio 2022 C++ build tools not found
    exit /b 1
)
if not exist "%OUT%" mkdir "%OUT%"
call :build x64 alvr_foveation.dll "%HERE%third_party\minhook\src\hde\hde64.c" "%HERE%third_party\nvapi\amd64\nvapi64.lib" || exit /b 1
call :build x64_x86 alvr_foveation32.dll "%HERE%third_party\minhook\src\hde\hde32.c" "%HERE%nvapi_x86.cpp" || exit /b 1
rem The OpenXR API layer manifest, next to the DLL it names (the 64-bit one).
copy /y "%HERE%alvr_foveation_layer.json" "%OUT%\" >nul
exit /b %ERRORLEVEL%

rem :build <vcvarsall architecture> <DLL name> <MinHook disassembler> <NVAPI: library or shim>
:build
setlocal
call "%VCAUX%\vcvarsall.bat" %1 >nul || exit /b 1
set OBJ=%HERE%obj\%1
if not exist "%OBJ%" mkdir "%OBJ%"
set MH=%HERE%third_party\minhook
cl /nologo /O2 /MT /EHsc /std:c++17 /LD /W3 /DUNICODE /D_UNICODE ^
    /I"%MH%\include" /I"%HERE%third_party\nvapi" /I"%HERE%third_party\vulkan" /I"%HERE%third_party\openxr" /I"%HERE%..\..\..\openvr\headers" ^
    /Fo"%OBJ%\\" /Fe"%OUT%\%2" ^
    "%HERE%alvr_foveation.cpp" "%HERE%foveation_vulkan.cpp" "%HERE%foveation_openxr.cpp" "%HERE%foveation_d3d12.cpp" "%HERE%foveation_probe.cpp" "%HERE%foveation_mipbias.cpp" "%HERE%foveation_guides.cpp" "%HERE%foveation_guides_streamline.cpp" "%HERE%foveation_hud_capture.cpp" "%HERE%foveation_passes.cpp" "%HERE%hud_vulkan_analysis.cpp" "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" %3 %4 ^
    /link /NOIMPLIB /NOEXP d3d11.lib psapi.lib
exit /b %ERRORLEVEL%
