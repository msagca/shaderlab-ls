# Measuring Unity's shader defines

Unity's shader compiler defines macros before a program's code: `SHADER_API_D3D11` and `SHADER_API_DX11` for Direct3D
11, `SHADER_AVAILABLE_*` for what the target supports, `SHADER_TARGET`, `SHADER_STAGE_*` and more. shaderlab-ls needs
the same macros to tell which `#if` branches compile and to compile a program the way Unity does.
`MeasureShaderDefines.cs` measures them in a Unity editor, and the result is committed to `src/unity/defines/`. Neither
the server nor CI ever runs Unity.

## Running it

1. Open a Unity project with the editor version to measure. A new project is fine; add the render pipeline packages
   (URP, HDRP) so their `#if` names are measured too. Build support modules aren't needed: 6000.6 measured Android, iOS,
   Linux and macOS without them. WebGPU gives no usable code unless the project uses it, and is then left out.
2. Copy `MeasureShaderDefines.cs` into an `Editor` folder of the project, such as `Assets/Editor/`.
3. Run **Tools > shaderlab-ls > Measure Shader Defines**. It writes `<major>.<minor>.json` (for example
   `6000.0.json`) to the project folder and shows it. In batch mode:

   ```sh
   Unity -batchmode -quit -projectPath <project> -executeMethod ShaderlabLs.MeasureShaderDefines.Batch -slsOutput <file>
   ```

4. Copy the file to `src/unity/defines/` here, replacing the one of the same minor version, and remove the script from
   the project.

The console may show compile errors for `Hidden/ShaderlabLsProbe` while it runs: the probe shader is only preprocessed,
never valid HLSL, and it is deleted at the end. Check the warnings that start with `shaderlab-ls:`, which name each
platform that was skipped and why.

## What it measures

A probe shader has one pass per `#pragma target`, each a list of `#ifdef NAME` blocks for every name a `#if` tests in
the editor's `CGIncludes` and the project's packages. Each pass is preprocessed for each platform and stage with
`ShaderData.Pass.PreprocessVariant`, with no keywords enabled, and what survives says which names Unity defines there
and to what.

`probed` lists the `SHADER_` names it looked for. shaderlab-ls takes those as not defined wherever no measurement
defines them, and a `SHADER_` name not looked for as not known either way. Each platform's entry in the file has:

| Key | What |
| --- | --- |
| `compiler`, `buildTarget` | The `ShaderCompilerPlatform` and `BuildTarget` it was measured with. |
| `base` | What every target and stage defines. |
| `targets` | What each `#pragma target` adds, `SHADER_TARGET` included. Unity caps it: 4.0 gives 35, and 4.6 and 5.0 give 45. |
| `stages` | What each stage measured adds, its `SHADER_STAGE_` names included. |
| `settings` | Defines that come from the project's settings (the `BuiltinShaderDefine` names: color space, lightmap encoding, ...). Another project may differ, so shaderlab-ls never treats them as known in `#if`. `SHADER_API_DESKTOP` and `SHADER_API_MOBILE` are in that list too, but the build target decides them, so they are measured with the platform. |

Vulkan, OpenGL Core and OpenGL ES give no code for the fragment stage alone, so only their vertex stage is measured
and stands for the whole program; Vulkan's defines both `SHADER_STAGE_VERTEX` and `SHADER_STAGE_FRAGMENT`. A platform
whose measurements are not `base` plus a target's part plus a stage's part is left out with a warning, as that would
mean this format can no longer describe what Unity does.

Not measured yet: compute shaders, the geometry, hull and domain stages, and keywords that raise the target (Unity
raises it to 3.5 for `INSTANCING_ON` and the stereo keywords).
