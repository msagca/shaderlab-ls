#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
namespace sls {
// .shader, .compute, .hlsl, .cginc and .hlslinc: the files references, renames and the index look at. GLSL is left
// to GLSL servers.
bool isShaderSource(const std::filesystem::path &path);
// Folders no one edits shaders in: what Unity, IDEs and version control generate, and Unity's hidden folders - a
// name starting with '.' or ending with '~' - which it does not import.
bool isSkippedFolder(const std::filesystem::path &name);
// A file's contents, read again only when its modification time changes. The same version of a file is the same
// string while it stays among the files read last, so the same pointer means the file has not changed; a new one
// may still be the same text, read again.
std::shared_ptr<const std::string> readCached(const std::filesystem::path &path);
// How many directory entries a walk of the workspace reads before it stops: `limit`, or less when the environment
// variable SHADERLAB_LS_MAX_WALK says so, which the tests use to reach the limit without a huge workspace.
size_t walkLimit(size_t limit);
// Whether `path` is in one of `roots`, outside the folders isSkippedFolder() names.
bool underRoots(const std::filesystem::path &path, const std::vector<std::filesystem::path> &roots);
} // namespace sls
