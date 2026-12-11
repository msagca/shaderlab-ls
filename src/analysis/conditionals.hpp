#pragma once
#include <common/text.hpp>
#include <filesystem>
#include <functional>
#include <hlsl/preprocessor.hpp>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
namespace sls {
// A preprocessor directive: #if, #define, #include and the rest.
struct Directive {
  std::string name; // "ifdef"
  std::string rest; // what follows the name, on one line, without comments: "_FANCY"
  Span span;
  std::shared_ptr<const hlsl::Macro> macro; // a #define's macro, parsed once
  std::optional<long long> value; // a #define's value, when it is object-like and a number
};
// The directives of text[range], in order.
std::vector<Directive> directivesOf(std::string_view text, Span range);
// A file an #include brings in, as the walk of the #if directives reads it.
struct IncludedCode {
  std::filesystem::path path;
  std::vector<Directive> directives;
  bool once = false; // #pragma once on its first line, which Unity reads it only once with
  // The name of its include guard: #ifndef X and #define X first, and the #endif of that #ifndef last.
  std::string guard;
};
// The include guard of code with these directives: see IncludedCode::guard. Empty when it has none.
std::string includeGuard(const std::vector<Directive> &directives);
// What the preprocessor is known to have defined at some point in the code. Everything here is three-valued: a
// name is defined, not defined, or not known to be either, and a condition that depends on what is not known is
// neither true nor false. Code is only ever called inactive when its condition is false for certain.
struct MacroState {
  std::map<std::string, std::optional<long long>, std::less<>> defined; // with its value, when it is a number
  std::set<std::string, std::less<>> undefined;
  std::set<std::string, std::less<>> unknown; // defined or #undef'd in code that may or may not be compiled
  // The definitions of the names in `defined` that a #define in code compiled for certain gave, which a condition
  // expands: #if AT_LEAST(MY_LEVEL, 10) once AT_LEAST and MY_LEVEL are known.
  // Keyed by the macro's own name, which the value keeps.
  std::unordered_map<std::string_view, std::shared_ptr<const hlsl::Macro>> macros;
  // Whether a name in none of the three is not defined (true) or not known (false): a program sees all its code
  // and knows what it defines, an include file is compiled with what its includer defined first.
  bool closed = true;
  // Names that may be defined where this state can't see: in an include file, or by Unity itself.
  std::function<bool(std::string_view)> elsewhere;
  // The file an #include written in `from` names, or nothing when none is found. Unset, includes are not followed,
  // and what they define is left to `elsewhere`.
  std::function<std::shared_ptr<const IncludedCode>(std::string_view name, const std::filesystem::path &from)> include;
  std::filesystem::path file; // the file whose code is walked, which its #includes are found from
  // An #include in code that may be compiled named a file not found, or the walk gave up on one: any name not known
  // may be defined there.
  bool open = false;
  std::set<std::string, std::less<>> once; // the files read that have #pragma once on their first line
  size_t includeBudget = 4000; // #includes the walk may still read, so that a tree that never ends can't hang it
};
// Walks the conditional directives of text[range] as the preprocessor would, keeping `state` up to date with the
// #define and #undef of the code it compiles and of the files its #includes bring in, and returns the code a false
// condition leaves out: from the line after the directive that turns it off to the start of the one that turns it
// back on.
std::vector<Span> inactiveRegions(std::string_view text, Span range, MacroState &state);
// Whether `name` is defined where `state` has got to: nullopt when that is not known.
std::optional<bool> isDefined(const MacroState &state, std::string_view name);
// Reads the file `#include "name"` brings in at the start of the code, as Unity's implicit includes are.
void includeFile(std::string_view name, MacroState &state);
// The value of a #if expression with what `state` knows: nothing when it depends on what is not known, or can't be
// parsed. The macros whose definitions `state` has are expanded; a call to any other function-like macro is not
// known.
std::optional<long long> evaluateExpression(std::string_view expression, const MacroState &state);
// A condition code is compiled under: `condition` is a #if expression (#ifdef X is "defined(X)"), and `holds` whether
// it is true there or false, as the conditions of the branches before an #else are.
struct Guard {
  std::string condition;
  bool holds = true;
};
// The conditions of the #if blocks around `offset` in text[range], outermost first. An include guard is left out.
std::vector<Guard> guardsAt(std::string_view text, Span range, size_t offset);
// How code under `guards` fares wherever code under `assumed` is compiled: ruled out by it, or else how many of its
// conditions it leaves unsettled - none when it is compiled there for certain.
struct GuardFit {
  bool excluded = false;
  int unsettled = 0;
};
GuardFit guardFit(const std::vector<Guard> &guards, const std::vector<Guard> &assumed);
} // namespace sls
