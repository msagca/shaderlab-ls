#pragma once
#include <span>
#include <string_view>
namespace sls {
// A table bundled from src/unity/defines/: its file name and contents. CMake generates bundledDefines() from the
// folder's .json files, so the server needs no files beside it.
struct BundledDefines {
  std::string_view name;
  std::string_view json;
};
std::span<const BundledDefines> bundledDefines();
} // namespace sls
