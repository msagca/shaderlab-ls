#include <algorithm>
#include <analysis/conditionals.hpp>
#include <cctype>
#include <common/util.hpp>
#include <deque>
#include <hlsl/builtins.hpp>
#include <hlsl/lexer.hpp>
#include <hlsl/scopes.hpp>
#include <hlsl/types.hpp>
#include <lsp/features.hpp>
#include <map>
#include <numeric>
#include <set>
#include <shaderlab/lexer.hpp>
#include <shaderlab/reference.hpp>
#include <tuple>
#include <unity/project.hpp>
#include <unordered_map>
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace sls {
namespace {
  // LSP CompletionItemKind
  enum ItemKind {
    kItemMethod = 2,
    kItemFunction = 3,
    kItemField = 5,
    kItemVariable = 6,
    kItemClass = 7,
    kItemModule = 9,
    kItemProperty = 10,
    kItemValue = 12,
    kItemKeyword = 14,
    kItemSnippet = 15,
    kItemConstant = 21,
    kItemStruct = 22,
  };
  // LSP SymbolKind
  enum SymbolKind {
    kSymModule = 2,
    kSymNamespace = 3,
    kSymPackage = 4,
    kSymClass = 5,
    kSymMethod = 6,
    kSymProperty = 7,
    kSymField = 8,
    kSymFunction = 12,
    kSymVariable = 13,
    kSymConstant = 14,
    kSymObject = 19,
    kSymStruct = 23,
  };
  json markdown(std::string value) {
    return {{"kind", "markdown"}, {"value", std::move(value)}};
  }
  std::string entryMarkdown(const ref::Entry &entry, std::string_view language = "shaderlab") {
    std::string text = "```" + std::string(language) + "\n" + std::string(entry.detail) + "\n```";
    if (!entry.doc.empty())
      text += "\n\n" + std::string(entry.doc);
    return text;
  }
  std::string valueMarkdown(const ref::Entry &entry) {
    return "**" + std::string(entry.name) + "** (" + std::string(entry.detail) + ")\n\n" + std::string(entry.doc);
  }
  std::string typeMarkdown(const hlsl::TypeDoc &type) {
    return "```hlsl\n" + type.detail + "\n```\n\n" + type.doc;
  }
  std::string spanText(const Analysis &a, Span span) {
    return a.text.substr(span.begin, span.end - span.begin);
  }
  // The nearest character before `begin` on the same line that is not a space or tab; '\n' at the start of a line.
  char charBefore(std::string_view text, size_t begin) {
    while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t'))
      --begin;
    return begin > 0 && text[begin - 1] != '\r' ? text[begin - 1] : '\n';
  }
  std::string propertyMarkdown(const Analysis &a, const MaterialProperty &property) {
    return "```shaderlab\n" + spanText(a, property.span) + "\n```\n\nMaterial property (" + property.type + ")";
  }
  Span wordAt(std::string_view text, size_t offset) {
    size_t begin = std::min(offset, text.size());
    size_t end = begin;
    while (begin > 0 && isIdentChar(text[begin - 1]))
      --begin;
    while (end < text.size() && isIdentChar(text[end]))
      ++end;
    return {begin, end};
  }
  bool inside(Span span, size_t offset) {
    return offset >= span.begin && offset <= span.end && !span.empty();
  }
  json location(const fs::path &path, std::string_view text, const LineIndex &lines, Span span, Encoding encoding) {
    return {{"uri", pathToUri(path)}, {"range", toRange(text, lines, span, encoding)}};
  }
  // ---- declarations across units and includes --------------------------------
  struct ExternalDecl {
    std::shared_ptr<const CachedFile> file;
    const HlslDecl *decl;
  };
  std::vector<std::shared_ptr<const CachedFile>> includedFiles(const Analysis &a, const std::vector<size_t> &units, const FeatureContext &context) {
    std::vector<std::shared_ptr<const CachedFile>> files = sls::includedFiles(a, units, context.editorOverride);
    files.insert(files.end(), context.outer.begin(), context.outer.end());
    return files;
  }
  int declPriority(DeclKind kind) {
    switch (kind) {
    case DeclKind::Function:
      return 0;
    case DeclKind::Struct:
      return 1;
    case DeclKind::CBuffer:
      return 2;
    case DeclKind::Variable:
      return 3;
    case DeclKind::Macro:
      return 4;
    case DeclKind::Field:
      return 5;
    }
    return 6;
  }
  // The #if conditions around a use in `unit`, which pick among the declarations of a name in different branches.
  std::vector<Guard> guardsAround(const Analysis &a, size_t unit, size_t offset) {
    return guardsAt(a.text, a.units[unit].range, offset);
  }
  // A declaration a use can see: one whose #if the use's own conditions don't rule out, and one they guarantee before
  // one they leave unsettled; then one in code the variant compiles before one an #if leaves out; then the fewer
  // conditions left unsettled the better; then by kind.
  using DeclRank = std::tuple<bool, bool, bool, int, int>;
  DeclRank declRank(const HlslDecl &decl, std::string_view text, Span range, const std::vector<Guard> &use) {
    GuardFit fit = guardFit(guardsAt(text, range, decl.nameSpan.begin), use);
    return {fit.excluded, fit.unsettled > 0, !decl.active, fit.unsettled, declPriority(decl.kind)};
  }
  const HlslDecl *bestDecl(const Analysis &a, size_t unit, const std::vector<const HlslDecl *> &candidates, const std::vector<Guard> &use) {
    const HlslDecl *best = nullptr;
    DeclRank bestRank;
    for (const HlslDecl *decl : candidates) {
      DeclRank rank = declRank(*decl, a.text, a.units[unit].range, use);
      if (!best || rank < bestRank)
        best = decl, bestRank = rank;
    }
    return best;
  }
  const HlslDecl *findLocalDecl(const Analysis &a, const std::vector<size_t> &units, std::string_view name, const std::vector<Guard> &use) {
    const HlslDecl *best = nullptr;
    DeclRank bestRank;
    for (size_t unit : units) {
      for (const HlslDecl &decl : a.units[unit].scan.decls) {
        if (decl.name != name)
          continue;
        DeclRank rank = declRank(decl, a.text, a.units[unit].range, use);
        if (!best || rank < bestRank)
          best = &decl, bestRank = rank;
      }
    }
    return best;
  }
  std::optional<ExternalDecl> findExternalDecl(const std::vector<std::shared_ptr<const CachedFile>> &files, std::string_view name, const std::vector<Guard> &use = {}) {
    std::optional<ExternalDecl> best;
    DeclRank bestRank;
    for (const auto &file : files) {
      for (const HlslDecl &decl : file->scan.decls) {
        if (decl.name != name || decl.kind == DeclKind::Field)
          continue;
        DeclRank rank = declRank(decl, file->text, {0, file->text.size()}, use);
        if (!best || rank < bestRank)
          best = ExternalDecl{file, &decl}, bestRank = rank;
      }
    }
    return best;
  }
  int itemKindFor(DeclKind kind) {
    switch (kind) {
    case DeclKind::Function:
      return kItemFunction;
    case DeclKind::Struct:
      return kItemStruct;
    case DeclKind::CBuffer:
      return kItemModule;
    case DeclKind::Variable:
      return kItemVariable;
    case DeclKind::Field:
      return kItemField;
    case DeclKind::Macro:
      return kItemConstant;
    }
    return kItemVariable;
  }
  std::string declMarkdown(const HlslDecl &decl, std::string_view where = {}) {
    std::string text = "```hlsl\n" + decl.detail + "\n```";
    if (!decl.doc.empty())
      text += "\n\n" + decl.doc;
    if (!decl.container.empty())
      text += "\n\nIn `" + decl.container + "`";
    if (!where.empty())
      text += "\n\nDefined in `" + std::string(where) + "`";
    return text;
  }
  // ---- completion helpers ------------------------------------------------------
  class Items {
  public:
    explicit Items(const FeatureContext &context)
      : context_(context) {}
    void add(std::string label, int kind, std::string detail = {}, std::string documentation = {}, std::string insertText = {}, bool snippet = false) {
      if (!labels_.insert(label).second)
        return;
      json item{{"label", label}, {"kind", kind}};
      if (!detail.empty())
        item["detail"] = std::move(detail);
      if (!documentation.empty())
        item["documentation"] = markdown(std::move(documentation));
      if (!insertText.empty()) {
        if (snippet && !context_.snippets)
          return addPlain(std::move(item), insertText);
        item["insertText"] = std::move(insertText);
        if (snippet)
          item["insertTextFormat"] = 2;
      }
      items_.push_back(std::move(item));
    }
    void addEntries(std::span<const ref::Entry> table, int kind, bool useSnippets = true) {
      for (const ref::Entry &entry : table) {
        bool snippet = useSnippets && !entry.snippet.empty();
        add(std::string(entry.name), kind, std::string(entry.detail), entryMarkdown(entry), snippet ? std::string(entry.snippet) : std::string(), snippet);
      }
    }
    void addValues(std::span<const ref::Entry> table, int kind = kItemValue, std::string_view quote = {}) {
      for (const ref::Entry &entry : table) {
        std::string insert = quote.empty() ? std::string() : std::string(quote) + std::string(entry.name) + std::string(quote);
        add(std::string(entry.name), kind, std::string(entry.detail), valueMarkdown(entry), insert);
      }
    }
    json result() {
      return {{"isIncomplete", false}, {"items", std::move(items_)}};
    }
  private:
    void addPlain(json item, const std::string &snippetText) {
      // Strip ${n:placeholder} / $n markers for clients without snippet support.
      std::string plain;
      for (size_t i = 0; i < snippetText.size(); ++i) {
        if (snippetText[i] == '$' && i + 1 < snippetText.size()) {
          if (snippetText[i + 1] == '{') {
            size_t colon = snippetText.find(':', i);
            size_t close = snippetText.find('}', i);
            if (colon != std::string::npos && close != std::string::npos && colon < close)
              plain += snippetText.substr(colon + 1, close - colon - 1);
            i = close == std::string::npos ? snippetText.size() : close;
            continue;
          }
          if (std::isdigit(static_cast<unsigned char>(snippetText[i + 1]))) {
            ++i;
            continue;
          }
        }
        plain.push_back(snippetText[i]);
      }
      item["insertText"] = plain;
      items_.push_back(std::move(item));
    }
    const FeatureContext &context_;
    std::set<std::string> labels_;
    json items_ = json::array();
  };
  void addDecl(Items &items, const HlslDecl &decl, std::string_view where = {}) {
    if (decl.kind == DeclKind::Field)
      return;
    items.add(decl.name, itemKindFor(decl.kind), decl.detail, declMarkdown(decl, where));
  }
  void addFunctions(Items &items, const Analysis &a, const std::vector<size_t> &units, const FeatureContext &context) {
    for (size_t unit : units) {
      for (const HlslDecl &decl : a.units[unit].scan.decls) {
        if (decl.kind == DeclKind::Function)
          addDecl(items, decl);
      }
    }
    for (const auto &file : includedFiles(a, units, context)) {
      for (const HlslDecl &decl : file->scan.decls) {
        if (decl.kind == DeclKind::Function)
          addDecl(items, decl, utf8(file->path.filename()));
      }
    }
  }
  // ---- expression types, for members after '.' --------------------------------
  // Enough of HLSL's types to say what follows a '.': the declared type of a parameter, local, global or field,
  // read from its declaration, and what indexing, a swizzle or a method call makes of it. Lexical like the rest:
  // a type hidden behind a macro other than Unity's texture macros is not seen through.
  struct CodeToken {
    enum Kind { Ident,
      Number,
      String,
      Punct } kind;
    Span span;
  };
  // The tokens of text[range], without comments and directive lines.
  std::vector<CodeToken> codeTokens(std::string_view text, Span range) {
    std::vector<CodeToken> result;
    for (const HlslToken &token : lexHlsl(text, range)) {
      switch (token.kind) {
      case HlslTok::Ident:
        result.push_back({CodeToken::Ident, token.span});
        break;
      case HlslTok::Number:
        result.push_back({CodeToken::Number, token.span});
        break;
      case HlslTok::String:
        result.push_back({CodeToken::String, token.span});
        break;
      case HlslTok::Punct:
        result.push_back({CodeToken::Punct, token.span});
        break;
      default:
        break;
      }
    }
    return result;
  }
  using hlsl::TypeRef;
  // Unity's texture declaration macros, TEXTURE2D(_BaseMap) and the like, as the type they declare.
  std::string canonicalType(std::string_view name) {
    bool upper = !name.empty() && std::none_of(name.begin(), name.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)); });
    if (!upper)
      return std::string(name);
    auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    std::string prefix = has("RW_") ? "RW" : "";
    bool array = has("ARRAY");
    if (has("TEXTURECUBE") || has("TEXCUBE"))
      return prefix + (array ? "TextureCubeArray" : "TextureCube");
    if (has("TEXTURE3D") || has("TEX3D"))
      return prefix + "Texture3D";
    if (has("TEXTURE2D") || has("TEX2D"))
      return prefix + (array ? "Texture2DArray" : "Texture2D");
    return std::string(name);
  }
  class TypeReader {
  public:
    TypeReader(std::string_view text, const std::vector<CodeToken> &tokens)
      : text_(text), tokens_(tokens) {}
    std::string_view str(size_t i) const {
      return text_.substr(tokens_[i].span.begin, tokens_[i].span.end - tokens_[i].span.begin);
    }
    bool punct(size_t i, char c) const {
      return i < tokens_.size() && tokens_[i].kind == CodeToken::Punct && text_[tokens_[i].span.begin] == c;
    }
    // The type declared before the name at tokens[k]: `float4 color`, `StructuredBuffer<Foo> buffer`, the `b` of
    // `float a, b`, or Unity's `TEXTURE2D(_BaseMap)`.
    std::optional<TypeRef> before(size_t k) const {
      if (k == 0)
        return std::nullopt;
      size_t p = k - 1;
      if (punct(p, ',')) {
        // Back to the start of the declaration, past the names declared before this one.
        int depth = 0;
        while (p > 0) {
          --p;
          if (punct(p, ')') || punct(p, ']') || punct(p, '>'))
            ++depth;
          if (punct(p, '(') || punct(p, '[') || punct(p, '<')) {
            if (depth == 0)
              break;
            --depth;
          }
          if (depth == 0 && (punct(p, ';') || punct(p, '{') || punct(p, '}')))
            break;
        }
        size_t first = tokens_[p].kind == CodeToken::Ident && p == 0 ? 0 : p + 1;
        while (first < k && tokens_[first].kind == CodeToken::Ident && hlsl::findKeyword(str(first)))
          ++first;
        // A type is followed by the first name it declares, or by its template argument: in a call's arguments,
        // `lerp(v, v, s)`, the first `v` is no type.
        bool declares = first + 1 < k && (tokens_[first + 1].kind == CodeToken::Ident || punct(first + 1, '<'));
        return first < k && tokens_[first].kind == CodeToken::Ident && declares ? at(first) : std::nullopt;
      }
      if (punct(p, '>')) {
        int depth = 0;
        for (size_t q = p + 1; q-- > 0;) {
          if (punct(q, '>'))
            ++depth;
          if (punct(q, '<') && --depth == 0)
            return q > 0 && tokens_[q - 1].kind == CodeToken::Ident ? at(q - 1) : std::nullopt;
        }
        return std::nullopt;
      }
      if (tokens_[p].kind == CodeToken::Ident)
        return hlsl::findKeyword(str(p)) ? std::nullopt : at(p);
      if (punct(p, '(') && p > 0 && tokens_[p - 1].kind == CodeToken::Ident && punct(k + 1, ')')) {
        std::string macro = canonicalType(str(p - 1));
        if (macro != str(p - 1))
          return TypeRef{macro, {}};
      }
      return std::nullopt;
    }
    // The type named at tokens[i], with its template argument if one follows.
    std::optional<TypeRef> at(size_t i) const {
      TypeRef type{canonicalType(str(i)), {}};
      if (punct(i + 1, '<')) {
        size_t j = i + 2;
        while (j < tokens_.size() && !punct(j, ',') && !punct(j, '>'))
          ++j;
        if (j > i + 2)
          type.element = std::string(text_.substr(tokens_[i + 2].span.begin, tokens_[j - 1].span.end - tokens_[i + 2].span.begin));
      }
      return type;
    }
  private:
    std::string_view text_;
    const std::vector<CodeToken> &tokens_;
  };
  // The type a declaration's text gives `name`: "float4 _Color", "TEXTURE2D(_BaseMap)", "Varyings vert(...)".
  std::optional<TypeRef> typeInDetail(std::string_view detail, std::string_view name) {
    std::vector<CodeToken> tokens = codeTokens(detail, {0, detail.size()});
    TypeReader reader(detail, tokens);
    for (size_t k = 0; k < tokens.size(); ++k) {
      if (tokens[k].kind == CodeToken::Ident && reader.str(k) == name)
        return reader.before(k);
    }
    return std::nullopt;
  }
  // A '.' and what comes before it: `input.uv`, `_Lights[i].color`, `GetData().position`.
  struct Segment {
    std::string name;
    int indexes = 0; // [i] after it
    bool call = false; // (...) after it
  };
  std::optional<std::vector<Segment>> chainBefore(std::string_view text, size_t dot, size_t floor) {
    std::vector<Segment> chain;
    auto skipSpaces = [&](size_t p) {
      while (p > floor && (text[p - 1] == ' ' || text[p - 1] == '\t'))
        --p;
      return p;
    };
    // The '(' or '[' that the ')' or ']' just before `p` closes.
    auto opening = [&](size_t p, char open, char close) -> std::optional<size_t> {
      int depth = 0;
      while (p > floor) {
        --p;
        if (text[p] == close)
          ++depth;
        if (text[p] == open && --depth == 0)
          return p;
        if (text[p] == ';' || text[p] == '{' || text[p] == '}')
          return std::nullopt;
      }
      return std::nullopt;
    };
    size_t pos = dot;
    while (true) {
      Segment segment;
      size_t p = skipSpaces(pos);
      while (p > floor && text[p - 1] == ']') {
        auto open = opening(p, '[', ']');
        if (!open)
          return std::nullopt;
        ++segment.indexes;
        p = skipSpaces(*open);
      }
      if (p > floor && text[p - 1] == ')') {
        auto open = opening(p, '(', ')');
        if (!open)
          return std::nullopt;
        segment.call = true;
        p = skipSpaces(*open);
      }
      size_t end = p;
      while (p > floor && isIdentChar(text[p - 1]))
        --p;
      if (p == end || std::isdigit(static_cast<unsigned char>(text[p])))
        return std::nullopt;
      segment.name = std::string(text.substr(p, end - p));
      chain.insert(chain.begin(), std::move(segment));
      size_t q = skipSpaces(p);
      if (q <= floor || text[q - 1] != '.')
        return chain;
      pos = q - 1;
    }
  }
  struct FoundDecl {
    const HlslDecl *decl;
    std::shared_ptr<const CachedFile> file; // null for a declaration in the document itself
    std::string where() const {
      return file ? displayPath(file->path) : std::string();
    }
  };
  class TypeResolver {
  public:
    TypeResolver(const Analysis &a, size_t unit, const FeatureContext &context)
      : a_(a), unit_(unit), units_(a.visibleUnits(unit)), files_(includedFiles(a, units_, context)) {}
    // The declaration of `name` among `kinds`, in this document before its includes.
    std::optional<FoundDecl> find(std::string_view name, std::initializer_list<DeclKind> kinds, std::string_view container = {}) const {
      auto matches = [&](const HlslDecl &decl) {
        return decl.name == name && std::find(kinds.begin(), kinds.end(), decl.kind) != kinds.end() && (container.empty() || decl.container == container);
      };
      // Code the variant compiles first: a field an #if swaps for another is the one compiled.
      for (bool active : {true, false}) {
        for (size_t u : units_) {
          for (const HlslDecl &decl : a_.units[u].scan.decls) {
            if (decl.active == active && matches(decl))
              return FoundDecl{&decl, nullptr};
          }
        }
      }
      for (const auto &file : files_) {
        for (const HlslDecl &decl : file->scan.decls) {
          if (matches(decl))
            return FoundDecl{&decl, file};
        }
      }
      return std::nullopt;
    }
    // The fields of a struct, from wherever it is declared.
    std::vector<FoundDecl> fields(std::string_view structName) const {
      std::vector<FoundDecl> result;
      auto add = [&](const std::vector<HlslDecl> &decls, const std::shared_ptr<const CachedFile> &file) {
        for (const HlslDecl &decl : decls) {
          if (decl.kind == DeclKind::Field && decl.container == structName && decl.active)
            result.push_back({&decl, file});
        }
      };
      for (size_t u : units_)
        add(a_.units[u].scan.decls, nullptr);
      if (result.empty()) {
        for (const auto &file : files_) {
          add(file->scan.decls, file);
          if (!result.empty())
            break;
        }
      }
      return result;
    }
    // The type of the expression that ends just before the '.' at `dot`.
    std::optional<TypeRef> typeBefore(size_t dot) const {
      auto chain = chainBefore(a_.text, dot, a_.units[unit_].range.begin);
      if (!chain)
        return std::nullopt;
      std::optional<TypeRef> type = canonical(baseType(chain->front(), dot));
      for (size_t i = 0; type && i < chain->size(); ++i) {
        const Segment &segment = (*chain)[i];
        if (i > 0)
          type = canonical(member(*type, segment));
        for (int k = 0; type && k < segment.indexes; ++k)
          type = canonical(element(*type));
      }
      return type;
    }
    std::optional<TypeRef> member(const TypeRef &type, const Segment &segment) const {
      if (segment.call) {
        if (hlsl::methodsOf(type.name).empty())
          return std::nullopt;
        if (segment.name.starts_with("SampleCmp") || segment.name.starts_with("CalculateLevelOfDetail"))
          return TypeRef{"float", {}};
        if (segment.name.starts_with("Gather"))
          return TypeRef{"float4", {}};
        return TypeRef{type.element.empty() ? "float4" : type.element, {}};
      }
      if (auto shape = hlsl::numericShape(type.name)) {
        if (shape->columns > 0)
          return segment.name.starts_with("_") ? std::optional(TypeRef{shape->scalar, {}}) : std::nullopt;
        size_t size = segment.name.size();
        if (size > 4)
          return std::nullopt;
        return TypeRef{size == 1 ? shape->scalar : shape->scalar + std::to_string(size), {}};
      }
      if (auto member = find(segment.name, {DeclKind::Field, DeclKind::Function}, type.name))
        return typeInDetail(member->decl->code(), segment.name);
      return std::nullopt;
    }
    // The functions named `name` that a call at `offset` may mean, one for each list of parameter types: of several
    // with the same list, as in the branches of an #if, the one bestDecl would pick. The document's own come first,
    // and an include's are left out where the document declares the same list. None an #if around the call rules out.
    std::vector<FoundDecl> overloads(std::string_view name, size_t offset) const {
      std::vector<Guard> use = guardsAround(a_, unit_, offset);
      struct Pick {
        FoundDecl found;
        DeclRank rank;
      };
      std::vector<std::pair<std::string, Pick>> picks;
      auto add = [&](const HlslDecl &decl, const std::shared_ptr<const CachedFile> &file, std::string_view text, Span range) {
        if (decl.kind != DeclKind::Function || decl.name != name || !decl.container.empty())
          return;
        DeclRank rank = declRank(decl, text, range, use);
        if (std::get<0>(rank))
          return;
        std::string key = parameterKey(decl);
        auto same = std::find_if(picks.begin(), picks.end(), [&](const auto &pick) { return pick.first == key; });
        if (same == picks.end())
          picks.push_back({key, Pick{{&decl, file}, rank}});
        else if (!same->second.found.file == !file && rank < same->second.rank)
          same->second = Pick{{&decl, file}, rank};
      };
      for (size_t u : units_) {
        for (const HlslDecl &decl : a_.units[u].scan.decls)
          add(decl, nullptr, a_.text, a_.units[u].range);
      }
      for (const auto &file : files_) {
        for (const HlslDecl &decl : file->scan.decls)
          add(decl, file, file->text, {0, file->text.size()});
      }
      std::vector<FoundDecl> result;
      for (const auto &[key, pick] : picks)
        result.push_back(pick.found);
      return result;
    }
    // The overloads of a call and the one its arguments choose, if they choose one.
    struct Call {
      std::vector<FoundDecl> candidates;
      std::optional<size_t> chosen;
    };
    // The call whose callee is the name at `callee`: `pick` in `pick(v)`. Nullopt where no '(' follows the name.
    std::optional<Call> callAt(Span callee) const {
      std::string_view text = a_.text;
      Span range = a_.units[unit_].range;
      std::vector<HlslToken> tokens = significantTokens(text, {callee.end, range.end});
      if (tokens.empty() || !isPunct(text, tokens[0], '('))
        return std::nullopt;
      std::string name(text.substr(callee.begin, callee.end - callee.begin));
      Call call{overloads(name, callee.begin), std::nullopt};
      if (call.candidates.size() == 1)
        call.chosen = 0;
      else if (call.candidates.size() > 1)
        call.chosen = choose(name, call.candidates, typesOf(argumentSpans(text, tokens, 0)), false);
      return call;
    }
    // Of `candidates` for a call to `name`, the one these arguments choose.
    std::optional<size_t> choose(std::string_view name, const std::vector<FoundDecl> &candidates, const std::vector<std::optional<TypeRef>> &arguments, bool more) const {
      std::vector<std::vector<hlsl::Parameter>> lists;
      for (const FoundDecl &candidate : candidates) {
        auto signature = hlsl::parseSignature(candidate.decl->code(), name);
        if (!signature)
          return std::nullopt;
        lists.push_back(std::move(signature->parameters));
      }
      return hlsl::chooseOverload(lists, arguments, more);
    }
    std::vector<std::optional<TypeRef>> typesOf(const std::vector<Span> &expressions) const {
      std::vector<std::optional<TypeRef>> types;
      for (Span expression : expressions)
        types.push_back(typeOf(expression));
      return types;
    }
    // The type of the expression in text[expression]: an argument such as `n.xy * 2`, `float3(0, 0, 1)` or
    // `pick(v)`. Nullopt where any part of it can't be worked out.
    std::optional<TypeRef> typeOf(Span expression, int depth = 0) const {
      if (depth > 16)
        return std::nullopt;
      ExpressionTyper typer(*this, a_.text, significantTokens(a_.text, expression), depth);
      return typer.whole();
    }
    // Tokens other than comments and directives.
    static std::vector<HlslToken> significantTokens(std::string_view text, Span range) {
      std::vector<HlslToken> tokens = lexHlsl(text, range);
      std::erase_if(tokens, [](const HlslToken &token) { return token.kind == HlslTok::Comment || token.kind == HlslTok::Directive; });
      return tokens;
    }
    static bool isPunct(std::string_view text, const HlslToken &token, char c) {
      return token.kind == HlslTok::Punct && text[token.span.begin] == c;
    }
    // The arguments of the call whose '(' is tokens[open]: the text between its commas, up to its ')' or the end
    // of the tokens. A call with nothing between its parentheses has none.
    static std::vector<Span> argumentSpans(std::string_view text, const std::vector<HlslToken> &tokens, size_t open) {
      std::vector<Span> arguments;
      int depth = 0;
      size_t first = open + 1;
      auto finish = [&](size_t end) {
        if (end > first)
          arguments.push_back({tokens[first].span.begin, tokens[end - 1].span.end});
        first = end + 1;
      };
      for (size_t i = open + 1; i < tokens.size(); ++i) {
        if (isPunct(text, tokens[i], '(') || isPunct(text, tokens[i], '['))
          ++depth;
        else if ((isPunct(text, tokens[i], ')') || isPunct(text, tokens[i], ']')) && depth > 0)
          --depth;
        else if (isPunct(text, tokens[i], ')')) {
          finish(i);
          return arguments;
        } else if (depth == 0 && isPunct(text, tokens[i], ',')) {
          finish(i);
        } else if (depth == 0 && (isPunct(text, tokens[i], ';') || isPunct(text, tokens[i], '{') || isPunct(text, tokens[i], '}'))) {
          break;
        }
      }
      finish(tokens.size());
      return arguments;
    }
  private:
    // What tells overloads apart: the types of their parameters.
    static std::string parameterKey(const HlslDecl &decl) {
      auto signature = hlsl::parseSignature(decl.code(), decl.name);
      if (!signature)
        return decl.code();
      std::string key;
      for (const hlsl::Parameter &parameter : signature->parameters)
        key += parameter.type.name + "<" + parameter.type.element + ">,";
      return key;
    }
    // A recursive-descent reading of an expression that works out its type as it goes, with HLSL's precedence. It
    // reads past what it can't type, so the rest of the expression is still read, and gives nullopt for the whole.
    class ExpressionTyper {
    public:
      ExpressionTyper(const TypeResolver &resolver, std::string_view text, std::vector<HlslToken> tokens, int depth)
        : resolver_(resolver), text_(text), tokens_(std::move(tokens)), depth_(depth) {}
      // The type of all the tokens, or nullopt where some are left over, as after an assignment.
      std::optional<TypeRef> whole() {
        if (tokens_.empty())
          return std::nullopt;
        auto type = ternary();
        return at_ == tokens_.size() ? type : std::nullopt;
      }
    private:
      bool done() const {
        return at_ >= tokens_.size();
      }
      std::string_view str(size_t i) const {
        return text_.substr(tokens_[i].span.begin, tokens_[i].span.end - tokens_[i].span.begin);
      }
      bool punct(size_t i, char c) const {
        return i < tokens_.size() && isPunct(text_, tokens_[i], c);
      }
      // The operator at the next token: two characters where the lexer split one such as == or <<.
      std::string_view peekOperator() const {
        if (done() || tokens_[at_].kind != HlslTok::Punct)
          return {};
        if (at_ + 1 < tokens_.size() && tokens_[at_ + 1].kind == HlslTok::Punct && tokens_[at_ + 1].span.begin == tokens_[at_].span.end) {
          std::string_view pair = text_.substr(tokens_[at_].span.begin, 2);
          static constexpr std::string_view kPairs[] = {"==", "!=", "<=", ">=", "&&", "||", "<<", ">>", "++", "--"};
          if (std::find(std::begin(kPairs), std::end(kPairs), pair) != std::end(kPairs))
            return pair;
        }
        return str(at_);
      }
      static int precedence(std::string_view op) {
        if (op == "||")
          return 1;
        if (op == "&&")
          return 2;
        if (op == "|")
          return 3;
        if (op == "^")
          return 4;
        if (op == "&")
          return 5;
        if (op == "==" || op == "!=")
          return 6;
        if (op == "<" || op == ">" || op == "<=" || op == ">=")
          return 7;
        if (op == "<<" || op == ">>")
          return 8;
        if (op == "+" || op == "-")
          return 9;
        if (op == "*" || op == "/" || op == "%")
          return 10;
        return 0;
      }
      std::optional<TypeRef> ternary() {
        auto condition = binary(1);
        if (peekOperator() != "?")
          return condition;
        ++at_;
        auto yes = ternary();
        if (peekOperator() != ":")
          return std::nullopt;
        ++at_;
        auto no = ternary();
        if (!yes || !no)
          return std::nullopt;
        return yes->name == no->name ? yes : hlsl::binaryType("+", *yes, *no);
      }
      std::optional<TypeRef> binary(int lowest) {
        auto left = unary();
        while (!done()) {
          std::string op(peekOperator());
          int level = precedence(op);
          if (level == 0 || level < lowest)
            break;
          at_ += op.size();
          auto right = binary(level + 1);
          left = left && right ? hlsl::binaryType(op, *left, *right) : std::nullopt;
        }
        return left;
      }
      std::optional<TypeRef> unary() {
        std::string_view op = peekOperator();
        if (op == "-" || op == "+" || op == "~" || op == "++" || op == "--") {
          at_ += op.size();
          return unary();
        }
        if (op == "!") {
          ++at_;
          auto operand = unary();
          return operand ? hlsl::binaryType("==", *operand, *operand) : std::nullopt;
        }
        // A cast: (float3)x.
        if (punct(at_, '(') && at_ + 2 < tokens_.size() && tokens_[at_ + 1].kind == HlslTok::Ident && punct(at_ + 2, ')') && at_ + 3 < tokens_.size()) {
          std::string_view type = str(at_ + 1);
          bool castable = hlsl::numericShape(type) || resolver_.find(type, {DeclKind::Struct});
          const HlslToken &next = tokens_[at_ + 3];
          bool operand = next.kind != HlslTok::Punct || punct(at_ + 3, '(') || punct(at_ + 3, '-') || punct(at_ + 3, '!') || punct(at_ + 3, '~');
          if (castable && operand) {
            at_ += 3;
            unary();
            return TypeRef{std::string(type), {}};
          }
        }
        return postfix();
      }
      std::optional<TypeRef> postfix() {
        auto type = primary();
        while (!done()) {
          if (punct(at_, '.') && at_ + 1 < tokens_.size() && tokens_[at_ + 1].kind == HlslTok::Ident) {
            std::string name(str(at_ + 1));
            at_ += 2;
            bool call = punct(at_, '(');
            if (call)
              skipGroup();
            type = type ? resolver_.canonical(resolver_.member(*type, Segment{name, 0, call})) : std::nullopt;
          } else if (punct(at_, '[')) {
            skipGroup();
            type = type ? resolver_.canonical(resolver_.element(*type)) : std::nullopt;
          } else if (peekOperator() == "++" || peekOperator() == "--") {
            at_ += 2;
          } else {
            break;
          }
        }
        return type;
      }
      std::optional<TypeRef> primary() {
        if (done())
          return std::nullopt;
        const HlslToken &token = tokens_[at_];
        if (token.kind == HlslTok::Number) {
          ++at_;
          return hlsl::numberType(str(at_ - 1));
        }
        if (punct(at_, '(')) {
          auto [open, close] = skipGroup();
          std::vector<HlslToken> inside(tokens_.begin() + static_cast<std::ptrdiff_t>(open + 1), tokens_.begin() + static_cast<std::ptrdiff_t>(close));
          return ExpressionTyper(resolver_, text_, std::move(inside), depth_).whole();
        }
        if (token.kind != HlslTok::Ident) {
          ++at_;
          return std::nullopt;
        }
        std::string name(str(at_));
        size_t offset = token.span.begin;
        ++at_;
        if (name == "true" || name == "false")
          return TypeRef{"bool", {}};
        if (!punct(at_, '('))
          return resolver_.valueType(name, offset);
        size_t open = at_;
        skipGroup();
        std::vector<Span> arguments = argumentSpans(text_, tokens_, open);
        if (hlsl::numericShape(name))
          return TypeRef{name, {}}; // a constructor: float3(0, 0, 1)
        std::vector<std::optional<TypeRef>> types;
        for (Span argument : arguments)
          types.push_back(resolver_.typeOf(argument, depth_ + 1));
        return resolver_.callType(name, offset, types);
      }
      // Past the (...) or [...] at the next token; the indexes of its brackets, the closing one past the end where it
      // isn't closed.
      std::pair<size_t, size_t> skipGroup() {
        size_t open = at_;
        int depth = 0;
        for (; at_ < tokens_.size(); ++at_) {
          if (punct(at_, '(') || punct(at_, '['))
            ++depth;
          else if ((punct(at_, ')') || punct(at_, ']')) && --depth == 0)
            return {open, at_++};
        }
        return {open, at_};
      }
      const TypeResolver &resolver_;
      std::string_view text_;
      std::vector<HlslToken> tokens_;
      size_t at_ = 0;
      int depth_;
    };
    // The type of a value named `name` at `offset`: a parameter, a local or a global.
    std::optional<TypeRef> valueType(std::string_view name, size_t offset) const {
      if (auto local = localType(name, offset))
        return canonical(local);
      if (auto global = find(name, {DeclKind::Variable}))
        return canonical(typeInDetail(global->decl->code(), name));
      return std::nullopt;
    }
    // `type` with the macros it is written with replaced by the types they stand for: `MY_REAL3` for float3, and
    // Core's `real3`. Only a macro whose body is one name counts; others are left as written.
    std::optional<TypeRef> canonical(std::optional<TypeRef> type) const {
      if (!type)
        return type;
      if (!included_) {
        included_ = includedMacros(files_);
        blocks_.emplace();
        for (size_t u : units_) {
          for (const hlsl::Macro &macro : a_.units[u].scan.macros)
            hlsl::addMacro(*blocks_, macro);
        }
      }
      // The document's own over an include's.
      auto macroNamed = [&](std::string_view name) -> const hlsl::Macro * {
        if (auto it = blocks_->find(name); it != blocks_->end())
          return it->second;
        auto it = included_->find(name);
        return it == included_->end() ? nullptr : it->second;
      };
      auto resolve = [&](std::string &name) {
        // A few steps at most, so a macro that names itself can't loop: `#define A B` `#define B A`.
        for (int step = 0; step < 8; ++step) {
          const hlsl::Macro *macro = macroNamed(name);
          if (!macro || macro->functionLike)
            return;
          std::string_view body = trim(macro->body);
          if (body.empty() || !isIdentStart(body[0]) || !std::all_of(body.begin(), body.end(), isIdentChar) || body == name)
            return;
          name = std::string(body);
        }
      };
      resolve(type->name);
      if (!type->element.empty())
        resolve(type->element);
      return type;
    }
    // The type a call to `name` at `offset` gives: the return type of the overload its arguments choose, or the one
    // all its overloads share; an intrinsic's from its signatures.
    std::optional<TypeRef> callType(std::string_view name, size_t offset, const std::vector<std::optional<TypeRef>> &arguments) const {
      std::vector<FoundDecl> candidates = overloads(name, offset);
      if (candidates.empty())
        return hlsl::intrinsicType(name, arguments);
      if (auto chosen = choose(name, candidates, arguments, false))
        return canonical(typeInDetail(candidates[*chosen].decl->code(), name));
      std::optional<TypeRef> shared;
      for (const FoundDecl &candidate : candidates) {
        auto type = canonical(typeInDetail(candidate.decl->code(), name));
        if (!type || (shared && shared->name != type->name))
          return std::nullopt;
        shared = type;
      }
      return shared;
    }
    std::optional<TypeRef> baseType(const Segment &base, size_t dot) const {
      if (base.call) {
        if (hlsl::numericShape(base.name))
          return TypeRef{base.name, {}}; // a constructor: float3(0, 0, 1)
        if (auto function = find(base.name, {DeclKind::Function}))
          return typeInDetail(function->decl->code(), base.name);
        return std::nullopt;
      }
      if (auto local = localType(base.name, dot))
        return local;
      if (auto global = find(base.name, {DeclKind::Variable}))
        return typeInDetail(global->decl->code(), base.name);
      return std::nullopt;
    }
    // A parameter or local declared before `offset` in the top-level declaration it is in.
    std::optional<TypeRef> localType(std::string_view name, size_t offset) const {
      std::vector<CodeToken> tokens = codeTokens(a_.text, {a_.units[unit_].range.begin, offset});
      TypeReader reader(a_.text, tokens);
      size_t start = 0;
      int depth = 0;
      for (size_t i = 0; i < tokens.size(); ++i) {
        if (reader.punct(i, '{'))
          ++depth;
        if (reader.punct(i, '}') && depth > 0 && --depth == 0)
          start = i + 1;
        if (reader.punct(i, ';') && depth == 0)
          start = i + 1;
      }
      std::optional<TypeRef> found;
      for (size_t k = start; k < tokens.size(); ++k) {
        if (tokens[k].kind != CodeToken::Ident || reader.str(k) != name)
          continue;
        bool declarator = k + 1 < tokens.size() && (reader.punct(k + 1, ';') || reader.punct(k + 1, ',') || reader.punct(k + 1, '=') ||
                                                     reader.punct(k + 1, ')') || reader.punct(k + 1, ':') || reader.punct(k + 1, '['));
        if (!declarator)
          continue;
        if (auto type = reader.before(k))
          found = type;
      }
      return found;
    }
    std::optional<TypeRef> element(const TypeRef &type) const {
      if (!type.element.empty())
        return TypeRef{type.element, {}};
      if (auto shape = hlsl::numericShape(type.name)) {
        if (shape->columns > 0)
          return TypeRef{shape->scalar + std::to_string(shape->columns), {}};
        return TypeRef{shape->scalar, {}};
      }
      if (!hlsl::methodsOf(type.name).empty())
        return TypeRef{"float4", {}}; // Texture2D without <T> holds float4
      return type; // an array
    }
    const Analysis &a_;
    size_t unit_;
    std::vector<size_t> units_;
    std::vector<std::shared_ptr<const CachedFile>> files_;
    // The macros the code sees, for `canonical`, gathered when first asked.
    mutable std::shared_ptr<const hlsl::MacroIndex> included_;
    mutable std::optional<hlsl::MacroIndex> blocks_;
  };
  // What the name at `word` names where it calls a function: on the name in a function's own declaration, that
  // declaration; on a call to an overloaded function, the overload its arguments choose, or every overload where they
  // don't choose one. Nullopt for anything else, which the declaration's name alone finds.
  std::optional<std::vector<FoundDecl>> callTargets(const Analysis &a, size_t unit, Span word, const FeatureContext &context) {
    if (charBefore(a.text, word.begin) == '.')
      return std::nullopt;
    for (const HlslDecl &decl : a.units[unit].scan.decls) {
      if (decl.kind == DeclKind::Function && decl.nameSpan.begin == word.begin)
        return std::vector<FoundDecl>{{&decl, nullptr}};
    }
    TypeResolver resolver(a, unit, context);
    auto call = resolver.callAt(word);
    if (!call || call->candidates.size() < 2)
      return std::nullopt;
    if (call->chosen)
      return std::vector<FoundDecl>{call->candidates[*call->chosen]};
    return call->candidates;
  }
  void addMembers(Items &items, const TypeResolver &resolver, const TypeRef &type) {
    if (auto shape = hlsl::numericShape(type.name)) {
      if (shape->columns > 0) {
        for (int r = 0; r < shape->rows; ++r) {
          for (int c = 0; c < shape->columns; ++c)
            items.add("_m" + std::to_string(r) + std::to_string(c), kItemField, shape->scalar, "Row " + std::to_string(r) + ", column " + std::to_string(c) + ".");
        }
        return;
      }
      // A scalar has an x too: 1.0.xxx is a float3.
      int size = shape->rows;
      for (std::string_view set : {"xyzw", "rgba"}) {
        for (int i = 0; i < size; ++i)
          items.add(std::string(1, set[i]), kItemField, shape->scalar);
        for (int length = 2; length <= size; ++length)
          items.add(std::string(set.substr(0, length)), kItemField, shape->scalar + std::to_string(length));
      }
      return;
    }
    for (const ref::Entry *method : hlsl::methodsOf(type.name))
      items.add(std::string(method->name), kItemMethod, {}, entryMarkdown(*method, "hlsl"));
    for (const FoundDecl &field : resolver.fields(type.name))
      items.add(field.decl->name, kItemField, field.decl->detail, declMarkdown(*field.decl, field.where()));
  }
  // The '.' before `begin`, if there is one with only spaces between.
  std::optional<size_t> dotBefore(std::string_view text, size_t begin, size_t floor) {
    while (begin > floor && (text[begin - 1] == ' ' || text[begin - 1] == '\t'))
      --begin;
    return begin > floor && text[begin - 1] == '.' ? std::optional(begin - 1) : std::nullopt;
  }
  // The field or method a member access names, `uv` in `input.uv`, found through the type of what is before the '.'.
  std::optional<FoundDecl> memberDecl(const Analysis &a, size_t unit, Span word, const FeatureContext &context) {
    auto dot = dotBefore(a.text, word.begin, a.units[unit].range.begin);
    if (!dot)
      return std::nullopt;
    TypeResolver resolver(a, unit, context);
    auto type = resolver.typeBefore(*dot);
    if (!type)
      return std::nullopt;
    return resolver.find(a.text.substr(word.begin, word.end - word.begin), {DeclKind::Field, DeclKind::Function}, type->name);
  }
  // Where the parameter or local `word` names is declared, by block scope, if it names one.
  std::optional<size_t> localDecl(const Analysis &a, size_t unit, Span word) {
    std::unordered_map<size_t, size_t> bindings = localBindings(a.text, a.units[unit].range);
    auto it = bindings.find(word.begin);
    return it == bindings.end() ? std::nullopt : std::optional(it->second);
  }
  // A parameter or local as it is declared, `out float3 normal` or `int i`: from the '(', ',' or start of the
  // statement before its name up to the name. A ',' inside <> such as vector<float, 3>'s is part of the type.
  std::string localMarkdown(const Analysis &a, size_t unit, size_t declaration) {
    size_t floor = a.units[unit].range.begin;
    size_t begin = declaration;
    int angle = 0;
    for (; begin > floor; --begin) {
      char c = a.text[begin - 1];
      if (c == '>')
        ++angle;
      else if (c == '<')
        --angle;
      else if (angle <= 0 && (c == '(' || c == ',' || c == ';' || c == '{' || c == '}'))
        break;
    }
    size_t end = wordAt(a.text, declaration).end;
    // A name a parameter macro declares, tex in TEXTURE2D_PARAM(tex, samp): the macro is its declaration.
    bool bare = trim(std::string_view(a.text).substr(begin, end - begin)) == std::string_view(a.text).substr(declaration, end - declaration);
    if (bare && begin > floor && (a.text[begin - 1] == '(' || a.text[begin - 1] == ',')) {
      size_t open = begin - 1;
      while (open > floor && a.text[open] != '(' && a.text[open] != ')' && a.text[open] != ';' && a.text[open] != '{' && a.text[open] != '}')
        --open;
      Span macro = wordAt(a.text, open);
      size_t close = a.text.find(')', end);
      if (a.text[open] == '(' && !macro.empty() && close != std::string::npos &&
          std::none_of(a.text.begin() + macro.begin, a.text.begin() + macro.end, [](char c) { return std::islower(static_cast<unsigned char>(c)); }))
        begin = macro.begin, end = close + 1;
    }
    std::string text;
    bool space = false;
    for (char c : a.text.substr(begin, end - begin)) {
      if (std::isspace(static_cast<unsigned char>(c))) {
        space = !text.empty();
        continue;
      }
      if (space)
        text.push_back(' ');
      space = false;
      text.push_back(c);
    }
    return "```hlsl\n" + text + "\n```";
  }
  json hlslCompletion(const Analysis &a, size_t unit, size_t offset, const FeatureContext &context) {
    Items items(context);
    std::vector<size_t> units = a.visibleUnits(unit);
    size_t lineStart = a.lines.lineStart(a.lines.lineOf(offset));
    std::string_view prefix = std::string_view(a.text).substr(lineStart, offset - lineStart);
    std::string_view trimmed = prefix;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t'))
      trimmed.remove_prefix(1);
    if (!trimmed.empty() && trimmed.front() == '#') {
      std::string_view after = trimmed.substr(1);
      while (!after.empty() && (after.front() == ' ' || after.front() == '\t'))
        after.remove_prefix(1);
      size_t wordEnd = 0;
      while (wordEnd < after.size() && isIdentChar(after[wordEnd]))
        ++wordEnd;
      if (wordEnd == after.size()) {
        items.addValues(ref::preprocessorDirectives(), kItemKeyword);
        return items.result();
      }
      if (after.substr(0, wordEnd) != "pragma")
        return items.result();
      std::vector<std::string_view> words;
      std::string_view rest = after.substr(wordEnd);
      size_t i = 0;
      while (i < rest.size()) {
        while (i < rest.size() && std::isspace(static_cast<unsigned char>(rest[i])))
          ++i;
        size_t begin = i;
        while (i < rest.size() && !std::isspace(static_cast<unsigned char>(rest[i])))
          ++i;
        if (i > begin)
          words.push_back(rest.substr(begin, i - begin));
      }
      bool trailingSpace = !rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()));
      size_t complete = trailingSpace ? words.size() : (words.empty() ? 0 : words.size() - 1);
      if (rest.empty())
        return items.result();
      if (complete == 0) {
        items.addEntries(ref::pragmas(), kItemKeyword);
        return items.result();
      }
      std::string_view pragma = words[0];
      if (complete == 1 && (pragma == "vertex" || pragma == "fragment" || pragma == "geometry" || pragma == "hull" ||
                             pragma == "domain" || pragma == "kernel" || pragma == "surface")) {
        addFunctions(items, a, units, context);
      } else if (complete == 1 && pragma == "target") {
        items.addValues(ref::pragmaTargets());
      } else if (pragma == "require") {
        items.addValues(ref::pragmaRequires());
      } else if (pragma == "only_renderers" || pragma == "exclude_renderers" || pragma == "skip_optimizations" ||
                 pragma == "use_dxc" || pragma == "never_use_dxc") {
        items.addValues(ref::renderers());
      }
      return items.result();
    }
    // After a '.', only the members of what is before it; nothing at all when its type can't be told, rather than
    // every name in scope.
    size_t wordStart = offset;
    while (wordStart > a.units[unit].range.begin && isIdentChar(a.text[wordStart - 1]))
      --wordStart;
    if (wordStart > a.units[unit].range.begin && a.text[wordStart - 1] == '.') {
      TypeResolver resolver(a, unit, context);
      if (auto type = resolver.typeBefore(wordStart - 1))
        addMembers(items, resolver, *type);
      return items.result();
    }
    // What the variant compiles first, so that of two declarations of a name the one shown is the one compiled.
    for (bool active : {true, false}) {
      for (size_t u : units) {
        for (const HlslDecl &decl : a.units[u].scan.decls) {
          if (decl.active == active)
            addDecl(items, decl);
        }
      }
    }
    if (a.kind == DocumentKind::ShaderLab) {
      for (const MaterialProperty &property : a.shader.properties) {
        items.add(property.name, kItemProperty, "Material property (" + property.type + ")", propertyMarkdown(a, property));
      }
    }
    for (const ref::Entry &keyword : hlsl::keywords())
      items.add(std::string(keyword.name), kItemKeyword, {}, entryMarkdown(keyword, "hlsl"));
    for (const std::string &type : hlsl::types()) {
      auto doc = hlsl::describeType(type);
      items.add(type, kItemClass, {}, doc ? typeMarkdown(*doc) : std::string());
    }
    // Everything goes in the documentation, for the client's side window; the list itself shows just the name.
    for (const ref::Entry &function : hlsl::intrinsics())
      items.add(std::string(function.name), kItemFunction, {}, entryMarkdown(function, "hlsl"));
    for (const auto &file : includedFiles(a, units, context)) {
      std::string where = utf8(file->path.filename());
      for (const HlslDecl &decl : file->scan.decls)
        addDecl(items, decl, where);
    }
    return items.result();
  }
  const Scope *scopeAt(const Analysis &a, size_t offset) {
    const Scope *best = nullptr;
    for (const Scope &scope : a.shader.scopes) {
      // A scope ends just past its '}'; an unclosed scope runs to the end of the file.
      bool closed = scope.span.end > 0 && a.text[scope.span.end - 1] == '}';
      bool contains = offset > scope.span.begin && (offset < scope.span.end || (!closed && offset <= scope.span.end));
      if (contains && (!best || scope.span.begin >= best->span.begin))
        best = &scope;
    }
    return best;
  }
  void addPropertyRefs(Items &items, const Analysis &a, bool bracketed) {
    for (const MaterialProperty &property : a.shader.properties) {
      std::string label = bracketed ? property.name : "[" + property.name + "]";
      items.add(label, kItemProperty, "Material property (" + property.type + ")", propertyMarkdown(a, property));
    }
  }
  json shaderLabCompletion(const Analysis &a, size_t offset, const FeatureContext &context) {
    Items items(context);
    size_t lineStart = a.lines.lineStart(a.lines.lineOf(offset));
    std::string prefix = a.text.substr(lineStart, offset - lineStart);
    bool inString = std::count(prefix.begin(), prefix.end(), '"') % 2 == 1;
    std::string beforeString = inString ? prefix.substr(0, prefix.rfind('"')) : prefix;
    std::string head = beforeString;
    if (!inString) {
      while (!head.empty() && isIdentChar(head.back()))
        head.pop_back();
    }
    std::vector<Token> tokens = lexShaderLab(head);
    tokens.pop_back(); // End
    bool afterBracket = !head.empty() && trim(head).size() > 0 && trim(head).back() == '[';
    const Scope *scope = scopeAt(a, offset);
    if (!scope) {
      if (!a.shader.hasShader) {
        items.add("Shader", kItemSnippet, "Shader \"<name>\" { ... }", "Defines a Shader object with a given name.", "Shader \"${1:Custom/NewShader}\"\n{\n\t$0\n}", true);
      }
      return items.result();
    }
    auto commandArgs = [&]() {
      if (tokens.empty() || tokens[0].kind != Tok::Ident)
        return;
      std::string_view command = tokens[0].text;
      if (afterBracket)
        return addPropertyRefs(items, a, true);
      size_t valueCount = static_cast<size_t>(std::count_if(tokens.begin() + 1, tokens.end(), [](const Token &t) {
        return t.kind == Tok::Ident || t.kind == Tok::Number || t.kind == Tok::RBracket;
      }));
      if (auto values = ref::commandValues(command); !values.empty() && !iequals(command, "BlendOp")) {
        if (valueCount == 0)
          items.addValues(values);
      } else if (iequals(command, "BlendOp")) {
        items.addValues(ref::blendOperations());
      } else if (iequals(command, "Blend")) {
        if (valueCount == 0)
          items.add("Off", kItemValue, "state", "Disables blending.");
        items.addValues(ref::blendFactors());
      } else if (iequals(command, "ColorMask")) {
        if (valueCount == 0)
          items.addValues(ref::colorMaskValues());
      } else if (iequals(command, "Fallback")) {
        if (valueCount == 0)
          items.add("Off", kItemValue, "Fallback Off", "Do not use a fallback Shader object.");
        return;
      } else if (!iequals(command, "Offset")) {
        return;
      }
      addPropertyRefs(items, a, false);
    };
    switch (scope->kind) {
    case ScopeKind::Shader:
      if (tokens.empty()) {
        items.addEntries(ref::shaderBlockKeywords(), kItemKeyword);
      } else {
        commandArgs();
      }
      break;
    case ScopeKind::SubShader:
    case ScopeKind::Pass:
      if (tokens.empty()) {
        items.addEntries(scope->kind == ScopeKind::Pass ? ref::passBlockKeywords() : ref::subShaderBlockKeywords(), kItemKeyword);
        items.addEntries(ref::commands(), kItemKeyword);
      } else {
        commandArgs();
      }
      break;
    case ScopeKind::Stencil:
      if (tokens.empty()) {
        items.addEntries(ref::stencilFields(), kItemKeyword);
      } else if (afterBracket) {
        addPropertyRefs(items, a, true);
      } else if (tokens.size() == 1 && tokens[0].kind == Tok::Ident) {
        items.addValues(ref::stencilFieldValues(tokens[0].text));
        addPropertyRefs(items, a, false);
      }
      break;
    case ScopeKind::Tags: {
      bool valuePosition = !tokens.empty() && tokens.back().kind == Tok::Equals;
      std::string_view quote = inString ? "" : "\"";
      if (valuePosition) {
        std::string key = tokens.size() >= 2 && tokens[tokens.size() - 2].kind == Tok::String ? stringValue(tokens[tokens.size() - 2]) : "";
        items.addValues(ref::tagValues(key), kItemValue, quote);
      } else {
        items.addValues(scope->parent == ScopeKind::Pass ? ref::passTags() : ref::subShaderTags(), kItemProperty, quote);
      }
      break;
    }
    case ScopeKind::Properties: {
      size_t open = prefix.rfind('[');
      size_t close = prefix.rfind(']');
      if (open != std::string::npos && (close == std::string::npos || close < open)) {
        items.addEntries(ref::propertyAttributes(), kItemKeyword);
      } else if (tokens.size() >= 4 && tokens[0].kind == Tok::Ident && tokens[1].kind == Tok::LParen &&
                 tokens[2].kind == Tok::String && tokens[3].kind == Tok::Comma && tokens.size() == 4) {
        items.addEntries(ref::propertyTypes(), kItemClass);
      } else if (tokens.size() >= 5 && tokens.back().kind == Tok::Comma && tokens[tokens.size() - 2].kind == Tok::String) {
        items.addEntries(ref::propertyTypes(), kItemClass);
      }
      break;
    }
    default:
      break;
    }
    return items.result();
  }
  // ---- hover helpers -----------------------------------------------------------
  json hoverResult(const Analysis &a, Span span, std::string value, const FeatureContext &context) {
    return {{"contents", markdown(std::move(value))}, {"range", toRange(a.text, a.lines, span, context.encoding)}};
  }
  std::span<const ref::Entry> tableForCommandArg(const Command &command, bool stencilField) {
    if (stencilField)
      return ref::stencilFieldValues(command.name);
    if (auto values = ref::commandValues(command.name); !values.empty())
      return values;
    if (iequals(command.name, "Blend"))
      return ref::blendFactors();
    if (iequals(command.name, "ColorMask"))
      return ref::colorMaskValues();
    return {};
  }
  std::vector<std::pair<const Command *, bool>> allCommands(const ShaderFile &shader) {
    std::vector<std::pair<const Command *, bool>> result;
    auto addList = [&](const std::vector<Command> &commands) {
      for (const Command &command : commands) {
        result.emplace_back(&command, false);
        for (const Command &child : command.children)
          result.emplace_back(&child, true);
      }
    };
    for (const SubShader &subShader : shader.subShaders) {
      addList(subShader.commands);
      for (const Pass &pass : subShader.passes)
        addList(pass.commands);
    }
    return result;
  }
  std::vector<std::pair<const std::vector<Tag> *, bool>> allTags(const ShaderFile &shader) {
    std::vector<std::pair<const std::vector<Tag> *, bool>> result;
    for (const SubShader &subShader : shader.subShaders) {
      result.emplace_back(&subShader.tags, false);
      for (const Pass &pass : subShader.passes)
        result.emplace_back(&pass.tags, true);
    }
    return result;
  }
  json shaderLabHover(const Analysis &a, size_t offset, const FeatureContext &context) {
    const ShaderFile &shader = a.shader;
    for (const MaterialProperty &property : shader.properties) {
      for (const PropertyAttribute &attribute : property.attributes) {
        if (inside(attribute.nameSpan, offset)) {
          if (const ref::Entry *entry = ref::find(ref::propertyAttributes(), attribute.name)) {
            return hoverResult(a, attribute.nameSpan, entryMarkdown(*entry), context);
          }
          return hoverResult(a, attribute.nameSpan, "Custom MaterialPropertyDrawer `" + attribute.name + "`", context);
        }
      }
      if (inside(property.typeSpan, offset)) {
        if (const ref::Entry *entry = ref::find(ref::propertyTypes(), property.type)) {
          return hoverResult(a, property.typeSpan, entryMarkdown(*entry), context);
        }
      }
      if (inside(property.nameSpan, offset))
        return hoverResult(a, property.nameSpan, propertyMarkdown(a, property), context);
      // A built-in texture named as a texture property's default: = "white" {}
      bool texture = false;
      for (std::string_view type : {"2D", "2DArray", "3D", "Cube", "CubeArray", "Any"})
        texture = texture || iequals(property.type, type);
      if (texture && inside(property.span, offset) && offset > property.typeSpan.end) {
        Span word = wordAt(a.text, offset);
        if (const ref::Entry *entry = ref::find(ref::textureDefaults(), spanText(a, word)))
          return hoverResult(a, word, valueMarkdown(*entry), context);
      }
    }
    for (auto [command, stencilField] : allCommands(shader)) {
      if (inside(command->nameSpan, offset)) {
        const ref::Entry *entry = stencilField ? ref::find(ref::stencilFields(), command->name) : ref::findCommand(command->name);
        if (!entry)
          return nullptr;
        std::string text = entryMarkdown(*entry);
        if (!stencilField && !iequals(command->name, "Stencil")) {
          text +=
            "\n\nUse it in a `Pass` block to set the render state for that Pass, or in a `SubShader` block to set "
            "the render state for all Passes in that SubShader.";
        }
        return hoverResult(a, command->nameSpan, text, context);
      }
      for (const CommandArg &arg : command->args) {
        if (arg.comma || !inside(arg.span, offset))
          continue;
        if (arg.propertyRef) {
          if (const MaterialProperty *property = shader.findProperty(arg.text)) {
            return hoverResult(a, arg.span, propertyMarkdown(a, *property), context);
          }
          return nullptr;
        }
        auto table = tableForCommandArg(*command, stencilField);
        if (iequals(command->name, "Blend") && iequals(arg.text, "Off")) {
          return hoverResult(a, arg.span, "**Off** (state)\n\nDisables blending.", context);
        }
        if (const ref::Entry *entry = ref::find(table, arg.text))
          return hoverResult(a, arg.span, valueMarkdown(*entry), context);
        return nullptr;
      }
    }
    for (auto [tags, isPass] : allTags(shader)) {
      for (const Tag &tag : *tags) {
        if (inside(tag.keySpan, offset)) {
          if (const ref::Entry *entry = ref::find(isPass ? ref::passTags() : ref::subShaderTags(), tag.key)) {
            return hoverResult(a, tag.keySpan, entryMarkdown(*entry), context);
          }
          return nullptr;
        }
        if (inside(tag.valueSpan, offset)) {
          if (const ref::Entry *entry = ref::find(ref::tagValues(tag.key), tag.value)) {
            return hoverResult(a, tag.valueSpan, valueMarkdown(*entry), context);
          }
          return nullptr;
        }
      }
    }
    for (const CodeBlock &block : shader.blocks) {
      if (inside(block.keyword, offset)) {
        if (const ref::Entry *entry = ref::find(ref::subShaderBlockKeywords(), blockKeyword(block.kind))) {
          return hoverResult(a, block.keyword, entryMarkdown(*entry), context);
        }
      }
    }
    Span word = wordAt(a.text, offset);
    if (word.empty())
      return nullptr;
    std::string name = spanText(a, word);
    if (iequals(name, "Shader")) {
      return hoverResult(a, word,
        "```shaderlab\nShader \"<name>\" { <optional: Material properties> <One or more SubShader "
        "definitions> <optional: custom editor> <optional: fallback> }\n```\n\nDefines a Shader object "
        "with a given name.",
        context);
    }
    if (const ref::Entry *entry = ref::findKeywordAnywhere(name))
      return hoverResult(a, word, entryMarkdown(*entry), context);
    // Legacy fixed-function commands are skipped by the parser, so they are recognised where they stand: first on
    // their line or just inside a block, as in Fog { Mode Off }.
    char before = charBefore(a.text, word.begin);
    if (before == '\n' || before == '{') {
      if (const ref::Entry *entry = ref::find(ref::legacyCommands(), name))
        return hoverResult(a, word, entryMarkdown(*entry), context);
      if (const ref::Entry *entry = ref::find(ref::legacySubCommands(), name))
        return hoverResult(a, word, entryMarkdown(*entry), context);
    }
    return nullptr;
  }
  const HlslPragma *pragmaAt(const Analysis &a, size_t unit, size_t offset) {
    for (const HlslPragma &pragma : a.units[unit].scan.pragmas) {
      if (inside(pragma.span, offset))
        return &pragma;
    }
    return nullptr;
  }
  bool isStagePragma(std::string_view name) {
    return name == "vertex" || name == "fragment" || name == "geometry" || name == "hull" || name == "domain" ||
           name == "kernel" || name == "surface";
  }
  json hlslHover(const Analysis &a, size_t unit, size_t offset, const FeatureContext &context) {
    std::vector<size_t> units = a.visibleUnits(unit);
    if (const HlslPragma *pragma = pragmaAt(a, unit, offset)) {
      if (inside(pragma->nameSpan, offset)) {
        if (const ref::Entry *entry = ref::find(ref::pragmas(), pragma->name)) {
          return hoverResult(a, pragma->nameSpan, entryMarkdown(*entry, "hlsl"), context);
        }
        if (ref::isKeywordPragma(pragma->name)) {
          std::string base = pragma->name.rfind("multi_compile", 0) == 0    ? "multi_compile"
                             : pragma->name.rfind("shader_feature", 0) == 0 ? "shader_feature"
                                                                            : "dynamic_branch";
          if (const ref::Entry *entry = ref::find(ref::pragmas(), base)) {
            return hoverResult(a, pragma->nameSpan, entryMarkdown(*entry, "hlsl"), context);
          }
        }
        return nullptr;
      }
      for (const PragmaArg &arg : pragma->args) {
        if (!inside(arg.span, offset))
          continue;
        std::span<const ref::Entry> table;
        if (pragma->name == "target")
          table = ref::pragmaTargets();
        if (pragma->name == "require")
          table = ref::pragmaRequires();
        if (pragma->name == "only_renderers" || pragma->name == "exclude_renderers" || pragma->name == "skip_optimizations")
          table = ref::renderers();
        if (const ref::Entry *entry = ref::find(table, arg.text))
          return hoverResult(a, arg.span, valueMarkdown(*entry), context);
        if (!isStagePragma(pragma->name))
          return nullptr;
        break;
      }
    }
    for (size_t u : units) {
      for (const HlslInclude &include : a.units[u].scan.includes) {
        if (inside(include.pathSpan, offset) && u == unit) {
          auto project = UnityProject::forFile(a.path, context.editorOverride);
          auto resolved = project->resolveInclude(include.path, a.path.parent_path());
          return hoverResult(a, include.pathSpan, resolved ? "`" + displayPath(*resolved) + "`" : "Include file not found.", context);
        }
      }
    }
    Span word = wordAt(a.text, offset);
    if (word.empty())
      return nullptr;
    std::string name = spanText(a, word);
    // What comes before the word tells a directive (#if), an attribute ([unroll]) and a semantic (: SV_Target) apart
    // from an identifier of the same name.
    char before = charBefore(a.text, word.begin);
    if (before == '#') {
      if (const ref::Entry *entry = ref::find(ref::preprocessorDirectives(), name))
        return hoverResult(a, word, entryMarkdown(*entry, "hlsl"), context);
    }
    if (before == ':') {
      if (const ref::Entry *entry = hlsl::findSemantic(name))
        return hoverResult(a, word, entryMarkdown(*entry, "hlsl"), context);
    }
    if (before == '.') {
      if (auto field = memberDecl(a, unit, word, context))
        return hoverResult(a, word, declMarkdown(*field->decl, field->where()), context);
    }
    if (before != '.') {
      if (auto declaration = localDecl(a, unit, word))
        return hoverResult(a, word, localMarkdown(a, unit, *declaration), context);
    }
    if (auto targets = callTargets(a, unit, word, context); targets && targets->size() == 1)
      return hoverResult(a, word, declMarkdown(*targets->front().decl, targets->front().where()), context);
    std::vector<Guard> use = guardsAround(a, unit, word.begin);
    const HlslDecl *decl = findLocalDecl(a, units, name, use);
    if (before == '[' && !decl) {
      if (const ref::Entry *entry = hlsl::findAttribute(name))
        return hoverResult(a, word, entryMarkdown(*entry, "hlsl"), context);
    }
    if (decl)
      return hoverResult(a, word, declMarkdown(*decl), context);
    if (a.kind == DocumentKind::ShaderLab) {
      if (const MaterialProperty *property = a.shader.findProperty(name)) {
        return hoverResult(a, word, propertyMarkdown(a, *property), context);
      }
    }
    if (before == '.') {
      if (const ref::Entry *method = hlsl::findMethod(name))
        return hoverResult(a, word, entryMarkdown(*method, "hlsl"), context);
    }
    if (const ref::Entry *intrinsic = hlsl::findIntrinsic(name))
      return hoverResult(a, word, entryMarkdown(*intrinsic, "hlsl"), context);
    if (const ref::Entry *keyword = hlsl::findKeyword(name))
      return hoverResult(a, word, entryMarkdown(*keyword, "hlsl"), context);
    if (auto type = hlsl::describeType(name))
      return hoverResult(a, word, typeMarkdown(*type), context);
    if (auto external = findExternalDecl(includedFiles(a, units, context), name, use)) {
      return hoverResult(a, word, declMarkdown(*external->decl, displayPath(external->file->path)), context);
    }
    return nullptr;
  }
  json symbol(const Analysis &a, std::string name, std::string detail, int kind, Span range, Span selection, json children, const FeatureContext &context) {
    if (range.end < selection.end || range.begin > selection.begin)
      range = selection;
    if (name.empty())
      name = "(unnamed)";
    json result{{"name", std::move(name)},
      {"kind", kind},
      {"range", toRange(a.text, a.lines, range, context.encoding)},
      {"selectionRange", toRange(a.text, a.lines, selection, context.encoding)}};
    if (!detail.empty())
      result["detail"] = std::move(detail);
    if (!children.empty())
      result["children"] = std::move(children);
    return result;
  }
  int symbolKindFor(DeclKind kind) {
    switch (kind) {
    case DeclKind::Function:
      return kSymFunction;
    case DeclKind::Struct:
      return kSymStruct;
    case DeclKind::CBuffer:
      return kSymNamespace;
    case DeclKind::Variable:
      return kSymVariable;
    case DeclKind::Field:
      return kSymField;
    case DeclKind::Macro:
      return kSymConstant;
    }
    return kSymVariable;
  }
  // The functions a stage pragma names as entry points, with the pragmas naming each, that the code of `unit` may
  // declare: the pragmas of the programs that see that code. In a .shader, a function in an HLSLINCLUDE block is the
  // entry point of each pass whose block names it, and the pragmas of a block are its own.
  std::map<std::string, std::vector<const HlslPragma *>, std::less<>> entryPragmas(const Analysis &a, size_t unit) {
    static constexpr std::string_view kStages[] = {"vertex", "fragment", "geometry", "hull", "domain", "kernel", "surface"};
    std::map<std::string, std::vector<const HlslPragma *>, std::less<>> result;
    for (size_t p = 0; p < a.units.size(); ++p) {
      if (a.kind == DocumentKind::ShaderLab) {
        std::vector<size_t> visible = a.visibleUnits(p);
        if (!a.isProgram(p) || std::find(visible.begin(), visible.end(), unit) == visible.end())
          continue;
      } else if (p != unit) {
        continue;
      }
      for (const HlslPragma &pragma : a.units[p].scan.pragmas) {
        if (!pragma.args.empty() && std::find(std::begin(kStages), std::end(kStages), pragma.name) != std::end(kStages))
          result[pragma.args[0].text].push_back(&pragma);
      }
    }
    return result;
  }
  size_t findWord(std::string_view text, std::string_view word, size_t from = 0) {
    for (size_t at = text.find(word, from); at != std::string_view::npos; at = text.find(word, at + 1)) {
      bool before = at == 0 || !isIdentChar(text[at - 1]);
      bool after = at + word.size() == text.size() || !isIdentChar(text[at + word.size()]);
      if (before && after)
        return at;
    }
    return std::string_view::npos;
  }
  // The text of `list` split at its commas outside parentheses, each part trimmed.
  std::vector<std::string> splitArguments(std::string_view list) {
    std::vector<std::string> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= list.size(); ++i) {
      if (i == list.size() || (list[i] == ',' && depth == 0)) {
        parts.emplace_back(trim(list.substr(start, i - start)));
        start = i + 1;
      } else if (list[i] == '(') {
        ++depth;
      } else if (list[i] == ')') {
        --depth;
      }
    }
    return parts;
  }
  // The arguments of the attribute `name` among a function's attributes, as written: "8, 8, 1" for numthreads in
  // [numthreads(8, 8, 1)]. Attribute names are not case sensitive.
  std::optional<std::string> attributeArguments(std::string_view attributes, std::string_view name) {
    std::string lower = toLower(attributes);
    for (size_t at = findWord(lower, name); at != std::string_view::npos; at = findWord(lower, name, at + 1)) {
      size_t open = at + name.size();
      while (open < attributes.size() && attributes[open] == ' ')
        ++open;
      if (open >= attributes.size() || attributes[open] != '(')
        continue;
      int depth = 0;
      for (size_t i = open; i < attributes.size(); ++i) {
        if (attributes[i] == '(')
          ++depth;
        else if (attributes[i] == ')' && --depth == 0)
          return std::string(trim(attributes.substr(open + 1, i - open - 1)));
      }
    }
    return std::nullopt;
  }
  // What `decl` defines `name` as, if it is a constant whose value can be worked out: an object-like #define, or a
  // static const with an initializer.
  std::optional<std::string> constantText(const HlslDecl &decl, std::string_view name) {
    if (decl.name != name)
      return std::nullopt;
    std::string_view detail = decl.detail;
    if (decl.kind == DeclKind::Macro) {
      size_t at = findWord(detail, name);
      if (at == std::string_view::npos || detail.ends_with(" ..."))
        return std::nullopt;
      std::string_view rest = detail.substr(at + name.size());
      if (rest.starts_with('('))
        return std::nullopt; // function-like
      rest = trim(rest);
      return rest.empty() ? std::nullopt : std::optional(std::string(rest));
    }
    if (decl.kind != DeclKind::Variable)
      return std::nullopt;
    size_t at = findWord(detail, name);
    if (at == std::string_view::npos)
      return std::nullopt;
    std::string_view head = detail.substr(0, at);
    if (findWord(head, "static") == std::string_view::npos || findWord(head, "const") == std::string_view::npos)
      return std::nullopt;
    std::string_view rest = trim(detail.substr(at + name.size()));
    if (!rest.starts_with('='))
      return std::nullopt;
    std::vector<std::string> values = splitArguments(rest.substr(1));
    return values.empty() || values[0].empty() ? std::nullopt : std::optional(values[0]);
  }
  // Works out integer constants as the compiler would see them: through the #defines and static consts of the code,
  // of the files it includes and, for a kernel, the macros its #pragma kernel defines. Include files are only read
  // when the code itself doesn't settle a name, as a thread group size from a shared header needs.
  class ConstantResolver {
  public:
    ConstantResolver(const Analysis &a, size_t unit, const FeatureContext &context)
      : a_(a), units_(a.visibleUnits(unit)), context_(context) {}
    std::optional<long long> evaluate(std::string_view expression, const HlslPragma *kernel) {
      return value(expression, kernel, 0);
    }
    // The files the code includes, read the first time they are needed.
    const std::vector<std::shared_ptr<const CachedFile>> &files() {
      if (!files_)
        files_ = includedFiles(a_, units_, context_);
      return *files_;
    }
  private:
    std::optional<long long> value(std::string_view expression, const HlslPragma *kernel, int depth) {
      if (depth > 16)
        return std::nullopt;
      MacroState state;
      for (size_t i = 0; i < expression.size();) {
        if (!isIdentChar(expression[i])) {
          ++i;
          continue;
        }
        size_t begin = i;
        while (i < expression.size() && isIdentChar(expression[i]))
          ++i;
        std::string name(expression.substr(begin, i - begin));
        if (!isIdentStart(name[0]) || name == "defined" || state.defined.contains(name))
          continue;
        auto text = definition(name, kernel);
        state.defined[name] = text ? value(*text, kernel, depth + 1) : std::nullopt;
      }
      return evaluateExpression(expression, state);
    }
    std::optional<std::string> definition(std::string_view name, const HlslPragma *kernel) {
      // #pragma kernel Main SIZE=64 FAST: Unity defines these for that kernel's compile.
      if (kernel) {
        for (size_t i = 1; i < kernel->args.size(); ++i) {
          std::string_view arg = kernel->args[i].text;
          size_t equals = arg.find('=');
          if (arg.substr(0, equals) == name)
            return equals == std::string_view::npos ? "1" : std::string(arg.substr(equals + 1));
        }
      }
      // A declaration the variant analyzed leaves out comes after the ones it keeps.
      for (bool active : {true, false}) {
        for (size_t u : units_) {
          for (const HlslDecl &decl : a_.units[u].scan.decls) {
            if (decl.active == active) {
              if (auto text = constantText(decl, name))
                return text;
            }
          }
        }
      }
      for (const auto &file : files()) {
        for (const HlslDecl &decl : file->scan.decls) {
          if (auto text = constantText(decl, name))
            return text;
        }
      }
      return std::nullopt;
    }
    const Analysis &a_;
    std::vector<size_t> units_;
    const FeatureContext &context_;
    std::optional<std::vector<std::shared_ptr<const CachedFile>>> files_;
  };
  // What documentSymbol says of a function beyond the protocol's fields, under "shaderlab": the stage it is the entry
  // point of, its attributes as written and its thread group size, as written and worked out.
  json functionFacts(const HlslDecl &decl, const std::vector<const HlslPragma *> *pragmas, ConstantResolver &resolver) {
    json facts = json::object();
    if (pragmas)
      facts["stage"] = pragmas->front()->name;
    if (!decl.attributes.empty())
      facts["attributes"] = decl.attributes;
    auto numthreads = attributeArguments(decl.attributes, "numthreads");
    if (!numthreads)
      return facts;
    facts["numthreads"] = *numthreads;
    std::vector<std::string> sizes = splitArguments(*numthreads);
    if (sizes.size() != 3)
      return facts;
    // A kernel named by several pragmas, one per set of keywords it is compiled with, has one size if they agree.
    std::vector<const HlslPragma *> kernels;
    for (const HlslPragma *pragma : pragmas ? *pragmas : std::vector<const HlslPragma *>{}) {
      if (pragma->name == "kernel")
        kernels.push_back(pragma);
    }
    if (kernels.empty())
      kernels.push_back(nullptr);
    std::optional<json> resolved;
    for (const HlslPragma *kernel : kernels) {
      json values = json::array();
      for (const std::string &size : sizes) {
        auto value = resolver.evaluate(size, kernel);
        if (!value)
          return facts;
        values.push_back(*value);
      }
      if (resolved && *resolved != values)
        return facts;
      resolved = std::move(values);
    }
    facts["numthreadsResolved"] = *resolved;
    return facts;
  }
  // How the document names `file`: as its own #include does, or else by its path from the document's folder.
  std::string includePath(const Analysis &a, size_t unit, const fs::path &file, const FeatureContext &context) {
    auto project = UnityProject::forFile(a.path, context.editorOverride);
    std::string key = pathKey(file);
    for (size_t v : a.visibleUnits(unit)) {
      for (const HlslInclude &include : a.units[v].scan.includes) {
        auto resolved = project->resolveInclude(include.path, a.path.parent_path());
        if (resolved && pathKey(*resolved) == key)
          return include.path;
      }
    }
    fs::path relative = file.lexically_relative(a.path.parent_path());
    std::u8string text = (relative.empty() ? file : relative).generic_u8string();
    return std::string(text.begin(), text.end());
  }
  // The entry points the stage pragmas of `unit` name whose functions an included file defines, as symbols. A
  // DocumentSymbol can't point into another file, so each stands on its pragma and says where its function is, and its
  // thread group size is worked out with what this document defines. A function found nowhere gets no symbol: there
  // is no signature to show.
  std::vector<std::pair<size_t, json>> includedEntrySymbols(const Analysis &a, size_t unit, const std::map<std::string, std::vector<const HlslPragma *>, std::less<>> &entries,
    ConstantResolver &resolver, const FeatureContext &context) {
    std::vector<std::pair<size_t, json>> result;
    const Span range = a.units[unit].range;
    std::vector<size_t> visible = a.visibleUnits(unit);
    for (const auto &[name, pragmas] : entries) {
      auto own = std::find_if(pragmas.begin(), pragmas.end(), [&](const HlslPragma *pragma) {
        return pragma->span.begin >= range.begin && pragma->span.end <= range.end;
      });
      if (own == pragmas.end())
        continue;
      bool local = std::any_of(visible.begin(), visible.end(), [&](size_t v) {
        const std::vector<HlslDecl> &decls = a.units[v].scan.decls;
        return std::any_of(decls.begin(), decls.end(), [&](const HlslDecl &decl) {
          return decl.kind == DeclKind::Function && decl.container.empty() && decl.name == name;
        });
      });
      if (local)
        continue;
      const CachedFile *where = nullptr;
      const HlslDecl *function = nullptr;
      for (const auto &file : resolver.files()) {
        for (const HlslDecl &decl : file->scan.decls) {
          if (decl.kind == DeclKind::Function && decl.container.empty() && decl.name == name) {
            where = file.get();
            function = &decl;
            break;
          }
        }
        if (function)
          break;
      }
      if (!function)
        continue;
      const HlslPragma &pragma = **own;
      json symbolJson = symbol(a, name, function->detail, kSymFunction, pragma.span, pragma.args[0].span, json::array(), context);
      json facts = functionFacts(*function, &pragmas, resolver);
      facts["definedIn"] = includePath(a, unit, where->path, context);
      facts["definedAt"] = where->lines.toPosition(where->text, function->nameSpan.begin, context.encoding).line;
      symbolJson["shaderlab"] = std::move(facts);
      result.emplace_back(pragma.span.begin, std::move(symbolJson));
    }
    return result;
  }
  // The declarations of a unit as symbols, a struct's fields and methods and a cbuffer's variables as its children,
  // and the entry points its pragmas name in included files, in the order they come in.
  json declSymbols(const Analysis &a, size_t unit, const FeatureContext &context) {
    const std::vector<HlslDecl> &decls = a.units[unit].scan.decls;
    // A declaration's container is the struct or cbuffer whose span holds it. Outer ones come first.
    std::vector<size_t> order(decls.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) {
      return decls[x].span.begin != decls[y].span.begin ? decls[x].span.begin < decls[y].span.begin : decls[x].span.end > decls[y].span.end;
    });
    std::vector<std::optional<size_t>> parent(decls.size());
    std::vector<std::vector<size_t>> children(decls.size());
    std::vector<size_t> roots;
    std::vector<size_t> open;
    for (size_t i : order) {
      while (!open.empty() && decls[open.back()].span.end < decls[i].span.end)
        open.pop_back();
      if (!open.empty()) {
        parent[i] = open.back();
        children[open.back()].push_back(i);
      } else if (decls[i].kind != DeclKind::Field) { // a field of a struct with no name to put it under
        roots.push_back(i);
      }
      if (decls[i].kind == DeclKind::Struct || decls[i].kind == DeclKind::CBuffer)
        open.push_back(i);
    }
    auto entries = entryPragmas(a, unit);
    ConstantResolver resolver(a, unit, context);
    auto build = [&](auto &self, size_t i) -> json {
      const HlslDecl &decl = decls[i];
      json list = json::array();
      for (size_t child : children[i])
        list.push_back(self(self, child));
      int kind = symbolKindFor(decl.kind);
      if (decl.kind == DeclKind::Function && parent[i] && decls[*parent[i]].kind == DeclKind::Struct)
        kind = kSymMethod;
      json result = symbol(a, decl.name, decl.detail, kind, decl.span, decl.nameSpan, std::move(list), context);
      if (decl.kind == DeclKind::Function && !parent[i]) {
        auto entry = entries.find(decl.name);
        json facts = functionFacts(decl, entry == entries.end() ? nullptr : &entry->second, resolver);
        if (!facts.empty())
          result["shaderlab"] = std::move(facts);
      }
      return result;
    };
    std::vector<std::pair<size_t, json>> placed = includedEntrySymbols(a, unit, entries, resolver, context);
    for (size_t root : roots)
      placed.emplace_back(decls[root].span.begin, build(build, root));
    std::stable_sort(placed.begin(), placed.end(), [](const auto &x, const auto &y) { return x.first < y.first; });
    json result = json::array();
    for (auto &[at, symbolJson] : placed)
      result.push_back(std::move(symbolJson));
    return result;
  }
  // ---- references and rename ---------------------------------------------------
  // An identifier in code. `item` numbers the top-level declarations of a unit — a function with its parameters and
  // body, a statement at file scope, a directive line — and is the scope a name nothing declares is searched in.
  struct Identifier {
    Span span;
    bool member = false; // follows '.': a struct member, a method or a swizzle
    size_t item = 0;
    std::optional<size_t> local; // where the parameter or local it names is declared, by block scope
  };
  // Every identifier in text[range], outside comments and strings. Unlike the declaration scan this reads directive
  // lines too, so `#pragma vertex vert` and macro bodies count as uses; only #include paths are skipped.
  std::vector<Identifier> identifiersIn(std::string_view text, Span range) {
    std::vector<Identifier> result;
    size_t i = range.begin;
    size_t end = std::min(range.end, text.size());
    int depth = 0;
    size_t item = 0;
    bool lineStart = true;
    bool directive = false;
    char last = 0;
    while (i < end) {
      char c = text[i];
      if (c == '\n') {
        size_t back = i;
        while (back > range.begin && text[back - 1] == '\r')
          --back;
        if (directive && !(back > range.begin && text[back - 1] == '\\')) {
          directive = false;
          if (depth == 0)
            ++item;
        }
        lineStart = true;
        ++i;
        continue;
      }
      if (std::isspace(static_cast<unsigned char>(c))) {
        ++i;
        continue;
      }
      if (c == '/' && i + 1 < end && text[i + 1] == '/') {
        while (i < end && text[i] != '\n')
          ++i;
        continue;
      }
      if (c == '/' && i + 1 < end && text[i + 1] == '*') {
        size_t close = text.find("*/", i + 2);
        i = close == std::string_view::npos || close + 2 > end ? end : close + 2;
        continue;
      }
      if (c == '#' && lineStart) {
        lineStart = false;
        directive = true;
        if (depth == 0)
          ++item;
        size_t word = i + 1;
        while (word < end && (text[word] == ' ' || text[word] == '\t'))
          ++word;
        if (text.substr(word, 7) == "include") {
          while (i < end && text[i] != '\n')
            ++i;
          continue;
        }
        last = c;
        ++i;
        continue;
      }
      lineStart = false;
      if (c == '"' || c == '\'') {
        ++i;
        while (i < end && text[i] != c && text[i] != '\n')
          i += text[i] == '\\' ? 2 : 1;
        i = std::min(i + 1, end);
        last = '"';
        continue;
      }
      if (std::isdigit(static_cast<unsigned char>(c))) {
        while (i < end && (isIdentChar(text[i]) || text[i] == '.'))
          ++i;
        last = '0';
        continue;
      }
      if (isIdentStart(c)) {
        size_t begin = i;
        while (i < end && isIdentChar(text[i]))
          ++i;
        result.push_back({{begin, i}, last == '.', item});
        last = 'a';
        continue;
      }
      if (!directive) {
        if (c == '{') {
          ++depth;
        } else if (c == '}') {
          if (depth > 0 && --depth == 0)
            ++item;
        } else if (c == ';' && depth == 0) {
          ++item;
        }
      }
      last = c;
      ++i;
    }
    return result;
  }
  // The identifiers of one unit, each with the parameter or local it names, if any.
  std::vector<Identifier> unitIdentifiers(const Analysis &a, size_t unit) {
    std::vector<Identifier> ids = identifiersIn(a.text, a.units[unit].range);
    std::unordered_map<size_t, size_t> bindings = localBindings(a.text, a.units[unit].range);
    for (Identifier &id : ids) {
      if (auto it = bindings.find(id.span.begin); it != bindings.end() && !id.member)
        id.local = it->second;
    }
    return ids;
  }
  // Unity binds a texture property's scale/offset, texel size, HDR decode values and sampler by name, so renaming
  // the texture renames these with it.
  bool isTextureProperty(const MaterialProperty &property) {
    static const char *const kTypes[] = {"2D", "3D", "Cube", "2DArray", "CubeArray", "Any"};
    return std::any_of(std::begin(kTypes), std::end(kTypes), [&](const char *type) { return iequals(property.type, type); });
  }
  std::vector<std::pair<std::string, std::string>> textureCompanions(const std::string &from, const std::string &to) {
    std::vector<std::pair<std::string, std::string>> result;
    for (const char *suffix : {"_ST", "_TexelSize", "_HDR"})
      result.emplace_back(from + suffix, to + suffix);
    result.emplace_back("sampler" + from, "sampler" + to);
    return result;
  }
  // The symbol at an offset and every place this document names it.
  struct SymbolUses {
    enum class Kind {
      Property,
      Global, // declared in this document
      External, // declared in an included file
      Member,
      Local,
    };
    Kind kind = Kind::Global;
    std::string name;
    Span at; // the occurrence the request was made on
    std::optional<Span> declaration;
    std::vector<Span> spans; // in document order, the declaration among them
    std::vector<size_t> units; // the code the symbol is visible in
    std::optional<size_t> item; // Local only: the declaration it is local to
    std::string refusal; // why it can't be renamed; empty when it can
    // The include file declaring it, which every file including it may name it too: an External symbol's, a Global's
    // in an include file, or the one that declares the shader variable a Property binds to.
    std::optional<fs::path> declFile;
  };
  bool isBuiltinName(std::string_view name) {
    return hlsl::isKeywordOrType(name) || hlsl::findIntrinsic(name);
  }
  // The units that see code declared in `unit`: an include block is seen by itself, the other include blocks and
  // the programs of its kind; a program block or an HLSL document only by itself.
  std::vector<size_t> unitsSeeing(const Analysis &a, size_t unit) {
    std::vector<size_t> result;
    for (size_t i = 0; i < a.units.size(); ++i) {
      if (a.isGlsl(i))
        continue;
      std::vector<size_t> visible = a.visibleUnits(i);
      if (std::find(visible.begin(), visible.end(), unit) != visible.end())
        result.push_back(i);
    }
    return result;
  }
  // `[_Prop]` in ShaderLab, outside Properties, where attributes are written the same way. From the tokens rather
  // than the parsed commands, so the fixed-function commands the parser skips (`SetTexture [_MainTex]`) count too.
  std::vector<std::pair<std::string, Span>> propertyRefs(const Analysis &a) {
    std::vector<std::pair<std::string, Span>> result;
    if (a.kind != DocumentKind::ShaderLab)
      return result;
    std::vector<Span> properties;
    for (const Scope &scope : a.shader.scopes) {
      if (scope.kind == ScopeKind::Properties)
        properties.push_back(scope.span);
    }
    std::vector<Token> tokens = lexShaderLab(a.text);
    for (size_t k = 0; k + 2 < tokens.size(); ++k) {
      if (tokens[k].kind != Tok::LBracket || tokens[k + 1].kind != Tok::Ident || tokens[k + 2].kind != Tok::RBracket)
        continue;
      Span span = tokens[k + 1].span;
      if (std::none_of(properties.begin(), properties.end(), [&](Span scope) { return inside(scope, span.begin); }))
        result.emplace_back(std::string(tokens[k + 1].text), span);
    }
    return result;
  }
  void sortSpans(std::vector<Span> &spans) {
    std::sort(spans.begin(), spans.end(), [](Span x, Span y) { return x.begin < y.begin; });
    spans.erase(std::unique(spans.begin(), spans.end(), [](Span x, Span y) { return x.begin == y.begin; }), spans.end());
  }
  // A material property: its declaration, its `[_Prop]` references and the shader variables Unity binds it to, in
  // GLSL blocks as well as HLSL ones.
  SymbolUses propertyUses(const Analysis &a, const std::string &name, Span at) {
    SymbolUses uses{SymbolUses::Kind::Property, name, at};
    if (const MaterialProperty *property = a.shader.findProperty(name)) {
      uses.declaration = property->nameSpan;
      uses.spans.push_back(property->nameSpan);
    }
    for (const auto &[text, span] : propertyRefs(a)) {
      if (text == name)
        uses.spans.push_back(span);
    }
    for (size_t i = 0; i < a.units.size(); ++i) {
      uses.units.push_back(i);
      for (const Identifier &id : unitIdentifiers(a, i)) {
        if (!id.member && !id.local && spanText(a, id.span) == name)
          uses.spans.push_back(id.span);
      }
    }
    sortSpans(uses.spans);
    return uses;
  }
  SymbolUses propertyUses(const Analysis &a, const std::string &name, Span at, const FeatureContext &context) {
    SymbolUses uses = propertyUses(a, name, at);
    // The variable it binds to, when an include file declares it rather than the shader.
    std::vector<size_t> code;
    bool declaredHere = false;
    for (size_t i = 0; i < a.units.size(); ++i) {
      if (a.isGlsl(i))
        continue;
      code.push_back(i);
      for (const HlslDecl &decl : a.units[i].scan.decls)
        declaredHere = declaredHere || (decl.name == name && decl.kind == DeclKind::Variable);
    }
    if (!declaredHere) {
      if (auto external = findExternalDecl(includedFiles(a, code, context), name); external && external->decl->kind == DeclKind::Variable)
        uses.declFile = external->file->path;
    }
    return uses;
  }
  std::optional<SymbolUses> symbolUses(const Analysis &a, size_t offset, const FeatureContext &context) {
    auto unit = a.unitAt(offset);
    if (!unit) {
      if (a.kind != DocumentKind::ShaderLab)
        return std::nullopt;
      for (const MaterialProperty &property : a.shader.properties) {
        if (inside(property.nameSpan, offset))
          return propertyUses(a, property.name, property.nameSpan, context);
      }
      for (const auto &[name, span] : propertyRefs(a)) {
        if (inside(span, offset))
          return propertyUses(a, name, span, context);
      }
      return std::nullopt;
    }
    std::vector<Identifier> ids = unitIdentifiers(a, *unit);
    auto hit = std::find_if(ids.begin(), ids.end(), [&](const Identifier &id) { return inside(id.span, offset); });
    if (hit == ids.end())
      return std::nullopt;
    std::string name = spanText(a, hit->span);
    // A parameter or local: its declaration and the uses its block scope gives it, whatever else shares its name.
    if (hit->local && !a.isGlsl(*unit)) {
      SymbolUses uses{SymbolUses::Kind::Local, name, hit->span};
      uses.units = {*unit};
      uses.item = hit->item;
      uses.declaration = Span{*hit->local, *hit->local + name.size()};
      for (const Identifier &id : ids) {
        if (id.local == hit->local)
          uses.spans.push_back(id.span);
      }
      sortSpans(uses.spans);
      return uses;
    }
    if (!hit->member && a.kind == DocumentKind::ShaderLab && a.shader.findProperty(name))
      return propertyUses(a, name, hit->span, context);
    if (a.isGlsl(*unit) || (!hit->member && isBuiltinName(name)))
      return std::nullopt;
    // The declaration this unit sees, its own first.
    const HlslDecl *decl = nullptr;
    size_t declUnit = *unit;
    std::vector<size_t> visible = a.visibleUnits(*unit);
    std::stable_partition(visible.begin(), visible.end(), [&](size_t v) { return v == *unit; });
    std::vector<Guard> use = guardsAround(a, *unit, hit->span.begin);
    for (size_t v : visible) {
      std::vector<const HlslDecl *> candidates;
      for (const HlslDecl &candidate : a.units[v].scan.decls) {
        if (candidate.name == name)
          candidates.push_back(&candidate);
      }
      if (const HlslDecl *best = bestDecl(a, v, candidates, use)) {
        decl = best;
        declUnit = v;
        break;
      }
    }
    SymbolUses uses{SymbolUses::Kind::Global, name, hit->span};
    if (hit->member || (decl && decl->kind == DeclKind::Field)) {
      uses.kind = SymbolUses::Kind::Member;
      uses.units = decl ? unitsSeeing(a, declUnit) : visible;
      for (size_t v : uses.units) {
        for (const HlslDecl &field : a.units[v].scan.decls) {
          if (field.kind == DeclKind::Field && field.name == name)
            uses.spans.push_back(field.nameSpan);
        }
        for (const Identifier &id : identifiersIn(a.text, a.units[v].range)) {
          if (id.member && spanText(a, id.span) == name)
            uses.spans.push_back(id.span);
        }
      }
      uses.refusal = "Struct members are matched by name alone, not by their struct's type, so renaming " + name +
                     " could also rename another struct's member or a swizzle.";
      sortSpans(uses.spans);
      return uses;
    }
    if (decl) {
      uses.declaration = decl->nameSpan;
      uses.units = unitsSeeing(a, declUnit);
      if (a.kind == DocumentKind::HlslInclude)
        uses.declFile = a.path;
    } else if (auto external = findExternalDecl(includedFiles(a, visible, context), name, use)) {
      uses.kind = SymbolUses::Kind::External;
      for (size_t v = 0; v < a.units.size(); ++v) {
        if (!a.isGlsl(v))
          uses.units.push_back(v);
      }
      uses.declFile = external->file->path;
      uses.refusal = name + " is declared in " + displayPath(external->file->path) + ", outside the workspace.";
    } else {
      // Nothing declares it at file scope: a parameter or a local, looked for in the declaration it is used in.
      uses.kind = SymbolUses::Kind::Local;
      uses.units = {*unit};
      uses.item = hit->item;
    }
    for (size_t v : uses.units) {
      for (const Identifier &id : v == *unit ? ids : unitIdentifiers(a, v)) {
        if (!id.member && !id.local && (!uses.item || id.item == *uses.item) && spanText(a, id.span) == name)
          uses.spans.push_back(id.span);
      }
    }
    sortSpans(uses.spans);
    return uses;
  }
  // Whether `name` is already used where `uses` would be renamed: the new name would collide with it or shadow it.
  bool nameInUse(const Analysis &a, const std::vector<size_t> &units, std::optional<size_t> item, bool property, std::string_view name) {
    if (property) {
      if (a.shader.findProperty(name))
        return true;
      for (const auto &[text, span] : propertyRefs(a)) {
        if (text == name)
          return true;
      }
    }
    for (size_t v : units) {
      for (const Identifier &id : identifiersIn(a.text, a.units[v].range)) {
        if (!id.member && (!item || id.item == *item) && spanText(a, id.span) == name)
          return true;
      }
      for (const HlslDecl &decl : a.units[v].scan.decls) {
        if (decl.name == name && decl.kind != DeclKind::Field)
          return true;
      }
    }
    return false;
  }
  bool nameInUse(const Analysis &a, const SymbolUses &uses, std::string_view name) {
    return nameInUse(a, uses.units, uses.item, uses.kind == SymbolUses::Kind::Property, name);
  }
  // ---- across files ------------------------------------------------------------
  // Whether a symbol is looked for in the files around the document: one declared in an include file is, when that
  // file is in the workspace or, for references alone, wherever it is.
  bool reachesWorkspace(const SymbolUses &uses, const Workspace &workspace) {
    return uses.declFile && (uses.kind == SymbolUses::Kind::External || workspace.contains(*uses.declFile));
  }
  // A symbol declared at file scope in `declFile` and named in one file that sees it.
  struct FileUses {
    std::shared_ptr<const Analysis> analysis;
    std::vector<size_t> units; // the code that sees the declaring file
    std::vector<Span> spans; // in document order
    std::optional<Span> declaration; // in the declaring file
    const MaterialProperty *property = nullptr; // the material property a shader binds to it
  };
  // The declaring file and every file in the workspace that includes it and names the symbol: in code that sees
  // the include, and as the material property of a shader whose variable it is.
  // `complete`, when given, is set to whether every workspace file was looked at.
  std::vector<FileUses> crossFileUses(const fs::path &declFile, const std::string &name, const Workspace &workspace, const FeatureContext &context, bool *complete = nullptr) {
    std::string declKey = pathKey(declFile);
    std::vector<fs::path> files = workspace.filesMentioning(name, complete);
    // With an index, only the files that can see the declaration are looked into: the ones that include the
    // declaring file, and the ones those include besides it, which are compiled after it - its siblings.
    std::set<std::string> siblings;
    if (auto includers = workspace.includers(declFile)) {
      std::set<std::string> reach{declKey};
      for (const fs::path &includer : *includers)
        reach.insert(pathKey(includer));
      std::vector<fs::path> roots = *includers;
      roots.push_back(declFile);
      for (const fs::path &sibling : workspace.included(roots).value_or(std::vector<fs::path>())) {
        if (reach.insert(pathKey(sibling)).second)
          siblings.insert(pathKey(sibling));
      }
      std::erase_if(files, [&](const fs::path &file) { return !reach.contains(pathKey(file)); });
    }
    if (std::none_of(files.begin(), files.end(), [&](const fs::path &file) { return pathKey(file) == declKey; }))
      files.push_back(declFile); // outside the workspace
    std::vector<FileUses> result;
    for (const fs::path &path : files) {
      FileUses uses{workspace.analysis(path)};
      if (!uses.analysis)
        continue;
      const Analysis &a = *uses.analysis;
      bool declaring = pathKey(path) == declKey;
      bool sibling = siblings.contains(pathKey(path));
      for (size_t u = 0; u < a.units.size(); ++u) {
        if (a.isGlsl(u))
          continue;
        bool sees = declaring || sibling;
        for (const auto &file : sees ? std::vector<std::shared_ptr<const CachedFile>>() : includedFiles(a, a.visibleUnits(u), context))
          sees = sees || pathKey(file->path) == declKey;
        if (sees)
          uses.units.push_back(u);
      }
      if (uses.units.empty())
        continue;
      for (size_t u : uses.units) {
        for (const Identifier &id : unitIdentifiers(a, u)) {
          if (!id.member && !id.local && spanText(a, id.span) == name)
            uses.spans.push_back(id.span);
        }
        for (const HlslDecl &decl : a.units[u].scan.decls) {
          if (declaring && !uses.declaration && decl.name == name && decl.kind != DeclKind::Field)
            uses.declaration = decl.nameSpan;
        }
      }
      uses.property = a.kind == DocumentKind::ShaderLab ? a.shader.findProperty(name) : nullptr;
      if (uses.property) {
        for (Span span : propertyUses(a, name, {}).spans)
          uses.spans.push_back(span);
      }
      sortSpans(uses.spans);
      result.push_back(std::move(uses));
    }
    return result;
  }
} // namespace
json toRange(std::string_view text, const LineIndex &lines, Span span, Encoding encoding) {
  Position start = lines.toPosition(text, span.begin, encoding);
  Position end = lines.toPosition(text, std::max(span.end, span.begin), encoding);
  return {{"start", {{"line", start.line}, {"character", start.character}}},
    {"end", {{"line", end.line}, {"character", end.character}}}};
}
json completion(const Analysis &a, size_t offset, const FeatureContext &context) {
  if (auto unit = a.unitAt(offset)) {
    if (!a.isGlsl(*unit))
      return hlslCompletion(a, *unit, offset, context);
    return {{"isIncomplete", false}, {"items", json::array()}};
  }
  if (a.kind == DocumentKind::ShaderLab)
    return shaderLabCompletion(a, offset, context);
  return {{"isIncomplete", false}, {"items", json::array()}};
}
json hover(const Analysis &a, size_t offset, const FeatureContext &context) {
  if (auto unit = a.unitAt(offset))
    return a.isGlsl(*unit) ? nullptr : hlslHover(a, *unit, offset, context);
  if (a.kind == DocumentKind::ShaderLab)
    return shaderLabHover(a, offset, context);
  return nullptr;
}
json definition(const Analysis &a, size_t offset, const FeatureContext &context) {
  auto local = [&](Span span) { return location(a.path, a.text, a.lines, span, context.encoding); };
  if (auto unit = a.unitAt(offset)) {
    if (a.isGlsl(*unit))
      return nullptr;
    std::vector<size_t> units = a.visibleUnits(*unit);
    auto project = UnityProject::forFile(a.path, context.editorOverride);
    for (const HlslInclude &include : a.units[*unit].scan.includes) {
      if (inside(include.pathSpan, offset)) {
        auto resolved = project->resolveInclude(include.path, a.path.parent_path());
        if (!resolved)
          return nullptr;
        return json{{"uri", pathToUri(*resolved)},
          {"range", {{"start", {{"line", 0}, {"character", 0}}}, {"end", {{"line", 0}, {"character", 0}}}}}};
      }
    }
    Span word = wordAt(a.text, offset);
    if (word.empty())
      return nullptr;
    std::string name = spanText(a, word);
    if (auto field = memberDecl(a, *unit, word, context)) {
      if (!field->file)
        return local(field->decl->nameSpan);
      return location(field->file->path, field->file->text, field->file->lines, field->decl->nameSpan, context.encoding);
    }
    if (auto declaration = localDecl(a, *unit, word))
      return local(wordAt(a.text, *declaration));
    if (auto targets = callTargets(a, *unit, word, context)) {
      json locations = json::array();
      for (const FoundDecl &target : *targets) {
        if (!target.file)
          locations.push_back(local(target.decl->nameSpan));
        else
          locations.push_back(location(target.file->path, target.file->text, target.file->lines, target.decl->nameSpan, context.encoding));
      }
      return locations.size() == 1 ? locations[0] : locations;
    }
    std::vector<Guard> use = guardsAround(a, *unit, word.begin);
    if (const HlslDecl *decl = findLocalDecl(a, units, name, use))
      return local(decl->nameSpan);
    if (a.kind == DocumentKind::ShaderLab) {
      if (const MaterialProperty *property = a.shader.findProperty(name))
        return local(property->nameSpan);
    }
    if (hlsl::isKeywordOrType(name))
      return nullptr;
    if (auto external = findExternalDecl(includedFiles(a, units, context), name, use)) {
      const CachedFile &file = *external->file;
      return location(file.path, file.text, file.lines, external->decl->nameSpan, context.encoding);
    }
    return nullptr;
  }
  if (a.kind != DocumentKind::ShaderLab)
    return nullptr;
  for (auto [command, stencilField] : allCommands(a.shader)) {
    for (const CommandArg &arg : command->args) {
      if (arg.propertyRef && inside(arg.span, offset)) {
        if (const MaterialProperty *property = a.shader.findProperty(arg.text))
          return local(property->nameSpan);
        return nullptr;
      }
    }
  }
  for (const MaterialProperty &property : a.shader.properties) {
    if (!inside(property.nameSpan, offset))
      continue;
    // From a property to the HLSL variable that receives it.
    for (const HlslUnit &unit : a.units) {
      for (const HlslDecl &decl : unit.scan.decls) {
        if (decl.name == property.name && decl.kind == DeclKind::Variable)
          return local(decl.nameSpan);
      }
    }
  }
  return nullptr;
}
namespace {
  // UTF-16 code units in `text`, which is how a signature's parameters are marked in its label.
  size_t utf16Length(std::string_view text) {
    size_t length = 0;
    for (unsigned char c : text) {
      if ((c & 0xC0) != 0x80)
        length += c >= 0xF0 ? 2 : 1;
    }
    return length;
  }
  // A signature for the client: `label` such as "float3 Brighten(float3 c, float k)", with its parameters found
  // between the parentheses. Optional parameters written "[, int2 offset]", as the method tables do, count too.
  json signature(const std::string &label, const std::string &doc) {
    json parameters = json::array();
    size_t open = label.find('(');
    if (open != std::string::npos) {
      int depth = 0;
      size_t start = open + 1;
      for (size_t i = open + 1; i < label.size(); ++i) {
        char c = label[i];
        if (c == '(' || c == '<')
          ++depth;
        bool end = c == ')' && depth == 0;
        if ((c == ')' || c == '>') && depth > 0 && !end)
          --depth;
        if (end || (c == ',' && depth == 0)) {
          size_t b = start, e = i;
          while (b < e && (std::isspace(static_cast<unsigned char>(label[b])) || label[b] == '[' || label[b] == ']'))
            ++b;
          while (e > b && (std::isspace(static_cast<unsigned char>(label[e - 1])) || label[e - 1] == '[' || label[e - 1] == ']'))
            --e;
          if (e > b)
            parameters.push_back({{"label", {utf16Length(std::string_view(label).substr(0, b)), utf16Length(std::string_view(label).substr(0, e))}}});
          start = i + 1;
        }
        if (end)
          break;
      }
    }
    json result{{"label", label}, {"parameters", std::move(parameters)}};
    if (!doc.empty())
      result["documentation"] = markdown(doc);
    return result;
  }
  // Whether `query`'s letters appear in `name` in order, case aside: "brt" finds Brighten.
  bool fuzzyMatch(std::string_view name, std::string_view query) {
    size_t at = 0;
    for (char c : name) {
      if (at < query.size() && std::tolower(static_cast<unsigned char>(c)) == std::tolower(static_cast<unsigned char>(query[at])))
        ++at;
    }
    return at == query.size();
  }
} // namespace
json signatureHelp(const Analysis &a, size_t offset, const FeatureContext &context) {
  auto unit = a.unitAt(offset);
  if (!unit || a.isGlsl(*unit))
    return nullptr;
  // Back from the cursor to the '(' of the call it is in, counting the commas before it at that call's own level.
  std::vector<HlslToken> tokens = lexHlsl(a.text, {a.units[*unit].range.begin, offset});
  auto is = [&](size_t k, char c) { return tokens[k].kind == HlslTok::Punct && a.text[tokens[k].span.begin] == c; };
  int depth = 0;
  int active = 0;
  std::optional<size_t> open;
  for (size_t k = tokens.size(); k-- > 0;) {
    if (tokens[k].kind == HlslTok::Directive)
      return nullptr;
    if (is(k, ')') || is(k, ']'))
      ++depth;
    else if ((is(k, '(') || is(k, '[')) && depth > 0)
      --depth;
    else if (is(k, '(')) {
      open = k;
      break;
    } else if (depth == 0 && (is(k, ',')))
      ++active;
    else if (depth == 0 && (is(k, ';') || is(k, '{') || is(k, '}') || is(k, '[')))
      return nullptr;
  }
  if (!open || *open == 0 || tokens[*open - 1].kind != HlslTok::Ident)
    return nullptr;
  Span callee = tokens[*open - 1].span;
  std::string name = a.text.substr(callee.begin, callee.end - callee.begin);
  json signatures = json::array();
  std::vector<FoundDecl> functions; // the declarations of the first signatures, in their order
  auto dot = dotBefore(a.text, callee.begin, a.units[*unit].range.begin);
  if (dot) {
    TypeResolver resolver(a, *unit, context);
    auto type = resolver.typeBefore(*dot);
    for (const ref::Entry *method : type ? hlsl::methodsOf(type->name) : std::vector<const ref::Entry *>()) {
      if (method->name == name)
        signatures.push_back(signature(std::string(method->detail), std::string(method->doc)));
    }
  } else {
    std::vector<size_t> units = a.visibleUnits(*unit);
    for (bool activeCode : {true, false}) {
      for (size_t u : units) {
        for (const HlslDecl &decl : a.units[u].scan.decls) {
          if (decl.kind == DeclKind::Function && decl.name == name && decl.active == activeCode) {
            signatures.push_back(signature(decl.detail, decl.doc));
            functions.push_back({&decl, nullptr});
          }
        }
      }
    }
    if (signatures.empty()) {
      for (const auto &file : includedFiles(a, units, context)) {
        for (const HlslDecl &decl : file->scan.decls) {
          if (decl.kind == DeclKind::Function && decl.name == name) {
            signatures.push_back(signature(decl.detail, decl.doc + (decl.doc.empty() ? "" : "\n\n") + "Defined in `" + displayPath(file->path) + "`"));
            functions.push_back({&decl, file});
          }
        }
      }
    }
    if (const ref::Entry *intrinsic = hlsl::findIntrinsic(name))
      signatures.push_back(signature(std::string(intrinsic->detail), std::string(intrinsic->doc)));
  }
  if (signatures.empty())
    return nullptr;
  // The overload the arguments typed choose, with room for the one the cursor is on; where they choose none, the
  // first overload with room for it.
  size_t chosen = 0;
  for (size_t i = 0; i < signatures.size(); ++i) {
    if (signatures[i]["parameters"].size() > static_cast<size_t>(active)) {
      chosen = i;
      break;
    }
  }
  if (functions.size() > 1) {
    std::vector<Span> typed;
    int level = 0;
    size_t first = *open + 1;
    for (size_t k = *open + 1; k < tokens.size(); ++k) {
      if (is(k, '(') || is(k, '['))
        ++level;
      else if ((is(k, ')') || is(k, ']')) && level > 0)
        --level;
      else if (level == 0 && is(k, ',')) {
        if (k > first)
          typed.push_back({tokens[first].span.begin, tokens[k - 1].span.end});
        first = k + 1;
      }
    }
    TypeResolver resolver(a, *unit, context);
    if (typed.size() == static_cast<size_t>(active)) {
      // The argument the cursor is in counts too, once there is one, as a call that could end there; where that
      // chooses nothing, as when the call needs more arguments, the ones before it choose.
      std::optional<size_t> choice;
      if (first < tokens.size()) {
        std::vector<Span> through = typed;
        through.push_back({tokens[first].span.begin, tokens.back().span.end});
        choice = resolver.choose(name, functions, resolver.typesOf(through), false);
      }
      if (!choice)
        choice = resolver.choose(name, functions, resolver.typesOf(typed), true);
      if (choice)
        chosen = *choice;
    }
  }
  return {{"signatures", std::move(signatures)}, {"activeSignature", chosen}, {"activeParameter", active}};
}
json workspaceSymbols(const std::string &query, const Workspace &workspace, const FeatureContext &context) {
  constexpr size_t kLimit = 1000;
  json result = json::array();
  if (const Index *index = workspace.index()) {
    for (const Index::Symbol &symbol : index->symbols(query, context.encoding, kLimit)) {
      std::string file = utf8(symbol.path.filename());
      json start{{"line", symbol.line}, {"character", symbol.column}};
      json end{{"line", symbol.line}, {"character", symbol.column + symbol.length}};
      int kind = symbol.kind == Index::kShaderName ? kSymClass : symbolKindFor(static_cast<DeclKind>(symbol.kind));
      result.push_back({{"name", symbol.name}, {"kind", kind}, {"location", {{"uri", workspace.uri(symbol.path)}, {"range", {{"start", start}, {"end", end}}}}},
        {"containerName", symbol.container.empty() ? file : symbol.container + " (" + file + ")"}});
    }
    return result;
  }
  for (const fs::path &path : workspace.files()) {
    auto a = workspace.analysis(path);
    if (!a)
      continue;
    std::string uri = workspace.uri(path);
    std::string file = utf8(path.filename());
    auto add = [&](const std::string &name, int kind, Span span, const std::string &container) {
      if (result.size() >= kLimit || !fuzzyMatch(name, query))
        return;
      // The client addresses an open document by the URI it opened it with.
      json where{{"uri", uri}, {"range", toRange(a->text, a->lines, span, context.encoding)}};
      result.push_back({{"name", name}, {"kind", kind}, {"location", std::move(where)}, {"containerName", container}});
    };
    if (a->kind == DocumentKind::ShaderLab && a->shader.hasShader && !a->shader.name.empty())
      add(a->shader.name, kSymClass, a->shader.nameSpan.empty() ? a->shader.keyword : a->shader.nameSpan, file);
    for (size_t u = 0; u < a->units.size(); ++u) {
      for (const HlslDecl &decl : a->isGlsl(u) ? std::vector<HlslDecl>() : a->units[u].scan.decls) {
        if (decl.kind != DeclKind::Field)
          add(decl.name, symbolKindFor(decl.kind), decl.nameSpan, decl.container.empty() ? file : decl.container + " (" + file + ")");
      }
    }
    if (result.size() >= kLimit)
      break;
  }
  return result;
}
json documentSymbols(const Analysis &a, const FeatureContext &context) {
  json result = json::array();
  if (a.kind != DocumentKind::ShaderLab)
    return a.units.empty() ? json::array() : declSymbols(a, 0, context);
  const ShaderFile &shader = a.shader;
  auto blockSymbols = [&](int subShader, int pass) {
    json list = json::array();
    for (size_t i = 0; i < a.units.size(); ++i) {
      const CodeBlock &block = shader.blocks[a.units[i].block];
      if (block.subShader != subShader || block.pass != pass)
        continue;
      Span range{block.keyword.begin, block.endKeyword.empty() ? block.content.end : block.endKeyword.end};
      list.push_back(symbol(a, blockKeyword(block.kind), "", kSymPackage, range, block.keyword, declSymbols(a, i, context), context));
    }
    return list;
  };
  if (!shader.hasShader)
    return blockSymbols(-1, -1);
  json children = json::array();
  if (!shader.propertiesKeyword.empty()) {
    json properties = json::array();
    for (const MaterialProperty &property : shader.properties) {
      properties.push_back(symbol(a, property.name, property.displayName + " (" + property.type + ")", kSymProperty, property.span, property.nameSpan, json::array(), context));
    }
    Span range = shader.propertiesKeyword;
    for (const Scope &scope : shader.scopes) {
      if (scope.kind == ScopeKind::Properties && scope.span.begin >= shader.propertiesKeyword.end) {
        range.end = scope.span.end;
        break;
      }
    }
    children.push_back(symbol(a, "Properties", "", kSymNamespace, range, shader.propertiesKeyword, properties, context));
  }
  for (json &block : blockSymbols(-1, -1))
    children.push_back(std::move(block));
  for (size_t s = 0; s < shader.subShaders.size(); ++s) {
    const SubShader &subShader = shader.subShaders[s];
    json subChildren = blockSymbols(static_cast<int>(s), -1);
    for (size_t p = 0; p < subShader.passes.size(); ++p) {
      const Pass &pass = subShader.passes[p];
      std::string lightMode;
      for (const Tag &tag : pass.tags) {
        if (iequals(tag.key, "LightMode"))
          lightMode = tag.value;
      }
      std::string name = pass.name.empty() ? "Pass" : "Pass \"" + pass.name + "\"";
      subChildren.push_back(symbol(a, name, lightMode, kSymObject, pass.span, pass.keyword, blockSymbols(static_cast<int>(s), static_cast<int>(p)), context));
    }
    std::string pipeline;
    for (const Tag &tag : subShader.tags) {
      if (iequals(tag.key, "RenderPipeline"))
        pipeline = tag.value;
    }
    children.push_back(symbol(a, "SubShader", pipeline, kSymModule, subShader.span, subShader.keyword, subChildren, context));
  }
  result.push_back(symbol(a, shader.name.empty() ? "Shader" : shader.name, "Shader", kSymClass, shader.span, shader.nameSpan.empty() ? shader.keyword : shader.nameSpan, children, context));
  return result;
}
json references(const Analysis &a, const std::string &uri, size_t offset, bool includeDeclaration, const FeatureContext &context, const Workspace &workspace) {
  auto uses = symbolUses(a, offset, context);
  if (!uses)
    return nullptr;
  json result = json::array();
  if (reachesWorkspace(*uses, workspace)) {
    for (const FileUses &file : crossFileUses(*uses->declFile, uses->name, workspace, context)) {
      const Analysis &f = *file.analysis;
      for (Span span : file.spans) {
        if (includeDeclaration || !file.declaration || span.begin != file.declaration->begin)
          result.push_back({{"uri", workspace.uri(f.path)}, {"range", toRange(f.text, f.lines, span, context.encoding)}});
      }
    }
    return result;
  }
  for (Span span : uses->spans) {
    if (includeDeclaration || !uses->declaration || span.begin != uses->declaration->begin)
      result.push_back({{"uri", uri}, {"range", toRange(a.text, a.lines, span, context.encoding)}});
  }
  return result;
}
json documentHighlights(const Analysis &a, size_t offset, const FeatureContext &context) {
  auto uses = symbolUses(a, offset, context);
  if (!uses)
    return nullptr;
  constexpr int kRead = 2, kWrite = 3; // DocumentHighlightKind
  json result = json::array();
  for (Span span : uses->spans) {
    bool declaration = uses->declaration && span.begin == uses->declaration->begin;
    result.push_back({{"range", toRange(a.text, a.lines, span, context.encoding)}, {"kind", declaration ? kWrite : kRead}});
  }
  return result;
}
namespace {
  // The symbol a rename starts from, refused when it can't be renamed safely.
  // A name a macro's body declares, as `DECLARE_TEX(_Main)` declares `sampler_Main`, is renamed only in the macro:
  // replacing the macro's use would change what it declares, and its uses alone would no longer name it.
  void refuseMacroDecls(const Analysis &a, const std::vector<size_t> &units, const std::vector<Span> &spans, const std::string &name) {
    auto refuse = [&] {
      throw RequestRefused(name + " is declared by a macro's expansion, so it can only be renamed by changing the macro.");
    };
    for (Span span : spans) {
      if (span.end > a.text.size() || a.text.compare(span.begin, span.end - span.begin, name) != 0)
        refuse();
    }
    for (size_t v : units) {
      for (const HlslDecl &decl : a.units[v].scan.decls) {
        if (decl.name == name && decl.expanded)
          refuse();
      }
    }
  }
  SymbolUses renamable(const Analysis &a, std::optional<SymbolUses> uses, const Workspace &workspace) {
    if (!uses)
      throw RequestRefused("There is no symbol here to rename.");
    refuseMacroDecls(a, uses->units, uses->spans, uses->name);
    // A symbol from an include file is renamed in that file and everything including it, when they are the user's.
    if (uses->kind == SymbolUses::Kind::External && uses->declFile && workspace.contains(*uses->declFile))
      uses->refusal.clear();
    if (!uses->refusal.empty())
      throw RequestRefused(uses->refusal);
    return std::move(*uses);
  }
  // The edits renaming `spans` in one file, and with a texture property the variables Unity binds by its name in
  // `units`.
  json renameEdits(const Analysis &a, const std::vector<size_t> &units, const std::vector<Span> &spans, bool texture, const std::string &from, const std::string &to, Encoding encoding) {
    refuseMacroDecls(a, units, spans, from);
    json edits = json::array();
    auto edit = [&](Span span, const std::string &text) {
      edits.push_back({{"range", toRange(a.text, a.lines, span, encoding)}, {"newText", text}});
    };
    for (Span span : spans)
      edit(span, to);
    if (texture) {
      auto companions = textureCompanions(from, to);
      for (size_t v : units) {
        for (const Identifier &id : unitIdentifiers(a, v)) {
          std::string text = spanText(a, id.span);
          for (const auto &[old, renamed] : companions) {
            if (!id.member && !id.local && text == old)
              edit(id.span, renamed);
          }
        }
      }
    }
    return edits;
  }
} // namespace
json prepareRename(const Analysis &a, size_t offset, const FeatureContext &context, const Workspace &workspace) {
  auto found = symbolUses(a, offset, context);
  if (!found)
    return nullptr;
  SymbolUses uses = renamable(a, std::move(found), workspace);
  return {{"range", toRange(a.text, a.lines, uses.at, context.encoding)}, {"placeholder", uses.name}};
}
json rename(const Analysis &a, const std::string &uri, size_t offset, const std::string &newName, const FeatureContext &context, const Workspace &workspace) {
  SymbolUses uses = renamable(a, symbolUses(a, offset, context), workspace);
  if (newName.empty() || !isIdentStart(newName[0]) || !std::all_of(newName.begin(), newName.end(), isIdentChar))
    throw RequestRefused("'" + newName + "' is not a valid identifier.");
  if (isBuiltinName(newName))
    throw RequestRefused(newName + " is an HLSL keyword, type or intrinsic.");
  auto inUse = [&] {
    return RequestRefused(newName + " is already in use here; renaming " + uses.name + " to it would change what the code means.");
  };
  json changes = json::object();
  if (newName == uses.name)
    return {{"changes", changes}};
  if (reachesWorkspace(uses, workspace)) {
    bool complete = true;
    std::vector<FileUses> files = crossFileUses(*uses.declFile, uses.name, workspace, context, &complete);
    // References can show what was found; a rename that edits only some of the uses breaks the rest.
    if (!complete)
      throw RequestRefused("The workspace has more files than shaderlab-ls looks through, so renaming " + uses.name +
                           " could miss some of its uses.");
    bool texture = false;
    for (const FileUses &file : files) {
      if (nameInUse(*file.analysis, file.units, std::nullopt, file.property != nullptr, newName))
        throw inUse();
      texture = texture || (file.property && isTextureProperty(*file.property));
    }
    for (const FileUses &file : files)
      changes[workspace.uri(file.analysis->path)] = renameEdits(*file.analysis, file.units, file.spans, texture, uses.name, newName, context.encoding);
    return {{"changes", changes}};
  }
  if (nameInUse(a, uses, newName))
    throw inUse();
  const MaterialProperty *property = uses.kind == SymbolUses::Kind::Property ? a.shader.findProperty(uses.name) : nullptr;
  changes[uri] = renameEdits(a, uses.units, uses.spans, property && isTextureProperty(*property), uses.name, newName, context.encoding);
  return {{"changes", changes}};
}
} // namespace sls
