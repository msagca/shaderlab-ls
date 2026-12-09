#pragma once
#include <common/text.hpp>
#include <hlsl/preprocessor.hpp>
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
  std::string detail; // declaration text, whitespace collapsed; with the expansion of a macro used in it
  std::string attributes; // a function's [attributes] as written, whitespace collapsed: [numthreads(8, 8, 1)]
  std::string container; // struct or cbuffer name for fields/members; a method's struct
  std::string doc; // the comment above the declaration, or after it on the same line, without comment markers
  bool zeroParams = false; // macro declared as NAME()
  bool active = true; // false inside code an #if leaves out of the variant analyzed
  // Declared by a macro's expansion, as UNITY_VERTEX_INPUT_INSTANCE_ID declares instanceID: `nameSpan` is then where the
  // macro is used, whose text is not the name.
  bool expanded = false;
};
struct HlslScan {
  std::vector<HlslPragma> pragmas;
  std::vector<HlslInclude> includes;
  std::vector<HlslDecl> decls;
  std::vector<hlsl::Macro> macros; // what each #define declares, in order, in every #if branch
};
// A light, error-tolerant scan of HLSL in source[range]. It does not evaluate the preprocessor's conditions:
// declarations in every #if branch are reported. It does expand the macros whose definitions it knows: its own
// #defines, in order, over `macros`, which looks up those of the files it includes. Of a macro defined more than once, as in the
// branches of an #if, one that expands to something is kept, so that what any branch declares is found. A use of a
// macro it doesn't know is read as it is written. Spans are offsets into `source`, and the span of a struct's or
// cbuffer's member lies within the span of the struct or cbuffer.
HlslScan scanHlsl(std::string_view source, Span range, const hlsl::MacroExpander::Lookup &macros = {});
} // namespace sls
