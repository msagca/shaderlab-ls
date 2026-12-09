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

4. Copy the file to `src/unity/defines/` here, replacing the one of the same minor version.
5. Run **Tools > shaderlab-ls > Capture Test Shaders** and pick this checkout's `tests/unity` folder. It preprocesses
   the shaders there, with the `.hlsl` files there next to them for their `#include`s, and compiles those with
   `// compile:` lines, then writes what Unity made of them to `tests/unity/captured/<major>.<minor>/`, which the
   tests compare with what shaderlab-ls dims and which overloads it chooses (see `tests/unity/README.md`). In batch
   mode:

   ```sh
   Unity -batchmode -quit -projectPath <project> -executeMethod ShaderlabLs.MeasureShaderDefines.BatchCapture -slsCaptures <checkout>/tests/unity
   ```

6. Remove the script from the project.

The console shows errors while it runs, and they are expected: the probe shader is only preprocessed, never valid HLSL,
and the compute probe is made to fail (see below). Both are deleted at the end. Check the warnings that start with
`shaderlab-ls:`, which name each platform or part that was left out and why.

## What it measures

A probe shader has one pass per `#pragma target`, each a list of `#ifdef NAME` blocks for every name a `#if` tests in
the editor's `CGIncludes` and the project's packages. Each pass is preprocessed for each platform and stage with
`ShaderData.Pass.PreprocessVariant`, with no keywords enabled, and what survives says which names Unity defines there
and to what.

`probed` lists the `SHADER_` names it looked for. shaderlab-ls takes those as not defined wherever no measurement
defines them, and a `SHADER_` name not looked for as not known either way. A name a measurement defines on one platform,
such as `UNITY_PLATFORM_ANDROID`, is not defined on a platform whose measurements don't.

`shortcuts` lists the keywords each `multi_compile_*` shortcut (`multi_compile_fog`, ...) declares, as
`ShaderUtil.GetPassKeywords` gives them for a pass with only that pragma. Unity doesn't say how they group into sets, so
shaderlab-ls treats each as possibly on or off unless the `keywords` setting enables it.

Each platform's entry in the file has:

| Key | What |
| --- | --- |
| `compiler`, `buildTarget` | The `ShaderCompilerPlatform` and `BuildTarget` it was measured with. |
| `base` | What every target and stage defines. |
| `targets` | What each `#pragma target` adds, `SHADER_TARGET` included. Unity caps it: 4.0 gives 35, and 4.6 and 5.0 give 45. |
| `stages` | What each stage measured adds, its `SHADER_STAGE_` names included. Geometry, hull and domain are measured in a pass at target 5.0 that has all three. |
| `stageTargets` | For each set of extra stages (`geometry`, `tessellation` for hull and domain, `geometry+tessellation`), what each `#pragma target` adds to the vertex stage of a pass with them, in place of `targets`. They raise `SHADER_TARGET` to values no plain target has: 40 with a geometry stage, 46 with hull and domain, 50 with all three. |
| `keywordTargets` | The target a keyword (`INSTANCING_ON`, the stereo keywords, ...) raises a pass at target 2.0 to, in the variants that have it. |
| `compute` | What a compute shader gets, measured only on the platforms the editor compiles compute shaders for (its own graphics APIs on the active build target). Unity 6000.6 defines no `SHADER_TARGET` there, nor the `UNITY_INSTANCED_*` names its graphics programs get. |
| `settings` | Defines that come from the project's settings (the `BuiltinShaderDefine` names: color space, lightmap encoding, ...). Another project may differ, so shaderlab-ls never treats them as known in `#if`. `SHADER_API_DESKTOP` and `SHADER_API_MOBILE` are in that list too, but the build target decides them, so they are measured with the platform. |

Vulkan, OpenGL Core and OpenGL ES give no code for the fragment stage alone, so only their vertex stage is measured
and stands for the whole program; Vulkan's defines both `SHADER_STAGE_VERTEX` and `SHADER_STAGE_FRAGMENT`. A platform
whose measurements are not `base` plus a target's part plus a stage's part is left out with a warning, as that would
mean this format can no longer describe what Unity does.

A raised target is recorded as the lowest target whose defines are the same as the pass's, so where Unity gives 4.0
the defines of 3.5 (both have `SHADER_TARGET` 35), the table says 3.5. The probe also checks that `#pragma target 4.5
KEYWORD` raises the target only in the variants with `KEYWORD`, as shaderlab-ls assumes, and warns if it doesn't.

Unity has no way to preprocess a compute shader, so the compute probe is compiled instead, and its errors carry the
answer. For each name it looked for, a macro is 1 where the name is defined and 0 where it isn't, and the digits of a
run of names, pasted onto an identifier the kernel never declares, come back in an "undeclared identifier" error. A
second kernel pastes the value of each name that is defined. A compiler that stops at its first error answers one run
per compile, so the runs not answered yet are compiled again until every one is.

Unity may compile a compute shader only when it is used, so the probe imports it synchronously, finds its kernels
and dispatches them, then reads the errors from `ShaderUtil.GetComputeShaderMessages` and from the console, where a
line ends with the platform it was compiled for, such as `(on d3d11)`. If neither has an error, the probe warns with
what the console said and the table gets no `compute`: shaderlab-ls then gives a compute shader the platform's `base`
and leaves what a target adds, and the stage names, unknown.
