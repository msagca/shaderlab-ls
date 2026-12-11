#include <algorithm>
#include <cctype>
#include <common/util.hpp>
#include <hlsl/preprocessor.hpp>
namespace sls::hlsl {
namespace {
  bool isPunct(const ExpandedToken &token, std::string_view text) {
    return token.kind == ExpandedToken::Punct && token.text == text;
  }
  constexpr int kMaxDepth = 64;
} // namespace
void addMacro(MacroIndex &index, const Macro &macro) {
  auto [it, added] = index.try_emplace(macro.name, &macro);
  if (!added && (!macro.body.empty() || it->second->body.empty()))
    it->second = &macro;
}
std::optional<Macro> parseDefine(std::string_view rest) {
  size_t i = 0;
  while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t'))
    ++i;
  size_t nameBegin = i;
  while (i < rest.size() && isIdentChar(rest[i]))
    ++i;
  if (i == nameBegin || !isIdentStart(rest[nameBegin]))
    return std::nullopt;
  Macro macro;
  macro.name = std::string(rest.substr(nameBegin, i - nameBegin));
  if (i < rest.size() && rest[i] == '(') {
    macro.functionLike = true;
    size_t close = rest.find(')', i);
    if (close == std::string_view::npos)
      return std::nullopt;
    std::string_view list = rest.substr(i + 1, close - i - 1);
    size_t start = 0;
    while (start <= list.size()) {
      size_t comma = list.find(',', start);
      std::string_view parameter = trim(list.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
      if (parameter == "...")
        macro.parameters.push_back("__VA_ARGS__");
      else if (parameter.ends_with("..."))
        macro.parameters.push_back(std::string(trim(parameter.substr(0, parameter.size() - 3))));
      else if (!parameter.empty())
        macro.parameters.push_back(std::string(parameter));
      if (comma == std::string_view::npos)
        break;
      start = comma + 1;
    }
    i = close + 1;
  }
  macro.body = std::string(trim(rest.substr(i)));
  return macro;
}
MacroExpander::MacroExpander(Lookup lookup, bool condition)
  : lookup_(std::move(lookup)), condition_(condition) {}
std::string_view MacroExpander::keep(std::string text) {
  arena_.push_back(std::move(text));
  return arena_.back();
}
std::vector<ExpandedToken> MacroExpander::tokenize(std::string_view source, Span origin, bool expanded) {
  std::string_view text = keep(std::string(source));
  std::vector<ExpandedToken> tokens;
  size_t i = 0;
  while (i < text.size()) {
    char c = text[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    size_t begin = i;
    ExpandedToken::Kind kind = ExpandedToken::Punct;
    if (isIdentStart(c)) {
      kind = ExpandedToken::Ident;
      while (i < text.size() && isIdentChar(text[i]))
        ++i;
    } else if (std::isdigit(static_cast<unsigned char>(c)) || (c == '.' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1])))) {
      kind = ExpandedToken::Number;
      while (i < text.size() && (isIdentChar(text[i]) || text[i] == '.' ||
                                  ((text[i] == '+' || text[i] == '-') && (text[i - 1] == 'e' || text[i - 1] == 'E') && !text.substr(begin).starts_with("0x"))))
        ++i;
    } else if (c == '"' || c == '\'') {
      kind = ExpandedToken::String;
      ++i;
      while (i < text.size() && text[i] != c) {
        if (text[i] == '\\')
          ++i;
        ++i;
      }
      i = std::min(i + 1, text.size());
    } else if (c == '#' && i + 1 < text.size() && text[i + 1] == '#') {
      i += 2;
    } else {
      ++i;
    }
    tokens.push_back({kind, text.substr(begin, i - begin), origin, expanded});
  }
  return tokens;
}
std::vector<ExpandedToken> MacroExpander::expand(const std::vector<ExpandedToken> &tokens) {
  std::deque<Work> work;
  for (const ExpandedToken &token : tokens)
    work.push_back({token, {}});
  return run(std::move(work), 0);
}
std::vector<ExpandedToken> MacroExpander::run(std::deque<Work> work, int depth) {
  std::vector<ExpandedToken> out;
  auto take = [&] {
    Work front = std::move(work.front());
    work.pop_front();
    return front;
  };
  while (!work.empty()) {
    Work current = take();
    const ExpandedToken &token = current.token;
    if (condition_ && token.kind == ExpandedToken::Ident && token.text == "defined") {
      // The name `defined` tests is not expanded: defined(X) asks about X itself.
      out.push_back(token);
      bool parenthesized = !work.empty() && isPunct(work.front().token, "(");
      if (parenthesized)
        out.push_back(take().token);
      if (!work.empty() && work.front().token.kind == ExpandedToken::Ident)
        out.push_back(take().token);
      if (parenthesized && !work.empty() && isPunct(work.front().token, ")"))
        out.push_back(take().token);
      continue;
    }
    const Macro *macro = token.kind == ExpandedToken::Ident && depth < kMaxDepth && budget_ > 0 ? lookup_(token.text) : nullptr;
    if (!macro || std::find(current.hidden.begin(), current.hidden.end(), macro->name) != current.hidden.end()) {
      out.push_back(token);
      continue;
    }
    const std::vector<std::string> &parameters = macro->parameters;
    bool variadic = !parameters.empty() && parameters.back() == "__VA_ARGS__";
    Span origin = token.origin;
    std::vector<std::vector<Work>> arguments;
    if (macro->functionLike) {
      // NAME without '(' after it is not a call; nor is one whose ')' never comes.
      if (work.empty() || !isPunct(work.front().token, "(")) {
        out.push_back(token);
        continue;
      }
      int nesting = 0;
      std::optional<size_t> close;
      arguments.emplace_back();
      for (size_t k = 0; k < work.size(); ++k) {
        const ExpandedToken &t = work[k].token;
        if (isPunct(t, "(") && nesting++ == 0)
          continue;
        if (isPunct(t, ")") && --nesting == 0) {
          close = k;
          break;
        }
        if (isPunct(t, ",") && nesting == 1 && !(variadic && arguments.size() >= parameters.size())) {
          arguments.emplace_back();
          continue;
        }
        arguments.back().push_back(work[k]);
      }
      if (!close) {
        out.push_back(token);
        continue;
      }
      if (!token.expanded && !work[*close].token.expanded)
        origin = {token.origin.begin, work[*close].token.origin.end};
      work.erase(work.begin(), work.begin() + static_cast<std::ptrdiff_t>(*close + 1));
      if (arguments.size() == 1 && arguments[0].empty() && parameters.empty())
        arguments.clear();
    }
    std::vector<std::string_view> hidden = current.hidden;
    hidden.push_back(macro->name);
    auto parameterOf = [&](const ExpandedToken &t) -> std::optional<size_t> {
      if (!macro->functionLike || t.kind != ExpandedToken::Ident)
        return std::nullopt;
      auto it = std::find(parameters.begin(), parameters.end(), t.text);
      return it == parameters.end() ? std::nullopt : std::optional(static_cast<size_t>(it - parameters.begin()));
    };
    auto raw = [&](size_t p) { return p < arguments.size() ? arguments[p] : std::vector<Work>(); };
    std::vector<ExpandedToken> body = tokenize(macro->body, origin, true);
    // The body with each parameter replaced: by its argument as written next to # or ##, and by its argument
    // expanded elsewhere. A "##" stays in as a marker for the pasting after.
    std::vector<Work> replaced;
    std::vector<bool> paste;
    for (size_t j = 0; j < body.size(); ++j) {
      const ExpandedToken &b = body[j];
      if (isPunct(b, "#") && macro->functionLike && j + 1 < body.size() && parameterOf(body[j + 1])) {
        std::string text = "\"";
        for (const Work &part : raw(*parameterOf(body[j + 1])))
          text += (text.size() > 1 ? " " : "") + std::string(part.token.text);
        replaced.push_back({{ExpandedToken::String, keep(text + "\""), origin, true}, hidden});
        paste.push_back(false);
        ++j;
        continue;
      }
      if (isPunct(b, "##")) {
        replaced.push_back({b, hidden});
        paste.push_back(true);
        continue;
      }
      if (auto p = parameterOf(b)) {
        bool pasted = (j > 0 && isPunct(body[j - 1], "##")) || (j + 1 < body.size() && isPunct(body[j + 1], "##"));
        std::vector<Work> argument = raw(*p);
        if (!pasted) {
          std::deque<Work> inner(argument.begin(), argument.end());
          argument.clear();
          for (ExpandedToken &t : run(std::move(inner), depth + 1))
            argument.push_back({t, current.hidden});
        }
        for (Work &part : argument) {
          replaced.push_back(std::move(part));
          paste.push_back(false);
        }
        continue;
      }
      replaced.push_back({b, hidden});
      paste.push_back(false);
    }
    // Pasting: the tokens on either side of a ## make one, where their text together is one token.
    std::vector<Work> result;
    for (size_t j = 0; j < replaced.size(); ++j) {
      if (!paste[j])
        result.push_back(std::move(replaced[j]));
      else if (!result.empty() && j + 1 < replaced.size() && !paste[j + 1]) {
        std::string joined = std::string(result.back().token.text) + std::string(replaced[j + 1].token.text);
        std::vector<ExpandedToken> made = tokenize(joined, origin, true);
        if (made.size() == 1) {
          result.back().token = made[0];
        } else {
          result.push_back(std::move(replaced[j + 1]));
        }
        ++j;
      }
    }
    for (Work &part : result) {
      for (std::string_view name : hidden) {
        if (std::find(part.hidden.begin(), part.hidden.end(), name) == part.hidden.end())
          part.hidden.push_back(name);
      }
    }
    budget_ = result.size() > budget_ ? 0 : budget_ - result.size();
    work.insert(work.begin(), std::make_move_iterator(result.begin()), std::make_move_iterator(result.end()));
  }
  return out;
}
} // namespace sls::hlsl
