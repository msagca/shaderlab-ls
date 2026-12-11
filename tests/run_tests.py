"""End-to-end tests: drives shaderlab-ls over stdio like an editor would.

Usage: python tests/run_tests.py path/to/shaderlab-ls.exe
"""

import json
import os
import pathlib
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

FIXTURES = pathlib.Path(__file__).parent / "fixtures"


class Client:
    def __init__(self, exe, env=None):
        environment = dict(os.environ, **env) if env else None
        self.proc = subprocess.Popen([exe, "--stdio"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=environment)
        self.messages = queue.Queue()
        self.next_id = 1
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        stream = self.proc.stdout
        while True:
            length = None
            while True:
                line = stream.readline()
                if not line:
                    return
                line = line.strip()
                if not line:
                    break
                name, _, value = line.decode().partition(":")
                if name.lower() == "content-length":
                    length = int(value)
            self.messages.put(json.loads(stream.read(length)))

    def send(self, message):
        body = json.dumps(message).encode()
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.proc.stdin.flush()

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def request(self, method, params, timeout=10):
        request_id = self.next_id
        self.next_id += 1
        self.send({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params})
        deadline = time.time() + timeout
        while time.time() < deadline:
            message = self.messages.get(timeout=deadline - time.time())
            if message.get("id") == request_id:
                if "error" in message:
                    raise AssertionError(f"{method} failed: {message['error']}")
                return message["result"]
            self.pending.append(message)
        raise AssertionError(f"{method} timed out")

    pending = []

    def diagnostics(self, uri, count, timeout=15):
        """Returns the `count`-th publishDiagnostics for uri (the first is syntax-only, the second includes FXC)."""
        seen = 0
        deadline = time.time() + timeout
        backlog = list(self.pending)
        self.pending.clear()
        while time.time() < deadline:
            message = backlog.pop(0) if backlog else self.messages.get(timeout=deadline - time.time())
            if message.get("method") == "textDocument/publishDiagnostics" and message["params"]["uri"] == uri:
                seen += 1
                if seen == count:
                    return message["params"]["diagnostics"]
        raise AssertionError(f"diagnostics for {uri} timed out")


def uri_for(path):
    return path.resolve().as_uri()


failures = []
# Set from the server's startup log. Shaders compile with FXC where it exists (Windows) and DXC elsewhere; with
# neither, HLSL is not compiled, there is one publishDiagnostics per document instead of two, and the compile checks
# below do not apply.
compiler = None  # "fxc" or "dxc": what a shader without #pragma use_dxc compiles with
has_dxc = False


def find_dxc():
    """A DXC to test with: $SHADERLAB_LS_TEST_DXC, else the newest Unity editor's on Windows. None leaves it to the
    server, which then looks on the system's library path."""
    if os.environ.get("SHADERLAB_LS_TEST_DXC"):
        return os.environ["SHADERLAB_LS_TEST_DXC"]
    if sys.platform == "win32":
        hub = pathlib.Path(os.environ.get("ProgramFiles", r"C:\Program Files"), "Unity", "Hub", "Editor")
        editors = sorted(hub.glob("*/Editor/Data/Tools/dxcompiler.dll"))
        if editors:
            return str(editors[-1])
    return None


def find_editor():
    """A Unity editor folder for --editor: $SHADERLAB_LS_TEST_EDITOR, else the newest installed with Unity Hub on
    Windows. None when there is none, and the checks that need Unity's include files are skipped."""
    if os.environ.get("SHADERLAB_LS_TEST_EDITOR"):
        return os.environ["SHADERLAB_LS_TEST_EDITOR"]
    if sys.platform == "win32":
        hub = pathlib.Path(os.environ.get("ProgramFiles", r"C:\Program Files"), "Unity", "Hub", "Editor")
        editors = sorted(hub.glob("*/Editor/Data/Resources/CGIncludes/UnityShaderUtilities.cginc"))
        if editors:
            return str(editors[-1].parents[3])
    return None


def diags(client, uri, timeout=15):
    """The diagnostics of the last pass: the compiler's where there is one, the syntax ones where there is not."""
    return client.diagnostics(uri, 2 if compiler else 1, timeout=timeout)


def skip(description, why="no HLSL compiler"):
    print(f"  [skip] {description} ({why})")


def check(condition, description):
    status = "ok  " if condition else "FAIL"
    print(f"  [{status}] {description}")
    if not condition:
        failures.append(description)


def has(diagnostics, line, fragment, severity=None, source=None):
    for d in diagnostics:
        if d["range"]["start"]["line"] == line - 1 and fragment in d["message"]:
            if severity is not None and d["severity"] != severity:
                continue
            if source is not None and d.get("source") != source:
                continue
            return True
    return False


def labels(result):
    items = result["items"] if isinstance(result, dict) else result
    return {item["label"] for item in items}


def open_doc(client, path):
    uri = uri_for(path)
    client.notify("textDocument/didOpen", {
        "textDocument": {"uri": uri, "languageId": "shaderlab", "version": 1, "text": path.read_text(encoding="utf-8")}
    })
    return uri


def main():
    exe = sys.argv[1]
    client = Client(exe)
    init = client.request("initialize", {
        "processId": None,
        "rootUri": None,
        "capabilities": {
            "general": {"positionEncodings": ["utf-16"]},
            "textDocument": {"completion": {"completionItem": {"snippetSupport": True}}},
        },
        "initializationOptions": {"diagnostics": {"delay": 0}, "indexCache": False, **({"dxcPath": find_dxc()} if find_dxc() else {})},
    })
    client.notify("initialized", {})
    global compiler, has_dxc
    log = " ".join(m["params"]["message"] for m in client.pending if m.get("method") == "window/logMessage")
    has_dxc = "DXC (" in log
    compiler = "fxc" if "FXC (" in log else "dxc" if has_dxc else None

    print("initialize")
    caps = init["capabilities"]
    check(caps["positionEncoding"] == "utf-16", "negotiates utf-16")
    check(caps["hoverProvider"] and caps["definitionProvider"] and caps["documentSymbolProvider"] and caps["referencesProvider"]
          and caps["documentHighlightProvider"] and caps["renameProvider"]["prepareProvider"], "advertises features")

    print("errors.shader")
    errors = FIXTURES / "errors.shader"
    uri = open_doc(client, errors)
    d = diags(client, uri)
    check(has(d, 7, "Unknown property type 'Float2'", 1), "unknown property type")
    check(has(d, 8, "default value of a Color property", 1), "property default value shape")
    check(has(d, 13, "Invalid PreviewType value 'Cube'", 2), "closed tag values")
    check(has(d, 14, "Invalid value 'Sideways' for Cull", 1), "command values")
    check(has(d, 16, "'_Missing' is not declared", 4), "undeclared property references are hints")
    check(has(d, 21, "Invalid ColorMask channels 'RGBX'", 1), "ColorMask channels")
    check(has(d, 22, "Offset <factor>, <units>", 1), "Offset arity")
    check(has(d, 25, "from 0 through 255", 1), "Stencil Ref range")
    check(has(d, 26, "Invalid comparison operation 'Sometimes'", 1), "Stencil comparison values")
    check(has(d, 32, "Unknown #pragma target value", 2), "pragma target values")
    if compiler:
        # FXC says "undeclared identifier", DXC "use of undeclared identifier".
        check(has(d, 35, "undeclared identifier 'undefinedThing'", 1, compiler), f"{compiler} error mapped into the Pass")
        compiled = [x for x in d if "undefinedThing" in x["message"]]
        # "            float4 frag() : SV_Target { /* é */ return _Color * " is 64 UTF-16 units.
        check(bool(compiled) and compiled[0]["range"]["start"]["character"] == 64,
              f"{compiler} byte columns converted to UTF-16")
    else:
        skip("compile errors mapped into the Pass")
    check(not any(x["range"]["start"]["line"] == 14 for x in d), "valid Blend with a property reference")
    missing = next((x for x in d if "'_Missing' is not declared" in x["message"]), None)
    fixes = client.request("textDocument/codeAction", {"textDocument": {"uri": uri}, "range": missing["range"] if missing else {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 0}},
                                                       "context": {"diagnostics": [missing] if missing else []}})
    fix = next((a for a in fixes if a["title"] == "Declare _Missing in Properties"), None)
    edit = fix["edit"]["changes"][uri][0] if fix else {}
    check(fix is not None and fix["kind"] == "quickfix" and '_Missing ("_Missing", Float) = 0' in edit.get("newText", ""),
          "a quick fix declares an undeclared property")
    check(missing is not None and missing.get("code") == "undeclared-property", "found by the hint's code, not its wording")
    if compiler:
        # Published at once on an edit, before the next compile: the last compile's errors move with the code.
        text = errors.read_text(encoding="utf-8")
        added = "// three lines, long enough that the old offsets would land lines earlier\n" * 3
        client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": added + text}]})
        d = client.diagnostics(uri, 1)
        moved = [x for x in d if "undefinedThing" in x["message"]]
        check(has(d, 38, "undeclared identifier 'undefinedThing'", 1, compiler) and moved[0]["range"]["start"]["character"] == 64,
              "a compile error moves down with the lines added above it")
        # Version 2's own compile publishes next; taken here, it can't be mistaken for what version 3 publishes.
        client.diagnostics(uri, 1)
        edited = added + text.replace("undefinedThing", "undefinedThing2")
        client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 3}, "contentChanges": [{"text": edited}]})
        d = client.diagnostics(uri, 1)
        check(not any("'undefinedThing'" in x["message"] for x in d), "and one on code that was edited goes until the next compile")
        client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": 4}, "contentChanges": [{"text": text}]})
        diags(client, uri)
    else:
        skip("compile errors moving with an edit")

    print("valid.shader")
    valid_uri = open_doc(client, FIXTURES / "valid.shader")
    d = diags(client, valid_uri)
    faded = [x for x in d if x.get("tags") == [1]]
    d = [x for x in d if x.get("tags") != [1]]
    check(d == [], "no diagnostics for a valid shader: " + "; ".join(x["message"] for x in d))
    check([(x["range"]["start"]["line"], x["severity"]) for x in faded] == [(67, 4)],
          "the #ifdef branch the default variant leaves out is faded, and nothing else")

    print("variants")
    variant_uri = uri_for(FIXTURES / "unsaved_variant.shader")
    # An error only the _EMISSION variant compiles.
    variant_text = (FIXTURES / "valid.shader").read_text(encoding="utf-8").replace("_BaseColor * 2.0", "_BaseColor * missingInEmission")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": variant_uri, "languageId": "shaderlab", "version": 1, "text": variant_text}})
    diags(client, variant_uri)

    def actions_on(line, diagnostics=()):
        return client.request("textDocument/codeAction", {"textDocument": {"uri": variant_uri},
                              "range": {"start": {"line": line, "character": 0}, "end": {"line": line, "character": 0}},
                              "context": {"diagnostics": list(diagnostics)}})

    compiled = []

    def faded_lines():
        found = diags(client, variant_uri)
        compiled[:] = [x["message"] for x in found if x.get("source") in ("fxc", "dxc")]
        return sorted(x["range"]["start"]["line"] for x in found if x.get("tags") == [1])

    titles = [a["title"] for a in actions_on(46)]
    check(titles == ["Check the variant with _EMISSION"], "a keyword set offers its other variants: " + str(titles))
    check([a["title"] for a in actions_on(47)] == ["Check the variant with _ALPHATEST_ON"], "so does a lone shader_feature")
    emission = actions_on(46)[0]["command"]
    client.request("workspace/executeCommand", {"command": emission["command"], "arguments": emission["arguments"]})
    check(faded_lines() == [69], "the chosen variant decides which branch is faded")
    if compiler:
        check(any("missingInEmission" in m and "[variant: _EMISSION]" in m for m in compiled), "and is the one compiled, named on what it reports")
    else:
        skip("the chosen variant is compiled")
    titles = [a["title"] for a in actions_on(46)]
    check(titles == ["Check the variant without _EMISSION", "Check the default variant again"], "and can be undone: " + str(titles))
    client.request("workspace/executeCommand", {"command": emission["command"], "arguments": [variant_uri]})
    check(faded_lines() == [67] and not compiled, "back to the default variant, which has no such error")

    include_uri = uri_for(FIXTURES / "unsaved_conditions.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": include_uri, "languageId": "hlsl", "version": 1, "text": "\n".join([
        "#define ON 1",
        "#if ON == 2",
        "float never;",
        "#endif",
        "#ifdef DEFINED_BY_THE_INCLUDER",
        "float maybe;",
        "#endif",
        "#if !defined(ON) || defined(SHADER_API_D3D11) && 0",
        "float neither;",
        "#elif 1",
        "float always;",
        "#else",
        "float after;",
        "#endif",
    ])}})
    hints = [x["range"]["start"]["line"] for x in client.diagnostics(include_uri, 1) if x.get("tags") == [1]]
    check(hints == [2, 8, 12], "an include file fades what is false for certain, not what its includer may define: " + str(hints))

    unity_defines_uri = uri_for(FIXTURES / "unsaved_unity_defines.shader")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": unity_defines_uri, "languageId": "shaderlab", "version": 1, "text": "\n".join([
        'Shader "U" { SubShader { Pass { HLSLPROGRAM',
        "#ifdef SHADER_API_DX11",
        "float dx11;",
        "#endif",
        "#if defined(SHADER_AVAILABLE_DERIVATIVES) && SHADER_REQUIRE_DERIVATIVES",
        "float derivatives;",
        "#endif",
        "#ifndef SHADER_API_D3D11",
        "float notD3D11;",
        "#endif",
        "#ifdef DEFINED_BY_NOBODY",
        "float nobody;",
        "#endif",
        "ENDHLSL } } }",
    ])}})
    hints = [x["range"]["start"]["line"] for x in client.diagnostics(unity_defines_uri, 1) if x.get("tags") == [1]]
    check(hints == [8, 11], "a program fades what Unity's platform and target defines may turn on only when it is sure: " + str(hints))

    variant_kernel = "\n".join([
        "#pragma kernel K",
        "#pragma multi_compile _ _FANCY",
        "struct S { float3 a;",
        "#ifdef _FANCY",
        "    float4 fancy;",
        "#endif",
        "};",
        "#ifdef _FANCY",
        "half4 v;",
        "#else",
        "float2 v;",
        "#endif",
        "[numthreads(1, 1, 1)] void K() { S s; s.; v.; }",
    ])
    kernel_uri = uri_for(FIXTURES / "unsaved_variant_kernel.compute")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": kernel_uri, "languageId": "hlsl", "version": 1, "text": variant_kernel}})
    last = variant_kernel.split("\n")[-1]

    def kernel_members(needle):
        position = {"line": 12, "character": last.index(needle) + len(needle)}
        return labels(client.request("textDocument/completion", {"textDocument": {"uri": kernel_uri}, "position": position}))

    check(kernel_members("s.") == {"a"}, "a field an #if leaves out of the variant is not offered")
    check("y" in kernel_members("v.") and "z" not in kernel_members("v."), "of two declarations, the one the variant compiles is used")

    # Declarations in #if branches the variant leaves out: a use goes to the one its own #if guarantees.
    guarded_kernel = "\n".join([
        "#pragma kernel K",
        "#pragma multi_compile _ _A _B",
        "#ifdef _A",
        "float Pick() { return 1; }",
        "#endif",
        "#if defined(_B)",
        "float Pick() { return 2; }",
        "#endif",
        "[numthreads(1, 1, 1)] void K() {",
        "#ifdef _B",
        "    Pick();",
        "#elif defined(_A)",
        "    Pick();",
        "#endif",
        "#if defined(_B) && defined(_C)",
        "    Pick();",
        "#endif",
        "}",
    ])
    guarded_uri = uri_for(FIXTURES / "unsaved_guarded_kernel.compute")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": guarded_uri, "languageId": "hlsl", "version": 1, "text": guarded_kernel}})
    for line, expected, branch in [(10, 6, "#ifdef _B"), (12, 3, "#elif after it"), (15, 6, "#if that ands _B with more")]:
        target = client.request("textDocument/definition", {"textDocument": {"uri": guarded_uri}, "position": {"line": line, "character": 5}})
        check(target is not None and target["range"]["start"]["line"] == expected, f"a call under {branch} goes to the definition that branch compiles")
    client.notify("textDocument/didClose", {"textDocument": {"uri": guarded_uri}})

    # A use whose own #if guarantees none of them: the variant decides, however deep each definition is nested.
    nested_kernel = "\n".join([
        "#pragma kernel K",
        "#if defined(_A)",
        "float Pick() { return 1; }",
        "#else",
        "#if defined(_B)",
        "float Pick() { return 2; }",
        "#else",
        "float Pick() { return 3; }",
        "#endif",
        "#endif",
        "[numthreads(1, 1, 1)] void K() {",
        "    Pick();",
        "}",
    ])
    nested_uri = uri_for(FIXTURES / "unsaved_nested_kernel.compute")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": nested_uri, "languageId": "hlsl", "version": 1, "text": nested_kernel}})
    target = client.request("textDocument/definition", {"textDocument": {"uri": nested_uri}, "position": {"line": 11, "character": 5}})
    check(target is not None and target["range"]["start"]["line"] == 7,
          "a call no #if guards goes to the definition the variant compiles, though it is nested deeper than another")
    client.notify("textDocument/didClose", {"textDocument": {"uri": nested_uri}})

    # Two headers of one function in #if branches, each opening its body: the declarations after it are still found.
    split_kernel = "\n".join([
        "#pragma kernel K",
        "#if defined(_A)",
        "float4 Pre(float4 p) {",
        "#elif defined(_B)",
        "float4 Pre(float4 p, uint i) {",
        "#endif",
        "    return p;",
        "}",
        "#ifdef _A",
        "float After() { return 1; }",
        "#endif",
        "[numthreads(1, 1, 1)] void K() {",
        "#ifdef _A",
        "    After();",
        "#endif",
        "}",
    ])
    split_uri = uri_for(FIXTURES / "unsaved_split_kernel.compute")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": split_uri, "languageId": "hlsl", "version": 1, "text": split_kernel}})
    target = client.request("textDocument/definition", {"textDocument": {"uri": split_uri}, "position": {"line": 13, "character": 5}})
    check(target is not None and target["range"]["start"]["line"] == 9, "a definition after a function with a header in each #if branch is found")
    outline = client.request("textDocument/documentSymbol", {"textDocument": {"uri": split_uri}})
    names = [s["name"] for s in outline]
    check(names.count("Pre") == 2 and "After" in names and "K" in names, "and each branch's header is a symbol, once: " + str(names))
    client.notify("textDocument/didClose", {"textDocument": {"uri": split_uri}})

    # A macro invoked without a semicolon, as Unity's surface shader template does: the function after it is still found.
    macro_kernel = "\n".join([
        "#pragma kernel K",
        "UNITY_INSTANCING_BUFFER_START(Props)",
        "UNITY_INSTANCING_BUFFER_END(Props)",
        "float Tint(float c) { return c; }",
        "UNITY_DECLARE_TEX2D(_Tex)",
        "[numthreads(1, 1, 1)] void K() { Tint(1); }",
    ])
    macro_uri = uri_for(FIXTURES / "unsaved_macro_kernel.compute")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": macro_uri, "languageId": "hlsl", "version": 1, "text": macro_kernel}})
    where_tint = {"textDocument": {"uri": macro_uri}, "position": {"line": 5, "character": 35}}
    target = client.request("textDocument/definition", where_tint)
    check(target is not None and target["range"]["start"]["line"] == 3, "a function after a macro invoked without a semicolon is found")
    hover = client.request("textDocument/hover", where_tint)
    check(hover is not None and "float Tint(float c)" in hover["contents"]["value"], "and its hover shows the function, not the macro")
    outline = [s["name"] for s in client.request("textDocument/documentSymbol", {"textDocument": {"uri": macro_uri}})]
    check("Tint" in outline and "K" in outline, "and both functions are symbols: " + str(outline))
    client.notify("textDocument/didClose", {"textDocument": {"uri": macro_uri}})

    # Methods of a struct, each in its own #if: a call inside the struct and one through an instance find them.
    method_kernel = "\n".join([
        "#pragma kernel K",
        "struct Surface {",
        "    float roughness;",
        "#if defined(_A)",
        "    inline float Specular(float x) { return x * roughness; }",
        "#endif",
        "#if defined(_A)",
        "    inline float Shade(float x) { return Specular(x); }",
        "#endif",
        "    float metallic;",
        "};",
        "[numthreads(1, 1, 1)] void K() { Surface s; s.Shade(s.metallic); }",
    ])
    method_uri = uri_for(FIXTURES / "unsaved_method_kernel.compute")
    method_lines = method_kernel.split("\n")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": method_uri, "languageId": "hlsl", "version": 1, "text": method_kernel}})
    def method_at(line, needle):
        return {"textDocument": {"uri": method_uri}, "position": {"line": line, "character": method_lines[line].index(needle) + 1}}
    for line, needle, expected, description in [(7, "Specular(x)", 4, "a method called from another method of its struct"),
                                                 (11, "Shade(", 7, "a method called through an instance"),
                                                 (11, "metallic)", 9, "a field declared after the methods")]:
        target = client.request("textDocument/definition", method_at(line, needle))
        check(target is not None and target["range"]["start"]["line"] == expected, f"definition of {description}")
    hover = client.request("textDocument/hover", method_at(7, "Specular(x)"))
    check(hover is not None and "inline float Specular(float x)" in hover["contents"]["value"] and "In `Surface`" in hover["contents"]["value"],
          "and its hover shows the method and its struct")
    client.notify("textDocument/didClose", {"textDocument": {"uri": method_uri}})

    # Declarations of many shapes: in each case « marks the name declared and » a use of it, which goes to it and
    # has a hover.
    for description, marked in [
        ("a parameter", "float F(float «radius) { return »radius * 2; }"),
        ("a local", "float F() { float «local = 1; return »local; }"),
        ("a local that shadows a global", "float x;\nfloat F() { float «x = 1; return »x; }"),
        ("a parameter that shadows a global", "float x;\nfloat F(float «x) { return »x; }"),
        ("a for variable", "float F() { float s = 0; for (int «i = 0; i < 4; i++) s += »i; return s; }"),
        ("an out parameter", "void F(out float «result) { »result = 1; }"),
        ("a parameter a macro declares", "float4 F(TEXTURE2D_PARAM(«tex, samp), float2 uv) { return SAMPLE_TEXTURE2D(»tex, samp, uv); }"),
        ("an instanced property", "UNITY_INSTANCING_BUFFER_START(Props)\n    UNITY_DEFINE_INSTANCED_PROP(float4, «_Color)\n"
                                  "UNITY_INSTANCING_BUFFER_END(Props)\nfloat4 F() { return UNITY_ACCESS_INSTANCED_PROP(Props, »_Color); }"),
        ("a global with a register", "Texture2D<float4> «_Tex : register(t0);\nSamplerState s;\nfloat4 F() { return »_Tex.Sample(s, 0); }"),
        ("a method after a macro with arguments", "struct S {\n    UNITY_FOG_COORDS(1)\n    float «Get() { return 1; }\n};\nfloat F(S s) { return s.»Get(); }"),
        ("a texture a macro declares without a semicolon", "UNITY_DECLARE_TEX2D(«_Tex)\nfloat4 F(float2 uv) { return UNITY_SAMPLE_TEX2D(»_Tex, uv); }"),
        ("a typedef", "typedef float3 «Color;\nfloat4 F() { »Color x = 0; return x.xyzz; }"),
        ("a typedef of a struct", "typedef struct { float a; } «Pair;\nfloat F() { »Pair p; return p.a; }"),
        ("a field of a typedef'd struct", "typedef struct { float «a; } Pair;\nfloat F(Pair p) { return p.»a; }"),
        ("a variable declared with its struct", "struct S { float a; } «gS;\nfloat F() { return »gS.a; }"),
        ("a declaration after an #if 0 with an unbalanced brace", "#if 0\nvoid Old() {\n#endif\nfloat «G() { return 1; }\nfloat F() { return »G(); }"),
        ("a declaration in an #if 0's #else", "#if 0\nvoid Old() {\n#else\nfloat «G() { return 1; }\n#endif\nfloat F() { return »G(); }"),
    ]:
        declared = marked.index("«")
        text = marked.replace("«", "", 1)
        used = text.index("»")
        text = text.replace("»", "", 1)
        declared -= 1 if declared > used else 0
        def position(offset):
            return {"line": text.count("\n", 0, offset), "character": offset - (text.rfind("\n", 0, offset) + 1)}
        shape_uri = uri_for(FIXTURES / "unsaved_shape.hlsl")
        client.notify("textDocument/didOpen", {"textDocument": {"uri": shape_uri, "languageId": "hlsl", "version": 1, "text": text}})
        where = {"textDocument": {"uri": shape_uri}, "position": position(used + 1)}
        target = client.request("textDocument/definition", where)
        hover = client.request("textDocument/hover", where)
        check(target is not None and target["range"]["start"] == position(declared) and hover is not None,
              f"definition and hover of {description}")
        client.notify("textDocument/didClose", {"textDocument": {"uri": shape_uri}})

    # An include guard written as #if !defined(X) is no condition on what it guards, as with #ifndef X.
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp)
        (folder / "guarded.hlsl").write_text("#ifndef GUARDED\n#define GUARDED\n#ifdef _Z\nfloat Pick() { return 2; }\n#endif\n#endif\n",
                                             encoding="utf-8", newline="\n")
        (folder / "plain.hlsl").write_text("#if !defined(PLAIN)\n#define PLAIN\nfloat Pick() { return 1; }\n#endif\n",
                                           encoding="utf-8", newline="\n")
        compute = folder / "guards.compute"
        compute.write_text('#pragma kernel K\n#include "guarded.hlsl"\n#include "plain.hlsl"\n[numthreads(1, 1, 1)] void K() { Pick(); }\n',
                           encoding="utf-8", newline="\n")
        guards_uri = open_doc(client, compute)
        target = client.request("textDocument/definition", {"textDocument": {"uri": guards_uri}, "position": {"line": 3, "character": 34}})
        check(target is not None and target["uri"].endswith("plain.hlsl"),
              "a definition under an #if !defined include guard alone is preferred to one under another #if")
        client.notify("textDocument/didClose", {"textDocument": {"uri": guards_uri}})


    print("unity_compat.shader")
    compat_uri = open_doc(client, FIXTURES / "unity_compat.shader")
    d = diags(client, compat_uri)
    unexpected = [x for x in d if x["severity"] < 4 and "Sideways" not in x["message"]]
    check(unexpected == [], "undocumented forms used by Unity's own shaders are accepted: " + "; ".join(
        f"{x['range']['start']['line'] + 1}: {x['message']}" for x in unexpected))
    check(has(d, 45, "Invalid value 'Sideways' for Cull", 1), "commands after a legacy command are still validated")
    check(has(d, 21, "'_CullMode' is not declared", 4), "undeclared property reference hint")

    print("byte order mark in an include")
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp)
        (folder / "bom.hlsl").write_bytes(b"\xef\xbb\xbf#define BOM_VALUE 1\n")
        compute = folder / "bom.compute"
        compute.write_text('#pragma kernel CSMain\n#include "bom.hlsl"\n[numthreads(1, 1, 1)]\nvoid CSMain() { float x = BOM_VALUE; }\n', encoding="utf-8")
        bom_uri = open_doc(client, compute)
        d = diags(client, bom_uri)
        check(d == [], "included files with a UTF-8 BOM compile: " + "; ".join(x["message"] for x in d))
        client.notify("textDocument/didClose", {"textDocument": {"uri": bom_uri}})
        client.diagnostics(bom_uri, 1)

    print("formatting")
    check(shutil.which("clang-format") is not None, "clang-format is on PATH (the expected output is laid out with it)")
    # Fixtures may be checked out with CRLF; the formatter keeps whatever it is given, so test with LF explicitly.
    source = (FIXTURES / "format_input.shader").read_bytes().replace(b"\r\n", b"\n")
    expected = (FIXTURES / "format_expected.shader").read_bytes().replace(b"\r\n", b"\n")
    # Unity's default layout is used only when no .clang-format is found from the file up to the root. The checks
    # that expect it therefore name a path in an empty temp folder rather than tests/fixtures, which a
    # .clang-format put anywhere in this repository - or above it - would reach.
    unstyled_dir = tempfile.TemporaryDirectory()
    unstyled = pathlib.Path(unstyled_dir.name)
    above = next((d for d in [unstyled, *unstyled.parents]
                  if (d / ".clang-format").exists() or (d / "_clang-format").exists()), None)
    check(above is None, "nothing above the temp folder configures clang-format"
          + (f", but {above} does: the default-layout checks below cannot hold" if above else ""))
    where = ["--assume-filename", str(unstyled / "format_input.shader")]
    run = subprocess.run([exe, "--format", "-"] + where, input=source, capture_output=True)
    check(run.returncode == 0 and run.stdout == expected, "output matches format_expected.shader")
    again = subprocess.run([exe, "--format", "-"] + where, input=expected, capture_output=True)
    check(again.stdout == expected, "formatting is idempotent")
    check(b"\n\n" not in expected and expected.endswith(b"}\n"),
          "MaxEmptyLinesToKeep is 0 by default, so the file has no empty lines")
    check(b"            void main()\n            {\n" in expected, "GLSLPROGRAM blocks are laid out as well")
    crlf = subprocess.run([exe, "--format", "-"] + where, input=source.replace(b"\n", b"\r\n"), capture_output=True)
    check(crlf.stdout == expected.replace(b"\n", b"\r\n"), "CRLF line endings are preserved")

    with tempfile.TemporaryDirectory() as temp:
        # A .clang-format anywhere above the file decides the layout of both the ShaderLab and the HLSL.
        project = pathlib.Path(temp)
        (project / ".clang-format").write_text("BasedOnStyle: LLVM\nUseTab: Always\nIndentWidth: 4\nTabWidth: 4\n")
        shader = project / "Configured.shader"
        shader.write_bytes(source)
        styled = subprocess.run([exe, "--format", str(shader)], capture_output=True).stdout
        check(b"\n\tProperties" in styled and b"\n\t\t\tHLSLPROGRAM" in styled, "UseTab indents with tabs")
        check(b'Shader "Tests/Format" {' in styled, "BreakBeforeBraces puts the '{' where clang-format would")
        check(b"\n\t\t\tfloat4 frag() : SV_Target { return 1; }" in styled, "clang-format lays out the HLSL")
        # LLVM keeps one empty line in a row: one left in the Properties, one in the HLSL, none at a block's edge.
        check(styled.count(b"\n\n") == 2 and b"\n\n\n" not in styled and styled.endswith(b"}\n"),
              "MaxEmptyLinesToKeep decides how many empty lines in a row survive")
        shader.write_bytes(styled)
        check(subprocess.run([exe, "--format", str(shader)], capture_output=True).stdout == styled,
              "formatting with a .clang-format is idempotent")

    broken = subprocess.run([exe, "--format", str(FIXTURES / "syntax.shader")], capture_output=True)
    check(broken.returncode == 1 and broken.stdout == b"" and b"missing '}'" in broken.stderr, "unbalanced files are refused")

    # .compute, .hlsl and .cginc files are HLSL from end to end: all of the file goes to clang-format, with the same
    # two HLSL fixes the code blocks of a .shader get - entry point attributes keep their own line and includes keep
    # their order. The fixtures folder has no .clang-format, so this is Unity's layout again.
    hlsl = (b'#pragma kernel CSMain\n#include "b.hlsl"\n#include "a.hlsl"\n\n\n'
            b'RWStructuredBuffer<float>  _Values;\n\n'
            b'[numthreads(8, 1, 1)]\nvoid CSMain(uint3 id : SV_DispatchThreadID)\n{\n  _Values[ id.x ] = 1;\n}\n')
    hlsl_expected = (b'#pragma kernel CSMain\n#include "b.hlsl"\n#include "a.hlsl"\n'
                     b'RWStructuredBuffer<float> _Values;\n'
                     b'[numthreads(8, 1, 1)]\nvoid CSMain(uint3 id : SV_DispatchThreadID)\n{\n    _Values[id.x] = 1;\n}\n')
    for extension in (".compute", ".hlsl", ".cginc"):
        hlsl_where = ["--assume-filename", str(unstyled / ("unsaved" + extension))]
        run = subprocess.run([exe, "--format", "-"] + hlsl_where, input=hlsl, capture_output=True)
        check(run.returncode == 0 and run.stdout == hlsl_expected, f"a {extension} file is laid out by clang-format")
        again = subprocess.run([exe, "--format", "-"] + hlsl_where, input=run.stdout, capture_output=True)
        check(again.stdout == hlsl_expected, f"formatting a {extension} file is idempotent")

    hlsl_where = ["--assume-filename", str(unstyled / "unsaved.compute")]
    crlf = subprocess.run([exe, "--format", "-"] + hlsl_where, input=hlsl.replace(b"\n", b"\r\n"), capture_output=True)
    check(crlf.stdout == hlsl_expected.replace(b"\n", b"\r\n"), "an HLSL file keeps its CRLF line endings")
    bom = subprocess.run([exe, "--format", "-"] + hlsl_where, input=b"\xef\xbb\xbf" + hlsl, capture_output=True)
    check(bom.stdout == b"\xef\xbb\xbf" + hlsl_expected, "an HLSL file keeps its UTF-8 BOM")
    without = subprocess.run([exe, "--format", "-", "--clang-format", "no-such-clang-format"] + hlsl_where,
                             input=hlsl, capture_output=True)
    check(without.returncode == 1 and without.stdout == b"" and b"clang-format" in without.stderr,
          "an HLSL file is left alone when clang-format cannot be run")

    # GLSL files are laid out the same way - clang-format reads them as C++, which they are close enough to - but
    # they are never analyzed, here as in a GLSLPROGRAM block.
    glsl = (b'#version 300 es\nlayout(location = 0) in  vec3 aPos;\n\n\n'
            b'void main()\n{\n  gl_Position = vec4( aPos, 1.0 );\n}\n')
    glsl_expected = (b'#version 300 es\nlayout(location = 0) in vec3 aPos;\n'
                     b'void main()\n{\n    gl_Position = vec4(aPos, 1.0);\n}\n')
    for extension in (".glsl", ".glslinc"):
        run = subprocess.run([exe, "--format", "-", "--assume-filename", str(unstyled / ("unsaved" + extension))],
                             input=glsl, capture_output=True)
        check(run.returncode == 0 and run.stdout == glsl_expected, f"a {extension} file is laid out by clang-format")

    format_uri = uri_for(unstyled / "format_input.shader")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": format_uri, "languageId": "shaderlab", "version": 1, "text": source.decode("utf-8")}})
    diags(client, format_uri)
    edits = client.request("textDocument/formatting", {"textDocument": {"uri": format_uri}, "options": {"tabSize": 4, "insertSpaces": True}})
    lines = source.decode("utf-8").split("\n")
    check(len(edits) == 1 and edits[0]["newText"] == expected.decode("utf-8")
          and edits[0]["range"]["end"]["line"] == len(lines) - 1, "LSP formatting returns the whole formatted document")
    # Range formatting: the lines of a range come out as whole-file formatting would leave them, and no others.
    source_text = source.decode("utf-8")
    expected_text = expected.decode("utf-8")

    def apply(text, edits):
        lines = text.split("\n")
        offsets = [0]
        for line in lines:
            offsets.append(offsets[-1] + len(line) + 1)
        def offset(position):
            return offsets[position["line"]] + position["character"] if position["line"] < len(lines) else len(text)
        for edit in sorted(edits, key=lambda e: offset(e["range"]["start"]), reverse=True):
            text = text[:offset(edit["range"]["start"])] + edit["newText"] + text[offset(edit["range"]["end"]):]
        return text

    def range_format(first, last):
        return client.request("textDocument/rangeFormatting", {
            "textDocument": {"uri": format_uri}, "options": {"tabSize": 4, "insertSpaces": True},
            "range": {"start": {"line": first, "character": 0}, "end": {"line": last, "character": 1}}})

    source_lines = source_text.split("\n")
    total = len(source_lines)
    whole = apply(source_text, range_format(0, total - 1))
    check(whole == expected_text, "range formatting over every line formats the whole file")
    pieces = source_text
    for first in range(0, total, 7):
        client.notify("textDocument/didChange", {"textDocument": {"uri": format_uri, "version": 2 + first},
                                                 "contentChanges": [{"text": pieces}]})
        pieces = apply(pieces, range_format(first, min(first + 6, total - 1)) if first < len(pieces.split("\n")) else [])
    client.notify("textDocument/didChange", {"textDocument": {"uri": format_uri, "version": 1000}, "contentChanges": [{"text": pieces}]})
    rest = range_format(0, len(pieces.split("\n")) - 1)
    check(apply(pieces, rest) == expected_text, "formatting a file range by range ends where formatting it whole does")
    client.notify("textDocument/didChange", {"textDocument": {"uri": format_uri, "version": 1001}, "contentChanges": [{"text": source_text}]})
    one = range_format(3, 3)
    touched = {line for e in one for line in range(e["range"]["start"]["line"], max(e["range"]["end"]["line"], e["range"]["start"]["line"] + 1))}
    alone = bool(one) and touched <= {3}
    check(alone, "a one-line range changes that line alone" + ("" if alone else ": " + json.dumps(one)))
    hlsl_uri = uri_for(unstyled / "unsaved_kernel.compute")
    client.notify("textDocument/didOpen",
                  {"textDocument": {"uri": hlsl_uri, "languageId": "hlsl", "version": 1, "text": hlsl.decode("utf-8")}})
    diags(client, hlsl_uri)
    edits = client.request("textDocument/formatting", {"textDocument": {"uri": hlsl_uri}, "options": {"tabSize": 4, "insertSpaces": True}})
    check(len(edits) == 1 and edits[0]["newText"] == hlsl_expected.decode("utf-8"),
          "LSP formatting lays out HLSL documents as well")
    glsl_uri = uri_for(unstyled / "unsaved.glsl")
    client.notify("textDocument/didOpen",
                  {"textDocument": {"uri": glsl_uri, "languageId": "glsl", "version": 1, "text": glsl.decode("utf-8")}})
    check(diags(client, glsl_uri) == [], "GLSL documents are never analyzed")
    edits = client.request("textDocument/formatting", {"textDocument": {"uri": glsl_uri}, "options": {"tabSize": 4, "insertSpaces": True}})
    check(len(edits) == 1 and edits[0]["newText"] == glsl_expected.decode("utf-8"),
          "LSP formatting lays out GLSL documents")
    where_gl = {"textDocument": {"uri": glsl_uri}, "position": {"line": 6, "character": 10}}
    check(labels(client.request("textDocument/completion", where_gl)) == set(), "no HLSL completion in a GLSL file")
    check(client.request("textDocument/hover", where_gl) is None, "no HLSL hover in a GLSL file")
    broken_uri = uri_for(FIXTURES / "unsaved_broken.shader")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": broken_uri, "languageId": "shaderlab", "version": 1, "text": 'Shader "X"\n{\n'}})
    client.diagnostics(broken_uri, 1)
    try:
        client.request("textDocument/formatting", {"textDocument": {"uri": broken_uri}, "options": {"tabSize": 4, "insertSpaces": True}})
        check(False, "LSP formatting reports unbalanced files as errors")
    except AssertionError as e:
        check("missing '}'" in str(e), "LSP formatting reports unbalanced files as errors")

    unstyled_dir.cleanup()

    print("syntax.shader")
    syntax_uri = open_doc(client, FIXTURES / "syntax.shader")
    d = diags(client, syntax_uri)
    check(has(d, 5, "'Name' is only valid inside a Pass"), "Name outside a Pass")
    check(has(d, 1, "Missing '}'"), "unclosed block")
    check(has(d, 10, "Unknown #pragma 'banana'", 2), "unknown pragma")
    check(has(d, 8, "Missing #pragma fragment", 2), "missing entry point pragma")

    print("kernel.compute")
    compute_uri = open_doc(client, FIXTURES / "kernel.compute")
    d = diags(client, compute_uri)
    if compiler:
        check(has(d, 9, "undeclared identifier 'notDeclared'", 1, compiler), f"compute kernels compiled with {compiler}")
    else:
        skip("compute kernels compiled")

    print("use_dxc.shader")
    use_dxc_uri = open_doc(client, FIXTURES / "use_dxc.shader")
    d = diags(client, use_dxc_uri)
    if has_dxc:
        check(has(d, 12, "undeclared identifier 'missingInDxc'", 1, "dxc"), "#pragma use_dxc compiles with DXC")
        check(len([x for x in d if x.get("source") in ("fxc", "dxc")]) == 1, "and with DXC alone")
    else:
        skip("#pragma use_dxc compiles with DXC", "no DXC")

    print("a closer in a comment")
    with tempfile.TemporaryDirectory() as temp:
        commented = pathlib.Path(temp) / "Commented.shader"
        commented.write_text("\n".join([
            'Shader "Tests/Commented" { SubShader { Pass {',
            "    CGPROGRAM",
            "    #pragma vertex vert",
            "    #pragma fragment frag",
            "    // ENDCG here is the code's, not the block's end",
            "    /* nor ENDCG here */",
            "    float4 vert(float4 p : POSITION) : SV_POSITION { return p; }",
            "    float4 frag() : SV_Target { return 1; }",
            "    ENDCG",
            "} } }",
            "",
        ]), encoding="utf-8", newline="\n")
        commented_uri = open_doc(client, commented)
        d = client.diagnostics(commented_uri, 1)
        check(not [x for x in d if x.get("source") == "shaderlab" and x["severity"] <= 2],
              "does not end the block: " + str([(x["range"]["start"]["line"], x["message"]) for x in d]))
        client.notify("textDocument/didClose", {"textDocument": {"uri": commented_uri}})

    print("pass defines and entry points")
    with tempfile.TemporaryDirectory() as temp:
        def compile_file(name, text):
            path = pathlib.Path(temp) / name
            path.write_text(text, encoding="utf-8", newline="\n")
            found = diags(client, open_doc(client, path))
            client.notify("textDocument/didClose", {"textDocument": {"uri": uri_for(path)}})
            return found

        def program(tags, pragmas, body):
            return ('Shader "Tests/Pass" { SubShader { Pass {\n'
                    f"    Tags {{ {tags} }}\n"
                    "    HLSLPROGRAM\n"
                    f"    {pragmas}\n"
                    f"{body}\n"
                    "    float4 vert(float4 p : POSITION) : SV_POSITION { return p; }\n"
                    "    ENDHLSL\n"
                    "} } }\n")

        if compiler:
            # The define comes from the LightMode entry's flag, which is the Built-in Render Pipeline's alone.
            d = compile_file("Meta.shader", program('"LightMode" = "Meta"', "#pragma vertex vert\n    #pragma fragment frag",
                                                "#ifndef UNITY_PASS_META\n#error no meta define\n#endif\n    float4 frag() : SV_Target { return 1; }"))
            check(not any("no meta define" in x["message"] for x in d), "a Built-in Render Pipeline pass gets its UNITY_PASS_ define")
            d = compile_file("Urp.shader", program('"LightMode" = "UniversalForward"', "#pragma vertex vert\n    #pragma fragment frag",
                                               "#ifdef UNITY_PASS_UNIVERSALFORWARD\n#error a urp define\n#endif\n    float4 frag() : SV_Target { return 1; }"))
            check(not any("a urp define" in x["message"] for x in d), "and a URP pass gets none")
        else:
            skip("pass defines")
        if has_dxc:
            # DXC gives this error no code, so it is known by its text: this pins the text.
            d = compile_file("NoEntry.shader", program('"LightMode" = "Always"', "#pragma vertex vert\n    #pragma fragment frag\n    #pragma use_dxc", ""))
            check(any(x.get("source") == "dxc" and x["range"]["start"]["line"] == 4 for x in d),
                  "DXC's missing entry point goes on the #pragma naming it: " + str([(x["range"]["start"]["line"], x["message"]) for x in d]))
        else:
            skip("DXC's missing entry point", "no DXC")
    print("an early return")
    if compiler == "fxc":
        with tempfile.TemporaryDirectory() as temp:
            early = pathlib.Path(temp) / "Early.shader"
            early.write_text("\n".join([
                'Shader "Tests/Early" { SubShader { Pass {',
                "    HLSLPROGRAM",
                "    #pragma vertex vert",
                "    #pragma fragment frag",
                "    float4 vert(float4 p : POSITION) : SV_POSITION { return p; }",
                "    float Half(float x) { if (x > 0.5) return 1; return 0; }",
                "    float4 frag(float4 pos : SV_POSITION) : SV_Target { return Half(pos.x); }",
                "    ENDHLSL",
                "} } }",
                "",
            ]), encoding="utf-8", newline="\n")
            early_uri = open_doc(client, early)
            d = diags(client, early_uri)
            # FXC with its optimizer off takes Half's result for one that may be unset (X4000); Unity compiles with it on.
            check(not any(x.get("code") == "X4000" for x in d), "is not taken for an unset result: " + str([x["message"] for x in d]))
            client.notify("textDocument/didClose", {"textDocument": {"uri": early_uri}})
    else:
        skip("an early return under FXC", "no FXC")

    print("completion.shader")
    completion = FIXTURES / "completion.shader"
    comp_uri = uri_for(completion)
    # Completion positions sit after a trailing space; add them here since editors strip them from files.
    lines = completion.read_text(encoding="utf-8").split("\n")
    for index in (12, 15, 16):
        lines[index] = lines[index].rstrip() + " "
    client.notify("textDocument/didOpen", {
        "textDocument": {"uri": comp_uri, "languageId": "shaderlab", "version": 1, "text": "\n".join(lines)}
    })
    doc = {"uri": comp_uri}

    def complete(line, character):
        return labels(client.request("textDocument/completion", {"textDocument": doc, "position": {"line": line, "character": character}}))

    items = complete(11, 12)
    check({"Cull", "ZWrite", "Stencil", "Tags", "Name", "HLSLPROGRAM"} <= items, "Pass-level keywords and commands")
    check("LOD" not in items, "SubShader-only keywords excluded from Pass")
    check({"Back", "Front", "Off"} <= complete(12, 17), "Cull values")
    check({"_Tint", "_Mode"} <= complete(13, 19), "property names after '['")
    check({"vertex", "fragment", "multi_compile", "target"} <= complete(15, 20), "pragma names")
    check("vert" in complete(16, 27), "entry point functions after #pragma vertex")
    items = complete(18, 47)
    check({"_Tint", "vert", "saturate", "float4"} <= items, "HLSL identifiers, properties and intrinsics")
    items = complete(4, 8)
    check(len(items) == 0 or "Cull" not in items, "no commands inside Properties")

    print("hover / definition / symbols")
    hover = client.request("textDocument/hover", {"textDocument": {"uri": valid_uri}, "position": {"line": 25, "character": 10}})
    check(hover is not None and "depth buffer" in hover["contents"]["value"], "hover on ZWrite shows the reference text")
    hover = client.request("textDocument/hover", {"textDocument": {"uri": valid_uri}, "position": {"line": 37, "character": 22}})
    check(hover is not None and "**Equal**" in hover["contents"]["value"], "hover on a Stencil comparison value")
    hover = client.request("textDocument/hover", {"textDocument": {"uri": valid_uri}, "position": {"line": 43, "character": 23}})
    check(hover is not None and "vertex shader" in hover["contents"]["value"], "hover on #pragma vertex")
    intrinsic_uri = uri_for(FIXTURES / "unsaved_intrinsics.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": intrinsic_uri, "languageId": "hlsl", "version": 1,
                                                            "text": "float f(float x) { return sqrt(x) + SQRT(x); }\n"}})
    hover = client.request("textDocument/hover", {"textDocument": {"uri": intrinsic_uri}, "position": {"line": 0, "character": 27}})
    check(hover is not None and "T sqrt(T x)" in hover["contents"]["value"] and "square root" in hover["contents"]["value"],
          "hover on an intrinsic shows its signature and description")
    hover = client.request("textDocument/hover", {"textDocument": {"uri": intrinsic_uri}, "position": {"line": 0, "character": 37}})
    check(hover is None, "intrinsics are matched case-sensitively")
    items = client.request("textDocument/completion", {"textDocument": {"uri": intrinsic_uri}, "position": {"line": 0, "character": 26}})
    items = items["items"] if isinstance(items, dict) else items
    lerp = next((item for item in items if item["label"] == "lerp"), None)
    check(lerp is not None and "detail" not in lerp and "labelDetails" not in lerp
          and "T lerp(T x, T y, T s)" in lerp.get("documentation", {}).get("value", ""),
          "intrinsic completions keep the list to the name and carry the signature and description as documentation")
    groupshared = next((item for item in items if item["label"] == "groupshared"), None)
    check(groupshared is not None and "thread group" in groupshared.get("documentation", {}).get("value", ""),
          "keyword completions carry their description as documentation")

    # One word of each kind, and a phrase its hover must contain.
    hlsl_source = "\n".join([
        "#define SCALE 2",
        "groupshared float cache[64];",
        "Texture2D _Tex; SamplerState sampler_Tex;",
        "struct V { float3 n : NORMAL; // object-space normal",
        "};",
        "// Scales the input.",
        "float3x3 Scale(half3 v) { return 0; }",
        "[numthreads(8, 8, 1)] void Kernel(uint3 id : SV_DispatchThreadID) {",
        "  float4 c = _Tex.SampleLevel(sampler_Tex, float2(0, 0), 0) + WaveActiveSum(1);",
        "  [unroll] for (int i = 0; i < 2; ++i) {}",
        "}",
        "float4 frag(float2 uv : TEXCOORD0) : SV_Target { return 0; }",
    ])
    hlsl_uri = uri_for(FIXTURES / "unsaved_hover.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": hlsl_uri, "languageId": "hlsl", "version": 1, "text": hlsl_source}})
    hlsl_lines = hlsl_source.split("\n")

    def hover_text(uri, lines, needle, skip=0):
        line = next(i for i, text in enumerate(lines) if needle in text)
        position = {"line": line, "character": lines[line].index(needle) + skip + 1}
        result = client.request("textDocument/hover", {"textDocument": {"uri": uri}, "position": position})
        return result["contents"]["value"] if result else ""

    for needle, expected, description in [
        ("define", "Defines a macro", "a # directive"),
        ("groupshared", "thread group", "an HLSL keyword"),
        ("half3", "A vector of 3 `half` components", "a vector type"),
        ("float3x3", "3 rows and 3 columns", "a matrix type"),
        ("Texture2D", "A 2D texture", "a resource type"),
        ("NORMAL", "vertex normal", "a semantic"),
        ("TEXCOORD0", "UV channel", "a numbered semantic"),
        ("SV_DispatchThreadID", "whole dispatch", "a system value"),
        ("numthreads", "thread group", "an attribute"),
        ("unroll", "Unrolls the loop", "a loop attribute"),
        ("SampleLevel", "mip level `lod`", "a texture method"),
        ("WaveActiveSum", "Shader Model 6.0", "a Shader Model 6 intrinsic"),
        ("Scale(", "Scales the input.", "the comment above a function"),
        ("n : NORMAL", "object-space normal", "the comment after a field"),
    ]:
        check(expected in hover_text(hlsl_uri, hlsl_lines, needle), f"hover describes {description}")

    shaderlab_source = "\n".join([
        'Shader "Legacy"',
        "{",
        '    Properties { _MainTex ("Texture", 2D) = "bump" {} }',
        "    SubShader",
        "    {",
        "        Pass",
        "        {",
        "            Lighting Off",
        "            Fog { Mode Off }",
        "        }",
        "    }",
        "}",
    ])
    legacy_uri = uri_for(FIXTURES / "unsaved_legacy.shader")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": legacy_uri, "languageId": "shaderlab", "version": 1, "text": shaderlab_source}})
    legacy_lines = shaderlab_source.split("\n")
    for needle, offset, expected, description in [
        ('"bump"', 1, "flat normal map", "a built-in texture default"),
        ("Lighting", 0, "per-vertex lighting", "a legacy command"),
        ("Mode", 0, "fog mode", "a command inside a legacy block"),
    ]:
        check(expected in hover_text(legacy_uri, legacy_lines, needle, offset), f"hover describes {description}")

    definition = client.request("textDocument/definition", {"textDocument": {"uri": valid_uri}, "position": {"line": 22, "character": 16}})
    check(definition is not None and definition["range"]["start"]["line"] == 8, "definition of [_Cull] goes to the property")
    definition = client.request("textDocument/definition", {"textDocument": {"uri": valid_uri}, "position": {"line": 43, "character": 29}})
    check(definition is not None and definition["range"]["start"]["line"] == 59, "definition of #pragma vertex target")
    definition = client.request("textDocument/definition", {"textDocument": {"uri": valid_uri}, "position": {"line": 67, "character": 24}})
    check(definition is not None and definition["range"]["start"]["line"] == 15, "definition into an HLSLINCLUDE block")

    symbols = client.request("textDocument/documentSymbol", {"textDocument": {"uri": valid_uri}})
    shader = symbols[0] if symbols else {}
    names = [child["name"] for child in shader.get("children", [])]
    check(shader.get("name") == "Tests/Valid" and names[:3] == ["Properties", "HLSLINCLUDE", "SubShader"], "outline structure")
    passes = shader["children"][2]["children"] if len(names) >= 3 else []
    check(any(p["name"] == 'Pass "ForwardLit"' for p in passes), "pass names in outline")

    print("document symbols")
    def find_symbol(symbols, name):
        for symbol in symbols:
            if symbol["name"] == name:
                return symbol
            found = find_symbol(symbol.get("children", []), name)
            if found:
                return found
        return None
    program = find_symbol(shader.get("children", []), "HLSLPROGRAM") or {}
    vert = find_symbol(program.get("children", []), "vert") or {}
    check(vert.get("shaderlab", {}).get("stage") == "vertex", "a pass's vertex function is its entry point: " + str(vert.get("shaderlab")))
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp)
        (folder / "Layout.cginc").write_text("\n".join([
            "#ifndef LAYOUT_INCLUDED",
            "#define LAYOUT_INCLUDED",
            "static const int GROUP_SIZE = 64;",
            '#include "Segment.cginc"',
            "#endif",
            "",
        ]), encoding="utf-8", newline="\n")
        segment_text = "\n".join([
            "struct Segment",
            "{",
            "    int Start;",
            "    int Count;",
            "    int Cursor;",
            "    int End()",
            "    {",
            "        return Start + Count;",
            "    }",
            "    inline static float3 Get(int index) { return index; }",
            "};",
            "#define SCALE(a, b) ((a) * \\",
            "    (b)) // scales two values",
            "",
        ])
        (folder / "Segment.cginc").write_text(segment_text, encoding="utf-8", newline="\n")
        example = folder / "Example.compute"
        example.write_text("\n".join([
            "#pragma kernel Main",
            "#pragma kernel Wide SIZE=32",
            "#pragma kernel Wide SIZE=32 FAST",
            "#pragma kernel Split SIZE=8",
            "#pragma kernel Split SIZE=16",
            '#include "Layout.cginc"',
            "#define HALF (GROUP_SIZE / 2)",
            "",
            "[numthreads(GROUP_SIZE, 1, 1)]",
            "void Main(uint3 groupId : SV_GroupID, uint threadIndex : SV_GroupIndex)",
            "{",
            "}",
            "[numthreads(SIZE, HALF, 1)] void Wide() {}",
            "[numthreads(SIZE, 1, 1)] void Split() {}",
            "float Helper(float x) { return x; }",
            "",
        ]), encoding="utf-8", newline="\n")
        example_uri = open_doc(client, example)
        outline = client.request("textDocument/documentSymbol", {"textDocument": {"uri": example_uri}})
        main = find_symbol(outline, "Main") or {}
        facts = main.get("shaderlab", {})
        check(facts.get("stage") == "kernel" and facts.get("attributes") == "[numthreads(GROUP_SIZE, 1, 1)]" and
              facts.get("numthreads") == "GROUP_SIZE, 1, 1" and facts.get("numthreadsResolved") == [64, 1, 1],
              "a kernel's stage and thread group size, resolved through an include: " + str(facts))
        check(main.get("range", {}).get("start") == {"line": 8, "character": 0} and main.get("range", {}).get("end") == {"line": 11, "character": 1}
              and main.get("selectionRange", {}).get("start") == {"line": 9, "character": 5},
              "a function's range runs from its attribute to its closing brace: " + str(main.get("range")))
        wide = (find_symbol(outline, "Wide") or {}).get("shaderlab", {})
        check(wide.get("numthreadsResolved") == [32, 32, 1], "through the kernel's own defines and a #define: " + str(wide))
        split = (find_symbol(outline, "Split") or {}).get("shaderlab", {})
        check(split.get("stage") == "kernel" and "numthreadsResolved" not in split, "and not when its pragmas disagree: " + str(split))
        helper = find_symbol(outline, "Helper") or {}
        check("shaderlab" not in helper, "a helper function is no entry point")
        half = find_symbol(outline, "HALF") or {}
        check(half.get("kind") == 14 and half.get("detail") == "#define HALF (GROUP_SIZE / 2)", "a #define is a constant: " + str(half))
        client.notify("textDocument/didClose", {"textDocument": {"uri": example_uri}})

        segment_uri = open_doc(client, folder / "Segment.cginc")
        outline = client.request("textDocument/documentSymbol", {"textDocument": {"uri": segment_uri}})
        check([s["name"] for s in outline] == ["Segment", "SCALE"], "members are not top-level symbols: " + str([s["name"] for s in outline]))
        segment = find_symbol(outline, "Segment") or {}
        members = [(c["name"], c["kind"], c.get("detail")) for c in segment.get("children", [])]
        check(members == [("Start", 8, "int Start"), ("Count", 8, "int Count"), ("Cursor", 8, "int Cursor"), ("End", 6, "int End()"),
                          ("Get", 6, "inline static float3 Get(int index)")], "a struct's fields and methods are its children: " + str(members))
        check(segment.get("range", {}).get("start") == {"line": 0, "character": 0} and segment.get("range", {}).get("end") == {"line": 10, "character": 2},
              "a struct's range runs through its closing '};': " + str(segment.get("range")))
        end = find_symbol(outline, "End") or {}
        check(end.get("range", {}).get("end") == {"line": 8, "character": 5}, "a method's range ends at its closing brace")
        scale = find_symbol(outline, "SCALE") or {}
        check(scale.get("detail") == "#define SCALE(a, b) ((a) * (b))" and scale.get("range", {}).get("end", {}).get("line") == 12,
              "a #define on two lines is joined, without its comment: " + str(scale))
        client.notify("textDocument/didClose", {"textDocument": {"uri": segment_uri}})

        # Kernels whose bodies an include file holds, guarded by a macro the program defines before including it again.
        (folder / "Schema.cginc").write_text("static const int MAX_GROUP = 1024;\n", encoding="utf-8", newline="\n")
        (folder / "FilterCore.cginc").write_text("\n".join([
            "#if !defined(FILTER_HELPERS)",
            "#define FILTER_HELPERS",
            "#define CULL_GROUP 64",
            "#endif",
            "#if defined(FILTER_KERNELS)",
            "[numthreads(CULL_GROUP, 1, 1)]",
            "void Cull(uint3 id : SV_DispatchThreadID) { }",
            "",
            "[numthreads(MAX_GROUP, 1, 1)]",
            "void Main(uint3 groupId : SV_GroupID) { }",
            "#endif",
            "",
        ]), encoding="utf-8", newline="\n")
        (folder / "lib").mkdir()
        (folder / "lib" / "Deep.cginc").write_text("[numthreads(4, 4, 1)] void Deep() { }\n", encoding="utf-8", newline="\n")
        (folder / "Wrapper.cginc").write_text('#include "lib/Deep.cginc"\n', encoding="utf-8", newline="\n")
        filter_compute = folder / "FilterA.compute"
        filter_compute.write_text("\n".join([
            '#include "Schema.cginc"',
            '#include "FilterCore.cginc"',
            "#pragma kernel Cull",
            "#pragma kernel Main",
            "#pragma kernel Main FAST",
            "#pragma kernel Deep",
            "#pragma kernel Missing",
            "#define FILTER_KERNELS",
            '#include "FilterCore.cginc"',
            '#include "Wrapper.cginc"',
            "",
        ]), encoding="utf-8", newline="\n")
        filter_uri = open_doc(client, filter_compute)
        outline = client.request("textDocument/documentSymbol", {"textDocument": {"uri": filter_uri}})
        names = [s["name"] for s in outline]
        check(names == ["Cull", "Main", "Deep", "FILTER_KERNELS"], "an entry point an include file defines is a symbol, once, in pragma order: " + str(names))
        cull = find_symbol(outline, "Cull") or {}
        facts = cull.get("shaderlab", {})
        check(cull.get("kind") == 12 and cull.get("detail") == "void Cull(uint3 id : SV_DispatchThreadID)" and
              facts.get("stage") == "kernel" and facts.get("definedIn") == "FilterCore.cginc" and facts.get("definedAt") == 6 and
              facts.get("numthreadsResolved") == [64, 1, 1], "with its signature, stage and where it is defined: " + str(cull))
        check(cull.get("range", {}).get("start") == {"line": 2, "character": 0} and
              cull.get("selectionRange", {}).get("start") == {"line": 2, "character": 15}, "and its ranges on its pragma: " + str(cull.get("selectionRange")))
        main = (find_symbol(outline, "Main") or {}).get("shaderlab", {})
        check(main.get("numthreadsResolved") == [1024, 1, 1] and main.get("definedAt") == 9,
              "a size from another include is worked out in the program's context: " + str(main))
        deep = (find_symbol(outline, "Deep") or {}).get("shaderlab", {})
        check(deep.get("definedIn") == "lib/Deep.cginc", "a file the program includes through another is named by its path: " + str(deep))
        client.notify("textDocument/didClose", {"textDocument": {"uri": filter_uri}})

        run = subprocess.run([exe, "--symbols", str(example)], capture_output=True)
        printed = json.loads(run.stdout) if run.returncode == 0 else []
        check(((find_symbol(printed, "Main") or {}).get("shaderlab") or {}).get("numthreadsResolved") == [64, 1, 1],
              "--symbols prints the same symbols: " + run.stderr.decode(errors="replace"))

    print("members")
    members_source = "\n".join([
        "struct Light { float3 direction; half4 color; };",
        "struct Surface { float3 normal; Light light; };",
        "StructuredBuffer<Light> _Lights;",
        "Texture2D<float> _Mask; Texture2D _Albedo; SamplerState sampler_Albedo;",
        "TEXTURE2D(_BaseMap);",
        "RWByteAddressBuffer _Raw;",
        "float4x4 _Matrix;",
        "Surface GetSurface() { Surface s = (Surface)0; return s; }",
        "float4 frag(Surface surface, float2 uv : TEXCOORD0) : SV_Target",
        "{",
        "    float3 n = surface.normal, m = n;",
        "    Light first = _Lights[0];",
        "    float k = surface.light.color.x + _Lights[1].color.r + first.direction.y + m.z + GetSurface().light.color.a;",
        "    return _Albedo.Sample(sampler_Albedo, uv) + _BaseMap.Sample(sampler_Albedo, uv) + _Mask.Load(0).x + _Matrix._m00 + 1.5;",
        "}",
    ])
    members_uri = uri_for(FIXTURES / "unsaved_members.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": members_uri, "languageId": "hlsl", "version": 1, "text": members_source}})
    members_lines = members_source.split("\n")

    def members_at(needle, occurrence=0):
        """Completion just after the '.' that ends `needle`."""
        line = next(i for i, text in enumerate(members_lines) if needle in text)
        index = -1
        for _ in range(occurrence + 1):
            index = members_lines[line].index(needle, index + 1)
        position = {"line": line, "character": index + len(needle)}
        return labels(client.request("textDocument/completion", {"textDocument": {"uri": members_uri}, "position": position}))

    check(members_at("surface.") == {"normal", "light"}, "a parameter's struct fields")
    check(members_at("surface.light.") == {"direction", "color"}, "a field's struct fields")
    check({"x", "y", "z", "w", "r", "g", "b", "a", "xyzw", "rgb"} <= members_at("surface.light.color."), "a vector's components")
    check("w" not in members_at("first.direction."), "only as many components as the vector has")
    check(members_at("_Lights[1].") == {"direction", "color"}, "an element of a StructuredBuffer of structs")
    check(members_at("first.") == {"direction", "color"}, "a local declared from an indexed buffer")
    check("z" in members_at("m.") and "w" not in members_at("m."), "the second name of a declaration with two")
    check(members_at("GetSurface().light.") == {"direction", "color"}, "through a function's return type")
    albedo = members_at("_Albedo.")
    check({"Sample", "SampleLevel", "Load", "Gather", "GetDimensions"} <= albedo and "Store" not in albedo, "a texture's methods")
    check("Sample" in members_at("_BaseMap."), "a texture declared with Unity's TEXTURE2D macro")
    check(members_at("_Mask.Load(0).") == {"x", "r"}, "what a texture's Load returns, from its <T>")
    check({"_m00", "_m33"} <= members_at("_Matrix."), "a matrix's elements")
    check(members_at("1.") == set(), "nothing after the '.' of a number")
    members_lines.append("void f() { _Raw. }")
    client.notify("textDocument/didChange", {"textDocument": {"uri": members_uri, "version": 2},
                                             "contentChanges": [{"text": "\n".join(members_lines)}]})
    check({"Store4", "Load2"} <= members_at("_Raw."), "a raw buffer's methods")

    def member_line(needle, skip):
        line = next(i for i, text in enumerate(members_lines) if needle in text)
        return {"textDocument": {"uri": members_uri}, "position": {"line": line, "character": members_lines[line].index(needle) + skip}}

    definition = client.request("textDocument/definition", member_line("first.direction", 7))
    check(definition is not None and definition["range"]["start"]["line"] == 0, "definition of a member goes to its struct's field")
    hover = client.request("textDocument/hover", member_line("surface.light.color", 14))
    check(hover is not None and "half4 color" in hover["contents"]["value"], "hover on a member shows its field")

    print("signature help")

    def signature_at(uri, lines, needle, skip):
        line = next(i for i, text in enumerate(lines) if needle in text)
        position = {"line": line, "character": lines[line].index(needle) + skip}
        return client.request("textDocument/signatureHelp", {"textDocument": {"uri": uri}, "position": position})

    sample = signature_at(members_uri, members_lines, "_Albedo.Sample(sampler_Albedo, uv)", len("_Albedo.Sample(sampler_Albedo, "))
    shown = sample["signatures"][sample["activeSignature"]] if sample else {}
    label = shown.get("label", "")
    params = [label[b:e] for b, e in (p["label"] for p in shown.get("parameters", []))]
    check("Sample(" in label and sample["activeParameter"] == 1 and params[:2] == ["SamplerState s", "location"],
          "a method's signature, on its second parameter: " + str(params[:3]))
    nested = signature_at(members_uri, members_lines, "GetSurface().light", len("GetSurface("))
    check(nested is not None and nested["signatures"][0]["label"].startswith("Surface GetSurface()") and nested["activeParameter"] == 0,
          "a function of the document")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": intrinsic_uri, "languageId": "hlsl", "version": 2,
                                                            "text": "float f(float x) { return lerp(x, sqrt(x), 0.5); }\n"}})
    inner = client.request("textDocument/signatureHelp", {"textDocument": {"uri": intrinsic_uri}, "position": {"line": 0, "character": 39}})
    outer = client.request("textDocument/signatureHelp", {"textDocument": {"uri": intrinsic_uri}, "position": {"line": 0, "character": 44}})
    check(inner is not None and inner["signatures"][0]["label"].startswith("T sqrt") and inner["activeParameter"] == 0, "an intrinsic, inside another call")
    check(outer is not None and outer["signatures"][0]["label"].startswith("T lerp") and outer["activeParameter"] == 2, "and the call around it, on its third parameter")

    print("overloads")
    overload_lines = [
        "float pick(float x) { return x; }",
        "float pick(float2 x) { return x.y; }",
        "half3 pick(half3 x, float s = 1) { return x * s; }",
        "struct Surface { float3 normal; };",
        "float shade(Surface s) { return 1; }",
        "float shade(float3 n) { return 0; }",
        "float mix(float a, float b) { return a; }",
        "float2 mix(float2 a, float2 b) { return a; }",
        "float4 vert(float4 p : POSITION) : SV_POSITION",
        "{",
        "    float2 v = 0;",
        "    Surface surface;",
        "    float a = pick(v);",
        "    float b = pick(1.0);",
        "    float c = pick(float3(1, 2, 3).xy);",
        "    float d = shade(surface);",
        "    float e = shade(surface.normal * 2);",
        "    float f = pick(normalize(v));",
        "    float g = pick(unknownThing);",
        "    float h = pick(v.x + 1);",
        "    half3 k = pick(half3(0, 0, 0), 2);",
        "    float m = pick(lerp(v, v, 0.5));",
        "    float2 n = mix(v, v);",
        "    return pick(pick(v));",
        "}",
    ]
    overload_uri = uri_for(FIXTURES / "unsaved_overloads.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": overload_uri, "languageId": "hlsl", "version": 1,
                                                            "text": "\n".join(overload_lines) + "\n"}})

    def overload_at(needle, skip=1, occurrence=0):
        line = next(i for i, text in enumerate(overload_lines) if needle in text)
        column = overload_lines[line].index(needle)
        for _ in range(occurrence):
            column = overload_lines[line].index(needle, column + 1)
        return {"textDocument": {"uri": overload_uri}, "position": {"line": line, "character": column + skip}}

    def targets(needle, occurrence=0):
        found = client.request("textDocument/definition", overload_at(needle, occurrence=occurrence))
        found = found if isinstance(found, list) else [found] if found else []
        return sorted(x["range"]["start"]["line"] for x in found)

    for needle, line, why in [
        ("pick(v);", 1, "a float2 argument"),
        ("pick(1.0)", 0, "a literal float, which fits float better than half3"),
        ("pick(float3", 1, "a swizzle of a constructor"),
        ("shade(surface)", 4, "a struct argument"),
        ("shade(surface.normal", 5, "an operation on a field"),
        ("pick(normalize", 1, "an intrinsic that returns its argument's size"),
        ("pick(v.x", 0, "a component plus a literal int"),
        ("pick(half3", 2, "two arguments, the second for a parameter with a default value"),
        ("pick(lerp", 1, "an intrinsic that returns its T argument's type"),
        ("mix(v, v)", 7, "two float2 arguments"),
    ]:
        found = targets(needle)
        check(found == [line], f"definition picks the overload for {why}: {found}")
    check(targets("pick(pick", 0) == [0] and targets("pick(v));") == [1],
          "a call whose argument is another call takes that call's return type: " + str([targets("pick(pick"), targets("pick(v));")]))
    check(targets("pick(unknownThing)") == [0, 1, 2], "an argument of unknown type goes to every overload: " + str(targets("pick(unknownThing)")))
    check(targets("pick(float2") == [1], "definition on an overload's own name is that overload: " + str(targets("pick(float2")))
    hover = client.request("textDocument/hover", overload_at("pick(v);"))
    check(hover is not None and "float pick(float2 x)" in hover["contents"]["value"], "hover shows the overload the arguments choose")
    helped = client.request("textDocument/signatureHelp", overload_at("mix(v, v)", len("mix(v, ")))
    check(helped is not None and helped["activeSignature"] == 1 and helped["activeParameter"] == 1,
          "signature help chooses the overload the arguments typed so far fit: " + str(helped and helped["activeSignature"]))
    helped = client.request("textDocument/signatureHelp", overload_at("pick(v);", len("pick(")))
    check(helped is not None and helped["activeSignature"] == 0, "and the first with room before any is typed")
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp).resolve()
        (folder / "Lib.hlsl").write_text("float tint(float x) { return x; }\nfloat3 tint(float3 x) { return x; }\n", encoding="utf-8")
        main_text = '#include "Lib.hlsl"\nfloat3 f(float3 c) { return tint(c); }\n'
        (folder / "Main.hlsl").write_text(main_text, encoding="utf-8")
        main_uri = uri_for(folder / "Main.hlsl")
        client.notify("textDocument/didOpen", {"textDocument": {"uri": main_uri, "languageId": "hlsl", "version": 1, "text": main_text}})
        found = client.request("textDocument/definition", {"textDocument": {"uri": main_uri},
                                                           "position": {"line": 1, "character": main_text.splitlines()[1].index("tint(") + 1}})
        check(found is not None and not isinstance(found, list) and found["uri"].endswith("Lib.hlsl") and found["range"]["start"]["line"] == 1,
              "definition picks among the overloads of an included file: " + str(found))
        client.notify("textDocument/didClose", {"textDocument": {"uri": main_uri}})
        client.request("workspace/symbol", {"query": ""})  # waits for the index to read the closed file again

    print("macros")
    macro_lines = [
        "#define MY_INSTANCE_ID uint instanceID : SV_InstanceID;",
        "#define MY_REAL3 float3",
        "#define AT_LEAST(a, b) ((a) >= (b))",
        "#define MY_LEVEL 5",
        "struct Attributes",
        "{",
        "    float4 positionOS : POSITION;",
        "    MY_INSTANCE_ID",
        "};",
        "#if AT_LEAST(MY_LEVEL, 10)",
        "float neverCompiled;",
        "#endif",
        "float4 vert(Attributes input) : SV_POSITION",
        "{",
        "    MY_REAL3 n = 0;",
        "    float2 v = n.xy;",
        "    uint id = input.instanceID;",
        "    return n.x;",
        "}",
    ]
    macro_uri = uri_for(FIXTURES / "unsaved_macros.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": macro_uri, "languageId": "hlsl", "version": 1,
                                                            "text": "\n".join(macro_lines) + "\n"}})
    macro_faded = sorted(x["range"]["start"]["line"] for x in diags(client, macro_uri) if x.get("tags") == [1])

    def macro_at(needle, skip=0):
        line = next(i for i, text in enumerate(macro_lines) if needle in text)
        return {"textDocument": {"uri": macro_uri}, "position": {"line": line, "character": macro_lines[line].index(needle) + skip}}

    fields = labels(client.request("textDocument/completion", macro_at("input.instanceID", len("input."))))
    check({"positionOS", "instanceID"} <= fields, "a field a macro declares is a member: " + str(fields))
    found = client.request("textDocument/definition", macro_at("input.instanceID", len("input.") + 1))
    check(found is not None and found["range"]["start"]["line"] == 7, "definition of a field a macro declares goes to the macro's use: " + str(found))
    hover = client.request("textDocument/hover", macro_at("input.instanceID", len("input.") + 1))
    check(hover is not None and "instanceID" in hover["contents"]["value"], "and hover shows it")
    components = labels(client.request("textDocument/completion", macro_at("n.xy", len("n."))))
    check({"x", "y", "z"} <= components and "w" not in components, "a local whose type is a macro has the type's members: " + str(sorted(components)[:8]))
    check(macro_faded == [10], "a function-like macro's call in #if is expanded: " + str(macro_faded))

    def rename_refusal(position):
        try:
            client.request("textDocument/rename", {**position, "newName": "renamed"})
        except AssertionError as error:
            return str(error)
        return ""

    check("macro" in rename_refusal(macro_at("input.instanceID", len("input.") + 1)), "renaming a field a macro declares is refused")
    renamed = client.request("textDocument/rename", {**macro_at("n.xy"), "newName": "normal"})
    check(renamed is not None and len(renamed["changes"][macro_uri]) == 3, "a local declared with a macro type renames as usual")
    client.notify("textDocument/didClose", {"textDocument": {"uri": macro_uri}})
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp).resolve()
        (folder / "Defs.hlsl").write_text("#define EXTRA_FIELD float extra;\n#define REAL2 float2\n#define DECLARE_TEX(name) Texture2D name; SamplerState sampler##name\n",
                                          encoding="utf-8")
        user_text = "\n".join([
            '#include "Defs.hlsl"',
            '#include "Missing.hlsl"',
            "struct S { float a; EXTRA_FIELD };",
            "DECLARE_TEX(_Main);",
            "#if FROM_MISSING",
            "float maybe;",
            "#endif",
            "float f(S s, REAL2 uv) { return s.extra + uv.x + _Main.Sample(sampler_Main, uv).x; }",
        ]) + "\n"
        (folder / "User.hlsl").write_text(user_text, encoding="utf-8")
        user_uri = uri_for(folder / "User.hlsl")
        user_lines = user_text.split("\n")
        client.notify("textDocument/didOpen", {"textDocument": {"uri": user_uri, "languageId": "hlsl", "version": 1, "text": user_text}})
        user_faded = sorted(x["range"]["start"]["line"] for x in diags(client, user_uri) if x.get("tags") == [1])

        def user_at(needle, skip=0):
            line = next(i for i, text in enumerate(user_lines) if needle in text)
            return {"textDocument": {"uri": user_uri}, "position": {"line": line, "character": user_lines[line].index(needle) + skip}}

        check("extra" in labels(client.request("textDocument/completion", user_at("s.extra", 2))), "a field an included file's macro declares")
        check("y" in labels(client.request("textDocument/completion", user_at("uv.x", 3))), "a parameter whose type is an included file's macro")
        found = client.request("textDocument/definition", user_at("sampler_Main", 1))
        check(found is not None and found["range"]["start"]["line"] == 3, "a name a macro pastes together goes to the macro's use: " + str(found))
        check("Sample" in labels(client.request("textDocument/completion", user_at("_Main.Sample", 6))), "a texture an included file's macro declares")
        check("macro" in rename_refusal(user_at("sampler_Main", 1)), "renaming a name a macro pastes together is refused")
        check(user_faded == [], "an include that can't be found leaves what it might define unknown, without an editor: " + str(user_faded))
        client.notify("textDocument/didClose", {"textDocument": {"uri": user_uri}})
        client.request("workspace/symbol", {"query": ""})  # waits for the index to read the closed file again
    # A declaration's detail is the code as written, and its macros expand as the variant analyzed defines them, as
    # HLSLSupport.cginc's uint and SV_Target0 do only for some targets.
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp).resolve()
        (folder / "Platform.hlsl").write_text("\n".join([
            "#ifndef LEGACY_TARGET",
            "#define SURFACE PlainSurface",
            "#else",
            "#define SURFACE LegacySurface",
            "#define uint int",
            "#define SV_Target0 COLOR0",
            "#endif",
        ]) + "\n", encoding="utf-8", newline="\n")
        written_lines = [
            "#pragma kernel K",
            '#include "Platform.hlsl"',
            "#define GROUP_SIZE 64",
            "struct PlainSurface { float plain; };",
            "struct LegacySurface { float legacy; };",
            "struct Output { float4 color : SV_Target0; };",
            "SURFACE gSurface;",
            "RWStructuredBuffer<uint> Result;",
            "uint Pick(uint x) { return x; }",
            "[numthreads(GROUP_SIZE, 1, 1)]",
            "void K(uint3 id : SV_DispatchThreadID) { Result[id.x] = gSurface.plain; }",
        ]
        (folder / "Written.compute").write_text("\n".join(written_lines) + "\n", encoding="utf-8", newline="\n")
        written_uri = open_doc(client, folder / "Written.compute")
        outline = client.request("textDocument/documentSymbol", {"textDocument": {"uri": written_uri}})
        facts = (find_symbol(outline, "K") or {}).get("shaderlab", {})
        check(facts.get("attributes") == "[numthreads(GROUP_SIZE, 1, 1)]" and facts.get("numthreads") == "GROUP_SIZE, 1, 1" and
              facts.get("numthreadsResolved") == [64, 1, 1], "numthreads as written, and its values worked out: " + str(facts))
        details = {name: (find_symbol(outline, name) or {}).get("detail") for name in ["color", "gSurface", "Pick", "K"]}
        check(details == {"color": "float4 color : SV_Target0", "gSurface": "SURFACE gSurface", "Pick": "uint Pick(uint x)",
                          "K": "void K(uint3 id : SV_DispatchThreadID)"}, "details as written, without macros expanded: " + str(details))
        line = next(i for i, text in enumerate(written_lines) if "gSurface.plain" in text)
        position = {"line": line, "character": written_lines[line].index("gSurface.plain") + len("gSurface.")}
        fields = labels(client.request("textDocument/completion", {"textDocument": {"uri": written_uri}, "position": position}))
        check(fields == {"plain"}, "a macro a false #if defines is not expanded: " + str(fields))
        client.notify("textDocument/didClose", {"textDocument": {"uri": written_uri}})
        client.request("workspace/symbol", {"query": ""})  # waits for the index to read the closed file again
    # The macros of included files settle #if as they would in the compile, but those of an #include that may not be
    # compiled are not known, and after an #include of a file not found, nothing not known before is.
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp).resolve()
        (folder / "Maybe.hlsl").write_text("#define MAYBE_LEVEL 1\n", encoding="utf-8")
        (folder / "Opens.hlsl").write_text('#include "Nowhere.hlsl"\n', encoding="utf-8")
        (folder / "Known.hlsl").write_text("#define KNOWN_LEVEL 1\n", encoding="utf-8")
        walk_lines = [
            'Shader "Walk" { SubShader { Pass {',
            "HLSLPROGRAM",
            "#pragma vertex v",
            "#pragma fragment f",
            '#include "Known.hlsl"',
            "#ifdef UNITY_SLS_NOT_KNOWN",
            '#include "Maybe.hlsl"',
            "#endif",
            "#if KNOWN_LEVEL == 0",
            "float knownOff;",
            "#endif",
            "#ifdef MAYBE_LEVEL",
            "float maybeOn;",
            "#endif",
            "#ifndef MAYBE_LEVEL",
            "float maybeOff;",
            "#endif",
            "#ifdef LATER_NAME",
            "float laterBefore;",
            "#endif",
            '#include "Opens.hlsl"',
            "#ifdef LATER_NAME",
            "float laterAfter;",
            "#endif",
            "float4 v() : SV_POSITION { return 0; }",
            "half4 f() : SV_Target { return 0; }",
            "ENDHLSL",
            "} } }",
        ]
        (folder / "Walk.shader").write_text("\n".join(walk_lines) + "\n", encoding="utf-8")
        walk_uri = open_doc(client, folder / "Walk.shader")
        walk_faded = {walk_lines[line] for x in diags(client, walk_uri) if x.get("tags") == [1]
                      for line in range(x["range"]["start"]["line"], x["range"]["end"]["line"] + 1)}
        check("float knownOff;" in walk_faded, "#if reads the macros of an included file: " + str(walk_faded))
        check("float maybeOn;" not in walk_faded and "float maybeOff;" not in walk_faded,
              "what an #include that may not be compiled defines is not known: " + str(walk_faded))
        check("float laterBefore;" in walk_faded and "float laterAfter;" not in walk_faded,
              "after an #include of a file not found, a name not known before is not known: " + str(walk_faded))
        client.notify("textDocument/didClose", {"textDocument": {"uri": walk_uri}})
        client.request("workspace/symbol", {"query": ""})  # waits for the index to read the closed file again

    print("references / highlights / rename")
    refs_source = "\n".join([
        'Shader "Tests/References"',
        "{",
        "    Properties",
        "    {",
        "        [HDR] _Color (\"Color\", Color) = (1, 1, 1, 1)",
        "        _MainTex (\"Texture\", 2D) = \"white\" {}",
        "        _Flag (\"Flag\", Float) = 0",
        "    }",
        "    HLSLINCLUDE",
        "    float4 _Color;",
        "    float Shared(float x) { return x * 2; }",
        "    ENDHLSL",
        "    SubShader",
        "    {",
        "        Cull [_Flag]",
        "        Pass",
        "        {",
        "            SetTexture [_MainTex] { combine texture }",
        "            HLSLPROGRAM",
        "            #pragma vertex vert",
        "            #pragma fragment frag",
        "            struct Attributes { float4 position : POSITION; float2 uv : TEXCOORD0; };",
        "            struct Varyings { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };",
        "            Texture2D _MainTex;",
        "            SamplerState sampler_MainTex;",
        "            float4 _MainTex_ST;",
        "            Varyings vert(Attributes input)",
        "            {",
        "                Varyings output;",
        "                output.position = input.position;",
        "                output.uv = input.uv * _MainTex_ST.xy + _MainTex_ST.zw;",
        "                return output;",
        "            }",
        "            float4 frag(Varyings input) : SV_Target",
        "            {",
        "                float4 color = _MainTex.Sample(sampler_MainTex, input.uv) * _Color;",
        "                return color * Shared(1); // _Color in a comment",
        "            }",
        "            ENDHLSL",
        "        }",
        "        Pass",
        "        {",
        "            HLSLPROGRAM",
        "            #pragma vertex vert",
        "            #pragma fragment frag",
        "            float4 vert() : SV_POSITION { float4 output = 0; return output * Shared(2); }",
        "            float4 frag() : SV_Target { return _Color; }",
        "            ENDHLSL",
        "        }",
        "    }",
        "}",
    ])
    refs_uri = uri_for(FIXTURES / "unsaved_references.shader")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": refs_uri, "languageId": "shaderlab", "version": 1, "text": refs_source}})
    refs_lines = refs_source.split("\n")

    def at(needle, skip=0, line_has=None):
        line = next(i for i, text in enumerate(refs_lines) if needle in text and (line_has is None or line_has in text))
        return {"textDocument": {"uri": refs_uri}, "position": {"line": line, "character": refs_lines[line].index(needle) + skip}}

    def found(result):
        return sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in result or [])

    def lines_of(result):
        return sorted({r["range"]["start"]["line"] for r in result or []})

    def references(position, include=True):
        return client.request("textDocument/references", {**position, "context": {"includeDeclaration": include}})

    def refused(method, params):
        try:
            client.request(method, params)
        except AssertionError as error:
            return str(error)
        return ""

    color = references(at("_Color", line_has="(\"Color\""))
    check(lines_of(color) == [4, 9, 35, 46], "a property's references reach its variable in every pass, not a comment")
    check(len(references(at("_Color", line_has="(\"Color\""), include=False)) == 3, "and leave its declaration out when asked")
    check(lines_of(references(at("_MainTex", 1, "SetTexture"))) == [5, 17, 23, 35],
          "from a [_MainTex] the parser skips, a texture's are found by its exact name")
    check(lines_of(references(at("vertex vert", 7))) == [19, 26], "an entry point stays within its pass")
    check(lines_of(references(at("Shared", line_has="Shared(2)"))) == [10, 36, 45], "an HLSLINCLUDE function is seen from both passes")
    output = references(at("output", line_has="Varyings output"))
    check(lines_of(output) == [28, 29, 30, 31] and len(output) == 4, "a local is found only in the function it is used in")
    check(lines_of(references(at("uv", line_has="input.uv *"))) == [21, 22, 30, 35], "a member is found by name, in every struct")

    scoped_source = "\n".join([
        "float shade;",
        "float f(float x)",
        "{",
        "    float shade = x;",
        "    for (int i = 0; i < 2; ++i) { float t = i; shade += t; }",
        "    for (int i = 0; i < 3; ++i) shade += i;",
        "    { float t = 2, u = t; shade *= u; }",
        "    return shade;",
        "}",
        "float g() { return shade; }",
    ])
    scoped_uri = uri_for(FIXTURES / "unsaved_scopes.hlsl")
    client.notify("textDocument/didOpen", {"textDocument": {"uri": scoped_uri, "languageId": "hlsl", "version": 1, "text": scoped_source}})
    scoped_lines = scoped_source.split("\n")

    def scoped(line, needle, occurrence=0):
        index = -1
        for _ in range(occurrence + 1):
            index = scoped_lines[line].index(needle, index + 1)
        return {"textDocument": {"uri": scoped_uri}, "position": {"line": line, "character": index}}

    def spots(result):
        return sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in result or [])

    first_i = spots(references(scoped(4, "i ")))
    check(len(first_i) == 4 and {line for line, _ in first_i} == {4}, "a for loop's variable is its own, not the next loop's: " + str(first_i))
    check({line for line, _ in spots(references(scoped(5, "i ")))} == {5}, "and the next loop's is its own")
    check(spots(references(scoped(4, "t ="))) == [(4, 40), (4, 56)], "a block's local is not its sibling block's")
    check(lines_of(references(scoped(6, "u ="))) == [6], "the second name of a declaration is a local too")
    check(lines_of(references(scoped(3, "shade"))) == [3, 4, 5, 6, 7], "a local that shadows a global has uses of its own")
    check(lines_of(references(scoped(0, "shade"))) == [0, 9], "and the global keeps the rest")
    global_edits = client.request("textDocument/rename", {**scoped(9, "shade"), "newName": "tone"})["changes"][scoped_uri]
    check(sorted(e["range"]["start"]["line"] for e in global_edits) == [0, 9], "renaming the global leaves the local that shadows it alone")

    highlights = client.request("textDocument/documentHighlight", at("_Flag", 1, "Cull"))
    check(sorted((h["range"]["start"]["line"], h["kind"]) for h in highlights or []) == [(6, 3), (14, 2)],
          "highlights mark the property's declaration as written and its uses as read")
    check(client.request("textDocument/documentHighlight", at("float4", line_has="_Color;")) is None, "a type has no references")

    prepared = client.request("textDocument/prepareRename", at("_MainTex", 1, "Texture2D"))
    check(prepared is not None and prepared.get("placeholder") == "_MainTex", "prepareRename offers the name")
    check("Struct members" in refused("textDocument/prepareRename", at("uv", line_has="input.uv *")), "a member can't be renamed")

    def rename(position, new_name):
        result = client.request("textDocument/rename", {**position, "newName": new_name})
        return result["changes"][refs_uri]

    def renamed(position, new_name):
        source = refs_lines[:]
        for edit in sorted(rename(position, new_name), key=lambda e: (-e["range"]["start"]["line"], -e["range"]["start"]["character"])):
            start, end = edit["range"]["start"], edit["range"]["end"]
            assert start["line"] == end["line"]
            text = source[start["line"]]
            source[start["line"]] = text[:start["character"]] + edit["newText"] + text[end["character"]:]
        return source

    texture = renamed(at("_MainTex", line_has="(\"Texture\""), "_BaseMap")
    check(not any("_MainTex" in line for line in texture), "renaming a texture leaves no _MainTex behind")
    check("SamplerState sampler_BaseMap;" in texture[24] and "_BaseMap_ST.zw" in texture[30] and "SetTexture [_BaseMap]" in texture[17],
          "and takes its sampler, scale/offset and [references] with it")
    local = renamed(at("output", line_has="output.position"), "result")
    check(local[31].strip() == "return result;" and "float4 output = 0" in local[45], "renaming a local leaves the other pass alone")
    check("return color * Twice(1);" in renamed(at("Shared", line_has="return x"), "Twice")[36], "renaming an HLSLINCLUDE function")
    for new_name, fragment, description in [
        ("_Flag", "already in use", "a name already in use"),
        ("float3", "keyword, type or intrinsic", "a type name"),
        ("2fast", "not a valid identifier", "an invalid identifier"),
    ]:
        check(fragment in refused("textDocument/rename", {**at("_Color", line_has="(\"Color\""), "newName": new_name}), f"rename refuses {description}")

    print("semantic tokens")
    legend = caps.get("semanticTokensProvider", {}).get("legend", {})
    check(bool(legend.get("tokenTypes")), "semantic tokens are offered by default")
    data = client.request("textDocument/semanticTokens/full", {"textDocument": {"uri": refs_uri}})["data"]
    tokens = {}
    line = character = 0
    for i in range(0, len(data), 5):
        delta_line, delta_character, length, kind, modifiers = data[i:i + 5]
        line += delta_line
        character = character + delta_character if delta_line == 0 else delta_character
        names = {name for bit, name in enumerate(legend["tokenModifiers"]) if modifiers & (1 << bit)}
        tokens[(line, character)] = (length, legend["tokenTypes"][kind], names)

    def token(needle, skip=0, line_has=None):
        position = at(needle, skip, line_has)["position"]
        return tokens.get((position["line"], position["character"]), (0, None, set()))

    for case in [
        ("Shader", None, "keyword", set(), "a ShaderLab keyword"),
        ("_Color", "(\"Color\"", "property", {"declaration"}, "a material property's declaration"),
        ("Color)", None, "type", set(), "a property type"),
        ("HDR", None, "decorator", set(), "a property attribute"),
        ("Cull", None, "keyword", set(), "a render state command"),
        ("_Flag", "Cull", "property", set(), "a [property] reference"),
        ("HLSLPROGRAM", None, "keyword", set(), "a code block keyword"),
        ("#pragma", "vertex", "keyword", set(), "a directive"),
        ("vertex vert", "#pragma", "function", set(), "an entry point in a pragma", 7),
        ("struct", "Attributes {", "keyword", set(), "an HLSL keyword"),
        ("Attributes", "struct", "struct", {"declaration"}, "a struct's declaration"),
        ("float4", "Attributes {", "type", {"defaultLibrary"}, "a built-in type"),
        ("POSITION", "Attributes {", "decorator", set(), "a semantic"),
        ("position", "Attributes {", "property", {"declaration"}, "a field's declaration"),
        ("vert", "Varyings vert", "function", {"declaration"}, "a function's declaration"),
        ("input", "Varyings vert", "parameter", {"declaration"}, "a parameter's declaration"),
        ("input", "output.position = input", "parameter", set(), "a parameter"),
        ("output", "Varyings output", "variable", {"declaration"}, "a local's declaration"),
        ("position", "output.position = input", "property", set(), "a member"),
        ("Sample", "_MainTex.Sample", "method", set(), "a method"),
        ("Shared", "Shared(1)", "function", set(), "a function from HLSLINCLUDE"),
        ("// _Color", None, "comment", set(), "a comment"),
        ("0", "Shared(2)", "number", set(), "a number"),
    ]:
        needle, line_has, kind, modifiers, description, *skip_lines = case
        length, kind_found, modifiers_found = token(needle, skip_lines[0] if skip_lines else 0, line_has)
        check(kind_found == kind and modifiers <= modifiers_found, f"semantic token for {description}"
              + ("" if kind_found == kind else f": {kind_found}"))
    quiet = Client(exe)
    quiet_init = quiet.request("initialize", {"processId": None, "rootUri": None, "capabilities": {}, "initializationOptions": {"semanticTokens": False}})
    check("semanticTokensProvider" not in quiet_init["capabilities"], "semanticTokens = false leaves them out, for an editor with a grammar")
    quiet.request("shutdown", None)
    quiet.notify("exit", None)
    quiet.proc.wait(timeout=10)

    print("workspace references / rename")
    workspace_dir = tempfile.TemporaryDirectory()
    top = pathlib.Path(workspace_dir.name).resolve()
    project = top / "Project"
    files = {
        "Shaders/Common.hlsl": '#include "../../External/Ext.hlsl"\nfloat4 _Tint;\nfloat3 Brighten(float3 c) { return c * _Tint.rgb; }\n',
        "Shaders/A.shader": "\n".join([
            'Shader "A"',
            "{",
            '    Properties { _Tint ("Tint", Color) = (1, 1, 1, 1) }',
            "    SubShader { Pass {",
            "        HLSLPROGRAM",
            "        #pragma vertex vert",
            "        #pragma fragment frag",
            '        #include "Common.hlsl"',
            "        float4 vert(float4 p : POSITION) : SV_POSITION { return p; }",
            "        float4 frag() : SV_Target { return float4(Brighten(_Tint.rgb) + Outside(1), 1); }",
            "        ENDHLSL",
            "    } }",
            "}",
        ]),
        "Shaders/B.compute": '#pragma kernel K\n#include "Common.hlsl"\nRWTexture2D<float4> _Out;\n[numthreads(1, 1, 1)] void K() { _Out[uint2(0, 0)] = float4(Brighten(1), 1); }\n',
        "Shaders/C.shader": 'Shader "C" { SubShader { Pass { HLSLPROGRAM\nfloat3 Brighten(float3 c) { return c; }\nENDHLSL } } }\n',
        "Shaders/E.shader": 'Shader "E" { Properties { _Tint ("Tint", Color) = (1, 1, 1, 1) } SubShader { Pass { HLSLPROGRAM\n#include "Common.hlsl"\nfloat4 f() { return _Tint; }\nENDHLSL } } }\n',
        "Library/D.hlsl": '#include "../Shaders/Common.hlsl"\nfloat3 g() { return Brighten(1); }\n',
    }
    for name, text in files.items():
        (project / name).parent.mkdir(parents=True, exist_ok=True)
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    (top / "External").mkdir()
    (top / "External" / "Ext.hlsl").write_text("float Outside(float x) { return x; }\n", encoding="utf-8", newline="\n")
    client.notify("workspace/didChangeWorkspaceFolders", {"event": {"added": [{"uri": uri_for(project), "name": "Project"}], "removed": []}})

    def path_of(uri):
        from urllib.parse import unquote, urlparse
        path = unquote(urlparse(uri).path)
        return str(pathlib.Path(path.lstrip("/") if sys.platform == "win32" else path).resolve()).lower()

    def where(name):
        return str((project / name).resolve()).lower()

    a_lines = files["Shaders/A.shader"].split("\n")
    a_uri = open_doc(client, project / "Shaders/A.shader")

    def in_a(needle, line_has=None):
        line = next(i for i, text in enumerate(a_lines) if needle in text and (line_has is None or line_has in text))
        return {"textDocument": {"uri": a_uri}, "position": {"line": line, "character": a_lines[line].index(needle) + 1}}

    brighten = references(in_a("Brighten"))
    reached = {path_of(r["uri"]) for r in brighten or []}
    expected_files = {where("Shaders/Common.hlsl"), where("Shaders/A.shader"), where("Shaders/B.compute")}
    check(reached == expected_files, "references reach the include file and every file including it, not a namesake nor Library"
          + ("" if reached == expected_files else ": " + str(sorted(reached))))
    check(len(brighten) == 3 and len(references(in_a("Brighten"), include=False)) == 2, "and know which is the declaration")

    renamed_files = client.request("textDocument/rename", {**in_a("Brighten"), "newName": "Lighten"})["changes"]
    check({path_of(u) for u in renamed_files} == reached and all(e["newText"] == "Lighten" for edits in renamed_files.values() for e in edits),
          "a function from an include file in the workspace is renamed in all of them")
    tint = client.request("textDocument/rename", {**in_a("_Tint", "Properties"), "newName": "_Color"})["changes"]
    by_file = {path_of(u): edits for u, edits in tint.items()}
    counts = {path: len(edits) for path, edits in by_file.items()}
    expected_counts = {where("Shaders/Common.hlsl"): 2, where("Shaders/A.shader"): 2, where("Shaders/E.shader"): 2}
    check(counts == expected_counts, "a property whose variable an include declares is renamed with it, in every shader binding it"
          + ("" if counts == expected_counts else ": " + str(counts)))
    check("outside the workspace" in refused("textDocument/prepareRename", in_a("Outside")), "a symbol declared outside the workspace can't be renamed")
    check(lines_of(references(in_a("Outside"))) == [0, 9], "but its references are found, its declaration among them")
    check("already in use" in refused("textDocument/rename", {**in_a("Brighten"), "newName": "_Out"}), "a new name in use in another file is refused")

    symbols = client.request("workspace/symbol", {"query": "brtn"})
    found = sorted((s["name"], pathlib.Path(path_of(s["location"]["uri"])).name) for s in symbols)
    check(found == [("Brighten", "c.shader"), ("Brighten", "common.hlsl")], "workspace symbols match a name's letters in order, open or not: " + str(found))
    shaders = {s["name"] for s in client.request("workspace/symbol", {"query": ""}) if s["kind"] == 5}
    check({"A", "C", "E"} <= shaders, "and name the shaders")
    help_line = next(i for i, text in enumerate(a_lines) if "Brighten(" in text)
    included = client.request("textDocument/signatureHelp", {"textDocument": {"uri": a_uri}, "position": {"line": help_line, "character": a_lines[help_line].index("Brighten(") + 9}})
    check(included is not None and "float3 Brighten(float3 c)" in included["signatures"][0]["label"], "signature help for a function from an include file")
    common_uri = open_doc(client, project / "Shaders/Common.hlsl")
    from_common = client.request("textDocument/rename", {"textDocument": {"uri": common_uri}, "position": {"line": 2, "character": 9}, "newName": "Lighten"})["changes"]
    check({path_of(u) for u in from_common} == reached, "renaming in an include file reaches the files including it")
    check(common_uri in from_common and a_uri in from_common, "open documents are addressed by the URIs the client opened them with")
    print("index")
    # An include file uses what a sibling declares: G.shader includes Input.hlsl, then Pass.hlsl, which uses its
    # declarations without including it.
    (project / "Shaders/Input.hlsl").write_text("float4 _Gloss;\nstruct Surf { float3 albedo; };\n", encoding="utf-8", newline="\n")
    pass_text = "float4 Shade(Surf s) { return _Gloss * s.albedo.x; }\n"
    (project / "Shaders/Pass.hlsl").write_text(pass_text, encoding="utf-8", newline="\n")
    (project / "Shaders/G.shader").write_text('Shader "G" { SubShader { Pass { HLSLPROGRAM\n#include "Input.hlsl"\n#include "Pass.hlsl"\nENDHLSL } } }\n',
                                              encoding="utf-8", newline="\n")
    for name in ("Input.hlsl", "Pass.hlsl", "G.shader"):
        client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(project / "Shaders" / name), "type": 1}]})
    client.request("workspace/symbol", {"query": "Shade"})  # waits for the index to take the changes in
    pass_uri = open_doc(client, project / "Shaders/Pass.hlsl")

    def in_pass(needle, skip=0):
        return {"textDocument": {"uri": pass_uri}, "position": {"line": 0, "character": pass_text.index(needle) + skip}}

    hover = client.request("textDocument/hover", in_pass("_Gloss"))
    check(hover is not None and "float4 _Gloss" in hover["contents"]["value"], "an include file sees what its includer declares before it")
    definition = client.request("textDocument/definition", in_pass("Surf"))
    check(definition is not None and path_of(definition["uri"]) == where("Shaders/Input.hlsl"), "and goes to it")
    check(labels(client.request("textDocument/completion", in_pass("s.albedo", 2))) == {"albedo"}, "and completes its members")
    gloss = client.request("textDocument/rename", {**in_pass("_Gloss"), "newName": "_Shine"})["changes"]
    check({path_of(u) for u in gloss} == {where("Shaders/Input.hlsl"), where("Shaders/Pass.hlsl")},
          "a sibling's declaration is renamed with its uses: " + str(sorted(pathlib.Path(path_of(u)).name for u in gloss)))
    client.notify("textDocument/didClose", {"textDocument": {"uri": pass_uri}})

    # A file the index learns of, and one it learns is gone.
    (project / "Shaders/H.shader").write_text('Shader "H" { SubShader { Pass { HLSLPROGRAM\n#include "Common.hlsl"\nfloat3 h() { return Brighten(1); }\nENDHLSL } } }\n',
                                              encoding="utf-8", newline="\n")
    client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(project / "Shaders/H.shader"), "type": 1}]})
    check(where("Shaders/H.shader") in {path_of(r["uri"]) for r in references(in_a("Brighten"))}, "a new file is found once it is reported")
    (project / "Shaders/H.shader").unlink()
    client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(project / "Shaders/H.shader"), "type": 3}]})
    check(where("Shaders/H.shader") not in {path_of(r["uri"]) for r in references(in_a("Brighten"))}, "and not once it is reported deleted")

    # An include file's conditions, worked out in the programs that include it.
    cond_text = "\n".join([
        "#ifdef _FEATURE",
        "float featureOnly;",
        "#endif",
        "#if LOCAL_ON",
        "float localOn;",
        "#else",
        "float localOff;",
        "#endif",
        "#ifdef NOTHING_DEFINES_THIS",
        "float never;",
        "#endif",
        "",
    ])
    (project / "Shaders/Cond.hlsl").write_text(cond_text, encoding="utf-8", newline="\n")
    (project / "Shaders/K.shader").write_text('Shader "K" { SubShader { Pass { HLSLPROGRAM\n#pragma multi_compile _ _FEATURE\n'
                                              '#define LOCAL_ON 1\n#include "Cond.hlsl"\nENDHLSL } } }\n', encoding="utf-8", newline="\n")
    for name in ("Cond.hlsl", "K.shader"):
        client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(project / "Shaders" / name), "type": 1}]})
    client.request("workspace/symbol", {"query": "featureOnly"})  # waits for the index
    cond_uri = open_doc(client, project / "Shaders/Cond.hlsl")

    def cond_faded(published):
        return sorted(x["range"]["start"]["line"] for x in published if x.get("tags") == [1])

    check(cond_faded(diags(client, cond_uri)) == [1, 6, 9],
          "an include file's #if is worked out with its includer's variant and the #defines before its #include")
    # A second includer that defines _FEATURE: what either compiles is not faded.
    (project / "Shaders/L.shader").write_text('Shader "L" { SubShader { Pass { HLSLPROGRAM\n#define _FEATURE 1\n'
                                              '#define LOCAL_ON 1\n#include "Cond.hlsl"\nENDHLSL } } }\n', encoding="utf-8", newline="\n")
    client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(project / "Shaders/L.shader"), "type": 1}]})
    check(cond_faded(diags(client, cond_uri)) == [6, 9], "and faded only where no includer compiles it, again when an includer appears")
    # More includers than are checked, each of which would fade the #else: what the unchecked ones compile is not known,
    # so the file is worked out alone, where nothing it tests is false for certain.
    def settled_faded(expected):
        # Each file changed is analyzed again on its own; the last of those passes is the one that counts.
        faded, deadline = None, time.time() + 15
        while faded != expected and time.time() < deadline:
            try:
                faded = cond_faded(diags(client, cond_uri, timeout=max(deadline - time.time(), 0.1)))
            except (AssertionError, queue.Empty):
                break
        return faded

    many = [project / f"Shaders/Many{i}.shader" for i in range(7)]
    for path in many:
        path.write_text('Shader "M" { SubShader { Pass { HLSLPROGRAM\n#define LOCAL_ON 1\n#include "Cond.hlsl"\nENDHLSL } } }\n',
                        encoding="utf-8", newline="\n")
        client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(path), "type": 1}]})
    check(settled_faded([]) == [], "and with more includers than are checked, it is not faded for what they define")
    for path in many:
        path.unlink()
        client.notify("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri_for(path), "type": 3}]})
    check(settled_faded([6, 9]) == [6, 9], "and faded again once few enough include it to check them all")
    client.notify("textDocument/didClose", {"textDocument": {"uri": cond_uri}})

    for uri in (a_uri, common_uri):
        client.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    client.notify("workspace/didChangeWorkspaceFolders", {"event": {"added": [], "removed": [{"uri": uri_for(project), "name": "Project"}]}})

    print("saved index")
    # A server that saved the index on exit; the next one loads it and indexes only what changed meanwhile.
    cache_dir = tempfile.TemporaryDirectory()
    saved_project = tempfile.TemporaryDirectory()
    saved_root = pathlib.Path(saved_project.name).resolve()
    (saved_root / "One.hlsl").write_text("float First(float x) { return x; }\n", encoding="utf-8", newline="\n")
    (saved_root / "Two.hlsl").write_text("float Second(float x) { return x; }\n", encoding="utf-8", newline="\n")
    options = {"diagnostics": {"compiler": "none"}, "indexCache": cache_dir.name}

    def session():
        server = Client(exe)
        server.request("initialize", {"processId": None, "rootUri": uri_for(saved_root), "capabilities": {}, "initializationOptions": options})
        server.notify("initialized", {})
        return server

    def finish(server):
        server.request("shutdown", None)
        server.notify("exit", None)
        server.proc.wait(timeout=10)

    def logged(server):
        return " ".join(m["params"]["message"] for m in server.pending if m.get("method") == "window/logMessage")

    first = session()
    check(len(first.request("workspace/symbol", {"query": "First"})) == 1, "a fresh index answers")
    finish(first)
    check(any(pathlib.Path(cache_dir.name).glob("*.idx")), "and is saved when the server exits")
    time.sleep(0.05)
    (saved_root / "Two.hlsl").write_text("float Third(float x) { return x; }\n", encoding="utf-8", newline="\n")
    second = session()
    found = {s["name"] for s in second.request("workspace/symbol", {"query": ""})}
    check("files loaded from" in logged(second), "the next server loads it")
    check({"First", "Third"} <= found and "Second" not in found, "and indexes again only the file that changed meanwhile: " + str(sorted(found)))
    finish(second)
    cache_dir.cleanup()
    saved_project.cleanup()

    print("names outside the system code page")
    # On Windows, a path converted to the ANSI code page throws for a character it has no mapping for, which used to
    # abort the server during the index crawl.
    unicode_project = tempfile.TemporaryDirectory()
    unicode_root = pathlib.Path(unicode_project.name).resolve()
    (unicode_root / "Assets" / "Shaders_🎨").mkdir(parents=True)
    (unicode_root / "Assets" / "Shaders_🎨" / "パレット🎨.hlsl").write_text("float Palette(float x) { return x; }\n", encoding="utf-8", newline="\n")
    (unicode_root / "Assets" / "Use.hlsl").write_text('#include "Shaders_🎨/パレット🎨.hlsl"\nfloat Use() { return Pal', encoding="utf-8", newline="\n")
    server = Client(exe)
    server.request("initialize", {"processId": None, "rootUri": uri_for(unicode_root), "capabilities": {}, "initializationOptions": {"diagnostics": {"compiler": "none"}, "indexCache": False}})
    server.notify("initialized", {})
    symbols = server.request("workspace/symbol", {"query": "Palette"}) or []
    check([pathlib.Path(path_of(s["location"]["uri"])).name for s in symbols] == ["パレット🎨.hlsl"], "the index finds a file in such a folder")
    use_uri = open_doc(server, unicode_root / "Assets" / "Use.hlsl")
    completion = server.request("textDocument/completion", {"textDocument": {"uri": use_uri}, "position": {"line": 1, "character": 24}})
    check("Palette" in labels(completion), "completion offers what it declares")
    hover = server.request("textDocument/hover", {"textDocument": {"uri": use_uri}, "position": {"line": 0, "character": 14}})
    check(hover is not None and "パレット🎨.hlsl" in json.dumps(hover, ensure_ascii=False), "and hover names it")
    server.request("shutdown", None)
    server.notify("exit", None)
    check(server.proc.wait(timeout=10) == 0, "and the server is still running to shut down cleanly")
    unicode_project.cleanup()

    print("a workspace walk that reaches its limit")
    # SHADERLAB_LS_MAX_WALK lowers the limit, so a few files stand in for a workspace with hundreds of thousands. The
    # index is complete when saved; the next server's crawl then stops short of most of it.
    cache_dir = tempfile.TemporaryDirectory()
    capped_project = tempfile.TemporaryDirectory()
    capped_root = pathlib.Path(capped_project.name).resolve()
    (capped_root / "Lib.hlsl").write_text("float Shared(float x) { return x; }\n", encoding="utf-8", newline="\n")
    for n in range(12):
        (capped_root / f"Use{n}.hlsl").write_text(f'#include "Lib.hlsl"\nfloat Use{n}() {{ return Shared(1); }}\n', encoding="utf-8", newline="\n")
    options = {"diagnostics": {"compiler": "none"}, "indexCache": cache_dir.name}

    def capped_session(env=None):
        server = Client(exe, env)
        server.request("initialize", {"processId": None, "rootUri": uri_for(capped_root), "capabilities": {}, "initializationOptions": options})
        server.notify("initialized", {})
        return server

    first = capped_session()
    check(len(first.request("workspace/symbol", {"query": "Use"})) == 12, "every file is indexed below the limit")
    finish(first)
    second = capped_session({"SHADERLAB_LS_MAX_WALK": "4"})
    uses = second.request("workspace/symbol", {"query": "Use"})
    check("are not indexed" in logged(second), "reaching the limit is logged")
    check(len(uses) == 12, "the files past it are kept, not taken for deleted: " + str(len(uses)))
    lib_uri = open_doc(second, capped_root / "Lib.hlsl")
    at_shared = {"textDocument": {"uri": lib_uri}, "position": {"line": 0, "character": 7}}
    found = second.request("textDocument/references", {**at_shared, "context": {"includeDeclaration": True}})
    check(len(found) == 13, "references still answer from the index: " + str(len(found)))
    try:
        second.request("textDocument/rename", {**at_shared, "newName": "Common"})
        refusal = ""
    except AssertionError as error:
        refusal = str(error)
    check("could miss some of its uses" in refusal, "a rename that cannot see every file is refused")
    finish(second)
    cache_dir.cleanup()
    capped_project.cleanup()

    print("a slow request")
    # A clang-format that hangs, and leaves a process of its own holding its output open: killing the clang-format
    # alone would leave the server waiting on that one.
    slow_dir = tempfile.TemporaryDirectory()
    slow_root = pathlib.Path(slow_dir.name).resolve()
    if sys.platform == "win32":
        hang = slow_root / "clang-format.cmd"
        hang.write_text("@echo off\r\nping -n 60 127.0.0.1 >nul\r\n", encoding="utf-8")
    else:
        hang = slow_root / "clang-format"
        hang.write_text("#!/bin/sh\nsleep 60\n", encoding="utf-8")
        hang.chmod(0o755)
    (slow_root / "Slow.hlsl").write_text("float Slow(float x) { return x; }\n", encoding="utf-8", newline="\n")
    server = Client(exe)
    server.request("initialize", {"processId": None, "rootUri": uri_for(slow_root), "capabilities": {},
                                  "initializationOptions": {"diagnostics": {"compiler": "none"}, "indexCache": False, "clangFormatPath": str(hang)}})
    server.notify("initialized", {})
    slow_uri = open_doc(server, slow_root / "Slow.hlsl")
    at_slow = {"textDocument": {"uri": slow_uri}, "position": {"line": 0, "character": 7}}

    def answer(server, request_id, timeout):
        """The response to `request_id`, from what has arrived or arrives within `timeout` seconds."""
        deadline = time.time() + timeout
        while True:
            for message in server.pending:
                if message.get("id") == request_id:
                    server.pending.remove(message)
                    return message
            try:
                message = server.messages.get(timeout=max(0.0, deadline - time.time()))
            except queue.Empty:
                return None
            if message.get("id") == request_id:
                return message
            server.pending.append(message)

    server.send({"jsonrpc": "2.0", "id": "format", "method": "textDocument/formatting",
                 "params": {"textDocument": {"uri": slow_uri}, "options": {"tabSize": 4, "insertSpaces": True}}})
    time.sleep(1)  # for the formatting to have started, rather than to find the document changed when it starts
    server.send({"jsonrpc": "2.0", "id": "cancelled", "method": "textDocument/references", "params": {**at_slow, "context": {"includeDeclaration": True}}})
    server.notify("$/cancelRequest", {"id": "cancelled"})
    server.send({"jsonrpc": "2.0", "id": "modified", "method": "textDocument/references", "params": {**at_slow, "context": {"includeDeclaration": True}}})
    started = time.time()
    server.notify("textDocument/didChange", {"textDocument": {"uri": slow_uri, "version": 2},
                                             "contentChanges": [{"text": "\nfloat Slow(float x) { return x; }\n"}]})
    hover = server.request("textDocument/hover", {"textDocument": {"uri": slow_uri}, "position": {"line": 1, "character": 7}})
    check(hover is not None and time.time() - started < 5, "an edit and a hover are taken in while formatting waits on clang-format")
    formatted = answer(server, "format", 30)
    check(formatted is not None and time.time() - started > 5 and formatted.get("error", {}).get("code") != -32801,
          "a clang-format that hangs is given up on")
    cancelled = answer(server, "cancelled", 5)
    check(cancelled is not None and cancelled.get("error", {}).get("code") == -32800, "a request cancelled while it waited is answered as cancelled")
    modified = answer(server, "modified", 5)
    check(modified is not None and modified.get("error", {}).get("code") == -32801, "one whose document changed while it waited is answered as such")
    server.request("shutdown", None)
    server.notify("exit", None)
    check(server.proc.wait(timeout=10) == 0, "and the server shuts down cleanly")
    slow_dir.cleanup()

    print("a Unity upgrade mid-session")
    upgrade_dir = tempfile.TemporaryDirectory()
    upgrade_root = pathlib.Path(upgrade_dir.name).resolve()
    (upgrade_root / "Assets").mkdir()
    (upgrade_root / "ProjectSettings").mkdir()
    version_file = upgrade_root / "ProjectSettings" / "ProjectVersion.txt"
    version_file.write_text("m_EditorVersion: 2022.3.0f1\n", encoding="utf-8")
    shader_text = ('Shader "V" { SubShader { Pass { HLSLPROGRAM\n#if UNITY_VERSION >= 600000\nfloat newUnity;\n#else\n'
                   'float oldUnity;\n#endif\nENDHLSL } } }\n')
    (upgrade_root / "Assets" / "V.shader").write_text(shader_text, encoding="utf-8", newline="\n")
    server = Client(exe)
    server.request("initialize", {"processId": None, "rootUri": uri_for(upgrade_root), "capabilities": {},
                                  "initializationOptions": {"diagnostics": {"compiler": "none"}, "indexCache": False}})
    server.notify("initialized", {})
    version_uri = open_doc(server, upgrade_root / "Assets" / "V.shader")
    faded = [x["range"]["start"]["line"] for x in server.diagnostics(version_uri, 1) if x.get("tags") == [1]]
    check(faded == [2], "UNITY_VERSION comes from ProjectVersion.txt: " + str(faded))
    version_file.write_text("m_EditorVersion: 6000.0.1f1\n", encoding="utf-8")
    time.sleep(2.5)  # past the time a project is trusted without looking at its files
    server.notify("textDocument/didChange", {"textDocument": {"uri": version_uri, "version": 2}, "contentChanges": [{"text": shader_text}]})
    faded = [x["range"]["start"]["line"] for x in server.diagnostics(version_uri, 1) if x.get("tags") == [1]]
    check(faded == [4], "and follows an upgrade without a restart: " + str(faded))
    server.request("shutdown", None)
    server.notify("exit", None)
    server.proc.wait(timeout=10)
    upgrade_dir.cleanup()

    print("measured defines")
    measured_dir = tempfile.TemporaryDirectory()
    measured_root = pathlib.Path(measured_dir.name).resolve()

    def platform_entry(base, high_target=None):
        return {"compiler": "-", "buildTarget": "-", "base": base,
                "targets": {"2.5": {"SHADER_TARGET": "25"}, "4.5": dict({"SHADER_TARGET": "45"}, **(high_target or {}))},
                "stages": {"vertex": {"SHADER_STAGE_VERTEX": "1"}, "fragment": {"SHADER_STAGE_FRAGMENT": "1"}},
                "settings": {"UNITY_COLORSPACE_GAMMA": "1"}}
    probed = ["SHADER_API_D3D11", "SHADER_API_DX11", "SHADER_API_MOBILE", "SHADER_API_VULKAN", "SHADER_AVAILABLE_COMPUTE",
              "SHADER_STAGE_VERTEX"]
    tables = measured_root / "tables"
    tables.mkdir()
    for version, dx11 in (("6000.0.30f1", True), ("2022.3.50f1", False)):
        d3d11 = {"SHADER_API_D3D11": "1", "SHADER_API_DESKTOP": "1"}
        if dx11:
            d3d11["SHADER_API_DX11"] = "1"
        d3d11_entry = platform_entry(d3d11, {"SHADER_AVAILABLE_COMPUTE": "1"})
        if dx11:
            d3d11_entry.update({"stageTargets": {"geometry": {"2.5": {"SHADER_TARGET": "40"}, "4.5": {"SHADER_TARGET": "50"}}},
                                "keywordTargets": {"INSTANCING_ON": "4.5"},
                                "compute": {"SHADER_API_D3D11": "1", "SHADER_STAGE_COMPUTE": "1", "SHADER_TARGET": "50"}})
        shortcuts = {"multi_compile_fog": ["FOG_EXP", "FOG_LINEAR"], "multi_compile_instancing": ["INSTANCING_ON"]} if dx11 else {}
        (tables / (version[:6] + ".json")).write_text(json.dumps({"unity": version, "probed": probed, "shortcuts": shortcuts, "platforms": {
            "d3d11": d3d11_entry,
            "vulkan-android": platform_entry({"SHADER_API_VULKAN": "1", "SHADER_API_MOBILE": "1", "UNITY_PLATFORM_ANDROID": "1"}),
            # What the probe once wrote for WebGPU in a project that doesn't use it.
            "webgpu-web": {"compiler": "-", "buildTarget": "-", "base": {}, "targets": {"2.5": {}}, "stages": {"vertex": {}}, "settings": {}},
        }}), encoding="utf-8")
    measured_shader = "\n".join([
        'Shader "M" { SubShader { Pass { HLSLPROGRAM',
        "#ifdef SHADER_API_DX11",
        "float dx11;",
        "#endif",
        "#ifdef SHADER_API_MOBILE",
        "float mobile;",
        "#endif",
        "#ifdef SHADER_AVAILABLE_COMPUTE",
        "float compute;",
        "#endif",
        "#ifdef SHADER_API_NOT_PROBED",
        "float notProbed;",
        "#endif",
        "#ifdef SHADER_STAGE_VERTEX",
        "float vertexOnly;",
        "#endif",
        "#ifndef SHADER_API_VULKAN",
        "float notVulkan;",
        "#endif",
        "ENDHLSL } } }",
    ])
    measured_docs = {}
    for name, version in (("exact", "6000.0.1f1"), ("older", "2022.3.0f1"), ("unmeasured", "2023.1.0f1"), ("none", None)):
        project = measured_root / name
        (project / "Assets").mkdir(parents=True)
        if version:
            (project / "ProjectSettings").mkdir()
            (project / "ProjectSettings" / "ProjectVersion.txt").write_text(f"m_EditorVersion: {version}\n", encoding="utf-8")
        (project / "Assets" / "M.shader").write_text(measured_shader, encoding="utf-8", newline="\n")
        measured_docs[name] = project / "Assets" / "M.shader"
    server = Client(exe, {"SHADERLAB_LS_DEFINES_DIR": str(tables)})
    server.request("initialize", {"processId": None, "rootUri": uri_for(measured_root), "capabilities": {},
                                  "initializationOptions": {"diagnostics": {"compiler": "none"}, "indexCache": False}})
    server.notify("initialized", {})

    opened = []

    # Each check opens a document of its own, so that one closed before can't answer with its last diagnostics.
    def measured_faded(name, text=measured_shader, extension=".shader"):
        opened.append(name)
        uri = uri_for(measured_docs[name].with_name(f"M{len(opened)}{extension}"))
        server.notify("textDocument/didOpen", {"textDocument": {"uri": uri, "languageId": "shaderlab", "version": 1, "text": text}})
        return [x["range"]["start"]["line"] for x in server.diagnostics(uri, 1) if x.get("tags") == [1]]

    faded = measured_faded("exact")
    check(faded == [5, 8], "Direct3D 11's measured defines fade what it never defines and nothing it may, a name never "
          "measured or one stage's define: " + str(faded))
    faded = measured_faded("exact", measured_shader.replace("HLSLPROGRAM", "HLSLPROGRAM\n#pragma target 4.5", 1))
    check(faded == [6], "a higher target gets what the table measured for it: " + str(faded))
    faded = measured_faded("exact", "\n".join([
        'Shader "T" { SubShader { Pass { HLSLPROGRAM',
        "#pragma target 5.0",
        "#if SHADER_TARGET >= 50",
        "float fifty;",
        "#endif",
        "ENDHLSL } } }",
    ]))
    check(faded == [3], "SHADER_TARGET is the table's, which Unity caps below the pragma's: " + str(faded))

    def program(*lines):
        return "\n".join(['Shader "R" { SubShader { Pass { HLSLPROGRAM', *lines, "ENDHLSL } } }"])
    shortcut_shader = program(
        "#pragma multi_compile_fog",
        "#pragma multi_compile_particles",
        "#ifdef FOG_LINEAR",
        "float fogLinear;",
        "#endif",
        "#ifndef FOG_LINEAR",
        "float noFogLinear;",
        "#endif",
        "#ifdef SOFTPARTICLES_ON",
        "float softParticles;",
        "#endif",
    )
    faded = measured_faded("exact", shortcut_shader)
    check(faded == [], "a shortcut's measured keywords may be on or off, and so may any name with a shortcut not measured: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": ["FOG_LINEAR"]}})
    faded = measured_faded("exact", shortcut_shader)
    check(faded == [7], "and a shortcut's keyword the keywords setting enables is on: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": []}})
    raised_shader = program(
        "#pragma multi_compile _ INSTANCING_ON",
        "#if SHADER_TARGET >= 45",
        "float raised;",
        "#endif",
    )
    faded = measured_faded("exact", raised_shader)
    check(faded == [3], "a keyword that raises the target doesn't where the variant lacks it: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": ["INSTANCING_ON"]}})
    faded = measured_faded("exact", raised_shader)
    check(faded == [], "and does where the variant has it: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": []}})
    faded = measured_faded("exact", raised_shader.replace("#pragma multi_compile _ INSTANCING_ON", "#pragma multi_compile_instancing"))
    check(faded == [], "a raise the variant may or may not have leaves SHADER_TARGET unknown: " + str(faded))
    geometry_shader = program("#pragma geometry geom", "#if SHADER_TARGET == 40", "float geometry40;", "#endif")
    faded = measured_faded("exact", geometry_shader)
    check(faded == [], "a pass with a geometry stage gets what the table measured for one: " + str(faded))
    faded = measured_faded("exact", geometry_shader.replace("#pragma geometry geom", ""))
    check(faded == [3], "and one without gets the plain target's: " + str(faded))
    keyword_target_shader = program(
        "#pragma multi_compile _ FOO",
        "#pragma target 4.5 FOO",
        "#if SHADER_TARGET >= 45",
        "float raised;",
        "#endif",
    )
    faded = measured_faded("exact", keyword_target_shader)
    check(faded == [4], "#pragma target with keywords applies only to the variants with them: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": ["FOO"]}})
    faded = measured_faded("exact", keyword_target_shader)
    check(faded == [], "and does to those: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"keywords": []}})
    compute_text = "\n".join([
        "#pragma kernel Main",
        "#if SHADER_TARGET >= 50",
        "float fifty;",
        "#endif",
        "#ifdef SHADER_API_DX11",
        "float dx11;",
        "#endif",
        "#ifndef SHADER_STAGE_COMPUTE",
        "float notCompute;",
        "#endif",
        "[numthreads(1, 1, 1)] void Main() {}",
    ])
    faded = measured_faded("exact", compute_text, ".compute")
    check(faded == [5, 8], "a compute shader gets the defines measured for compute shaders: " + str(faded))
    faded = measured_faded("exact", program("#ifdef UNITY_PLATFORM_ANDROID", "float android;", "#endif"))
    check(faded == [2], "a name Unity defines on another platform is not defined on this one: " + str(faded))
    faded = measured_faded("older")
    check(faded == [2, 5, 8], "the table of the project's own Unity version is used: " + str(faded))
    faded = measured_faded("unmeasured")
    check(faded == [5, 8], "a version with no table gets the newest, with what the tables disagree on unknown: " + str(faded))
    faded = measured_faded("none")
    check(faded == [5, 8], "and so does a file in no Unity project: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"platform": "vulkan-android", "defines": ["SHADER_API_DX11"]}})
    faded = measured_faded("exact")
    check(faded == [8, 17], "the platform setting picks another platform's defines, and the defines setting wins over them: " + str(faded))
    faded = measured_faded("exact", compute_text, ".compute")
    check(faded == [], "a compute shader on a platform with no compute measurement leaves the target's defines unknown: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"platform": "metal-ios", "defines": []}})
    faded = measured_faded("exact")
    check(faded == [], "a platform no table has leaves Unity's names unknown: " + str(faded))
    server.notify("workspace/didChangeConfiguration", {"settings": {"platform": "webgpu-web"}})
    faded = measured_faded("exact")
    check(faded == [], "and so does a platform whose measurement found nothing, not even SHADER_TARGET: " + str(faded))
    if compiler:
        server.notify("workspace/didChangeConfiguration", {"settings": {"platform": "d3d11", "diagnostics": {"compiler": "auto"}}})
        compiled_uri = uri_for(measured_docs["exact"].with_name("Compiled.shader"))
        server.notify("textDocument/didOpen", {"textDocument": {"uri": compiled_uri, "languageId": "shaderlab", "version": 1, "text": "\n".join([
            'Shader "C" { SubShader { Pass { HLSLPROGRAM',
            "#pragma vertex vert",
            "#pragma fragment frag",
            "#ifndef SHADER_API_DX11",
            "#error no table define",
            "#endif",
            "float4 vert() : SV_POSITION { return 0; }",
            "float4 frag() : SV_Target { return 0; }",
            "ENDHLSL } } }",
        ])}})
        found = diags(server, compiled_uri)
        check(not any("no table define" in x["message"] for x in found), "the compile gets the platform's measured defines: " +
              "; ".join(x["message"] for x in found))
    else:
        skip("the compile gets the platform's measured defines")
    server.request("shutdown", None)
    server.notify("exit", None)
    server.proc.wait(timeout=10)
    measured_dir.cleanup()

    print("unity captures")
    # What Unity's preprocessor kept of each shader in tests/unity, captured by tools/unity-defines, against what the
    # server, with the defines table bundled for that Unity version, leaves out. A marker that shaderlab-ls dims must be
    # gone from Unity's output, and a sls_d_ marker gone from it must be dimmed. A sls_u_ marker hangs on what the
    # server can't know (the project's settings, the stage, a shortcut's keywords), so it is only checked one way.
    unity_dir = pathlib.Path(__file__).parent / "unity"
    tables_dir = pathlib.Path(__file__).parent.parent / "src" / "unity" / "defines"
    captured = sorted((unity_dir / "captured").glob("*/*.json"))
    if not captured:
        skip("Unity's preprocessor agrees with what is dimmed", "no output captured in tests/unity/captured")
    marker = re.compile(r"\bsls_([du])_\w+")
    for capture_file in captured:
        data = json.loads(capture_file.read_text(encoding="utf-8"))
        version = capture_file.parent.name
        fixture = unity_dir / (capture_file.stem + ".shader")
        if not (tables_dir / (version + ".json")).exists() or not fixture.exists():
            skip(f"Unity {version} agrees on {capture_file.stem}", "no table or shader for it")
            continue
        fixture_lines = fixture.read_text(encoding="utf-8").splitlines()
        groups = {}
        for entry in data["captures"]:
            groups.setdefault((entry["platform"], tuple(entry["keywords"])), []).append(entry)
        # The pass of each line, by its HLSLPROGRAM: a pass Unity gave no output for, such as one with a geometry stage
        # on Metal, says nothing about its markers.
        pass_of, passes = [], -1
        for text in fixture_lines:
            passes += text.strip() == "HLSLPROGRAM"
            pass_of.append(passes)
        capture_dir = tempfile.TemporaryDirectory()
        project = pathlib.Path(capture_dir.name).resolve()
        (project / "Assets").mkdir()
        (project / "ProjectSettings").mkdir()
        (project / "ProjectSettings" / "ProjectVersion.txt").write_text(f"m_EditorVersion: {data['unity']}\n", encoding="utf-8")
        # The files the shaders include, where an #include of one by its name finds it, as in the capture.
        for include in unity_dir.glob("*.hlsl"):
            shutil.copy(include, project / "Assets" / include.name)
        server = Client(exe)
        server.request("initialize", {"processId": None, "rootUri": uri_for(project), "capabilities": {},
                                      "initializationOptions": {"diagnostics": {"compiler": "none"}, "indexCache": False}})
        server.notify("initialized", {})
        for n, ((platform, keywords), entries) in enumerate(sorted(groups.items())):
            codes = [entry["code"] for entry in entries]
            captured_passes = {entry["pass"] for entry in entries}
            server.notify("workspace/didChangeConfiguration", {"settings": {"platform": platform, "keywords": list(keywords)}})
            uri = uri_for(project / "Assets" / f"{fixture.stem}{n}.shader")
            server.notify("textDocument/didOpen", {"textDocument": {"uri": uri, "languageId": "shaderlab", "version": 1,
                                                                    "text": "\n".join(fixture_lines) + "\n"}})
            dimmed = [(x["range"]["start"]["line"], x["range"]["end"]["line"]) for x in server.diagnostics(uri, 1)
                      if x.get("tags") == [1] and x["message"].startswith("Not compiled")]
            wrong = []
            for line, text in enumerate(fixture_lines):
                if pass_of[line] not in captured_passes:
                    continue
                for found in marker.finditer(text):
                    kept = any(re.search(r"\b" + found.group(0) + r"\b", code) for code in codes)
                    faded = any(start <= line <= end for start, end in dimmed)
                    if faded and kept:
                        wrong.append(found.group(0) + " is dimmed but Unity compiles it")
                    elif found.group(1) == "d" and not faded and not kept:
                        wrong.append(found.group(0) + " is not dimmed but Unity leaves it out")
            check(not wrong, f"Unity {data['unity']} agrees on {fixture.name} for {platform}" +
                  (" with " + " ".join(keywords) if keywords else "") + ": " + "; ".join(wrong))
        # Which overload each sls_o_ line's call chooses, by the struct Unity's compiler names in its error, or none
        # where it calls the call ambiguous. A line the passes, compiled with different compilers, disagree on says
        # nothing.
        chosen = {}
        for entry in data.get("compiles", []):
            if "line" not in entry:
                continue
            text = " ".join(m["message"] for m in entry["messages"] if m["severity"] == "Error")
            found = re.search(r"struct (\w+)' to", text)
            answer = found.group(1) if found else "ambiguous" if "ambiguous" in text else None
            chosen.setdefault(entry["line"], set()).add(answer)
        if chosen:
            server.notify("workspace/didChangeConfiguration", {"settings": {"platform": "d3d11", "keywords": []}})
            uri = uri_for(project / "Assets" / f"{fixture.stem}.shader")
            server.notify("textDocument/didOpen", {"textDocument": {"uri": uri, "languageId": "shaderlab", "version": 1,
                                                                    "text": "\n".join(fixture_lines) + "\n"}})
            server.diagnostics(uri, 1)
        for line, answers in sorted(chosen.items()):
            answer = next(iter(answers))
            text = fixture_lines[line - 1]
            call = re.search(r"= (\w+)\(", text)
            if len(answers) != 1 or answer is None or not call:
                continue
            at = {"textDocument": {"uri": uri}, "position": {"line": line - 1, "character": call.start(1) + 1}}
            found = server.request("textDocument/definition", at)
            # With every argument typed: at the call's closing parenthesis, the last on the line.
            helped = server.request("textDocument/signatureHelp", {**at, "position": {"line": line - 1, "character": text.rindex(")")}})
            label = helped["signatures"][helped["activeSignature"]]["label"] if helped and helped.get("signatures") else ""
            if answer == "ambiguous":
                check(isinstance(found, list) and len(found) >= 2,
                      f"Unity {data['unity']} finds {text.strip()} ambiguous, and definition goes to every overload: {found}")
            else:
                target = found if not isinstance(found, list) else (found[0] if len(found) == 1 else None)
                landed = fixture_lines[target["range"]["start"]["line"]] if target else ""
                check(f"{answer} {call.group(1)}(" in landed,
                      f"Unity {data['unity']} chooses {answer} for {text.strip()}, and so does definition: {landed.strip() or found}")
                check(label.startswith(answer + " "),
                      f"Unity {data['unity']} chooses {answer} for {text.strip()}, and so does signature help: {label}")
        server.request("shutdown", None)
        server.notify("exit", None)
        server.proc.wait(timeout=10)
        capture_dir.cleanup()

    print("malformed input")
    server = Client(exe)
    try:
        init = server.request("initialize", {"processId": None, "rootUri": None, "capabilities": {},
                                             "initializationOptions": {"diagnostics": {"compiler": "none", "delay": "soon"}}})
    except AssertionError:
        init = None
    check(init is not None and "capabilities" in init, "a setting of the wrong type does not fail initialize")
    server.notify("initialized", {})
    # A length no message comes near: read past rather than allocated, so the server is still there to answer.
    server.proc.stdin.write(b"Content-Length: 1000000000000\r\n\r\n")
    server.proc.stdin.close()
    code = server.proc.wait(timeout=10)
    check(code == 1, f"a corrupt Content-Length ends the session cleanly at the end of its input, not in a crash: {code}")

    print("--check")
    with tempfile.TemporaryDirectory() as temp:
        folder = pathlib.Path(temp)
        editor = find_editor()
        # Unity includes HLSLSupport.cginc, UnityShaderVariables.cginc and UnityShaderUtilities.cginc in CGPROGRAM
        # code, so UnityObjectToClipPos needs no #include there.
        (folder / "Probe.shader").write_text("\n".join([
            'Shader "Probe" { SubShader { Pass {',
            "CGPROGRAM",
            "#pragma vertex Vert",
            "#pragma fragment Frag",
            "float4 Vert(float4 v : POSITION) : SV_POSITION { return UnityObjectToClipPos(v); }",
            "fixed4 Frag() : SV_Target { return unity_ObjectToWorld[0]; }",
            "ENDCG",
            "} } }",
        ]) + "\n", encoding="utf-8", newline="\n")
        if compiler and editor:
            run = subprocess.run([exe, "--check", str(folder / "Probe.shader"), "--editor", editor], capture_output=True)
            check(run.returncode == 0 and not run.stdout, "CGPROGRAM code sees UnityShaderUtilities.cginc: " + run.stdout.decode(errors="replace"))
        else:
            skip("CGPROGRAM code sees UnityShaderUtilities.cginc", "no HLSL compiler or Unity editor")

        def kernel(name, body):
            (folder / name).write_text("\n".join([
                "#pragma kernel Main",
                "RWStructuredBuffer<float> _Out;",
                "float Nothing(float x)",
                "{",
                "    [loop] for (uint i = 0; i < 1; i++) { x += _Out[i]; }",
                "    return x;",
                "}",
                "[numthreads(64, 1, 1)]",
                "void Main(uint3 id : SV_DispatchThreadID)",
                "{",
                "    _Out[id.x] = " + body + ";",
                "}",
            ]) + "\n", encoding="utf-8", newline="\n")
            run = subprocess.run([exe, "--check", str(folder / name)], capture_output=True)
            lines = run.stdout.decode(errors="replace").splitlines()
            located = re.compile(re.escape(str(folder / name)) + r":\d+:\d+: (error|warning|info|hint): .+ \[\w+")
            return run.returncode, lines, all(located.match(line) for line in lines)
        if compiler:
            # FXC lists lerp's candidates on lines of their own.
            code, lines, each = kernel("Candidates.compute", "lerp(1, 2)")
            check(code == 1 and lines and each, "--check prints each diagnostic on one line: " + "\n".join(lines))
            # FXC warns about the loop once for each of the three places Nothing is inlined.
            code, lines, each = kernel("Inlined.compute", "Nothing(1) + Nothing(2) + Nothing(3)")
            loop = [line for line in lines if "iteration(s)" in line]
            check(code == 0 and each and len(loop) <= 1 and (not loop or loop[0].count("iteration(s)") == 1),
                  "a warning repeated for each inlined call is said once: " + "\n".join(lines))
            if compiler == "fxc":
                check(len(loop) == 1, "FXC warns about a [loop] that runs once: " + "\n".join(lines))
        else:
            skip("--check prints each diagnostic on one line")

        # An include file has no entry point, but its syntax and types are still checked.
        broken = "float Broken(float x)\n{\n    return x +;\n}\n"
        for name in ("Broken.hlsl", "Broken.cginc"):
            (folder / name).write_text(broken, encoding="utf-8", newline="\n")
        (folder / "Fine.hlsl").write_text("float4 Twice(float4 v) { return v * 2; }\n"
                                          "float4 Edge(float2 uv) { clip(uv.x); return ddx(uv.x); }\n", encoding="utf-8", newline="\n")
        if compiler:
            for name in ("Broken.hlsl", "Broken.cginc"):
                run = subprocess.run([exe, "--check", str(folder / name)], capture_output=True)
                out = run.stdout.decode(errors="replace")
                check(run.returncode == 1 and f"{name}:3:" in out and ": error: " in out, f"--check finds a syntax error in {name}: " + out)
            run = subprocess.run([exe, "--check", str(folder / "Fine.hlsl")], capture_output=True)
            check(run.returncode == 0 and not run.stdout,
                  "--check passes an include file whose functions use fragment intrinsics nothing calls: " + run.stdout.decode(errors="replace"))
            # The editor only preprocesses one: its code may use what its includers declare.
            broken_uri = uri_for(folder / "Broken.hlsl")
            client.notify("textDocument/didOpen", {"textDocument": {"uri": broken_uri, "languageId": "hlsl", "version": 1, "text": broken}})
            d = client.diagnostics(broken_uri, 2)
            check(not any(x.get("source") == compiler for x in d), "the editor does not compile an include file: " + str(d))
            client.notify("textDocument/didClose", {"textDocument": {"uri": broken_uri}})
        else:
            skip("--check compiles an include file")
        if compiler and editor:
            (folder / "Clip.cginc").write_text("float4 Clip(float4 v) { return UnityObjectToClipPos(v); }\n", encoding="utf-8", newline="\n")
            run = subprocess.run([exe, "--check", str(folder / "Clip.cginc"), "--editor", editor], capture_output=True)
            check(run.returncode == 0 and not run.stdout, "a .cginc sees what CGPROGRAM code does: " + run.stdout.decode(errors="replace"))
        else:
            skip("a .cginc sees what CGPROGRAM code does", "no HLSL compiler or Unity editor")

    print("edits")
    client.notify("textDocument/didChange", {
        "textDocument": {"uri": valid_uri, "version": 2},
        "contentChanges": [{"text": (FIXTURES / "valid.shader").read_text(encoding="utf-8").replace("ZWrite Off", "ZWrite Maybe")}],
    })
    d = client.diagnostics(valid_uri, 1)
    check(has(d, 26, "Invalid value 'Maybe' for ZWrite", 1), "diagnostics follow didChange")

    client.request("shutdown", None)
    client.notify("exit", None)
    code = client.proc.wait(timeout=10)
    check(code == 0, "clean shutdown")

    print()
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
