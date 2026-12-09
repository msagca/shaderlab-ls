#include <algorithm>
#include <cctype>
#include <hlsl/builtins.hpp>
#include <hlsl/lexer.hpp>
#include <hlsl/types.hpp>
namespace sls::hlsl {
namespace {
  // The kinds of scalar, lowest first, as an operation between two of them takes the higher. Other is Unity's real
  // and fixed, whose kind a #define decides.
  enum class Scalar { Bool,
    Int,
    Uint,
    Half,
    Float,
    Double,
    Other };
  Scalar kindOf(std::string_view scalar) {
    if (scalar == "bool")
      return Scalar::Bool;
    if (scalar == "int" || scalar == "min16int" || scalar == "min12int")
      return Scalar::Int;
    if (scalar == "uint" || scalar == "dword" || scalar == "min16uint")
      return Scalar::Uint;
    if (scalar == "half" || scalar == "min16float" || scalar == "min10float")
      return Scalar::Half;
    if (scalar == "float")
      return Scalar::Float;
    if (scalar == "double")
      return Scalar::Double;
    return Scalar::Other;
  }
  struct Numeric {
    std::string scalar;
    int rows = 1;
    int columns = 0; // 0 for a scalar or a vector
    bool matrix() const {
      return columns > 0;
    }
    int count() const {
      return matrix() ? rows * columns : rows;
    }
  };
  std::optional<Numeric> numeric(const TypeRef &type) {
    auto shape = numericShape(type.name);
    if (!shape)
      return std::nullopt;
    return Numeric{shape->scalar, shape->rows, shape->columns};
  }
  std::string spell(std::string_view scalar, int rows, int columns) {
    std::string name(scalar);
    if (columns > 0)
      return name + std::to_string(rows) + "x" + std::to_string(columns);
    return rows > 1 ? name + std::to_string(rows) : name;
  }
  // The scalar of an operation between two operands: a literal gives way to the other operand, but a literal float
  // makes an integer operation float; otherwise the higher kind wins.
  std::optional<TypeRef> combineScalars(const Numeric &left, bool leftLiteral, const Numeric &right, bool rightLiteral) {
    Scalar l = kindOf(left.scalar), r = kindOf(right.scalar);
    auto integral = [](Scalar kind) { return kind == Scalar::Bool || kind == Scalar::Int || kind == Scalar::Uint; };
    if (leftLiteral && rightLiteral)
      return TypeRef{l == Scalar::Float || r == Scalar::Float ? "float" : "int", {}, true};
    if (leftLiteral || rightLiteral) {
      const Numeric &typed = leftLiteral ? right : left;
      Scalar literal = leftLiteral ? l : r;
      if (literal == Scalar::Float && integral(kindOf(typed.scalar)))
        return TypeRef{"float", {}};
      return TypeRef{typed.scalar, {}};
    }
    if (left.scalar == right.scalar)
      return TypeRef{left.scalar, {}};
    if (l == Scalar::Other || r == Scalar::Other)
      return std::nullopt;
    return TypeRef{l >= r ? left.scalar : right.scalar, {}};
  }
  // The size of a scalar of each kind, for what narrows and widens: bool has none.
  int sizeOf(Scalar kind) {
    return kind == Scalar::Half ? 16 : kind == Scalar::Double ? 64
                                     : kind == Scalar::Bool   ? 0
                                                              : 32;
  }
  // What turning the scalar of `from` into that of `to` costs: see Fit.
  unsigned scalarFit(const Numeric &from, bool literal, const Numeric &to) {
    if (from.scalar == to.scalar)
      return Fit::Exact;
    Scalar f = kindOf(from.scalar), t = kindOf(to.scalar);
    if (f == Scalar::Other || t == Scalar::Other)
      return Fit::Unknown;
    auto family = [](Scalar kind) { return kind == Scalar::Bool ? 0 : kind == Scalar::Int || kind == Scalar::Uint ? 1
                                                                                                                  : 2; };
    unsigned cost = 0;
    if (family(f) != family(t)) {
      cost |= Fit::KindChange;
      if (!literal && f != Scalar::Bool && t != Scalar::Bool && sizeOf(t) < sizeOf(f))
        cost |= Fit::Narrowing;
      return cost;
    }
    if (literal)
      return Fit::Exact;
    if (f != t)
      return family(f) == 1 ? Fit::SignChange : sizeOf(t) < sizeOf(f) ? Fit::Narrowing
                                                                      : Fit::Widening;
    return Fit::Widening; // half and min16float: the same kind, spelled two ways
  }
  bool isModifier(std::string_view word) {
    static constexpr std::string_view kModifiers[] = {"in", "out", "inout", "uniform", "const", "precise", "static", "volatile", "linear", "centroid",
      "nointerpolation", "noperspective", "sample", "point", "line", "lineadj", "triangle", "triangleadj", "row_major", "column_major", "unorm",
      "snorm", "inline", "export", "groupshared", "shared", "extern"};
    return std::find(std::begin(kModifiers), std::end(kModifiers), word) != std::end(kModifiers);
  }
  TypeRef plain(TypeRef type) {
    type.literal = false;
    return type;
  }
  std::optional<TypeRef> mulType(const std::vector<std::optional<TypeRef>> &arguments) {
    if (arguments.size() != 2 || !arguments[0] || !arguments[1])
      return std::nullopt;
    auto a = numeric(*arguments[0]), b = numeric(*arguments[1]);
    if (!a || !b)
      return std::nullopt;
    auto scalar = combineScalars(*a, arguments[0]->literal, *b, arguments[1]->literal);
    if (!scalar)
      return std::nullopt;
    std::string s = scalar->name;
    if (a->count() == 1)
      return TypeRef{spell(s, b->rows, b->columns), {}};
    if (b->count() == 1)
      return TypeRef{spell(s, a->rows, a->columns), {}};
    if (!a->matrix() && b->matrix())
      return TypeRef{spell(s, b->columns, 0), {}};
    if (a->matrix() && !b->matrix())
      return TypeRef{spell(s, a->rows, 0), {}};
    if (a->matrix() && b->matrix())
      return TypeRef{spell(s, a->rows, b->columns), {}};
    return TypeRef{s, {}};
  }
} // namespace
std::optional<Signature> parseSignature(std::string_view text, std::string_view name) {
  std::vector<HlslToken> tokens = lexHlsl(text, {0, text.size()});
  auto str = [&](size_t i) { return text.substr(tokens[i].span.begin, tokens[i].span.end - tokens[i].span.begin); };
  auto punct = [&](size_t i, char c) { return i < tokens.size() && tokens[i].kind == HlslTok::Punct && text[tokens[i].span.begin] == c; };
  size_t at = 0;
  while (at < tokens.size() && !(tokens[at].kind == HlslTok::Ident && str(at) == name && punct(at + 1, '(')))
    ++at;
  if (at == tokens.size())
    return std::nullopt;
  // The type named at tokens[i], with a template argument that runs to tokens[end].
  auto typeAt = [&](size_t i, size_t end) {
    TypeRef type{std::string(str(i)), {}};
    if (punct(i + 1, '<') && end > i + 2) {
      size_t b = tokens[i + 2].span.begin, e = tokens[end - 1].span.end;
      type.element = std::string(text.substr(b, e - b));
    }
    return type;
  };
  Signature signature;
  if (at > 0) {
    size_t p = at - 1;
    if (punct(p, '>')) {
      int depth = 0;
      for (size_t q = p + 1; q-- > 0;) {
        if (punct(q, '>'))
          ++depth;
        if (punct(q, '<') && --depth == 0) {
          if (q > 0 && tokens[q - 1].kind == HlslTok::Ident)
            signature.returns = typeAt(q - 1, p);
          break;
        }
      }
    } else if (tokens[p].kind == HlslTok::Ident && !isModifier(str(p))) {
      signature.returns = TypeRef{std::string(str(p)), {}};
    }
  }
  // The parameters: the tokens between the parentheses, split at the commas outside any (), [] or <>.
  std::vector<std::pair<size_t, size_t>> ranges;
  int depth = 0;
  size_t start = at + 2;
  for (size_t i = at + 2; i < tokens.size(); ++i) {
    if (punct(i, '(') || punct(i, '[') || punct(i, '<'))
      ++depth;
    bool close = punct(i, ')') || punct(i, ']') || punct(i, '>');
    if (close && depth > 0) {
      --depth;
      continue;
    }
    if (punct(i, ')') || (punct(i, ',') && depth == 0)) {
      ranges.emplace_back(start, i);
      start = i + 1;
      if (punct(i, ')'))
        break;
    }
  }
  for (auto [b, e] : ranges) {
    size_t i = b;
    while (i < e && tokens[i].kind == HlslTok::Ident && isModifier(str(i)))
      ++i;
    if (i >= e || tokens[i].kind != HlslTok::Ident)
      continue;
    if (str(i) == "void" && i + 1 == e)
      continue;
    size_t end = i + 1;
    if (punct(i + 1, '<')) {
      int nested = 0;
      for (end = i + 1; end < e; ++end) {
        if (punct(end, '<'))
          ++nested;
        if (punct(end, '>') && --nested == 0)
          break;
      }
    }
    Parameter parameter{typeAt(i, end), false};
    for (size_t k = i; k < e; ++k)
      parameter.optional = parameter.optional || punct(k, '=');
    signature.parameters.push_back(std::move(parameter));
  }
  return signature;
}
unsigned fit(const TypeRef &from, const TypeRef &to) {
  if (from.name.empty() || to.name.empty())
    return Fit::Unknown;
  auto f = numeric(from), t = numeric(to);
  if (!f || !t) {
    if (f || t || from.name != to.name)
      return Fit::None;
    if (!from.element.empty() && !to.element.empty() && from.element != to.element)
      return Fit::None;
    return Fit::Exact;
  }
  unsigned shape;
  if (f->matrix() || t->matrix()) {
    if (f->rows == t->rows && f->columns == t->columns)
      shape = Fit::Exact;
    else if (f->count() == 1)
      shape = Fit::Splat; // a scalar fills every component
    else if (f->matrix() && t->matrix() && t->rows <= f->rows && t->columns <= f->columns)
      shape = Fit::Truncation;
    else
      return Fit::None;
  } else if (f->rows == t->rows) {
    shape = Fit::Exact;
  } else if (f->rows == 1) {
    shape = Fit::Splat;
  } else if (t->rows < f->rows) {
    shape = Fit::Truncation;
  } else {
    return Fit::None;
  }
  unsigned element = scalarFit(*f, from.literal, *t);
  if (element == Fit::Unknown)
    return Fit::Unknown;
  return shape | element;
}
std::optional<size_t> chooseOverload(const std::vector<std::vector<Parameter>> &candidates, const std::vector<std::optional<TypeRef>> &arguments, bool more) {
  struct Viable {
    size_t index;
    std::vector<unsigned> fits;
  };
  std::vector<Viable> viable;
  size_t n = arguments.size();
  for (size_t i = 0; i < candidates.size(); ++i) {
    const std::vector<Parameter> &parameters = candidates[i];
    size_t required = static_cast<size_t>(std::count_if(parameters.begin(), parameters.end(), [](const Parameter &p) { return !p.optional; }));
    if (more ? parameters.size() <= n : (n < required || n > parameters.size()))
      continue;
    Viable candidate{i, {}};
    bool passes = true;
    for (size_t j = 0; j < n && passes; ++j) {
      unsigned f = arguments[j] ? fit(*arguments[j], parameters[j].type) : Fit::Unknown;
      passes = f != Fit::None;
      candidate.fits.push_back(f);
    }
    if (passes)
      viable.push_back(std::move(candidate));
  }
  if (viable.size() == 1)
    return viable[0].index;
  // Whether `w` beats `c`: as good for every argument and better for one. An argument either can't be fitted to
  // decides nothing, so it only lets `w` win where both take the same type there.
  auto beats = [&](const Viable &w, const Viable &c) {
    bool better = false;
    for (size_t j = 0; j < n; ++j) {
      unsigned fw = w.fits[j], fc = c.fits[j];
      if (fw == Fit::Unknown || fc == Fit::Unknown) {
        const TypeRef &a = candidates[w.index][j].type, &b = candidates[c.index][j].type;
        if (a.name != b.name || a.element != b.element)
          return false;
        continue;
      }
      if (fw > fc)
        return false;
      better = better || fw < fc;
    }
    return better;
  };
  for (const Viable &w : viable) {
    if (std::all_of(viable.begin(), viable.end(), [&](const Viable &c) { return &c == &w || beats(w, c); }))
      return w.index;
  }
  return std::nullopt;
}
std::optional<TypeRef> binaryType(std::string_view op, const TypeRef &left, const TypeRef &right) {
  auto l = numeric(left), r = numeric(right);
  if (!l || !r)
    return std::nullopt;
  if (op == "<<" || op == ">>")
    return plain(left);
  int rows, columns;
  if (l->count() == 1)
    rows = r->rows, columns = r->columns;
  else if (r->count() == 1)
    rows = l->rows, columns = l->columns;
  else if (!l->matrix() && !r->matrix())
    rows = std::min(l->rows, r->rows), columns = 0; // the longer vector is cut down
  else if (l->rows == r->rows && l->columns == r->columns)
    rows = l->rows, columns = l->columns;
  else
    return std::nullopt;
  bool boolean = op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=" || op == "&&" || op == "||";
  if (boolean)
    return TypeRef{spell("bool", rows, columns), {}};
  auto scalar = combineScalars(*l, left.literal, *r, right.literal);
  if (!scalar)
    return std::nullopt;
  return TypeRef{spell(scalar->name, rows, columns), {}, scalar->literal};
}
TypeRef numberType(std::string_view literal) {
  std::string text;
  for (char c : literal)
    text.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (text.starts_with("0x"))
    return text.find('u') != std::string::npos ? TypeRef{"uint", {}} : TypeRef{"int", {}, true};
  bool real = text.find('.') != std::string::npos || text.find('e') != std::string::npos;
  if (real) {
    if (text.ends_with("h"))
      return {"half", {}};
    if (text.ends_with("lf") || text.ends_with("l"))
      return {"double", {}};
    if (text.ends_with("f"))
      return {"float", {}};
    return {"float", {}, true};
  }
  if (text.find('u') != std::string::npos)
    return {"uint", {}};
  if (text.ends_with("l"))
    return {"int", {}};
  return {"int", {}, true};
}
std::optional<TypeRef> intrinsicType(std::string_view name, const std::vector<std::optional<TypeRef>> &arguments) {
  const ref::Entry *entry = findIntrinsic(name);
  if (!entry)
    return std::nullopt;
  if (name == "mul")
    return mulType(arguments);
  // The overload with room for the arguments, or else the first.
  std::optional<Signature> signature;
  std::string_view lines = entry->detail;
  while (!lines.empty()) {
    size_t end = lines.find('\n');
    std::string_view line = lines.substr(0, end);
    lines = end == std::string_view::npos ? std::string_view() : lines.substr(end + 1);
    auto parsed = parseSignature(line, name);
    if (!parsed)
      continue;
    if (!signature)
      signature = parsed;
    if (parsed->parameters.size() == arguments.size()) {
      signature = parsed;
      break;
    }
  }
  if (!signature || signature->returns.name.empty())
    return std::nullopt;
  const std::string &returns = signature->returns.name;
  // The type the arguments give a generic parameter: the operands of T taken together, as an operation would.
  auto generic = [&](auto matches) -> std::optional<TypeRef> {
    std::optional<TypeRef> result;
    for (size_t j = 0; j < arguments.size() && j < signature->parameters.size(); ++j) {
      if (!matches(signature->parameters[j].type.name))
        continue;
      if (!arguments[j])
        return std::nullopt;
      result = result ? binaryType("+", *result, *arguments[j]) : arguments[j];
      if (!result)
        return std::nullopt;
    }
    return result;
  };
  auto isT = [](const std::string &type) { return type == "T"; };
  if (returns == "T") {
    auto type = generic(isT);
    return type ? std::optional(plain(*type)) : std::nullopt;
  }
  if (returns == "floatN" || returns == "floatMxN") {
    auto type = generic([](const std::string &type) { return type.starts_with("float") && !numericShape(type); });
    auto shape = type ? numeric(*type) : std::nullopt;
    if (!shape)
      return std::nullopt;
    Scalar kind = kindOf(shape->scalar);
    std::string scalar = kind == Scalar::Half || kind == Scalar::Double ? shape->scalar : "float";
    if (returns == "floatMxN")
      return TypeRef{spell(scalar, shape->columns > 0 ? shape->columns : shape->rows, shape->columns > 0 ? shape->rows : 0), {}};
    return TypeRef{spell(scalar, shape->rows, 0), {}};
  }
  // A scalar returned for each component of a T argument, as by sign or asfloat; all and any answer for the whole.
  bool componentwise = name != "all" && name != "any" && std::any_of(signature->parameters.begin(), signature->parameters.end(), [](const Parameter &p) { return p.type.name == "T"; });
  if (componentwise && numericShape(returns) && numericShape(returns)->rows == 1) {
    auto type = generic(isT);
    auto shape = type ? numeric(*type) : std::nullopt;
    if (!shape)
      return std::nullopt;
    return TypeRef{spell(returns, shape->rows, shape->columns), {}};
  }
  return signature->returns;
}
} // namespace sls::hlsl
