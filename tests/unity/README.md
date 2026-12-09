# Tests against Unity's preprocessor

Each `.shader` here declares a marker, `float sls_d_<name>;` or `float sls_u_<name>;`, in each branch of its `#if`s.
`tools/unity-defines` preprocesses the shader in Unity for each `// capture: <platform> [KEYWORD ...]` line, every pass
and stage, and writes Unity's output to `captured/<major>.<minor>/<shader>.json`. The `unity captures` section of
`../run_tests.py` opens the shader with that platform and those keywords as settings, in a project of that Unity
version, and checks for each marker:

- Dimmed, then Unity left it out.
- A `sls_d_` marker Unity left out is dimmed. A `sls_u_` marker hangs on what the server can't know, such as the
  project's settings, the stage or a shortcut's keywords, so it is only checked the first way.

The test uses the define table bundled for the captured version, so it checks the table and the server together, and
it never runs Unity.

To capture after changing a shader here or measuring a new Unity version, run **Tools > shaderlab-ls > Capture Test
Shaders** in Unity and pick this folder: see `tools/unity-defines/README.md`. A marker's name must be unique in its
shader, a shader's capture lines must name platforms the table has, and its passes must all be in its first SubShader,
as the test counts them by their `HLSLPROGRAM` lines. A pass Unity gave no output for, such as one with a geometry
stage on Metal, which has none, is not checked.
