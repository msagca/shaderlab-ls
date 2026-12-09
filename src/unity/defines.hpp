#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
  // For #if: the SHADER_ names Unity's include files test that the platform never defines.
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
// For tests, SHADERLAB_LS_DEFINES_DIR names a folder whose .json tables are read instead of the bundled ones.
std::optional<UnityDefines> unityDefines(std::string_view editorVersion, std::string_view platform, int target);
// The name `#pragma only_renderers` and `exclude_renderers` give the platform: vulkan for vulkan-android, and d3d11 for
// d3d12 too.
std::string rendererOf(std::string_view platform);
} // namespace sls
