#pragma once
#include <shaderlab/model.hpp>
#include <string_view>
namespace sls {
// The code of the hint on a [_Prop] that names no declared property, which the quick fix declaring it looks for.
inline constexpr std::string_view kUndeclaredPropertyCode = "undeclared-property";
// Parses a .shader file into its ShaderLab structure and reports syntax and value errors.
// HLSL inside code blocks is not inspected here.
ShaderFile parseShaderLab(std::string_view source);
} // namespace sls
