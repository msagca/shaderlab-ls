#pragma once
#include <common/text.hpp>
#include <string>
#include <string_view>
#include <vector>
namespace sls {
struct PragmaArg {
  std::string text;
  Span span;
};
struct HlslPragma {
  std::string name;
  Span nameSpan;
  std::vector<PragmaArg> args;
  Span span; // whole directive line
};
struct HlslInclude {
  std::string path;
  Span pathSpan; // inside the quotes
  Span span;
  bool withPragmas = false;
};
enum class DeclKind { Function,
  Struct,
  CBuffer,
  Variable,
  Field,
  Macro };
struct HlslDecl {
  DeclKind kind = DeclKind::Variable;
  std::string name;
  Span nameSpan;
  // The whole declaration: from its attributes or type to the end of its body, the ';' after a struct's closing
  // brace or the end of a #define. A declaration whose body never closes ends where its header does.
  Span span;
  std::string detail; // declaration text, whitespace collapsed
  std::string attributes; // a function's [attributes] as written, whitespace collapsed: [numthreads(8, 8, 1)]
  std::string container; // struct or cbuffer name for fields/members; a method's struct
  std::string doc; // the comment above the declaration, or after it on the same line, without comment markers
  bool zeroParams = false; // macro declared as NAME()
  bool active = true; // false inside code an #if leaves out of the variant analyzed
};
struct HlslScan {
  std::vector<HlslPragma> pragmas;
  std::vector<HlslInclude> includes;
  std::vector<HlslDecl> decls;
};
// A light, error-tolerant scan of HLSL in source[range]. It does not evaluate the preprocessor:
// declarations in every #if branch are reported. Spans are offsets into `source`, and the span of a struct's or
// cbuffer's member lies within the span of the struct or cbuffer.
HlslScan scanHlsl(std::string_view source, Span range);
} // namespace sls
