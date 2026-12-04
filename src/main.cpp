#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#endif
#include <analysis/analysis.hpp>
#include <analysis/hlsl_check.hpp>
#include <common/util.hpp>
#include <cstdio>
#include <cstring>
#include <format/formatter.hpp>
#include <iostream>
#include <iterator>
#include <lsp/features.hpp>
#include <lsp/server.hpp>
#include <lsp/transport.hpp>
#include <string>
namespace {
void printUsage() {
  std::printf(
    "shaderlab-ls %s - ShaderLab/HLSL language server for Unity\n"
    "\n"
    "Usage:\n"
    "  shaderlab-ls [--stdio]\n"
    "  shaderlab-ls --check <file> [check options]\n"
    "  shaderlab-ls --format <file|-> [format options]\n"
    "  shaderlab-ls --symbols <file> [--editor <path>]\n"
    "  shaderlab-ls --version | --help\n"
    "\n"
    "Modes:\n"
    "  --stdio                   Run the language server over stdio.\n"
    "  --check <file>            Print diagnostics for a .shader, .compute,\n"
    "                            .hlsl or .cginc file; exit 1 on errors.\n"
    "                            An include file is compiled on its own.\n"
    "  --format <file|->         Print the formatted file (- reads stdin);\n"
    "                            exit 1 if it can't be formatted.\n"
    "  --symbols <file>          Print the file's document symbols as\n"
    "                            JSON, as textDocument/documentSymbol\n"
    "                            answers them.\n"
    "\n"
    "Check options:\n"
    "  --editor <path>           Unity editor to take includes from.\n"
    "  --dxc <library>           DXC library to try first.\n"
    "  --compiler <name>         auto (default), fxc, dxc or none.\n"
    "\n"
    "Format options:\n"
    "  --assume-filename <path>  Where stdin's text lives, which picks\n"
    "                            the .clang-format that applies.\n"
    "  --clang-format <exe>      The clang-format to format with.\n",
    SHADERLAB_LS_VERSION);
}
// Windows opens the standard streams in text mode, which would rewrite the newlines of a formatted file.
void binaryStdout() {
#ifdef _WIN32
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}
void binaryStdin() {
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
#endif
}
int formatFile(const std::string &file, const std::string &assumeFilename, const std::string &clangFormat) {
  binaryStdout();
  std::string source;
  if (file == "-") {
    binaryStdin();
    source.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
  } else {
    auto text = sls::readFile(std::filesystem::path(std::u8string(file.begin(), file.end())));
    if (!text) {
      std::fprintf(stderr, "Cannot read %s\n", file.c_str());
      return 2;
    }
    source = std::move(*text);
  }
  const std::string &styleFor = file == "-" ? assumeFilename : file;
  std::filesystem::path stylePath(std::u8string(styleFor.begin(), styleFor.end()));
  sls::FormatOptions options = sls::resolveStyle(stylePath, clangFormat);
  // Text with no name of its own - stdin without --assume-filename - is taken for ShaderLab.
  sls::DocumentKind kind = styleFor.empty() ? sls::DocumentKind::ShaderLab : sls::documentKindFor(stylePath);
  sls::FormatResult result = kind == sls::DocumentKind::ShaderLab ? sls::formatShaderLab(source, options)
                                                                  : sls::formatCode(source, options);
  if (!result.ok) {
    std::fprintf(stderr, "shaderlab-ls: can't format %s: %s\n", file == "-" ? "stdin" : file.c_str(), result.error.c_str());
    return 1;
  }
  std::fwrite(result.text.data(), 1, result.text.size(), stdout);
  return 0;
}
const char *severityName(sls::Severity severity) {
  switch (severity) {
  case sls::Severity::Error:
    return "error";
  case sls::Severity::Warning:
    return "warning";
  case sls::Severity::Information:
    return "info";
  case sls::Severity::Hint:
    return "hint";
  }
  return "";
}
// A message of several lines, such as FXC's list of candidate functions, is printed on one, so that every line of
// --check's output is a whole `file:line:col: severity: message [code]` diagnostic.
std::string oneLine(std::string_view message) {
  std::string out;
  for (size_t start = 0; start <= message.size();) {
    size_t end = message.find('\n', start);
    if (end == std::string_view::npos)
      end = message.size();
    std::string_view part = sls::trim(message.substr(start, end - start));
    start = end + 1;
    if (part.empty())
      continue;
    if (!out.empty())
      out += out.back() == ':' ? " " : "; ";
    out += part;
  }
  return out;
}
sls::CompilerChoice compilerChoice(std::string_view name) {
  if (name == "fxc")
    return sls::CompilerChoice::Fxc;
  if (name == "dxc")
    return sls::CompilerChoice::Dxc;
  if (name == "none")
    return sls::CompilerChoice::None;
  return sls::CompilerChoice::Auto;
}
int check(const std::string &file, const std::string &editor, const std::string &dxc, const std::string &compiler) {
  std::filesystem::path path(std::u8string(file.begin(), file.end()));
  auto text = sls::readFile(path);
  if (!text) {
    std::fprintf(stderr, "Cannot read %s\n", file.c_str());
    return 2;
  }
  auto analysis = sls::analyze(std::filesystem::absolute(path), std::move(*text));
  sls::CheckOptions options;
  options.editorOverride = std::filesystem::path(std::u8string(editor.begin(), editor.end()));
  options.dxcLibrary = std::filesystem::path(std::u8string(dxc.begin(), dxc.end()));
  options.compiler = compilerChoice(compiler);
  // The editor only preprocesses an include file, whose code may use what its includers declare. Here the file is
  // all there is to check, so it is compiled as it stands.
  options.compileIncludeFiles = true;
  std::vector<sls::Diagnostic> diagnostics = analysis->diagnostics;
  if (sls::canCompileHlsl(analysis->path, options)) {
    auto compiled = sls::checkHlsl(*analysis, options, [] { return false; });
    diagnostics.insert(diagnostics.end(), compiled.begin(), compiled.end());
  } else if (options.compiler != sls::CompilerChoice::None) {
    std::fprintf(stderr, "No HLSL compiler: FXC exists on Windows only, and no DXC was found (see --dxc).\n");
  }
  int errors = 0;
  for (const sls::Diagnostic &diagnostic : diagnostics) {
    sls::Position position = analysis->lines.toPosition(analysis->text, diagnostic.span.begin, sls::Encoding::Utf8);
    std::printf("%s:%d:%d: %s: %s [%s%s%s]\n", file.c_str(), position.line + 1, position.character + 1, severityName(diagnostic.severity), oneLine(diagnostic.message).c_str(), diagnostic.source.c_str(), diagnostic.code.empty() ? "" : " ", diagnostic.code.c_str());
    if (diagnostic.severity == sls::Severity::Error)
      ++errors;
  }
  return errors > 0 ? 1 : 0;
}
// A batch client such as a documentation build gets the symbols without an LSP session. Positions are in UTF-16
// code units, as a client that negotiates nothing gets them from the server.
int symbols(const std::string &file, const std::string &editor) {
  std::filesystem::path path(std::u8string(file.begin(), file.end()));
  auto text = sls::readFile(path);
  if (!text) {
    std::fprintf(stderr, "Cannot read %s\n", file.c_str());
    return 2;
  }
  auto analysis = sls::analyze(std::filesystem::absolute(path), std::move(*text));
  sls::FeatureContext context;
  context.editorOverride = std::filesystem::path(std::u8string(editor.begin(), editor.end()));
  binaryStdout();
  std::string json = sls::documentSymbols(*analysis, context).dump(2) + "\n";
  std::fwrite(json.data(), 1, json.size(), stdout);
  return 0;
}
} // namespace
int main(int argc, char **argv) {
#ifndef _WIN32
  // clang-format may exit before it has read all of its input; that must not take the server with it.
  std::signal(SIGPIPE, SIG_IGN);
#endif
  std::string checkFile;
  std::string symbolsFile;
  std::string formatPath;
  std::string editor;
  std::string assumeFilename;
  std::string clangFormat;
  std::string dxc;
  std::string compiler;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--version") == 0) {
      std::printf("shaderlab-ls %s\n", SHADERLAB_LS_VERSION);
      return 0;
    }
    if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
      printUsage();
      return 0;
    }
    if (std::strcmp(argv[i], "--check") == 0 && i + 1 < argc) {
      checkFile = argv[++i];
    } else if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) {
      symbolsFile = argv[++i];
    } else if (std::strcmp(argv[i], "--editor") == 0 && i + 1 < argc) {
      editor = argv[++i];
    } else if (std::strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
      formatPath = argv[++i];
    } else if (std::strcmp(argv[i], "--assume-filename") == 0 && i + 1 < argc) {
      assumeFilename = argv[++i];
    } else if (std::strcmp(argv[i], "--clang-format") == 0 && i + 1 < argc) {
      clangFormat = argv[++i];
    } else if (std::strcmp(argv[i], "--dxc") == 0 && i + 1 < argc) {
      dxc = argv[++i];
    } else if (std::strcmp(argv[i], "--compiler") == 0 && i + 1 < argc) {
      compiler = argv[++i];
    } else if (std::strcmp(argv[i], "--stdio") != 0) {
      std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
      printUsage();
      return 2;
    }
  }
  if (!formatPath.empty())
    return formatFile(formatPath, assumeFilename, clangFormat);
  if (!checkFile.empty())
    return check(checkFile, editor, dxc, compiler);
  if (!symbolsFile.empty())
    return symbols(symbolsFile, editor);
  sls::Transport transport;
  sls::Server server(transport);
  return server.run();
}
