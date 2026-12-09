#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <common/util.hpp>
#include <nlohmann/json.hpp>
#include <unity/defines.hpp>
#include <unity/defines_data.hpp>
#include <vector>
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace sls {
namespace {
  struct Platform {
    DefineMap base;
    std::map<int, DefineMap> targets; // by SHADER_TARGET's value: 25 for 2.5
    std::map<std::string, DefineMap, std::less<>> stages; // by the table's stage name: vertex, fragment
    DefineMap settings;
    // What each target gives a pass with a set of stages beyond vertex and fragment, by the set's name, in place of
    // `targets`: "geometry", "tessellation" or "geometry+tessellation".
    std::map<std::string, std::map<int, DefineMap>, std::less<>> stageTargets;
    // The target a keyword such as INSTANCING_ON raises a program to.
    std::map<std::string, int, std::less<>> keywordTargets;
    std::optional<DefineMap> compute; // measured only for the editor's own graphics APIs
  };
  using Version = std::array<int, 2>; // major, minor
  struct Table {
    Version version{};
    std::set<std::string, std::less<>> probed;
    std::map<std::string, std::vector<std::string>, std::less<>> shortcuts; // multi_compile_fog: its keywords
    std::map<std::string, Platform, std::less<>> platforms;
  };
  // "6000.0.32f1" or "6000.0" as {6000, 0}.
  std::optional<Version> parseVersion(std::string_view text) {
    Version version{};
    const char *p = text.data(), *end = text.data() + text.size();
    for (int i = 0; i < 2; ++i) {
      auto [next, error] = std::from_chars(p, end, version[i]);
      if (error != std::errc())
        return std::nullopt;
      p = next;
      if (i == 0) {
        if (p == end || *p != '.')
          return std::nullopt;
        ++p;
      }
    }
    return version;
  }
  // "2.5" as 25, as SHADER_TARGET has it.
  std::optional<int> parseTarget(std::string_view text) {
    if (text.size() != 3 || text[1] != '.' || !std::isdigit(static_cast<unsigned char>(text[0])) || !std::isdigit(static_cast<unsigned char>(text[2])))
      return std::nullopt;
    return (text[0] - '0') * 10 + (text[2] - '0');
  }
  std::map<std::string, int, std::less<>> targetMap(const json &object) {
    std::map<std::string, int, std::less<>> result;
    for (const auto &[name, value] : object.items()) {
      if (auto target = value.is_string() ? parseTarget(value.get<std::string>()) : std::nullopt)
        result[name] = *target;
    }
    return result;
  }
  DefineMap defineMap(const json &object) {
    DefineMap result;
    for (const auto &[name, value] : object.items()) {
      if (value.is_string())
        result[name] = value.get<std::string>();
    }
    return result;
  }
  // A table as tools/unity-defines writes it; nothing when it is not one.
  std::optional<Table> parseTable(std::string_view text) {
    json root = json::parse(text, nullptr, false);
    if (!root.is_object() || !root.contains("unity") || !root["unity"].is_string() || !root.contains("platforms") || !root["platforms"].is_object())
      return std::nullopt;
    auto version = parseVersion(root["unity"].get<std::string>());
    if (!version)
      return std::nullopt;
    Table table;
    table.version = *version;
    if (root.contains("probed") && root["probed"].is_array()) {
      for (const json &name : root["probed"]) {
        if (name.is_string())
          table.probed.insert(name.get<std::string>());
      }
    }
    json shortcuts = root.value("shortcuts", json::object());
    for (const auto &[name, keywords] : shortcuts.items()) {
      std::vector<std::string> &list = table.shortcuts[name];
      for (const json &keyword : keywords.is_array() ? keywords : json::array()) {
        if (keyword.is_string())
          list.push_back(keyword.get<std::string>());
      }
    }
    for (const auto &[name, entry] : root["platforms"].items()) {
      if (!entry.is_object())
        continue;
      Platform platform;
      platform.base = defineMap(entry.value("base", json::object()));
      platform.settings = defineMap(entry.value("settings", json::object()));
      // Kept in variables: items() of the temporary value() returns would outlive it.
      json targets = entry.value("targets", json::object()), stages = entry.value("stages", json::object());
      for (const auto &[target, defines] : targets.items()) {
        if (auto value = parseTarget(target))
          platform.targets[*value] = defineMap(defines);
      }
      for (const auto &[stage, defines] : stages.items())
        platform.stages[stage] = defineMap(defines);
      json stageTargets = entry.value("stageTargets", json::object());
      for (const auto &[set, parts] : stageTargets.items()) {
        if (!parts.is_object())
          continue;
        for (const auto &[target, defines] : parts.items()) {
          if (auto value = parseTarget(target))
            platform.stageTargets[set][*value] = defineMap(defines);
        }
      }
      platform.keywordTargets = targetMap(entry.value("keywordTargets", json::object()));
      if (entry.contains("compute") && entry["compute"].is_object())
        platform.compute = defineMap(entry["compute"]);
      // Every platform Unity compiles for defines SHADER_TARGET, so an entry without it is a failed measurement, such
      // as WebGPU in a project that doesn't use it. Kept, it would leave every probed name undefined.
      bool measured = platform.base.contains("SHADER_TARGET") ||
                      std::ranges::any_of(platform.targets, [](const auto &part) { return part.second.contains("SHADER_TARGET"); });
      if (measured)
        table.platforms[name] = std::move(platform);
    }
    return table;
  }
  std::vector<Table> loadTables() {
    std::vector<Table> tables;
    std::string folder = environmentVariable("SHADERLAB_LS_DEFINES_DIR");
    if (!folder.empty()) {
      std::error_code error;
      for (const fs::directory_entry &entry : fs::directory_iterator(pathFromUtf8(folder), error)) {
        if (entry.path().extension() != ".json")
          continue;
        if (auto text = readFile(entry.path())) {
          if (auto table = parseTable(*text))
            tables.push_back(std::move(*table));
        }
      }
    } else {
      for (const BundledDefines &bundled : bundledDefines()) {
        if (auto table = parseTable(bundled.json))
          tables.push_back(std::move(*table));
      }
    }
    return tables;
  }
  const std::vector<Table> &tables() {
    static const std::vector<Table> loaded = loadTables();
    return loaded;
  }
  // What a platform defines at `target` in every stage of a pass with the stages `stageSet` adds ("geometry", ...;
  // empty for none), and what is defined at some targets and not others when the target is not known (0). A target
  // that wasn't measured gets the nearest one below it, or the lowest. A set the platform has no measurement for, such
  // as a geometry stage on Metal, which can't compile one, gets the targets of a pass without it.
  struct AtTarget {
    DefineMap defined;
    std::set<std::string, std::less<>> varying;
  };
  AtTarget atTarget(const Platform &platform, int target, std::string_view stageSet) {
    AtTarget result{platform.base, {}};
    auto set = platform.stageTargets.find(stageSet);
    const std::map<int, DefineMap> &targets = set != platform.stageTargets.end() ? set->second : platform.targets;
    if (targets.empty())
      return result;
    if (target > 0) {
      auto it = targets.upper_bound(target);
      const DefineMap &part = it == targets.begin() ? it->second : std::prev(it)->second;
      result.defined.insert(part.begin(), part.end());
      return result;
    }
    // Any program may include the code, whatever its target and stages.
    std::vector<const DefineMap *> parts;
    for (const auto &[value, part] : platform.targets)
      parts.push_back(&part);
    for (const auto &[name, byTarget] : platform.stageTargets) {
      for (const auto &[value, part] : byTarget)
        parts.push_back(&part);
    }
    DefineMap common = *parts.front();
    for (const DefineMap *part : parts) {
      for (const auto &[name, text] : *part)
        result.varying.insert(name);
      std::erase_if(common, [&](const auto &define) {
        auto found = part->find(define.first);
        return found == part->end() || found->second != define.second;
      });
    }
    for (const auto &define : common)
      result.varying.erase(define.first);
    result.defined.insert(common.begin(), common.end());
    return result;
  }
  std::string_view stagePrefix(std::string_view stage) {
    if (stage == "vertex")
      return "vs";
    if (stage == "fragment")
      return "ps";
    if (stage == "geometry")
      return "gs";
    if (stage == "hull")
      return "hs";
    if (stage == "domain")
      return "ds";
    return stage;
  }
  // The table of the project's minor version, else the newest; null when none is bundled. `exact` says which.
  const Table *chooseTable(std::string_view editorVersion, bool &exact) {
    const std::vector<Table> &all = tables();
    exact = false;
    if (all.empty())
      return nullptr;
    auto version = parseVersion(editorVersion);
    for (const Table &table : all) {
      if (version && table.version == *version) {
        exact = true;
        return &table;
      }
    }
    return &*std::max_element(all.begin(), all.end(), [](const Table &a, const Table &b) { return a.version < b.version; });
  }
  // What a platform defines in a compute shader, with what is not known for #if, as AtTarget has it: the compute
  // measurement, or else the defines at `target`, of which what the target adds is not known. Unity compiles compute
  // shaders at a target of its own, which the graphics targets need not match.
  AtTarget atCompute(const Platform &platform, int target) {
    if (platform.compute)
      return {*platform.compute, {}};
    AtTarget result = atTarget(platform, target, {});
    auto part = platform.targets.upper_bound(target);
    if (part != platform.targets.begin()) {
      for (const auto &[name, value] : std::prev(part)->second)
        result.varying.insert(name);
    }
    return result;
  }
} // namespace
std::optional<UnityDefines> unityDefines(std::string_view editorVersion, std::string_view platformName, int target, bool compute, std::string_view stageSet) {
  bool exact = false;
  const Table *chosen = chooseTable(editorVersion, exact);
  if (!chosen)
    return std::nullopt;
  auto platform = chosen->platforms.find(platformName);
  if (platform == chosen->platforms.end())
    return std::nullopt;
  auto at = [&](const Platform &p) { return compute ? atCompute(p, target) : atTarget(p, target, stageSet); };
  UnityDefines result;
  AtTarget ours = at(platform->second);
  result.defined = ours.defined;
  result.unknown = ours.varying;
  result.compile = ours.defined;
  result.compile.insert(platform->second.settings.begin(), platform->second.settings.end());
  for (const auto &[name, value] : platform->second.settings)
    result.unknown.insert(name);
  // A program's #if is looked at for all its stages together, so what one stage adds is not known there. A compute
  // measurement has its one stage's defines in it already.
  if (!compute || !platform->second.compute) {
    for (const auto &[stage, part] : platform->second.stages) {
      result.stages[std::string(stagePrefix(stage))] = part;
      for (const auto &[name, value] : part)
        result.unknown.insert(name);
    }
  }
  // Another version's table may not agree with the one chosen for a version none was measured in.
  if (!exact) {
    for (const Table &other : tables()) {
      auto otherPlatform = other.platforms.find(platformName);
      if (&other == chosen || otherPlatform == other.platforms.end())
        continue;
      AtTarget theirs = at(otherPlatform->second);
      for (const auto &[name, value] : theirs.defined) {
        auto found = ours.defined.find(name);
        if (found == ours.defined.end() || found->second != value)
          result.unknown.insert(name);
      }
      for (const auto &[name, value] : ours.defined) {
        if (!theirs.defined.contains(name))
          result.unknown.insert(name);
      }
      result.unknown.insert(theirs.varying.begin(), theirs.varying.end());
      for (const auto &[name, value] : otherPlatform->second.settings)
        result.unknown.insert(name);
      for (const auto &[stage, part] : otherPlatform->second.stages) {
        for (const auto &[name, value] : part)
          result.unknown.insert(name);
      }
    }
  }
  for (const std::string &name : result.unknown)
    result.defined.erase(name);
  // Not defined: the SHADER_ names looked for, and the names Unity defines on another platform, such as
  // UNITY_PLATFORM_ANDROID, where this one doesn't.
  // A compute shader on a platform with no compute measurement may have what another's has, SHADER_STAGE_COMPUTE.
  std::set<std::string, std::less<>> measured = chosen->probed;
  auto add = [&](const DefineMap &part) {
    for (const auto &[name, value] : part)
      measured.insert(name);
  };
  for (const auto &[name, other] : chosen->platforms) {
    add(other.base);
    for (const auto &[target, part] : other.targets)
      add(part);
    for (const auto &[stage, part] : other.stages)
      add(part);
    for (const auto &[set, byTarget] : other.stageTargets) {
      for (const auto &[target, part] : byTarget)
        add(part);
    }
    if (other.compute && (!compute || platform->second.compute))
      add(*other.compute);
  }
  for (const std::string &name : measured) {
    if (!result.defined.contains(name) && !result.unknown.contains(name))
      result.undefined.insert(name);
  }
  return result;
}
int unityRaisedTarget(std::string_view editorVersion, std::string_view platformName, int target, const std::vector<std::string> &keywords) {
  bool exact = false;
  const Table *chosen = chooseTable(editorVersion, exact);
  if (!chosen)
    return target;
  auto platform = chosen->platforms.find(platformName);
  if (platform == chosen->platforms.end())
    return target;
  for (const std::string &keyword : keywords) {
    if (auto raised = platform->second.keywordTargets.find(keyword); raised != platform->second.keywordTargets.end())
      target = std::max(target, raised->second);
  }
  return target;
}
std::optional<std::vector<std::string>> unityShortcutKeywords(std::string_view pragma) {
  std::optional<std::vector<std::string>> result;
  for (const Table &table : tables()) {
    auto found = table.shortcuts.find(pragma);
    if (found == table.shortcuts.end())
      continue;
    if (!result)
      result.emplace();
    for (const std::string &keyword : found->second) {
      if (std::find(result->begin(), result->end(), keyword) == result->end())
        result->push_back(keyword);
    }
  }
  return result;
}
std::string_view stageSetOf(bool geometry, bool tessellation) {
  if (geometry && tessellation)
    return "geometry+tessellation";
  if (geometry)
    return "geometry";
  return tessellation ? "tessellation" : "";
}
std::string rendererOf(std::string_view platform) {
  std::string_view renderer = platform.substr(0, platform.find('-'));
  return std::string(renderer == "d3d12" ? "d3d11" : renderer);
}
} // namespace sls
