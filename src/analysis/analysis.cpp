#include <algorithm>
#include <analysis/analysis.hpp>
#include <analysis/conditionals.hpp>
#include <cctype>
#include <common/recent_cache.hpp>
#include <common/util.hpp>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <shaderlab/parser.hpp>
#include <shaderlab/reference.hpp>
#include <unity/defines.hpp>
#include <unity/project.hpp>
namespace fs = std::filesystem;
namespace sls {
DocumentKind documentKindFor(const fs::path &path) {
  std::string extension = toLower(utf8(path.extension()));
  if (extension == ".shader")
    return DocumentKind::ShaderLab;
  if (extension == ".compute")
    return DocumentKind::Compute;
  if (extension == ".glsl" || extension == ".glslinc")
    return DocumentKind::Glsl;
  return DocumentKind::HlslInclude;
}
std::optional<size_t> Analysis::unitAt(size_t offset) const {
  for (size_t i = 0; i < units.size(); ++i) {
    if (units[i].range.containsInclusive(offset))
      return i;
  }
  return std::nullopt;
}
bool Analysis::isProgram(size_t unit) const {
  if (kind == DocumentKind::Compute)
    return true;
  if (kind != DocumentKind::ShaderLab || units[unit].block < 0)
    return false;
  return isProgramBlock(shader.blocks[units[unit].block].kind);
}
bool Analysis::isGlsl(size_t unit) const {
  if (kind == DocumentKind::Glsl)
    return true;
  if (kind != DocumentKind::ShaderLab || units[unit].block < 0)
    return false;
  return shader.blocks[units[unit].block].kind == BlockKind::GlslProgram;
}
std::vector<size_t> Analysis::visibleUnits(size_t unit) const {
  if (kind != DocumentKind::ShaderLab || units[unit].block < 0)
    return {unit};
  const CodeBlock &block = shader.blocks[units[unit].block];
  if (block.kind == BlockKind::GlslProgram)
    return {unit};
  BlockKind includeKind = isCgBlock(block.kind) ? BlockKind::CgInclude : BlockKind::HlslInclude;
  std::vector<size_t> result;
  for (size_t i = 0; i < units.size(); ++i) {
    if (i != unit && shader.blocks[units[i].block].kind == includeKind)
      result.push_back(i);
  }
  result.push_back(unit);
  return result;
}
namespace {
  std::optional<fs::path> resolveIncludeCached(const std::shared_ptr<const UnityProject> &project, std::string_view name, const fs::path &dir);
} // namespace
namespace {
  void addDiagnostic(Analysis &analysis, Span span, Severity severity, std::string message) {
    Diagnostic diagnostic;
    diagnostic.span = span;
    diagnostic.severity = severity;
    diagnostic.message = std::move(message);
    analysis.diagnostics.push_back(std::move(diagnostic));
  }
  bool isStagePragma(std::string_view name) {
    return name == "vertex" || name == "fragment" || name == "geometry" || name == "hull" || name == "domain" ||
           name == "kernel" || name == "surface";
  }
  void validatePragmas(Analysis &analysis, size_t unitIndex) {
    const HlslUnit &unit = analysis.units[unitIndex];
    for (const HlslPragma &pragma : unit.scan.pragmas) {
      const std::string &name = pragma.name;
      bool keyword = ref::isKeywordPragma(name);
      if (!keyword && !ref::find(ref::pragmas(), name)) {
        addDiagnostic(analysis, pragma.nameSpan, Severity::Warning, "Unknown #pragma '" + name + "'.");
        continue;
      }
      if (isStagePragma(name) && pragma.args.empty()) {
        addDiagnostic(analysis, pragma.nameSpan, Severity::Error, "#pragma " + name + " requires a function name.");
      } else if (keyword) {
        if (pragma.args.empty()) {
          addDiagnostic(analysis, pragma.nameSpan, Severity::Error, "#pragma " + name + " requires at least one keyword.");
        }
        std::vector<std::string_view> seen;
        for (const PragmaArg &arg : pragma.args) {
          bool valid = !arg.text.empty() && std::all_of(arg.text.begin(), arg.text.end(), isIdentChar) && !std::isdigit(static_cast<unsigned char>(arg.text[0]));
          if (!valid) {
            addDiagnostic(analysis, arg.span, Severity::Error, "Invalid keyword name '" + arg.text + "'.");
          } else if (std::find(seen.begin(), seen.end(), arg.text) != seen.end() && arg.text.find_first_not_of('_') != std::string::npos) {
            addDiagnostic(analysis, arg.span, Severity::Error, "A keyword set can't include the same keyword twice.");
          }
          seen.push_back(arg.text);
        }
      } else if (name == "target") {
        if (pragma.args.size() != 1 || !ref::find(ref::pragmaTargets(), pragma.args[0].text)) {
          Span span = pragma.args.empty() ? pragma.nameSpan : pragma.args[0].span;
          addDiagnostic(analysis, span, Severity::Warning, "Unknown #pragma target value. Expected one of: 2.0, 2.5, 3.0, 3.5, 4.0, gl4.1, 4.5, 4.6, 5.0.");
        }
      } else if (name == "require") {
        if (pragma.args.empty())
          addDiagnostic(analysis, pragma.nameSpan, Severity::Warning, "#pragma require needs at least one value.");
        for (const PragmaArg &arg : pragma.args) {
          if (!ref::find(ref::pragmaRequires(), arg.text)) {
            addDiagnostic(analysis, arg.span, Severity::Warning, "Unknown #pragma require value '" + arg.text + "'.");
          }
        }
      } else if (name == "only_renderers" || name == "exclude_renderers" || name == "skip_optimizations") {
        if (pragma.args.empty())
          addDiagnostic(analysis, pragma.nameSpan, Severity::Warning, "#pragma " + name + " needs at least one graphics API.");
        for (const PragmaArg &arg : pragma.args) {
          if (!ref::find(ref::renderers(), arg.text)) {
            addDiagnostic(analysis, arg.span, Severity::Warning, "Unknown graphics API '" + arg.text + "'.");
          }
        }
      }
    }
  }
  void checkProgramEntryPoints(Analysis &analysis, size_t unitIndex) {
    bool vertex = false, fragment = false, exempt = false;
    for (size_t visible : analysis.visibleUnits(unitIndex)) {
      for (const HlslPragma &pragma : analysis.units[visible].scan.pragmas) {
        vertex |= pragma.name == "vertex";
        fragment |= pragma.name == "fragment";
        // Surface and ray tracing programs have no vertex/fragment entry points.
        exempt |= pragma.name == "surface" || pragma.name == "raytracing";
      }
      // Entry point pragmas may come from a file included with #include_with_pragmas.
      for (const HlslInclude &include : analysis.units[visible].scan.includes)
        exempt |= include.withPragmas;
    }
    if (exempt || (vertex && fragment))
      return;
    const CodeBlock &block = analysis.shader.blocks[analysis.units[unitIndex].block];
    if (block.pass < 0 && block.subShader >= 0 && !vertex && !fragment)
      return; // SubShader-level blocks are for surface shaders
    std::string missing = !vertex && !fragment ? "#pragma vertex and #pragma fragment" : !vertex ? "#pragma vertex"
                                                                                                 : "#pragma fragment";
    addDiagnostic(analysis, block.keyword, Severity::Warning, "Missing " + missing + "; both are required in regular graphics shaders.");
  }
  std::optional<long long> defineValue(const std::string &text) {
    char *end = nullptr;
    long long value = std::strtoll(text.c_str(), &end, 0);
    return !text.empty() && end == text.c_str() + text.size() ? std::optional(value) : std::nullopt;
  }
  int targetOf(std::string_view text) {
    static const std::pair<std::string_view, int> kTargets[] = {{"2.0", 20}, {"2.5", 25}, {"3.0", 30}, {"3.5", 35}, {"4.0", 40}, {"4.5", 45}, {"4.6", 46}, {"gl4.1", 46}, {"5.0", 50}};
    for (auto [name, value] : kTargets) {
      if (text == name)
        return value;
    }
    return 0;
  }
  // What the compile of unit `u` defines before its code: the platform's defines, the target, the Unity version, the
  // `defines` setting and the variant's keywords. A name only an include file or Unity itself might define is not known
  // either way.
  MacroState unitState(const Analysis &a, size_t u, const AnalyzeOptions &options, const VariantChoice &variant, std::function<bool(std::string_view)> elsewhere) {
    bool program = a.kind == DocumentKind::Compute || a.isProgram(u);
    MacroState state;
    state.closed = a.kind != DocumentKind::HlslInclude;
    state.elsewhere = std::move(elsewhere);
    state.file = a.path;
    state.include = [project = UnityProject::forFile(a.path, options.editorOverride)](std::string_view name, const fs::path &from) -> std::shared_ptr<const IncludedCode> {
      auto resolved = resolveIncludeCached(project, name, from.parent_path());
      auto file = resolved ? loadCachedFile(*resolved) : nullptr;
      return file ? std::shared_ptr<const IncludedCode>(file, &file->code) : nullptr;
    };
    bool compute = a.kind == DocumentKind::Compute;
    int target = compute ? 50 : 25;
    // The program's pragmas, and those of the files it includes with #include_with_pragmas, whose keyword sets are
    // its own as much as the ones it writes out.
    std::vector<const HlslPragma *> pragmas;
    std::vector<std::shared_ptr<const CachedFile>> pragmaFiles;
    auto project = UnityProject::forFile(a.path, options.editorOverride);
    for (size_t v : a.visibleUnits(u)) {
      for (const HlslPragma &pragma : a.units[v].scan.pragmas)
        pragmas.push_back(&pragma);
      for (const HlslInclude &include : a.units[v].scan.includes) {
        auto resolved = include.withPragmas ? project->resolveInclude(include.path, a.path.parent_path()) : std::nullopt;
        if (auto file = resolved ? loadCachedFile(*resolved) : nullptr) {
          for (const HlslPragma &pragma : file->scan.pragmas)
            pragmas.push_back(&pragma);
          pragmaFiles.push_back(std::move(file));
        }
      }
    }
    // "#pragma target 4.5 KEYWORD ...": the target of the variants with any of the keywords.
    std::vector<std::pair<int, std::vector<std::string>>> keywordTargets;
    bool geometry = false, tessellation = false;
    bool unmeasuredShortcut = false;
    for (const HlslPragma *pragmaPointer : pragmas) {
      const HlslPragma &pragma = *pragmaPointer;
      if (pragma.name == "target" && !pragma.args.empty() && targetOf(pragma.args[0].text) > 0) {
        if (pragma.args.size() == 1) {
          target = targetOf(pragma.args[0].text);
        } else {
          keywordTargets.push_back({targetOf(pragma.args[0].text), {}});
          for (size_t i = 1; i < pragma.args.size(); ++i)
            keywordTargets.back().second.push_back(pragma.args[i].text);
        }
      }
      geometry = geometry || pragma.name == "geometry";
      tessellation = tessellation || pragma.name == "hull" || pragma.name == "domain";
      // A shortcut's keywords are known by name only, so a variant may have any of them unless the document or the
      // `keywords` setting says.
      if (ref::isShortcutKeywordPragma(pragma.name)) {
        auto keywords = unityShortcutKeywords(pragma.name);
        if (!keywords)
          unmeasuredShortcut = true;
        std::vector<std::string> chosen = program ? chosenShortcutKeywords(pragma, variant) : std::vector<std::string>();
        for (const std::string &keyword : keywords ? *keywords : std::vector<std::string>()) {
          if (std::ranges::find(chosen, keyword) != chosen.end())
            state.defined[keyword] = 1;
          else if (program && std::ranges::find(variant.document, "!" + keyword) != variant.document.end())
            state.undefined.insert(keyword);
          else
            state.unknown.insert(keyword);
        }
        continue;
      }
      if (!ref::isKeywordPragma(pragma.name))
        continue;
      // A program knows its variant; an include block is compiled into every program, each with its own.
      std::vector<std::string> enabled = program ? enabledKeywords(pragma, variant) : std::vector<std::string>();
      for (const PragmaArg &arg : pragma.args) {
        if (isNoKeyword(arg.text))
          continue;
        if (std::find(enabled.begin(), enabled.end(), arg.text) != enabled.end())
          state.defined[arg.text] = 1;
        else if (program)
          state.undefined.insert(arg.text);
      }
    }
    // Without the keywords a shortcut no table measured, a name the program never declares may be one of them.
    if (unmeasuredShortcut)
      state.closed = false;
    if (!program && a.kind == DocumentKind::ShaderLab) {
      for (const HlslUnit &other : a.units) {
        for (const HlslPragma &pragma : other.scan.pragmas) {
          for (const PragmaArg &arg : ref::isKeywordPragma(pragma.name) ? pragma.args : std::vector<PragmaArg>())
            state.unknown.insert(arg.text);
        }
      }
    }
    // The target Unity compiles at: the variant's keywords may raise it. With keywords the variant may or may not
    // have, `target` is the lowest it may be and `highest` the highest. A geometry, hull or domain stage changes what
    // a target gives, which the table has for each set of them.
    std::vector<std::string> on, maybe;
    for (const auto &[name, value] : state.defined)
      on.push_back(name);
    maybe = on;
    maybe.insert(maybe.end(), state.unknown.begin(), state.unknown.end());
    int highest = target;
    for (const auto &[value, keywords] : keywordTargets) {
      if (std::ranges::any_of(keywords, [&](const std::string &k) { return std::ranges::find(on, k) != on.end(); }))
        target = std::max(target, value);
      if (std::ranges::any_of(keywords, [&](const std::string &k) { return std::ranges::find(maybe, k) != maybe.end(); }))
        highest = std::max(highest, value);
    }
    target = unityRaisedTarget(project->editorVersion(), options.platform, target, on);
    highest = unityRaisedTarget(project->editorVersion(), options.platform, std::max(highest, target), maybe);
    std::string_view stageSet = program ? stageSetOf(geometry, tessellation) : std::string_view();
    // What Unity defines on the platform, as measured in Unity. Without a table that has the platform, Direct3D 11's two
    // that are certain, and definedElsewhere leaves the rest of Unity's names unknown.
    if (auto unity = unityDefines(project->editorVersion(), options.platform, program ? target : 0, compute, stageSet)) {
      for (const auto &[name, value] : unity->defined)
        state.defined[name] = defineValue(value);
      state.unknown.insert(unity->unknown.begin(), unity->unknown.end());
      state.undefined.insert(unity->undefined.begin(), unity->undefined.end());
      // What a raise the variant may or may not have would change is not known.
      auto raised = program && highest != target ? unityDefines(project->editorVersion(), options.platform, highest, compute, stageSet) : std::nullopt;
      for (const auto &[name, value] : raised ? raised->defined : DefineMap()) {
        auto ours = unity->defined.find(name);
        if (ours == unity->defined.end() || ours->second != value) {
          state.unknown.insert(name);
          state.defined.erase(name);
          state.undefined.erase(name);
        }
      }
      for (const auto &[name, value] : raised ? unity->defined : DefineMap()) {
        if (!raised->defined.contains(name)) {
          state.unknown.insert(name);
          state.defined.erase(name);
        }
      }
    } else if (options.platform == "d3d11") {
      state.defined["SHADER_API_D3D11"] = 1;
      state.defined["SHADER_API_DESKTOP"] = 1;
    }
    // An include block's target is each program's, which may raise it. A table's SHADER_TARGET wins over the pragma's:
    // Unity gives 35 for 4.0 and 45 for 5.0.
    if (!program || (highest != target && !state.defined.contains("SHADER_TARGET")))
      state.unknown.insert("SHADER_TARGET");
    else if (!state.defined.contains("SHADER_TARGET") && !state.unknown.contains("SHADER_TARGET"))
      state.defined["SHADER_TARGET"] = target;
    if (project->versionMacro() > 0)
      state.defined["UNITY_VERSION"] = project->versionMacro();
    // Unity includes these in CGPROGRAM code before the code itself.
    if (a.kind == DocumentKind::ShaderLab && a.units[u].block >= 0 && isCgBlock(a.shader.blocks[a.units[u].block].kind)) {
      for (std::string_view name : kCgImplicitIncludes)
        includeFile(name, state);
    }
    // The `defines` setting says what is defined, whatever the table says.
    for (const ShaderDefine &define : options.defines) {
      state.defined[define.name] = defineValue(define.value);
      state.unknown.erase(define.name);
      state.undefined.erase(define.name);
    }
    return state;
  }
  // Names Unity may define, which a condition can't be sure of either way where the state doesn't set them. Unity
  // defines more of the SHADER_API_, SHADER_AVAILABLE_ and SHADER_REQUIRE_ families than the few the state sets,
  // depending on the platform and target (SHADER_API_DX11 and SHADER_AVAILABLE_DERIVATIVES for Direct3D 11), so a name
  // of those families that the state doesn't set is not known either. What include files define, the walk of the #if
  // directives reads from them, and an #include of a file not found leaves every name not known.
  std::function<bool(std::string_view)> definedElsewhere() {
    return [](std::string_view name) {
      for (std::string_view prefix : {"__", "UNITY_", "SHADER_STAGE_", "SHADER_API_", "SHADER_AVAILABLE_", "SHADER_REQUIRE_"}) {
        if (name.starts_with(prefix))
          return true;
      }
      return false;
    };
  }
  // The code in both lists.
  std::vector<Span> overlap(const std::vector<Span> &x, const std::vector<Span> &y) {
    std::vector<Span> result;
    size_t i = 0, j = 0;
    while (i < x.size() && j < y.size()) {
      size_t begin = std::max(x[i].begin, y[j].begin), end = std::min(x[i].end, y[j].end);
      if (begin < end)
        result.push_back({begin, end});
      (x[i].end < y[j].end ? i : j)++;
    }
    return result;
  }
  // An include file's code that no includer compiles: worked out once for each, in the program that includes it, with
  // that program's variant and what it defines before the #include. Nothing when an includer is not a program that
  // includes it directly, in which case its conditions are not known either way.
  std::optional<std::vector<Span>> inactiveInIncluders(const Analysis &a, const AnalyzeOptions &options, std::string &names) {
    std::optional<std::vector<Span>> common;
    std::string key = pathKey(a.path);
    for (const std::shared_ptr<const Analysis> &includer : options.includers) {
      const Analysis &program = *includer;
      auto project = UnityProject::forFile(program.path, options.editorOverride);
      // The program and the unit of it whose #include brings this file in.
      std::optional<std::tuple<size_t, size_t, Span>> site;
      for (size_t u = 0; u < program.units.size() && !site; ++u) {
        if (program.isGlsl(u) || !(program.kind == DocumentKind::Compute || program.isProgram(u)))
          continue;
        for (size_t v : program.visibleUnits(u)) {
          for (const HlslInclude &include : program.units[v].scan.includes) {
            auto resolved = project->resolveInclude(include.path, program.path.parent_path());
            if (!site && resolved && pathKey(*resolved) == key)
              site = {u, v, include.span};
          }
        }
      }
      if (!site)
        return std::nullopt;
      auto [u, v, include] = *site;
      MacroState state = unitState(program, u, options, {{}, options.variant.global}, definedElsewhere());
      // What the program defines before the #include, in the blocks before it and in its own up to it.
      bool compiled = true;
      for (size_t w : program.visibleUnits(u)) {
        if (w != v) {
          inactiveRegions(program.text, program.units[w].range, state);
          continue;
        }
        std::vector<Span> before = inactiveRegions(program.text, {program.units[v].range.begin, include.begin}, state);
        compiled = before.empty() || before.back().end < include.begin;
        break;
      }
      if (!compiled)
        continue; // the variant does not include it at all, and says nothing about its code
      std::vector<Span> regions = inactiveRegions(a.text, a.units[0].range, state);
      common = common ? overlap(*common, regions) : regions;
      names += (names.empty() ? "" : ", ") + utf8(program.path.filename());
    }
    return common;
  }
  // What the walk of a unit's #if directives found, besides the code it leaves out.
  struct UnitWalk {
    std::string message; // why its inactive code is not compiled
    // What is defined at the end of its code, and of the include blocks before it, in the variant analyzed. Unset
    // for an include file worked out in the programs that include it.
    std::optional<MacroState> state;
  };
  // The code each unit's #if directives leave out of the variant analyzed, worked out with what the compile defines.
  // An include file is worked out in the programs that include it when there are any, and with what it defines
  // itself when not: a condition on anything else is then not known either way.
  std::vector<UnitWalk> findInactiveCode(Analysis &a, const AnalyzeOptions &options) {
    auto elsewhere = definedElsewhere();
    std::vector<UnitWalk> walks(a.units.size());
    for (size_t u = 0; u < a.units.size(); ++u) {
      if (a.isGlsl(u))
        continue;
      bool program = a.kind == DocumentKind::Compute || a.isProgram(u);
      HlslUnit &unit = a.units[u];
      std::string &message = walks[u].message;
      std::string includers;
      std::optional<std::vector<Span>> inIncluders;
      if (a.kind == DocumentKind::HlslInclude && !options.includers.empty())
        inIncluders = inactiveInIncluders(a, options, includers);
      if (inIncluders) {
        unit.inactive = std::move(*inIncluders);
        message = "Not compiled where it is included, in the variants checked of " + includers + ".";
      } else {
        MacroState &state = walks[u].state.emplace(unitState(a, u, options, options.variant, elsewhere));
        // The include blocks a program sees come before it, as Unity compiles them.
        std::vector<size_t> visible = a.visibleUnits(u);
        for (size_t v : visible) {
          if (v != u)
            inactiveRegions(a.text, a.units[v].range, state);
        }
        unit.inactive = inactiveRegions(a.text, unit.range, state);
        std::string variant;
        for (size_t v : visible) {
          for (const HlslPragma &pragma : a.units[v].scan.pragmas) {
            std::vector<std::string> enabled = program ? enabledKeywords(pragma, options.variant) : std::vector<std::string>();
            if (program && enabled.empty())
              enabled = chosenShortcutKeywords(pragma, options.variant);
            for (const std::string &keyword : enabled)
              variant += (variant.empty() ? "" : ", ") + keyword;
          }
        }
        message = program ? "Not compiled in the variant checked (" + (variant.empty() ? std::string("no keywords") : "keywords: " + variant) + ")."
                          : "Not compiled: an #if leaves it out.";
      }
    }
    return walks;
  }
  // Marks the declarations in the code an #if leaves out, and fades that code.
  void markInactiveCode(Analysis &a, const std::vector<UnitWalk> &walks) {
    for (size_t u = 0; u < a.units.size(); ++u) {
      if (a.isGlsl(u))
        continue;
      HlslUnit &unit = a.units[u];
      for (HlslDecl &decl : unit.scan.decls) {
        decl.active = std::none_of(unit.inactive.begin(), unit.inactive.end(), [&](Span region) {
          return decl.nameSpan.begin >= region.begin && decl.nameSpan.begin < region.end;
        });
      }
      for (Span region : unit.inactive) {
        // Up to the end of its last line, so that it ends on text rather than at the start of the line after.
        Span span = region;
        while (span.end > span.begin && (a.text[span.end - 1] == '\n' || a.text[span.end - 1] == '\r'))
          --span.end;
        if (span.empty())
          continue;
        Diagnostic diagnostic;
        diagnostic.span = span;
        diagnostic.severity = Severity::Hint;
        diagnostic.unnecessary = true;
        diagnostic.message = walks[u].message;
        a.diagnostics.push_back(std::move(diagnostic));
      }
    }
  }
  // Scans each unit again with the macros it sees before its code: those of the files it includes, then those of the
  // include blocks before it, so that a declaration written with a macro reads as what it expands to. Where the walk
  // of its #if directives settles whether a macro is defined, its definitions are the ones the variant analyzed
  // compiles: HLSLSupport.cginc defines uint as int for GLES alone. Where it doesn't, any definition stands.
  void expandIncludedMacros(Analysis &a, const AnalyzeOptions &options, const std::vector<UnitWalk> &walks) {
    for (size_t u = 0; u < a.units.size(); ++u) {
      if (a.isGlsl(u))
        continue;
      std::vector<size_t> visible = a.visibleUnits(u);
      auto included = includedMacros(includedFiles(a, visible, options.editorOverride));
      hlsl::MacroIndex blocks;
      for (size_t v : visible) {
        if (v == u)
          continue;
        for (const hlsl::Macro &macro : a.units[v].scan.macros)
          hlsl::addMacro(blocks, macro);
      }
      if (included->empty() && blocks.empty())
        continue;
      const std::optional<MacroState> &state = walks[u].state;
      auto anyDefinition = [&](std::string_view name) -> const hlsl::Macro * {
        auto file = included->find(name);
        const hlsl::Macro *fromFile = file == included->end() ? nullptr : file->second;
        auto block = blocks.find(name);
        // An include block's macro comes after the files', unless it has nothing in it and theirs has.
        if (block != blocks.end() && (!fromFile || !block->second->body.empty() || fromFile->body.empty()))
          return block->second;
        return fromFile;
      };
      auto lookup = [&](std::string_view name) -> const hlsl::Macro * {
        if (!state)
          return anyDefinition(name);
        if (auto it = state->macros.find(name); it != state->macros.end())
          return it->second.get();
        return isDefined(*state, name) == false ? nullptr : anyDefinition(name);
      };
      a.units[u].scan = scanHlsl(a.text, a.units[u].range, lookup);
    }
  }
} // namespace
std::shared_ptr<const Analysis> analyze(fs::path path, std::string text, const AnalyzeOptions &options) {
  auto analysis = std::make_shared<Analysis>();
  analysis->kind = documentKindFor(path);
  analysis->path = std::move(path);
  analysis->text = std::move(text);
  analysis->lines = LineIndex(analysis->text);
  if (analysis->kind == DocumentKind::ShaderLab) {
    analysis->shader = parseShaderLab(analysis->text);
    analysis->diagnostics = analysis->shader.diagnostics;
    for (size_t i = 0; i < analysis->shader.blocks.size(); ++i) {
      const CodeBlock &block = analysis->shader.blocks[i];
      HlslUnit unit;
      unit.range = block.content;
      unit.block = static_cast<int>(i);
      if (block.kind != BlockKind::GlslProgram)
        unit.scan = scanHlsl(analysis->text, block.content);
      analysis->units.push_back(std::move(unit));
    }
  } else {
    HlslUnit unit;
    unit.range = {0, analysis->text.size()};
    // A GLSL document is one unit so that positions inside it resolve, but nothing reads it as HLSL.
    if (analysis->kind != DocumentKind::Glsl)
      unit.scan = scanHlsl(analysis->text, unit.range);
    analysis->units.push_back(std::move(unit));
  }
  // The #if walk comes first, as what it finds defined decides how the code's macros expand.
  std::vector<UnitWalk> walks = findInactiveCode(*analysis, options);
  expandIncludedMacros(*analysis, options, walks);
  for (size_t i = 0; i < analysis->units.size(); ++i) {
    if (analysis->isGlsl(i))
      continue;
    validatePragmas(*analysis, i);
    if (analysis->kind == DocumentKind::ShaderLab && analysis->isProgram(i))
      checkProgramEntryPoints(*analysis, i);
  }
  markInactiveCode(*analysis, walks);
  return analysis;
}
namespace {
  // Blanks the "()" after every use of a zero-parameter macro, skipping comments and strings.
  void blankEmptyMacroParens(std::string &text, const std::set<std::string> &names) {
    size_t i = 0;
    while (i < text.size()) {
      char c = text[i];
      if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
        while (i < text.size() && text[i] != '\n')
          ++i;
      } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
        size_t close = text.find("*/", i + 2);
        i = close == std::string::npos ? text.size() : close + 2;
      } else if (c == '"') {
        ++i;
        while (i < text.size() && text[i] != '"' && text[i] != '\n')
          i += text[i] == '\\' ? 2 : 1;
        ++i;
      } else if (isIdentStart(c)) {
        size_t begin = i;
        while (i < text.size() && isIdentChar(text[i]))
          ++i;
        if (!names.contains(text.substr(begin, i - begin)))
          continue;
        size_t j = i;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t'))
          ++j;
        if (j >= text.size() || text[j] != '(')
          continue;
        size_t k = j + 1;
        while (k < text.size() && (text[k] == ' ' || text[k] == '\t'))
          ++k;
        if (k >= text.size() || text[k] != ')')
          continue;
        text[j] = ' ';
        text[k] = ' ';
        i = k + 1;
      } else {
        ++i;
      }
    }
  }
} // namespace
std::string rewriteForFxc(std::string_view original, bool *pragmaOnce, const std::set<std::string> *zeroParamMacros) {
  // FXC rejects a UTF-8 byte order mark; three spaces keep byte columns unchanged.
  std::string withoutBom;
  std::string_view hlsl = original;
  if (original.substr(0, 3) == "\xEF\xBB\xBF") {
    withoutBom = "   " + std::string(original.substr(3));
    hlsl = withoutBom;
  }
  std::string out;
  out.reserve(hlsl.size());
  size_t start = 0;
  while (start <= hlsl.size()) {
    size_t end = hlsl.find('\n', start);
    bool last = end == std::string_view::npos;
    if (last)
      end = hlsl.size();
    std::string_view line = hlsl.substr(start, end - start);
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
      ++i;
    bool handled = false;
    if (i < line.size() && line[i] == '#') {
      size_t j = i + 1;
      while (j < line.size() && (line[j] == ' ' || line[j] == '\t'))
        ++j;
      size_t wordBegin = j;
      while (j < line.size() && isIdentChar(line[j]))
        ++j;
      std::string_view word = line.substr(wordBegin, j - wordBegin);
      if (word == "pragma") {
        size_t k = j;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t'))
          ++k;
        size_t nameBegin = k;
        while (k < line.size() && isIdentChar(line[k]))
          ++k;
        std::string_view name = line.substr(nameBegin, k - nameBegin);
        // Unity 6000.6 reads a file again for each #include unless #pragma once is its first line, as measured with
        // tools/unity-defines; anywhere else the pragma does nothing there, so it is blanked here too.
        bool firstLine = start == 0 && i == (withoutBom.empty() ? 0 : 3);
        if (name == "once" && firstLine && pragmaOnce)
          *pragmaOnce = true;
        if (!ref::isStandardHlslPragma(name) || (name == "once" && !firstLine)) {
          if (!line.empty() && line.back() == '\r')
            out.push_back('\r');
          handled = true;
        }
      } else if (word == "include_with_pragmas" || word == "define_for_platform_compiler") {
        std::string_view replacement = word == "include_with_pragmas" ? "include" : "define";
        out.append(line.substr(0, wordBegin));
        out.append(replacement);
        out.append(word.size() - replacement.size(), ' ');
        out.append(line.substr(j));
        handled = true;
      }
    }
    if (!handled)
      out.append(line);
    if (last)
      break;
    out.push_back('\n');
    start = end + 1;
  }
  if (zeroParamMacros && !zeroParamMacros->empty())
    blankEmptyMacroParens(out, *zeroParamMacros);
  return out;
}
namespace {
  // How long what was read from disk is trusted before the file is looked at again.
  constexpr auto kFileRecheck = std::chrono::seconds(2);
  // Where an #include leads, kept for a moment: the walk of the #if directives follows hundreds of them on each edit,
  // and each would otherwise ask the file system about every place the file might be.
  std::optional<fs::path> resolveIncludeCached(const std::shared_ptr<const UnityProject> &project, std::string_view name, const fs::path &dir) {
    struct Entry {
      std::chrono::steady_clock::time_point checked;
      std::optional<fs::path> resolved;
      std::shared_ptr<const UnityProject> project; // kept, so that no other project takes its place in the key
    };
    static std::mutex mutex;
    static RecentCache<Entry> cache(8192);
    std::string key = std::to_string(reinterpret_cast<uintptr_t>(project.get())) + "\n" + pathKey(dir) + "\n" + std::string(name);
    auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard lock(mutex);
      if (auto *entry = cache.find(key); entry && now - entry->checked < kFileRecheck)
        return entry->resolved;
    }
    auto resolved = project->resolveInclude(name, dir);
    std::lock_guard lock(mutex);
    cache.put(key, {now, resolved, project});
    return resolved;
  }
} // namespace
std::vector<std::shared_ptr<const CachedFile>> followIncludes(const Analysis &a, const std::vector<size_t> &units, const fs::path &editorOverride);
std::shared_ptr<const CachedFile> loadCachedFile(const fs::path &path) {
  struct Entry {
    fs::file_time_type time;
    std::chrono::steady_clock::time_point checked;
    std::shared_ptr<const CachedFile> file;
  };
  static std::mutex mutex;
  // The include files read last: Unity's libraries and the packages' are a few thousand at most, so this keeps them
  // all, and drops files no one includes any more.
  static RecentCache<Entry> cache(4096);
  std::string key = pathKey(path);
  auto now = std::chrono::steady_clock::now();
  {
    // A file checked a moment ago is not checked again: one request reads hundreds of include files, and asking the
    // file system about each of them every time costs more than everything else the request does.
    std::lock_guard lock(mutex);
    if (auto *entry = cache.find(key); entry && now - entry->checked < kFileRecheck)
      return entry->file;
  }
  std::error_code ec;
  auto time = fs::last_write_time(path, ec);
  if (ec)
    return nullptr;
  {
    std::lock_guard lock(mutex);
    if (auto *entry = cache.find(key); entry && entry->time == time) {
      entry->checked = now;
      return entry->file;
    }
  }
  auto text = readFile(path);
  if (!text)
    return nullptr;
  auto file = std::make_shared<CachedFile>();
  file->path = path;
  file->text = std::move(*text);
  file->lines = LineIndex(file->text);
  file->scan = scanHlsl(file->text, {0, file->text.size()});
  bool once = false;
  rewriteForFxc(file->text, &once);
  file->pragmaOnce = once;
  file->code = {path, directivesOf(file->text, {0, file->text.size()}), once, {}};
  file->code.guard = includeGuard(file->code.directives);
  std::lock_guard lock(mutex);
  cache.put(key, {time, now, file});
  return file;
}
std::shared_ptr<const hlsl::MacroIndex> includedMacros(const std::vector<std::shared_ptr<const CachedFile>> &files) {
  // The index points into the files' scans, so it keeps the files.
  struct Entry {
    std::vector<std::shared_ptr<const CachedFile>> files;
    hlsl::MacroIndex index;
  };
  static std::mutex mutex;
  // A few include trees at a time: a document's code blocks usually share one, and an edit asks for it again.
  static RecentCache<std::shared_ptr<const Entry>> cache(16);
  // A cached file is replaced, not changed, when it changes on disk, so the files are known by where they are in
  // memory; the entry keeps them, so no other file can take that place meanwhile.
  std::string key;
  for (const auto &file : files)
    key += std::to_string(reinterpret_cast<uintptr_t>(file.get())) + ",";
  {
    std::lock_guard lock(mutex);
    if (auto *entry = cache.find(key))
      return {*entry, &(*entry)->index};
  }
  auto entry = std::make_shared<Entry>();
  entry->files = files;
  for (const auto &file : files) {
    for (const hlsl::Macro &macro : file->scan.macros)
      hlsl::addMacro(entry->index, macro);
  }
  std::shared_ptr<const Entry> stored = entry;
  std::lock_guard lock(mutex);
  cache.put(key, stored);
  return {stored, &stored->index};
}
std::vector<std::shared_ptr<const CachedFile>> includedFiles(const Analysis &a, const std::vector<size_t> &units, const fs::path &editorOverride) {
  auto now = std::chrono::steady_clock::now();
  auto memoKey = std::pair(units, pathKey(editorOverride));
  {
    std::lock_guard lock(a.includeMemo->mutex);
    auto it = a.includeMemo->entries.find(memoKey);
    if (it != a.includeMemo->entries.end() && now - it->second.first < kFileRecheck)
      return it->second.second;
  }
  std::vector<std::shared_ptr<const CachedFile>> files = followIncludes(a, units, editorOverride);
  std::lock_guard lock(a.includeMemo->mutex);
  a.includeMemo->entries[memoKey] = {now, files};
  return files;
}
std::vector<std::shared_ptr<const CachedFile>> followIncludes(const Analysis &a, const std::vector<size_t> &units, const fs::path &editorOverride) {
  auto project = UnityProject::forFile(a.path, editorOverride);
  std::vector<std::shared_ptr<const CachedFile>> files;
  std::set<std::string> visited;
  std::deque<std::pair<std::string, fs::path>> queue;
  for (size_t unit : units) {
    for (const HlslInclude &include : a.units[unit].scan.includes)
      queue.emplace_back(include.path, a.path.parent_path());
  }
  if (a.kind == DocumentKind::ShaderLab) {
    for (size_t unit : units) {
      if (a.units[unit].block >= 0 && isCgBlock(a.shader.blocks[a.units[unit].block].kind)) {
        for (std::string_view name : kCgImplicitIncludes)
          queue.emplace_back(std::string(name), a.path.parent_path());
        break;
      }
    }
  }
  while (!queue.empty() && files.size() < 400) {
    auto [name, dir] = queue.front();
    queue.pop_front();
    auto resolved = project->resolveInclude(name, dir);
    if (!resolved || !visited.insert(pathKey(*resolved)).second)
      continue;
    auto file = loadCachedFile(*resolved);
    if (!file)
      continue;
    for (const HlslInclude &include : file->scan.includes)
      queue.emplace_back(include.path, resolved->parent_path());
    files.push_back(std::move(file));
  }
  return files;
}
} // namespace sls
