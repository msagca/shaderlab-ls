#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>
namespace sls::hlsl {
// A type as code spells it: float4, Attributes, StructuredBuffer<Foo>.
struct TypeRef {
  std::string name;
  std::string element; // the template argument: Foo for StructuredBuffer<Foo>
  // An unsuffixed literal, 1 or 1.0, whose type gives way to the other operand's in an operation and fits a
  // parameter of any numeric type.
  bool literal = false;
};
// A parameter of a function as its declaration spells it.
struct Parameter {
  TypeRef type;
  bool optional = false; // it has a default value
};
struct Signature {
  TypeRef returns; // no name where none is written, as for the intrinsic mul
  std::vector<Parameter> parameters;
};
// The signature of the function `name` in a declaration's text: "float pick(float2 x)", or one line of an
// intrinsic's, "T lerp(T x, T y, T s)". Modifiers (in, out, inout, const, ...), semantics and array sizes are left
// out of a parameter's type.
std::optional<Signature> parseSignature(std::string_view text, std::string_view name);
// How well an argument of type `from` fits a parameter of type `to`, best first, as HLSL ranks overloads: the same
// type; a promotion of the scalar (half to float); another conversion of the scalar, or a scalar to a vector; and
// a vector or matrix cut down to fewer components. None where the argument can't be passed, and Unknown where it
// can't be told, as with Unity's real, which a #define makes half or float.
enum class Fit { Exact,
  Promotion,
  Conversion,
  Truncation,
  None,
  Unknown };
Fit fit(const TypeRef &from, const TypeRef &to);
// The overload that `arguments` choose among `candidates`, as an index into them: the one that fits every argument at
// least as well as each other candidate, and one argument better. An argument of unknown type decides nothing, so
// candidates that differ in that parameter can't be told apart. Nullopt when no candidate wins. With `more`, the call
// is still being typed and has more arguments to come, so a candidate needs a parameter past them.
std::optional<size_t> chooseOverload(const std::vector<std::vector<Parameter>> &candidates, const std::vector<std::optional<TypeRef>> &arguments, bool more = false);
// The type of `left op right`, for an operator such as +, == or &&; nullopt where the operands don't say.
std::optional<TypeRef> binaryType(std::string_view op, const TypeRef &left, const TypeRef &right);
// The type of a literal number: 1 is a literal int, 1.0 a literal float, 1u a uint and 1.0h a half.
TypeRef numberType(std::string_view literal);
// The type the intrinsic `name` returns for these arguments, from the signatures in its reference entry: T for the
// type of its T arguments, floatN for a float of their size. Nullopt for an unknown intrinsic or arguments that
// don't say.
std::optional<TypeRef> intrinsicType(std::string_view name, const std::vector<std::optional<TypeRef>> &arguments);
} // namespace sls::hlsl
