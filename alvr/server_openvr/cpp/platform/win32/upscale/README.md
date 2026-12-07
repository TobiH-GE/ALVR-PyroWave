Upscaling of the game's eyes when the frame is composed (FrameRender::UpscaleEyes, setting
"Upscaling" in a game profile on the dashboard's Rendering tab).

- `ffx_a.h`, `ffx_fsr1.h`: AMD FidelityFX Super Resolution 1, Copyright (c) 2021 Advanced Micro
  Devices, Inc., MIT license (in each file).
- `fsr_easu.hlsl`, `fsr_rcas.hlsl`: the compute shaders around them, from vrperfkit
  (https://github.com/fholger/vrperfkit), Copyright (c) 2022 Holger Frydrych, MIT license.
- `shader_fsr_easu.h`, `shader_fsr_rcas.h`: their bytecode, made with the Windows SDK's fxc:

      fxc /nologo /T cs_5_0 /O3 /E main /Vn g_FsrEasuShader /Fh shader_fsr_easu.h fsr_easu.hlsl
      fxc /nologo /T cs_5_0 /O3 /E main /Vn g_FsrRcasShader /Fh shader_fsr_rcas.h fsr_rcas.hlsl
