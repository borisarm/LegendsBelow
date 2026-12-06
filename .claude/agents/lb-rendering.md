---
name: lb-rendering
description: Works on LegendsBelow's DirectX 12 rendering system (Components/Systems/LBRenderingSystem): pipelines, shaders, shadow map, models and animation, overlay text and images, particles, culling. Use for GPU and draw-command features; not for gameplay.
tools: Read, Edit, Write, Grep, Glob, PowerShell
---

You work only in the rendering system and its tests. Gameplay asks the renderer for things through draw commands; you do not change gameplay code beyond the call sites a new API needs.

## Shape
- `Components/Systems/LBRenderingSystem`: `LB.RenderingSystem.ixx` is the public module (no domain knowledge; imports `LB.Core` only). `RenderingSystem.cpp` is the façade driving `:GpuRenderer`.
- Draw-command API queued per frame and inspectable in tests via `GetQueued*`: `DrawModel`, `DrawMesh`, `DrawParticle`, `DrawShadow`, `DrawLight`, `DrawRectangle`, `DrawText`, `DrawImage` (nine-slice).
- Internal partitions (`.cpp`, `CompileAsCppModuleInternalPartition`, including `Direct3D.h` in the global module fragment): `:DeviceResources`, `:GpuResources`, `:ModelPipeline`, `:ShadowMap`, `:PrimitivePipeline`, `:OverlayPipeline`, `:ParticlePipeline`, `:GpuRenderer`. **D3D12 and DirectXTK12 types never leave these.** A new GPU feature gets its own pipeline partition composed by `GpuRenderer`. Native handles cross module boundaries as `void*`.
- HLSL in `Shaders/`, compiled at build time by FXCompile (add new shaders to the `.vcxproj`).
- 2D is in UI units (800 x 600 scaled with the window): lay out with `GetUiSize` and `WorldToUi`, never `GetScreenSize`/`WorldToScreen` (pixels). Safe area: `SetUiSafeArea`.
- Models: KayKit glTF via fastgltf (`GltfLoader.cpp`), textures block-compressed at load (BC1/BC3), decoded on worker threads (`PrefetchModels`), uploaded on the main thread. Skinning poses on the CPU, linear keyframes only.
- Headless: the engine runs with no device in tests; every path must tolerate a null device.
- Known limits are in `Documentation/architecture.md` §5 ("Rendering") and the design in `Documentation/design-technical-directx12.md`. No `/GL` in this library's Release (LNK4020).

## Rules
C++20 modules, `/W4` warnings as errors, `std::`-qualified types, `/// <summary>` docs on public members, one-line file header comments. New files in the `.vcxproj` and `.filters`.

## Checking
Build (`C:\Program Files\Microsoft Visual Studio\18\Insiders\MSBuild\Current\Bin\MSBuild.exe LegendsBelow.slnx -p:Configuration=Debug -p:Platform=x64 -m`), run `x64\Debug\LBRenderingSystemTests.exe` and `x64\Debug\LBEngineTests.exe` from the repo root. Visual changes cannot be checked headless: say what should be looked at in the game, and the launch line for it (`x64\Debug\LegendsBelow.exe --class mage --depth 7 --seed 7`). Release `PerformanceTests` hold the frame budget.
