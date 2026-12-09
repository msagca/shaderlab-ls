# Tests against Unity's preprocessor and compiler

The shaders here are run through Unity by `tools/unity-defines`, which writes what Unity made of each to
`captured/<major>.<minor>/<shader>.json`. The `unity captures` section of `../run_tests.py` checks the server against
it, in a project of that Unity version, with the define table bundled for that version. It checks the table and the
server together, and it never runs Unity.

## Preprocessor: what is dimmed

A shader with `// capture: <platform> [KEYWORD ...]` lines declares a marker, `float sls_d_<name>;` or
`float sls_u_<name>;`, in each branch of its `#if`s. Each pass and stage is preprocessed for each capture line. The
test opens the shader with that platform and those keywords as settings, and checks for each marker:

- Dimmed, then Unity left it out.
- A `sls_d_` marker Unity left out is dimmed. A `sls_u_` marker hangs on what the server can't know, such as the
  project's settings, the stage or a shortcut's keywords, so it is only checked the first way.

A shader's capture lines must name platforms the table has, and its passes must all be in its first SubShader, as the
test counts them by their `HLSLPROGRAM` lines. A pass Unity gave no output for, such as one with a geometry stage on
Metal, which has none, is not checked.

## Compiler: which overload a call chooses

A shader with `// compile: <platform> [KEYWORD ...]` lines has calls on lines with an `sls_o_` name, such as
`SlsNone sls_o_vec_float = vec(f);`. Each overload returns a struct of its own, and the call's result is put in a type
nothing converts to, so the compiler's error names the struct of the overload it chose, or says the call is ambiguous.
Unity reports a compile's first error only, so each such line is compiled on its own, with the others blanked. The test
checks that definition goes to the overload Unity chose, or to every overload where Unity found the call ambiguous, and
that signature help, with the call's arguments typed, shows the overload Unity chose.

## Capturing

To capture after changing a shader here or measuring a new Unity version, run **Tools > shaderlab-ls > Capture Test
Shaders** in Unity and pick this folder: see `tools/unity-defines/README.md`. A `.hlsl` file here goes next to the
shaders in both, so a shader can include it by its name. A marker's name must be unique in its shader.
