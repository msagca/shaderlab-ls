#pragma once
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
namespace sls {
bool iequals(std::string_view a, std::string_view b);
bool istartsWith(std::string_view text, std::string_view prefix);
std::string toLower(std::string_view text);
std::string_view trim(std::string_view text);
bool isIdentStart(char c);
bool isIdentChar(char c);
std::optional<std::string> readFile(const std::filesystem::path &path);
std::filesystem::path uriToPath(std::string_view uri);
std::string pathToUri(const std::filesystem::path &path);
// Absolute, lexically normal, forward slashes, and lowercase where the file system ignores case: for comparing paths.
std::string pathKey(const std::filesystem::path &path);
// Absolute path with forward slashes, preserving case: for #line directives and display.
std::string displayPath(const std::filesystem::path &path);
// The path as UTF-8, as it is spelled. Never path::string(): on Windows that converts to the ANSI code page, and
// throws for a character the code page has no mapping for, such as an emoji in a folder name.
std::string utf8(const std::filesystem::path &path);
// A path from UTF-8 text, such as JSON or a key from pathKey. Constructing one from a std::string directly reads it in
// the ANSI code page on Windows, which garbles anything outside ASCII and throws for some of it.
std::filesystem::path pathFromUtf8(std::string_view text);
// An environment variable's value, empty when it is not set.
std::string environmentVariable(const char *name);
} // namespace sls
