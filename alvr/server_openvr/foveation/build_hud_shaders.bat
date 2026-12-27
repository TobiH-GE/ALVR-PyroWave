@echo off
rem Compiles hud_analysis.hlsl to SPIR-V for foveation_hud_capture.cpp: one header per kernel in
rem hud_spirv\ (committed, so build.bat needs no shader compiler). Needs the Vulkan SDK's dxc.
setlocal
set HERE=%~dp0
set DXC=
for /d %%d in (C:\VulkanSDK\*) do if exist "%%d\Bin\dxc.exe" set "DXC=%%d\Bin\dxc.exe"
if "%DXC%"=="" (
    echo dxc.exe of the Vulkan SDK not found
    exit /b 1
)
if not exist "%HERE%hud_spirv" mkdir "%HERE%hud_spirv"
set COMMON=-spirv -T cs_6_0 -E main -fvk-u-shift 4 0 -fspv-target-env=vulkan1.0 -O3 -DRANGE12
call :one Prepare -DPREPARE || exit /b 1
call :one Halve -DHALVE || exit /b 1
call :one Moments -DMOMENTS || exit /b 1
call :one BoxH1 -DBOX -DSCALAR -DHORIZ1 || exit /b 1
call :one BoxV1 -DBOX -DSCALAR -DHORIZ0 || exit /b 1
call :one BoxH4 -DBOX -DHORIZ1 || exit /b 1
call :one BoxV4 -DBOX -DHORIZ0 || exit /b 1
call :one Coef -DCOEF || exit /b 1
call :one Apply -DAPPLY || exit /b 1
call :one Weights -DWEIGHTS || exit /b 1
call :one Mask -DMASK || exit /b 1
call :one Motion -DMOTION || exit /b 1
call :one Match -DMATCH || exit /b 1
call :one Consistent -DCONSISTENT || exit /b 1
echo done
exit /b 0

:one
"%DXC%" %COMMON% %2 %3 %4 %5 -Fh "%HERE%hud_spirv\%1.h" -Vn kHud%1Spirv "%HERE%hud_analysis.hlsl" || exit /b 1
exit /b 0
