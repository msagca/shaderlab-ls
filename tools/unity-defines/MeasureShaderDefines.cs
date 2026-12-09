// Measures the macros Unity's shader compiler defines before a program's code, for shaderlab-ls to bundle. Copy this
// file into an Editor folder of a Unity project and run Tools > shaderlab-ls > Measure Shader Defines, or run it in
// batch mode:
//
//   Unity -batchmode -quit -projectPath <project> -executeMethod ShaderlabLs.MeasureShaderDefines.Batch [-slsOutput <file>]
//
// It writes <major>.<minor>.json (6000.0.json), which goes in src/unity/defines/ of shaderlab-ls. See the README next
// to this file.
//
// How it measures: a probe shader has one pass per #pragma target, and each pass is a list of
//
//   #ifdef NAME
//   sls_def "NAME" NAME sls_end
//   #endif
//
// for every name that a #if of Unity's own include files tests. Preprocessing a pass for a platform leaves one line
// for each name Unity defines there, with its value expanded after the quoted name. The passes include nothing, so
// what is defined is what Unity's compiler itself defines.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using UnityEditor;
using UnityEditor.Rendering;
using UnityEngine;
using UnityEngine.Rendering;
namespace ShaderlabLs
{
    public static class MeasureShaderDefines
    {
        // A platform is a shader compiler platform and a build target, which decides SHADER_API_MOBILE and the like.
        // The enums are named as strings so the script compiles on editors that lack some of them.
        struct Platform
        {
            public string Name;
            public string[] Compilers; // the enum's names over the versions: D3D11 was D3D
            public string BuildTarget;
        }
        static readonly Platform[] Platforms =
        {
            new Platform { Name = "d3d11", Compilers = new[] { "D3D11", "D3D" }, BuildTarget = "StandaloneWindows64" },
            new Platform { Name = "d3d12", Compilers = new[] { "D3D12" }, BuildTarget = "StandaloneWindows64" },
            new Platform { Name = "vulkan-windows", Compilers = new[] { "Vulkan" }, BuildTarget = "StandaloneWindows64" },
            new Platform { Name = "vulkan-linux", Compilers = new[] { "Vulkan" }, BuildTarget = "StandaloneLinux64" },
            new Platform { Name = "vulkan-android", Compilers = new[] { "Vulkan" }, BuildTarget = "Android" },
            new Platform { Name = "glcore-windows", Compilers = new[] { "OpenGLCore" }, BuildTarget = "StandaloneWindows64" },
            new Platform { Name = "glcore-linux", Compilers = new[] { "OpenGLCore" }, BuildTarget = "StandaloneLinux64" },
            new Platform { Name = "gles3-android", Compilers = new[] { "GLES3x" }, BuildTarget = "Android" },
            new Platform { Name = "gles3-web", Compilers = new[] { "GLES3x" }, BuildTarget = "WebGL" },
            new Platform { Name = "metal-macos", Compilers = new[] { "Metal" }, BuildTarget = "StandaloneOSX" },
            new Platform { Name = "metal-ios", Compilers = new[] { "Metal" }, BuildTarget = "iOS" },
            new Platform { Name = "webgpu-web", Compilers = new[] { "WebGPU" }, BuildTarget = "WebGL" },
        };
        // shaderlab-ls's names for #pragma target, and the value SHADER_TARGET has for each.
        static readonly string[] Targets = { "2.0", "2.5", "3.0", "3.5", "4.0", "4.5", "4.6", "5.0" };
        static readonly (string Name, ShaderType Type)[] Stages = { ("vertex", ShaderType.Vertex), ("fragment", ShaderType.Fragment) };
        const string ProbeFolder = "Assets/ShaderlabLsProbe";
        [MenuItem("Tools/shaderlab-ls/Measure Shader Defines")]
        static void Menu()
        {
            string output = Run(DefaultOutput());
            EditorUtility.RevealInFinder(output);
        }
        public static void Batch()
        {
            string[] args = Environment.GetCommandLineArgs();
            int at = Array.IndexOf(args, "-slsOutput");
            Run(at >= 0 && at + 1 < args.Length ? args[at + 1] : DefaultOutput());
        }
        static string DefaultOutput()
        {
            return Path.GetFullPath(Path.Combine(Application.dataPath, "..", VersionKey() + ".json"));
        }
        // 6000.0.32f1 -> 6000.0: one table per minor version.
        static string VersionKey()
        {
            string[] parts = Application.unityVersion.Split('.');
            return parts.Length >= 2 ? parts[0] + "." + parts[1] : Application.unityVersion;
        }
        static string Run(string output)
        {
            SortedSet<string> names = CandidateNames();
            Directory.CreateDirectory(ProbeFolder);
            string shaderPath = ProbeFolder + "/Probe.shader";
            File.WriteAllText(shaderPath, ProbeShader(names));
            AssetDatabase.ImportAsset(shaderPath, ImportAssetOptions.ForceSynchronousImport);
            var json = new StringBuilder();
            var problems = new List<string>();
            try
            {
                Shader shader = AssetDatabase.LoadAssetAtPath<Shader>(shaderPath);
                if (shader == null)
                    throw new InvalidOperationException("The probe shader did not import: " + shaderPath);
                ShaderData.Subshader subshader = ShaderUtil.GetShaderData(shader).GetSubshader(0);
                // SHADER_API_DESKTOP and SHADER_API_MOBILE are in the settings enum, but the build target decides them.
                var settings = new HashSet<string>(Enum.GetNames(typeof(BuiltinShaderDefine)));
                settings.ExceptWith(new[] { "SHADER_API_DESKTOP", "SHADER_API_MOBILE" });
                json.Append("{\n");
                json.Append("  \"unity\": ").Append(Quote(Application.unityVersion)).Append(",\n");
                // The SHADER_ names looked for, which the server takes as not defined where no measurement defines
                // them. A SHADER_ name not looked for stays unknown, as no #if of Unity's tests it.
                json.Append("  \"probed\": [").Append(string.Join(", ", names.Where(n => n.StartsWith("SHADER_", StringComparison.Ordinal)).Select(Quote))).Append("],\n");
                json.Append("  \"platforms\": {");
                bool first = true;
                foreach (Platform platform in Platforms)
                {
                    string entry = MeasurePlatform(platform, subshader, settings, problems);
                    if (entry == null)
                        continue;
                    json.Append(first ? "\n" : ",\n").Append("    ").Append(Quote(platform.Name)).Append(": ").Append(entry);
                    first = false;
                }
                json.Append("\n  }\n}\n");
            }
            finally
            {
                AssetDatabase.DeleteAsset(ProbeFolder);
            }
            File.WriteAllText(output, json.ToString());
            foreach (string problem in problems)
                Debug.LogWarning("shaderlab-ls: " + problem);
            Debug.Log("shaderlab-ls: wrote " + output + " (" + names.Count + " names probed)");
            return output;
        }
        // Every name a #if, #ifdef, #ifndef or #elif tests in the editor's CGIncludes and the project's packages: the
        // names a condition shaderlab-ls evaluates may depend on.
        static SortedSet<string> CandidateNames()
        {
            // CGIncludes moved under Resources in later editors (6000.6 has it there).
            var roots = new List<string>
            {
                Path.Combine(EditorApplication.applicationContentsPath, "CGIncludes"),
                Path.Combine(EditorApplication.applicationContentsPath, "Resources", "CGIncludes"),
            };
            foreach (UnityEditor.PackageManager.PackageInfo package in UnityEditor.PackageManager.PackageInfo.GetAllRegisteredPackages())
                roots.Add(package.resolvedPath);
            var condition = new Regex(@"^\s*#\s*(?:if|ifdef|ifndef|elif)\b(.*)$");
            var identifier = new Regex(@"[A-Za-z_][A-Za-z0-9_]*");
            var names = new SortedSet<string>(StringComparer.Ordinal);
            foreach (string root in roots.Where(Directory.Exists))
            {
                foreach (string file in Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories))
                {
                    string extension = Path.GetExtension(file).ToLowerInvariant();
                    if (extension != ".hlsl" && extension != ".cginc" && extension != ".shader" && extension != ".compute" && extension != ".hlslinc")
                        continue;
                    foreach (string line in File.ReadLines(file))
                    {
                        Match match = condition.Match(line);
                        if (!match.Success)
                            continue;
                        string text = match.Groups[1].Value;
                        int comment = text.IndexOf("//", StringComparison.Ordinal);
                        if (comment >= 0)
                            text = text.Substring(0, comment);
                        foreach (Match name in identifier.Matches(text))
                        {
                            if (name.Value != "defined")
                                names.Add(name.Value);
                        }
                    }
                }
            }
            // The defines that come from the project's settings, whether or not a #if tests them.
            foreach (string name in Enum.GetNames(typeof(BuiltinShaderDefine)))
                names.Add(name);
            // These would end the probe's code block.
            names.ExceptWith(new[] { "ENDHLSL", "ENDCG", "ENDGLSL" });
            return names;
        }
        static string ProbeShader(IEnumerable<string> names)
        {
            var probe = new StringBuilder();
            foreach (string name in names)
                probe.Append("#ifdef ").Append(name).Append("\nsls_def \"").Append(name).Append("\" ").Append(name).Append(" sls_end\n#endif\n");
            var shader = new StringBuilder("Shader \"Hidden/ShaderlabLsProbe\"\n{\n    SubShader\n    {\n");
            foreach (string target in Targets)
            {
                shader.Append("        Pass\n        {\n            HLSLPROGRAM\n");
                shader.Append("            #pragma vertex vert\n            #pragma fragment frag\n");
                shader.Append("            #pragma target ").Append(target).Append('\n');
                shader.Append(probe);
                shader.Append("float4 vert(float4 position : POSITION) : SV_POSITION { return position; }\n");
                shader.Append("half4 frag() : SV_Target { return 0; }\n");
                shader.Append("            ENDHLSL\n        }\n");
            }
            shader.Append("    }\n}\n");
            return shader.ToString();
        }
        static readonly Regex Defined = new Regex("sls_def\\s+\"([A-Za-z0-9_]+)\"(.*?)sls_end", RegexOptions.Singleline);
        // One platform's entry: the defines every target and stage has ("base"), those a target adds ("targets"), those
        // a stage adds ("stages"), and those that come from the project's settings ("settings", the BuiltinShaderDefine
        // names: color space, lightmap encoding and the like), which another project may not have. Null when the
        // platform can't be measured here.
        static string MeasurePlatform(Platform platform, ShaderData.Subshader subshader, HashSet<string> settingNames, List<string> problems)
        {
            ShaderCompilerPlatform compiler = default;
            if (!platform.Compilers.Any(name => Enum.TryParse(name, out compiler)))
            {
                problems.Add(platform.Name + ": this editor has no compiler platform " + string.Join(" or ", platform.Compilers));
                return null;
            }
            if (!Enum.TryParse(platform.BuildTarget, out BuildTarget buildTarget))
            {
                problems.Add(platform.Name + ": this editor has no build target " + platform.BuildTarget);
                return null;
            }
            // Null where the stage gave no code. Vulkan, OpenGL Core and OpenGL ES give none for the fragment stage alone
            // and report success. WebGPU, unless the project uses it, gives code for the vertex stage that holds none of
            // the probe's lines, which would read as nothing defined, so code without them counts as none.
            var measured = new SortedDictionary<string, string>[Targets.Length, Stages.Length];
            string foreign = null;
            for (int t = 0; t < Targets.Length; ++t)
            {
                ShaderData.Pass pass = subshader.GetPass(t);
                for (int s = 0; s < Stages.Length; ++s)
                {
                    ShaderData.PreprocessedVariant variant = pass.PreprocessVariant(Stages[s].Type, new string[0], compiler, buildTarget, true);
                    if (!variant.Success)
                    {
                        string messages = string.Join("; ", variant.Messages.Select(m => m.message));
                        problems.Add(platform.Name + ": preprocessing failed (is its build support installed?): " + messages);
                        return null;
                    }
                    if (string.IsNullOrWhiteSpace(variant.PreprocessedCode))
                        continue;
                    var defines = new SortedDictionary<string, string>(StringComparer.Ordinal);
                    foreach (Match match in Defined.Matches(variant.PreprocessedCode))
                        defines[match.Groups[1].Value] = Regex.Replace(match.Groups[2].Value, @"\s+", " ").Trim();
                    if (defines.Count == 0)
                    {
                        foreign = foreign ?? variant.PreprocessedCode.Trim();
                        continue;
                    }
                    measured[t, s] = defines;
                }
            }
            // A stage counts where every target gave code for it. Where only the vertex stage does, its defines stand for
            // the program's.
            int[] stagesMeasured = Enumerable.Range(0, Stages.Length).Where(s => Enumerable.Range(0, Targets.Length).All(t => measured[t, s] != null)).ToArray();
            for (int s = 0; s < Stages.Length; ++s)
            {
                if (!stagesMeasured.Contains(s))
                    problems.Add(platform.Name + ": the " + Stages[s].Name + " stage gave no code" + (Enumerable.Range(0, Targets.Length).Any(t => measured[t, s] != null) ? " for some targets" : "") + ", so it is not measured");
            }
            if (foreign != null)
                problems.Add(platform.Name + ": some code held none of the probe's lines, so it is not measured; it begins: " + foreign.Substring(0, Math.Min(foreign.Length, 200)));
            if (stagesMeasured.Length == 0)
            {
                problems.Add(platform.Name + ": no stage gave code; is " + compiler + " among the project's graphics APIs for " + buildTarget + "?");
                return null;
            }
            // Measured for every stage that gave code, so the parts below never see a stage that didn't.
            IEnumerable<(int T, int S)> cells = Enumerable.Range(0, Targets.Length).SelectMany(t => stagesMeasured.Select(s => (t, s)));
            var settings = new SortedDictionary<string, string>(StringComparer.Ordinal);
            foreach (var define in measured[0, stagesMeasured[0]].Where(d => settingNames.Contains(d.Key)))
                settings[define.Key] = define.Value;
            // SHADER_STAGE_ names belong to their stage even where only one stage is measured, which would otherwise
            // leave them in the shared part. Vulkan's vertex stage defines SHADER_STAGE_FRAGMENT too.
            var stageNames = new SortedDictionary<string, string>[Stages.Length];
            foreach (var (t, s) in cells)
            {
                var defines = measured[t, s];
                foreach (string name in settingNames)
                    defines.Remove(name);
                var own = new SortedDictionary<string, string>(defines.Where(d => d.Key.StartsWith("SHADER_STAGE_", StringComparison.Ordinal)).ToDictionary(d => d.Key, d => d.Value), StringComparer.Ordinal);
                foreach (string name in own.Keys)
                    defines.Remove(name);
                if (stageNames[s] == null)
                    stageNames[s] = own;
                else if (!stageNames[s].SequenceEqual(own))
                {
                    problems.Add(platform.Name + ": the " + Stages[s].Name + " stage's SHADER_STAGE_ names differ between targets, so it is not measured");
                    return null;
                }
            }
            var shared = Intersect(cells.Select(c => measured[c.T, c.S]).ToList());
            // What a target adds is what all its stages have beyond the shared defines, and the same for a stage.
            var targets = new SortedDictionary<string, string>[Targets.Length];
            for (int t = 0; t < Targets.Length; ++t)
                targets[t] = Minus(Intersect(stagesMeasured.Select(s => measured[t, s]).ToList()), shared);
            var stages = new SortedDictionary<string, string>[Stages.Length];
            foreach (int s in stagesMeasured)
                stages[s] = Minus(Intersect(Enumerable.Range(0, Targets.Length).Select(t => measured[t, s]).ToList()), shared);
            // The three parts must give back every measurement, or the format can't hold what Unity does.
            foreach (var (t, s) in cells)
            {
                var rebuilt = new SortedDictionary<string, string>(shared, StringComparer.Ordinal);
                foreach (var define in targets[t].Concat(stages[s]))
                    rebuilt[define.Key] = define.Value;
                if (!rebuilt.SequenceEqual(measured[t, s]))
                {
                    problems.Add(platform.Name + ", target " + Targets[t] + ", " + Stages[s].Name +
                        ": the defines are not the shared ones plus the target's plus the stage's, so the platform is left out. Measured only: " +
                        string.Join(", ", measured[t, s].Where(d => !rebuilt.TryGetValue(d.Key, out string v) || v != d.Value).Select(d => d.Key + "=" + d.Value)) +
                        ". Rebuilt only: " +
                        string.Join(", ", rebuilt.Where(d => !measured[t, s].TryGetValue(d.Key, out string v) || v != d.Value).Select(d => d.Key + "=" + d.Value)));
                    return null;
                }
            }
            foreach (int s in stagesMeasured)
            {
                foreach (var define in stageNames[s])
                    stages[s][define.Key] = define.Value;
            }
            var entry = new StringBuilder("{\n");
            entry.Append("      \"compiler\": ").Append(Quote(compiler.ToString())).Append(",\n");
            entry.Append("      \"buildTarget\": ").Append(Quote(buildTarget.ToString())).Append(",\n");
            entry.Append("      \"base\": ").Append(Object(shared)).Append(",\n");
            entry.Append("      \"targets\": {");
            for (int t = 0; t < Targets.Length; ++t)
                entry.Append(t == 0 ? "\n" : ",\n").Append("        ").Append(Quote(Targets[t])).Append(": ").Append(Object(targets[t]));
            entry.Append("\n      },\n      \"stages\": {");
            for (int i = 0; i < stagesMeasured.Length; ++i)
                entry.Append(i == 0 ? "\n" : ",\n").Append("        ").Append(Quote(Stages[stagesMeasured[i]].Name)).Append(": ").Append(Object(stages[stagesMeasured[i]]));
            entry.Append("\n      },\n      \"settings\": ").Append(Object(settings)).Append("\n    }");
            return entry.ToString();
        }
        static SortedDictionary<string, string> Intersect(List<SortedDictionary<string, string>> sets)
        {
            var result = new SortedDictionary<string, string>(sets[0], StringComparer.Ordinal);
            foreach (var set in sets.Skip(1))
            {
                foreach (string name in result.Keys.ToList())
                {
                    if (!set.TryGetValue(name, out string value) || value != result[name])
                        result.Remove(name);
                }
            }
            return result;
        }
        static SortedDictionary<string, string> Minus(SortedDictionary<string, string> set, SortedDictionary<string, string> less)
        {
            var result = new SortedDictionary<string, string>(StringComparer.Ordinal);
            foreach (var define in set)
            {
                if (!less.TryGetValue(define.Key, out string value) || value != define.Value)
                    result[define.Key] = define.Value;
            }
            return result;
        }
        static string Object(SortedDictionary<string, string> defines)
        {
            return "{" + string.Join(", ", defines.Select(d => Quote(d.Key) + ": " + Quote(d.Value))) + "}";
        }
        static string Quote(string text)
        {
            var quoted = new StringBuilder("\"");
            foreach (char c in text)
            {
                if (c == '"' || c == '\\')
                    quoted.Append('\\').Append(c);
                else if (c < ' ')
                    quoted.Append("\\u").Append(((int)c).ToString("x4", CultureInfo.InvariantCulture));
                else
                    quoted.Append(c);
            }
            return quoted.Append('"').ToString();
        }
    }
}
