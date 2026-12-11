# Using shaderlab-ls

## Command line

```text
shaderlab-ls [--stdio]
shaderlab-ls --check <file> [check options]
shaderlab-ls --format <file|-> [format options]
shaderlab-ls --symbols <file> [--editor <path>]
shaderlab-ls --version | --help
```

Modes:

| option | effect |
| --- | --- |
| `--stdio` | Run the language server over stdio (the default). |
| `--check <file>` | Print diagnostics for a `.shader`, `.compute`, `.hlsl` or `.cginc` file, one per line as `file:line:column: severity: message [source code]`; exit 1 on errors. An include file is compiled on its own, so a name it takes from the files that include it is reported as undeclared. A `.cginc` gets the files Unity includes in CGPROGRAM code. |
| `--format <file\|->` | Print the formatted file (`-` reads stdin); exit 1 if it can't be formatted. |
| `--symbols <file>` | Print the file's [document symbols](#document-symbols) as JSON, as `textDocument/documentSymbol` answers them, with positions in UTF-16 code units. `--editor` picks the Unity editor its includes come from. |

Check options:

| option | effect |
| --- | --- |
| `--editor <path>` | Unity editor to take includes from. |
| `--dxc <library>` | DXC library to try first. |
| `--compiler <name>` | `auto` (default), `fxc`, `dxc` or `none`. |

Format options:

| option | effect |
| --- | --- |
| `--assume-filename <path>` | Where stdin's text lives, which picks the `.clang-format` that applies. |
| `--clang-format <exe>` | The clang-format to format with. |

## Document symbols

`textDocument/documentSymbol` gives a `.shader` file's Shader, Properties, SubShaders, Passes and code blocks, and in
the code its functions, structs, cbuffers, global variables and `#define`s. A struct's fields and methods, and a
cbuffer's variables, are its children. Each symbol's `range` is its whole declaration, from its attributes through its
closing brace, `};` or the end of its `#define`; `selectionRange` is its name. Its `detail` is the declaration as
written, without its macros expanded, except for a name that only a macro's expansion declares, such as the
`instanceID` of `UNITY_VERTEX_INPUT_INSTANCE_ID`: its `detail` is the expansion.

A function at file scope may also carry a `shaderlab` object, which the protocol leaves room for and clients that
don't know it ignore. An entry point whose function an included file defines gets a symbol of its own, on its
`#pragma` line since a symbol can't point into another file, with the function's signature as `detail`.

| Property | Meaning |
| --- | --- |
| `stage` | The stage it is the entry point of, when a `#pragma vertex`, `fragment`, `geometry`, `hull`, `domain`, `kernel` or `surface` names it: in a `.shader`, the pragma of a block that sees the function. |
| `attributes` | Its attributes as written, such as `[numthreads(GROUP_SIZE, 1, 1)]`. |
| `numthreads` | The arguments of its `numthreads` attribute as written: `GROUP_SIZE, 1, 1`. |
| `numthreadsResolved` | Those arguments worked out, `[64, 1, 1]`, through the `#define`s and `static const`s of the file and the files it includes, and the macros its `#pragma kernel` lines define. Missing when a name can't be worked out, or when the kernel's pragmas give different sizes. |
| `definedIn` | For an entry point an included file defines: that file, as the document's `#include` names it, or else by its path from the document's folder. |
| `definedAt` | The line of the function's name in that file, counted from 0 as LSP positions are. |

```json
{"name": "Main", "kind": 12, "detail": "void Main(uint3 groupId : SV_GroupID)",
 "shaderlab": {"stage": "kernel", "attributes": "[numthreads(GROUP_SIZE, 1, 1)]",
               "numthreads": "GROUP_SIZE, 1, 1", "numthreadsResolved": [64, 1, 1]}}
```

## Settings

Pass as `initializationOptions`, or later through `workspace/didChangeConfiguration` (optionally under a `shaderlab`
key):

| Setting | Default | Meaning |
| --- | --- | --- |
| `clangFormatPath` | auto | The clang-format to format with. A run that takes over 10 seconds is stopped. |
| `dxcPath` | auto | The DXC library (`dxcompiler.dll`, `libdxcompiler.so`) to try first. |
| `unityEditorPath` | auto | Unity install to take built-in includes and packages from. |
| `keywords` | `[]` | Shader keywords to treat as enabled when compiling. A keyword of a `multi_compile_*` shortcut such as `multi_compile_fog` is otherwise neither on nor off: Unity doesn't say which of them its default variant has. Keywords that raise the target, such as `INSTANCING_ON`, and `#pragma target 4.5 KEYWORD` raise it in the variants that have them. |
| `defines` | `[]` | Extra macros for every compile, as `NAME` or `NAME=VALUE`. |
| `platform` | `d3d11` | The platform whose macros decide which `#if` branches are compiled and which a compile sees: `d3d11`, `d3d12`, `vulkan-windows`, `vulkan-linux`, `vulkan-android`, `glcore-windows`, `glcore-linux`, `gles3-android`, `gles3-web`, `metal-macos`, `metal-ios` or `webgpu-web`. The macros come from tables measured in Unity and built into the server, one for each Unity version (the project's, or the newest when there is none for it). A platform no table has leaves Unity's `SHADER_API_*` names unknown, so no code under them is dimmed. A compute shader gets what Unity was measured to define for compute shaders, on the platforms the table measured it for; elsewhere, what its target adds, `SHADER_TARGET` included, is not known. |
| `diagnostics.compiler` | `auto` | `auto`, `fxc`, `dxc` or `none`. |
| `diagnostics.delay` | `400` | Milliseconds to wait after an edit before compiling. |
| `indexCache` | `true` | Where the index is saved between sessions: `true` for the user's cache folder, `false` for nowhere, or a folder. |
| `semanticTokens` | `true` | `true` or `false` for all languages, or `{"shaderlab": ..., "hlsl": ..., "glsl": ...}` for each. |
