#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
namespace sls {
using DefineMap = std::map<std::string, std::string, std::less<>>;
// What Unity's shader compiler defines before a program's code on one platform, from the tables measured in Unity by
// tools/unity-defines and bundled from src/unity/defines/: one table for each Unity minor version.
struct UnityDefines {
  // For #if: defined in every stage a program compiles, with their values as written.
  DefineMap defined;
  // For #if: defined in some stages or targets and not others, in some Unity versions and not others, or by the
  // project's settings, so not known either way.
  std::set<std::string, std::less<>> unknown;
  // For #if: the SHADER_ names Unity's include files test that the platform never defines, and the names Unity defines
  // on other platforms only, such as UNITY_PLATFORM_ANDROID.
  std::set<std::string, std::less<>> undefined;
  // For a compile, which needs a value for everything: what every stage gets from the table chosen, the settings of the
  // project it was measured in included (color space, lightmap encoding, ...).
  DefineMap compile;
  // For a compile: what a stage adds, by shaderlab-ls's stage prefix, "vs" for vertex and "ps" for fragment.
  std::map<std::string, DefineMap, std::less<>> stages;
};
// The defines of `platform` (d3d11, vulkan-android, ...) at `target` (25 for 2.5; 0 when not known, as for an include
// block, which every program's target may compile), from the table of the Unity version `editorVersion` ("6000.0.32f1"
// or "6000.0"). With no table for that version, or no version, the newest table, and what differs between the tables
// is not known. Nothing when that table lacks the platform, or no table is bundled.
//
// For a compute shader (`compute`), what the table measured for compute shaders, which Unity compiles at a target of
// its own; where it measured none, the defines at `target`, with what the target adds not known for #if.
//
// A pass with a geometry stage, or hull and domain ones, gets other defines at a target than one without: with a
// geometry stage at 2.0, SHADER_TARGET is 40, where 4.0 without one gives 35. `stageSet` names the stages it has, as
// stageSetOf gives it.
//
// For tests, SHADERLAB_LS_DEFINES_DIR names a folder whose .json tables are read instead of the bundled ones.
std::optional<UnityDefines> unityDefines(std::string_view editorVersion, std::string_view platform, int target, bool compute = false, std::string_view stageSet = {});
// The name of the stages beyond vertex and fragment a pass has, as the tables have it: "geometry", "tessellation" (hull
// and domain), "geometry+tessellation" or empty.
std::string_view stageSetOf(bool geometry, bool tessellation);
// The target Unity compiles a program at, from the one its #pragma target gives (`target`): an enabled keyword such as
// INSTANCING_ON (`keywords`) raises it where the table of `editorVersion` measured that it does on `platform`. To a
// target with the same defines as the one Unity raises it to, which may be lower: 3.5 for 4.0, whose defines Unity
// makes the same.
int unityRaisedTarget(std::string_view editorVersion, std::string_view platform, int target, const std::vector<std::string> &keywords);
// The keywords a #pragma shortcut such as multi_compile_fog declares, in any table; nothing when no table measured it.
// Unity doesn't say how they group into sets, so which of them a variant has is not known.
std::optional<std::vector<std::string>> unityShortcutKeywords(std::string_view pragma);
// The name `#pragma only_renderers` and `exclude_renderers` give the platform: vulkan for vulkan-android, and d3d11 for
// d3d12 too.
std::string rendererOf(std::string_view platform);
} // namespace sls
