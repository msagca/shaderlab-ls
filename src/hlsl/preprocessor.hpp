#pragma once
#include <common/text.hpp>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
namespace sls::hlsl {
// A macro as a #define declares it.
struct Macro {
  std::string name;
  bool functionLike = false; // NAME(...) rather than NAME
  std::vector<std::string> parameters; // __VA_ARGS__ last for "..."
  std::string body; // the replacement, on one line, without comments
};
// The macro of a #define, from the text after "define": "NAME(a, b) body". Nullopt without a name. A macro is
// function-like only where '(' follows its name with no space between, as in C.
std::optional<Macro> parseDefine(std::string_view rest);
// The macros known at some point in the code, by name.
using MacroTable = std::map<std::string, Macro, std::less<>>;
// Macros by name, pointing at definitions kept elsewhere: for the many an include tree defines, which copying would cost
// more than reading them.
using MacroIndex = std::unordered_map<std::string_view, const Macro *>;
// Adds `macro` to `index`. Every branch of an #if is read, so a definition with nothing in it doesn't replace one with
// something: of `#if A #define M float3 #else #define M #endif`, M stays a type.
void addMacro(MacroIndex &index, const Macro &macro);
// A token of code after its macros are expanded.
struct ExpandedToken {
  enum Kind { Ident,
    Number,
    String,
    Punct } kind;
  std::string_view text; // in the source, or in the expander that made the token
  // Where it is in the source: its own span for a token of the source, the span of the outermost macro use that
  // produced it for one of a macro's body. An argument keeps the span it has where it is written.
  Span origin;
  bool expanded = false; // it comes from a macro's body, so `text` is not what the source has at `origin`
};
// Expands macros token by token, as the C preprocessor does: a function-like macro's arguments are expanded before
// they are put in its body, except next to # and ##, and the result is read again, with no macro expanded inside its
// own expansion. A call to a function-like macro that never closes is left as it is.
class MacroExpander {
public:
  using Lookup = std::function<const Macro *(std::string_view)>;
  // `condition`: the tokens are an #if expression, where the name after `defined` is not expanded.
  explicit MacroExpander(Lookup lookup, bool condition = false);
  std::vector<ExpandedToken> expand(const std::vector<ExpandedToken> &tokens);
  // The tokens of `text`, all with `origin`.
  std::vector<ExpandedToken> tokenize(std::string_view text, Span origin, bool expanded);
private:
  struct Work {
    ExpandedToken token;
    std::vector<std::string_view> hidden; // macros not to expand in it: the ones it comes from
  };
  std::vector<ExpandedToken> run(std::deque<Work> work, int depth);
  std::string_view keep(std::string text);
  Lookup lookup_;
  bool condition_;
  size_t budget_ = 200000; // tokens it may still produce, so a macro that grows without end can't hang it
  std::deque<std::string> arena_; // the text of tokens it made
};
} // namespace sls::hlsl
