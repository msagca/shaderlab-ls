// Measures the macros Unity's shader compiler defines before a program's code, for shaderlab-ls to bundle, and captures
// what Unity's preprocessor and compiler make of shaderlab-ls's test shaders. Copy this file into an Editor folder of a Unity
// project and run Tools > shaderlab-ls > Measure Shader Defines, or run it in batch mode:
//
//   Unity -batchmode -quit -projectPath <project> -executeMethod ShaderlabLs.MeasureShaderDefines.Batch [-slsOutput <file>]
//   Unity -batchmode -quit -projectPath <project> -executeMethod ShaderlabLs.MeasureShaderDefines.BatchCapture -slsCaptures <shaderlab-ls>/tests/unity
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
// what is defined is what Unity's compiler itself defines. More passes, with the same list, measure the stages beyond
// vertex and fragment and what raises a program's target.
//
// Unity has no way to preprocess a compute shader, so a compute shader is compiled instead, and its errors carry the
// answer: see MeasureCompute.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;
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
        // The stages a pass may add, and the sets of them a pass may have: each set changes what a target gives, as
        // SHADER_TARGET is 40 with a geometry stage at 2.0 where it is 35 at 4.0 without.
        static readonly (string Name, ShaderType Type)[] MoreStages = { ("geometry", ShaderType.Geometry), ("hull", ShaderType.Hull), ("domain", ShaderType.Domain) };
        static readonly (string Name, string Pragmas, string[] Stages)[] StageSets =
        {
            ("geometry", "#pragma geometry geom\n", new[] { "geometry" }),
            ("tessellation", "#pragma hull hull\n#pragma domain domain\n", new[] { "hull", "domain" }),
            ("geometry+tessellation", "#pragma geometry geom\n#pragma hull hull\n#pragma domain domain\n", new[] { "geometry", "hull", "domain" }),
        };
        // Keywords that may raise a program's target in the variants that have them.
        static readonly string[] RaisingKeywords = { "INSTANCING_ON", "PROCEDURAL_INSTANCING_ON", "DOTS_INSTANCING_ON", "STEREO_INSTANCING_ON", "STEREO_MULTIVIEW_ON", "UNITY_SINGLE_PASS_STEREO" };
        // A keyword of the probe's own, to see that "#pragma target 4.5 KEYWORD" raises the target only where it is on.
        const string TargetKeyword = "SLS_PROBE_KEYWORD";
        // The #pragma shortcuts that declare keywords of their own, as shaderlab-ls's pragma table lists them.
        static readonly string[] Shortcuts =
        {
            "multi_compile_fog", "multi_compile_fwdadd", "multi_compile_fwdadd_fullshadows", "multi_compile_fwdbase", "multi_compile_fwdbasealpha",
            "multi_compile_instancing", "multi_compile_lightpass", "multi_compile_particles", "multi_compile_prepassfinal",
            "multi_compile_shadowcaster", "multi_compile_shadowcollector",
        };
        // The probe's passes after the one per target.
        static readonly int StageSetPasses = Targets.Length; // each target with each of StageSets, in that order
        static readonly int KeywordPasses = StageSetPasses + StageSets.Length * Targets.Length; // target 2.0 with one of RaisingKeywords each
        static readonly int TargetKeywordPass = KeywordPasses + RaisingKeywords.Length; // target 2.0, and 4.5 with TargetKeyword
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
        [MenuItem("Tools/shaderlab-ls/Capture Test Shaders")]
        static void CaptureMenu()
        {
            string folder = EditorUtility.OpenFolderPanel("shaderlab-ls's tests/unity folder", "", "");
            if (!string.IsNullOrEmpty(folder))
                EditorUtility.RevealInFinder(Capture(folder));
        }
        public static void BatchCapture()
        {
            string[] args = Environment.GetCommandLineArgs();
            int at = Array.IndexOf(args, "-slsCaptures");
            if (at < 0 || at + 1 >= args.Length)
                throw new ArgumentException("-slsCaptures <shaderlab-ls>/tests/unity is required");
            Capture(args[at + 1]);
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
        // A platform's measurements, written out as its entry in the table.
        class Entry
        {
            public string Compiler, BuildTarget;
            public SortedDictionary<string, string> Base, Settings;
            public SortedDictionary<string, string>[] Targets;
            public List<(string Name, SortedDictionary<string, string> Defines)> Stages = new List<(string, SortedDictionary<string, string>)>();
            public List<(string Name, SortedDictionary<string, string>[] Targets)> StageTargets = new List<(string, SortedDictionary<string, string>[])>();
            public SortedDictionary<string, string> KeywordTargets = new SortedDictionary<string, string>(StringComparer.Ordinal);
            public SortedDictionary<string, string> Compute;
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
                var entries = new List<(string Name, Entry Entry)>();
                foreach (Platform platform in Platforms)
                {
                    Entry entry = MeasurePlatform(platform, subshader, settings, problems);
                    if (entry != null)
                        entries.Add((platform.Name, entry));
                }
                foreach (var (name, defines) in MeasureCompute(names.ToList(), settings, problems))
                {
                    Entry entry = entries.FirstOrDefault(e => e.Name == name).Entry;
                    if (entry != null)
                        entry.Compute = defines;
                }
                SortedDictionary<string, List<string>> shortcuts = MeasureShortcuts(problems);
                json.Append("{\n");
                json.Append("  \"unity\": ").Append(Quote(Application.unityVersion)).Append(",\n");
                // The SHADER_ names looked for, which the server takes as not defined where no measurement defines
                // them. A SHADER_ name not looked for stays unknown, as no #if of Unity's tests it.
                json.Append("  \"probed\": [").Append(string.Join(", ", names.Where(n => n.StartsWith("SHADER_", StringComparison.Ordinal)).Select(Quote))).Append("],\n");
                json.Append("  \"shortcuts\": {");
                bool firstShortcut = true;
                foreach (var shortcut in shortcuts)
                {
                    json.Append(firstShortcut ? "\n" : ",\n").Append("    ").Append(Quote(shortcut.Key)).Append(": [").Append(string.Join(", ", shortcut.Value.Select(Quote))).Append("]");
                    firstShortcut = false;
                }
                json.Append("\n  },\n");
                json.Append("  \"platforms\": {");
                for (int i = 0; i < entries.Count; ++i)
                    json.Append(i == 0 ? "\n" : ",\n").Append("    ").Append(Quote(entries[i].Name)).Append(": ").Append(Write(entries[i].Entry));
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
        // The pragmas of each pass of the probe shader, in the order of the pass indices above.
        static List<string> ProbePasses()
        {
            var passes = Targets.Select(target => "#pragma target " + target + "\n").ToList();
            foreach (var set in StageSets)
                passes.AddRange(Targets.Select(target => "#pragma target " + target + "\n" + set.Pragmas));
            foreach (string keyword in RaisingKeywords)
                passes.Add("#pragma target 2.0\n#pragma multi_compile _ " + keyword + "\n");
            passes.Add("#pragma target 2.0\n#pragma target 4.5 " + TargetKeyword + "\n#pragma multi_compile _ " + TargetKeyword + "\n");
            return passes;
        }
        static string ProbeShader(IEnumerable<string> names)
        {
            var probe = new StringBuilder();
            foreach (string name in names)
                probe.Append("#ifdef ").Append(name).Append("\nsls_def \"").Append(name).Append("\" ").Append(name).Append(" sls_end\n#endif\n");
            var shader = new StringBuilder("Shader \"Hidden/ShaderlabLsProbe\"\n{\n    SubShader\n    {\n");
            foreach (string pragmas in ProbePasses())
            {
                shader.Append("        Pass\n        {\n            HLSLPROGRAM\n");
                shader.Append("            #pragma vertex vert\n            #pragma fragment frag\n");
                shader.Append(pragmas);
                shader.Append(probe);
                shader.Append("float4 vert(float4 position : POSITION) : SV_POSITION { return position; }\n");
                shader.Append("half4 frag() : SV_Target { return 0; }\n");
                shader.Append("            ENDHLSL\n        }\n");
            }
            shader.Append("    }\n}\n");
            return shader.ToString();
        }
        static readonly Regex Defined = new Regex("sls_def\\s+\"([A-Za-z0-9_]+)\"(.*?)sls_end", RegexOptions.Singleline);
        // The defines one stage of one pass gets: null where it gave no code. Vulkan, OpenGL Core and OpenGL ES give none
        // for the fragment stage alone and report success. WebGPU, unless the project uses it, gives code for the vertex
        // stage that holds none of the probe's lines, which would read as nothing defined, so code without them counts
        // as none, and `foreign` keeps the start of it.
        static SortedDictionary<string, string> Preprocess(ShaderData.Pass pass, ShaderType type, string[] keywords, ShaderCompilerPlatform compiler, BuildTarget buildTarget, out string failure, ref string foreign)
        {
            failure = null;
            ShaderData.PreprocessedVariant variant = pass.PreprocessVariant(type, keywords, compiler, buildTarget, true);
            if (!variant.Success)
            {
                failure = string.Join("; ", variant.Messages.Select(m => m.message));
                return null;
            }
            if (string.IsNullOrWhiteSpace(variant.PreprocessedCode))
                return null;
            var defines = new SortedDictionary<string, string>(StringComparer.Ordinal);
            foreach (Match match in Defined.Matches(variant.PreprocessedCode))
                defines[match.Groups[1].Value] = Regex.Replace(match.Groups[2].Value, @"\s+", " ").Trim();
            if (defines.Count == 0)
            {
                foreign = foreign ?? variant.PreprocessedCode.Trim();
                return null;
            }
            return defines;
        }
        // Takes the settings and the SHADER_STAGE_ names out of `defines`, and gives back the SHADER_STAGE_ names.
        static SortedDictionary<string, string> SplitStageNames(SortedDictionary<string, string> defines, HashSet<string> settingNames)
        {
            foreach (string name in settingNames)
                defines.Remove(name);
            var own = new SortedDictionary<string, string>(StringComparer.Ordinal);
            foreach (var define in defines.Where(d => d.Key.StartsWith("SHADER_STAGE_", StringComparison.Ordinal)).ToList())
            {
                own[define.Key] = define.Value;
                defines.Remove(define.Key);
            }
            return own;
        }
        // One platform's entry: the defines every target and stage has ("base"), those a target adds ("targets"), those
        // a stage adds ("stages"), and those that come from the project's settings ("settings", the BuiltinShaderDefine
        // names: color space, lightmap encoding and the like), which another project may not have; then what raises the
        // target. Null when the platform can't be measured here.
        static Entry MeasurePlatform(Platform platform, ShaderData.Subshader subshader, HashSet<string> settingNames, List<string> problems)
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
            var measured = new SortedDictionary<string, string>[Targets.Length, Stages.Length];
            string foreign = null;
            for (int t = 0; t < Targets.Length; ++t)
            {
                ShaderData.Pass pass = subshader.GetPass(t);
                for (int s = 0; s < Stages.Length; ++s)
                {
                    measured[t, s] = Preprocess(pass, Stages[s].Type, new string[0], compiler, buildTarget, out string failure, ref foreign);
                    if (failure != null)
                    {
                        problems.Add(platform.Name + ": preprocessing failed (is its build support installed?): " + failure);
                        return null;
                    }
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
                var own = SplitStageNames(measured[t, s], settingNames);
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
                var rebuilt = Union(shared, targets[t], stages[s]);
                if (!rebuilt.SequenceEqual(measured[t, s]))
                {
                    problems.Add(platform.Name + ", target " + Targets[t] + ", " + Stages[s].Name +
                        ": the defines are not the shared ones plus the target's plus the stage's, so the platform is left out. " + Difference(measured[t, s], rebuilt));
                    return null;
                }
            }
            var entry = new Entry { Compiler = compiler.ToString(), BuildTarget = buildTarget.ToString(), Base = shared, Settings = settings, Targets = targets };
            foreach (int s in stagesMeasured)
                entry.Stages.Add((Stages[s].Name, Union(stages[s], stageNames[s])));
            if (!stagesMeasured.Contains(0))
            {
                problems.Add(platform.Name + ": without the vertex stage, the other stages and what raises the target are not measured");
                return entry;
            }
            MeasureMore(platform.Name, subshader, compiler, buildTarget, settingNames, measured, shared, targets, entry, problems);
            return entry;
        }
        // The stages beyond vertex and fragment, what each target gives a pass that has them, and the target one of
        // RaisingKeywords gives a program at target 2.0. Each is left out, with a warning, where Unity's answer doesn't
        // fit what the table can say.
        static void MeasureMore(string name, ShaderData.Subshader subshader, ShaderCompilerPlatform compiler, BuildTarget buildTarget, HashSet<string> settingNames,
            SortedDictionary<string, string>[,] measured, SortedDictionary<string, string> shared, SortedDictionary<string, string>[] targets,
            Entry entry, List<string> problems)
        {
            string foreign = null;
            // What a pass's vertex stage gets, without the settings and SHADER_STAGE_ names; null where it can't be had.
            SortedDictionary<string, string> Vertex(int pass, string[] keywords, string what)
            {
                var defines = Preprocess(subshader.GetPass(pass), ShaderType.Vertex, keywords, compiler, buildTarget, out string failure, ref foreign);
                if (defines == null)
                {
                    problems.Add(name + ": " + what + " gave " + (failure != null ? "an error: " + failure : "no code") + ", so it is not measured");
                    return null;
                }
                SplitStageNames(defines, settingNames);
                return defines;
            }
            // The lowest target whose vertex stage gets the same defines; null where none does.
            string TargetLike(SortedDictionary<string, string> defines)
            {
                for (int t = 0; t < Targets.Length; ++t)
                {
                    if (defines.SequenceEqual(measured[t, 0]))
                        return Targets[t];
                }
                return null;
            }
            void Raise(string what, SortedDictionary<string, string> defines, Action<string> record)
            {
                if (defines == null)
                    return;
                string target = TargetLike(defines);
                if (target == null)
                    problems.Add(name + ": " + what + " at target 2.0 gives defines no target has, so it is not measured. " + Difference(defines, measured[0, 0]));
                else if (target != Targets[0])
                    record(target);
            }
            // What each target gives a pass with each set of stages, beyond the shared defines. A set the platform
            // can't compile, such as a geometry stage on Metal, is left out.
            int last = Targets.Length - 1;
            foreach (var (set, index) in StageSets.Select((set, index) => (set, index)))
            {
                var parts = new SortedDictionary<string, string>[Targets.Length];
                string failure = null;
                for (int t = 0; t < Targets.Length && failure == null; ++t)
                {
                    var defines = Preprocess(subshader.GetPass(StageSetPasses + index * Targets.Length + t), ShaderType.Vertex, new string[0], compiler, buildTarget, out string error, ref foreign);
                    if (defines == null)
                    {
                        failure = "at target " + Targets[t] + " gave " + (error != null ? "an error: " + error : "no code");
                        continue;
                    }
                    SplitStageNames(defines, settingNames);
                    var missing = shared.Where(d => !defines.TryGetValue(d.Key, out string value) || value != d.Value).Select(d => d.Key).ToList();
                    if (missing.Count > 0)
                        failure = "at target " + Targets[t] + " lacks shared defines (" + string.Join(", ", missing) + ")";
                    parts[t] = Minus(defines, shared);
                }
                if (failure != null)
                    problems.Add(name + ": a pass with " + set.Name + " " + failure + ", so it is not measured");
                else
                    entry.StageTargets.Add((set.Name, parts));
            }
            // What a stage adds to its pass's defines at 5.0, from the largest set that has it.
            foreach (var (stageName, type) in MoreStages)
            {
                int index = Array.FindLastIndex(StageSets, set => set.Stages.Contains(stageName) && entry.StageTargets.Any(m => m.Name == set.Name));
                if (index < 0)
                    continue;
                var program = Union(shared, entry.StageTargets.First(m => m.Name == StageSets[index].Name).Targets[last]);
                var defines = Preprocess(subshader.GetPass(StageSetPasses + index * Targets.Length + last), type, new string[0], compiler, buildTarget, out string failure, ref foreign);
                if (defines == null)
                {
                    problems.Add(name + ": the " + stageName + " stage gave " + (failure != null ? "an error: " + failure : "no code") + ", so it is not measured");
                    continue;
                }
                var own = SplitStageNames(defines, settingNames);
                var missing = program.Where(d => !defines.TryGetValue(d.Key, out string value) || value != d.Value).Select(d => d.Key).ToList();
                if (missing.Count > 0)
                {
                    problems.Add(name + ": the " + stageName + " stage lacks defines its pass's vertex stage has (" + string.Join(", ", missing) + "), so it is not measured");
                    continue;
                }
                entry.Stages.Add((stageName, Union(Minus(defines, program), own)));
            }
            for (int k = 0; k < RaisingKeywords.Length; ++k)
            {
                string keyword = RaisingKeywords[k];
                var defines = Vertex(KeywordPasses + k, new[] { keyword }, keyword);
                defines?.Remove(keyword);
                Raise(keyword, defines, target => entry.KeywordTargets[keyword] = target);
            }
            // shaderlab-ls raises the target of "#pragma target 4.5 KEYWORD" only in the variants with KEYWORD, as
            // Unity's manual says. Say so if this editor does otherwise.
            var without = Vertex(TargetKeywordPass, new string[0], "a pass with #pragma target 4.5 " + TargetKeyword);
            var with = Vertex(TargetKeywordPass, new[] { TargetKeyword }, "a pass with #pragma target 4.5 " + TargetKeyword + " and the keyword");
            with?.Remove(TargetKeyword);
            int at45 = Array.IndexOf(Targets, "4.5");
            if (without != null && !without.SequenceEqual(measured[0, 0]))
                problems.Add(name + ": #pragma target 4.5 " + TargetKeyword + " raises the target without the keyword too. " + Difference(without, measured[0, 0]));
            if (with != null && !with.SequenceEqual(measured[at45, 0]))
                problems.Add(name + ": #pragma target 4.5 " + TargetKeyword + " doesn't give target 4.5 with the keyword. " + Difference(with, measured[at45, 0]));
            if (foreign != null)
                problems.Add(name + ": some code held none of the probe's lines; it begins: " + foreign.Substring(0, Math.Min(foreign.Length, 200)));
        }
        // The keywords each of Shortcuts declares, as Unity lists a pass's keywords. Unity gives no way to see how they
        // group into sets, so shaderlab-ls only learns their names.
        static SortedDictionary<string, List<string>> MeasureShortcuts(List<string> problems)
        {
            var result = new SortedDictionary<string, List<string>>(StringComparer.Ordinal);
            // GetPassKeywords takes the pass by ref in some editors and by in in others, so it is called by reflection.
            MethodInfo getPassKeywords = typeof(ShaderUtil).GetMethods(BindingFlags.Public | BindingFlags.Static)
                .FirstOrDefault(m => m.Name == "GetPassKeywords" && m.GetParameters().Length == 2);
            if (getPassKeywords == null)
            {
                problems.Add("this editor has no ShaderUtil.GetPassKeywords, so the shortcuts' keywords are not measured");
                return result;
            }
            var shader = new StringBuilder("Shader \"Hidden/ShaderlabLsShortcuts\"\n{\n    SubShader\n    {\n");
            foreach (string shortcut in Shortcuts)
            {
                shader.Append("        Pass\n        {\n            HLSLPROGRAM\n            #pragma vertex vert\n            #pragma fragment frag\n");
                shader.Append("            #pragma ").Append(shortcut).Append('\n');
                shader.Append("float4 vert(float4 position : POSITION) : SV_POSITION { return position; }\n");
                shader.Append("half4 frag() : SV_Target { return 0; }\n");
                shader.Append("            ENDHLSL\n        }\n");
            }
            shader.Append("    }\n}\n");
            string path = ProbeFolder + "/Shortcuts.shader";
            File.WriteAllText(path, shader.ToString());
            AssetDatabase.ImportAsset(path, ImportAssetOptions.ForceSynchronousImport);
            Shader loaded = AssetDatabase.LoadAssetAtPath<Shader>(path);
            if (loaded == null)
            {
                problems.Add("the shortcuts' shader did not import, so their keywords are not measured");
                return result;
            }
            for (int i = 0; i < Shortcuts.Length; ++i)
            {
                var keywords = (LocalKeyword[])getPassKeywords.Invoke(null, new object[] { loaded, new PassIdentifier(0, (uint)i) });
                result[Shortcuts[i]] = keywords.Select(k => k.name).Distinct().OrderBy(k => k, StringComparer.Ordinal).ToList();
            }
            return result;
        }
        // What a compute shader gets, on each platform the editor compiles compute shaders for: Unity compiles one only
        // for the editor's graphics APIs, and has no way to preprocess one. So the probe is a kernel whose errors carry
        // the answer: for every name, a macro that is 1 where the name is defined and 0 where it isn't, and the digits
        // of a run of names pasted onto sls_c<run>_ make an identifier the kernel uses and never declares. The compiler
        // names it in an error: "undeclared identifier 'sls_c3_0110...'". A second kernel pastes the value of each
        // name a platform defines onto sls_v<index>_ the same way. A compiler may stop at its first error, so the runs
        // not yet answered are compiled again until all are, or a round answers none.
        static List<(string Platform, SortedDictionary<string, string> Defines)> MeasureCompute(List<string> names, HashSet<string> settingNames, List<string> problems)
        {
            var result = new List<(string, SortedDictionary<string, string>)>();
            const int Run = 60;
            int runs = (names.Count + Run - 1) / Run;
            var header = new StringBuilder("#pragma kernel sls_main\nRWStructuredBuffer<int> sls_out;\n#define SLS_CAT(a, b) a##b\n#define SLS_X(a, b) SLS_CAT(a, b)\n");
            for (int i = 0; i < names.Count; ++i)
                header.Append("#ifdef ").Append(names[i]).Append("\n#define SLS_B").Append(i).Append(" 1\n#else\n#define SLS_B").Append(i).Append(" 0\n#endif\n");
            var bits = new Dictionary<string, string[]>(); // by compiler platform, by run
            var answer = new Regex(@"\bsls_c(\d+)_([01]+)\b");
            List<int> pending = Enumerable.Range(0, runs).ToList();
            string firstMessage = null;
            while (pending.Count > 0)
            {
                var source = new StringBuilder(header.ToString()).Append("[numthreads(1, 1, 1)]\nvoid sls_main()\n{\n");
                foreach (int run in pending)
                {
                    string pasted = "sls_c" + run + "_";
                    for (int i = run * Run; i < Math.Min(names.Count, (run + 1) * Run); ++i)
                        pasted = "SLS_X(" + pasted + ", SLS_B" + i + ")";
                    source.Append("    sls_out[").Append(run).Append("] = ").Append(pasted).Append(";\n");
                }
                source.Append("}\n");
                var messages = CompileCompute(source.ToString(), problems);
                if (messages == null)
                    return result;
                firstMessage = firstMessage ?? messages.Select(m => m.Text).FirstOrDefault();
                bool answered = false;
                foreach (Message message in messages)
                {
                    Match match = answer.Match(message.Text ?? "");
                    if (!match.Success)
                        continue;
                    string platform = message.Platform;
                    if (!bits.TryGetValue(platform, out string[] runBits))
                        bits[platform] = runBits = new string[runs];
                    int run = int.Parse(match.Groups[1].Value, CultureInfo.InvariantCulture);
                    if (run < runs && runBits[run] == null)
                    {
                        runBits[run] = match.Groups[2].Value;
                        answered = true;
                    }
                }
                if (!answered)
                {
                    problems.Add("compute: the compiler's errors held no answer, so compute shaders are not measured. The first: " + (firstMessage ?? "(none)"));
                    return result;
                }
                pending = Enumerable.Range(0, runs).Where(run => bits.Values.Any(b => b[run] == null)).ToList();
            }
            var defined = new Dictionary<string, List<string>>();
            foreach (var platformBits in bits)
            {
                string platform = platformBits.Key;
                string all = string.Concat(platformBits.Value);
                if (all.Length != names.Count)
                {
                    problems.Add("compute, " + platform + ": " + all.Length + " answers for " + names.Count + " names, so it is not measured");
                    continue;
                }
                defined[platform] = Enumerable.Range(0, names.Count).Where(i => all[i] == '1').Select(i => names[i]).ToList();
            }
            // The values, for the names any platform defines.
            List<string> valued = defined.Values.SelectMany(n => n).Distinct().OrderBy(n => n, StringComparer.Ordinal).ToList();
            var values = defined.Keys.ToDictionary(p => p, p => new string[valued.Count]);
            var valueAnswer = new Regex(@"\bsls_v(\d+)_(\w*)");
            pending = Enumerable.Range(0, valued.Count).ToList();
            while (pending.Count > 0)
            {
                var source = new StringBuilder("#pragma kernel sls_main\nRWStructuredBuffer<int> sls_out;\n#define SLS_CAT(a, b) a##b\n#define SLS_X(a, b) SLS_CAT(a, b)\n");
                source.Append("[numthreads(1, 1, 1)]\nvoid sls_main()\n{\n");
                foreach (int i in pending)
                    source.Append("    sls_out[").Append(i).Append("] = SLS_X(sls_v").Append(i).Append("_, ").Append(valued[i]).Append(");\n");
                source.Append("}\n");
                var messages = CompileCompute(source.ToString(), problems);
                if (messages == null)
                    return result;
                bool answered = false;
                foreach (Message message in messages)
                {
                    Match match = valueAnswer.Match(message.Text ?? "");
                    if (!match.Success || !values.TryGetValue(message.Platform, out string[] platformValues))
                        continue;
                    int i = int.Parse(match.Groups[1].Value, CultureInfo.InvariantCulture);
                    if (i < valued.Count && platformValues[i] == null)
                    {
                        platformValues[i] = match.Groups[2].Value;
                        answered = true;
                    }
                }
                pending = Enumerable.Range(0, valued.Count).Where(i => defined.Any(d => d.Value.Contains(valued[i]) && values[d.Key][i] == null)).ToList();
                if (!answered && pending.Count > 0)
                {
                    problems.Add("compute: no value could be read for " + string.Join(", ", pending.Select(i => valued[i])) + ", so compute shaders are not measured");
                    return result;
                }
            }
            Enum.TryParse(EditorUserBuildSettings.activeBuildTarget.ToString(), out BuildTarget active);
            foreach (var platformDefined in defined)
            {
                string compiler = platformDefined.Key;
                List<string> platformNames = platformDefined.Value;
                var defines = new SortedDictionary<string, string>(StringComparer.Ordinal);
                foreach (string name in platformNames.Where(n => !settingNames.Contains(n)))
                    defines[name] = values[compiler][valued.IndexOf(name)];
                Platform[] matching = Platforms.Where(p => p.Compilers.Contains(compiler) && p.BuildTarget == active.ToString()).ToArray();
                if (matching.Length == 0)
                    problems.Add("compute: " + compiler + " for " + active + " is no platform of shaderlab-ls's, so it is left out");
                foreach (Platform platform in matching)
                    result.Add((platform.Name, defines));
            }
            if (result.Count == 0 && problems.All(p => !p.StartsWith("compute", StringComparison.Ordinal)))
                problems.Add("compute: no platform compiled the probe kernel");
            return result;
        }
        // A compiler message: its text and the compiler platform's name (D3D11, Vulkan, ...).
        struct Message
        {
            public string Text, Platform;
        }
        // The errors and warnings of a compute shader with `source`; null, with a problem, when it doesn't import. The
        // editor may compile a compute shader only once it is used, so the kernel is looked up and dispatched, and the
        // errors are taken from the console as well as from the shader, where the console's say "(on d3d11)".
        static List<Message> CompileCompute(string source, List<string> problems)
        {
            string path = ProbeFolder + "/Probe.compute";
            File.WriteAllText(path, source);
            var logged = new List<string>();
            Application.LogCallback collect = (condition, stackTrace, type) => logged.Add(condition);
            Application.logMessageReceived += collect;
            ComputeShader compute;
            try
            {
                AssetDatabase.ImportAsset(path, ImportAssetOptions.ForceSynchronousImport | ImportAssetOptions.ForceUpdate);
                compute = AssetDatabase.LoadAssetAtPath<ComputeShader>(path);
                if (compute == null)
                {
                    problems.Add("compute: the probe kernel did not import, so compute shaders are not measured");
                    return null;
                }
                try
                {
                    int kernel = compute.FindKernel("sls_main");
                    compute.GetKernelThreadGroupSizes(kernel, out uint x, out uint y, out uint z);
                    using (var buffer = new ComputeBuffer(1, sizeof(int)))
                    {
                        compute.SetBuffer(kernel, "sls_out", buffer);
                        compute.Dispatch(kernel, 1, 1, 1);
                    }
                }
                catch (Exception)
                {
                    // A kernel that doesn't compile may throw; its errors are what is wanted.
                }
            }
            finally
            {
                Application.logMessageReceived -= collect;
            }
            var messages = ShaderUtil.GetComputeShaderMessages(compute).Select(m => new Message { Text = m.message, Platform = m.platform.ToString() }).ToList();
            var on = new Regex(@"\(on (\w+)\)");
            var platforms = new Dictionary<string, string> { { "d3d11", "D3D11" }, { "d3d12", "D3D12" }, { "vulkan", "Vulkan" }, { "metal", "Metal" }, { "glcore", "OpenGLCore" }, { "gles3", "GLES3x" } };
            foreach (string text in logged)
            {
                Match match = on.Match(text);
                if (match.Success && platforms.TryGetValue(match.Groups[1].Value.ToLowerInvariant(), out string platform))
                    messages.Add(new Message { Text = text, Platform = platform });
            }
            if (messages.Count == 0)
                problems.Add("compute: no message from the compiler; the console said: " + (logged.Count == 0 ? "nothing" : string.Join(" | ", logged.Take(5))));
            return messages;
        }
        // Preprocesses each test shader in `folder` (shaderlab-ls's tests/unity) for the platforms and keywords its
        // "// capture: <platform> [KEYWORD ...]" lines name, every pass and stage, and writes Unity's output to
        // captured/<major>.<minor>/<shader>.json in that folder, for the tests to compare with. Returns that folder.
        static string Capture(string folder)
        {
            string output = Path.Combine(folder, "captured", VersionKey());
            Directory.CreateDirectory(output);
            Directory.CreateDirectory(ProbeFolder);
            var problems = new List<string>();
            var spec = new Regex(@"^\s*//\s*(capture|compile):\s*(\S+)((?:\s+\w+)*)\s*$");
            try
            {
                // The files the shaders include go next to them first, so an #include of one by its name finds it.
                foreach (string file in Directory.GetFiles(folder, "*.hlsl"))
                    File.Copy(file, ProbeFolder + "/" + Path.GetFileName(file), true);
                AssetDatabase.Refresh(ImportAssetOptions.ForceSynchronousImport);
                foreach (string file in Directory.GetFiles(folder, "*.shader").OrderBy(f => f, StringComparer.Ordinal))
                {
                    string name = Path.GetFileNameWithoutExtension(file);
                    string text = File.ReadAllText(file);
                    var captures = new List<(string Platform, string[] Keywords)>();
                    var compiles = new List<(string Platform, string[] Keywords)>();
                    foreach (string line in text.Split('\n'))
                    {
                        Match match = spec.Match(line.TrimEnd('\r'));
                        if (match.Success)
                            (match.Groups[1].Value == "capture" ? captures : compiles).Add((match.Groups[2].Value, match.Groups[3].Value.Split(new[] { ' ', '\t' }, StringSplitOptions.RemoveEmptyEntries)));
                    }
                    string path = ProbeFolder + "/" + name + ".shader";
                    File.WriteAllText(path, text);
                    AssetDatabase.ImportAsset(path, ImportAssetOptions.ForceSynchronousImport);
                    Shader shader = AssetDatabase.LoadAssetAtPath<Shader>(path);
                    if (shader == null)
                    {
                        problems.Add(name + ": did not import");
                        continue;
                    }
                    ShaderData data = ShaderUtil.GetShaderData(shader);
                    var json = new StringBuilder("{\n  \"unity\": ").Append(Quote(Application.unityVersion)).Append(",\n  \"captures\": [");
                    bool first = true;
                    foreach (var (platformName, keywords) in captures)
                    {
                        Platform platform = Platforms.FirstOrDefault(p => p.Name == platformName);
                        ShaderCompilerPlatform compiler = default;
                        if (platform.Name == null || !platform.Compilers.Any(c => Enum.TryParse(c, out compiler)) || !Enum.TryParse(platform.BuildTarget, out BuildTarget buildTarget))
                        {
                            problems.Add(name + ": no platform " + platformName + " in this editor");
                            continue;
                        }
                        for (int s = 0; s < data.SubshaderCount; ++s)
                        {
                            ShaderData.Subshader subshader = data.GetSubshader(s);
                            for (int p = 0; p < subshader.PassCount; ++p)
                            {
                                foreach (var (stageName, type) in Stages)
                                {
                                    ShaderData.PreprocessedVariant variant = subshader.GetPass(p).PreprocessVariant(type, keywords, compiler, buildTarget, true);
                                    if (!variant.Success)
                                    {
                                        problems.Add(name + ", " + platformName + ", pass " + p + ", " + stageName + ": " + string.Join("; ", variant.Messages.Select(m => m.message)));
                                        continue;
                                    }
                                    if (string.IsNullOrWhiteSpace(variant.PreprocessedCode))
                                        continue;
                                    json.Append(first ? "\n" : ",\n").Append("    {\"platform\": ").Append(Quote(platformName))
                                        .Append(", \"keywords\": [").Append(string.Join(", ", keywords.Select(Quote))).Append("]")
                                        .Append(", \"subshader\": ").Append(s).Append(", \"pass\": ").Append(p)
                                        .Append(", \"stage\": ").Append(Quote(stageName)).Append(", \"code\": ").Append(Quote(variant.PreprocessedCode)).Append('}');
                                    first = false;
                                }
                            }
                        }
                    }
                    // What the compiler says of each pass: its errors and warnings, by line of the shader. Unity gives a
                    // compile's first error only, so each line with an sls_o_ name in it is compiled on its own, with
                    // the others blanked, and its entry has its line.
                    json.Append("\n  ],\n  \"compiles\": [");
                    first = true;
                    string[] lines = text.Split('\n');
                    var cases = Enumerable.Range(0, lines.Length).Where(i => lines[i].Contains("sls_o_")).ToList();
                    var versions = cases.Count == 0 ? new List<(int Line, Shader Shader)> { (0, shader) } : new List<(int, Shader)>();
                    foreach (int line in cases)
                    {
                        string casePath = ProbeFolder + "/" + name + "_" + (line + 1) + ".shader";
                        File.WriteAllText(casePath, string.Join("\n", lines.Select((l, i) => i == line || !cases.Contains(i) ? l : (l.EndsWith("\r") ? "\r" : ""))));
                        AssetDatabase.ImportAsset(casePath, ImportAssetOptions.ForceSynchronousImport);
                        Shader caseShader = AssetDatabase.LoadAssetAtPath<Shader>(casePath);
                        if (caseShader == null)
                            problems.Add(name + ", line " + (line + 1) + ": did not import");
                        else
                            versions.Add((line + 1, caseShader));
                    }
                    foreach (var (platformName, keywords) in compiles)
                    {
                        Platform platform = Platforms.FirstOrDefault(p => p.Name == platformName);
                        ShaderCompilerPlatform compiler = default;
                        if (platform.Name == null || !platform.Compilers.Any(c => Enum.TryParse(c, out compiler)) || !Enum.TryParse(platform.BuildTarget, out BuildTarget buildTarget))
                        {
                            problems.Add(name + ": no platform " + platformName + " in this editor");
                            continue;
                        }
                        foreach (var (line, version) in versions)
                        {
                            ShaderData versionData = ShaderUtil.GetShaderData(version);
                            for (int s = 0; s < versionData.SubshaderCount; ++s)
                            {
                                ShaderData.Subshader subshader = versionData.GetSubshader(s);
                                for (int p = 0; p < subshader.PassCount; ++p)
                                {
                                    ShaderData.VariantCompileInfo variant = subshader.GetPass(p).CompileVariant(ShaderType.Vertex, keywords, compiler, buildTarget, true);
                                    json.Append(first ? "\n" : ",\n").Append("    {\"platform\": ").Append(Quote(platformName))
                                        .Append(", \"keywords\": [").Append(string.Join(", ", keywords.Select(Quote))).Append("]");
                                    if (line > 0)
                                        json.Append(", \"line\": ").Append(line);
                                    json.Append(", \"subshader\": ").Append(s).Append(", \"pass\": ").Append(p)
                                        .Append(", \"stage\": \"vertex\", \"success\": ").Append(variant.Success ? "true" : "false").Append(", \"messages\": [");
                                    bool firstMessage = true;
                                    foreach (ShaderMessage message in variant.Messages)
                                    {
                                        json.Append(firstMessage ? "\n" : ",\n").Append("      {\"line\": ").Append(message.line)
                                            .Append(", \"severity\": ").Append(Quote(message.severity.ToString()))
                                            .Append(", \"message\": ").Append(Quote(message.message)).Append('}');
                                        firstMessage = false;
                                    }
                                    json.Append(firstMessage ? "]}" : "\n    ]}");
                                    first = false;
                                }
                            }
                        }
                    }
                    json.Append("\n  ]\n}\n");
                    File.WriteAllText(Path.Combine(output, name + ".json"), json.ToString());
                }
            }
            finally
            {
                AssetDatabase.DeleteAsset(ProbeFolder);
            }
            foreach (string problem in problems)
                Debug.LogWarning("shaderlab-ls: " + problem);
            Debug.Log("shaderlab-ls: wrote " + output);
            return output;
        }
        static string Write(Entry entry)
        {
            var text = new StringBuilder("{\n");
            text.Append("      \"compiler\": ").Append(Quote(entry.Compiler)).Append(",\n");
            text.Append("      \"buildTarget\": ").Append(Quote(entry.BuildTarget)).Append(",\n");
            text.Append("      \"base\": ").Append(Object(entry.Base)).Append(",\n");
            text.Append("      \"targets\": {");
            for (int t = 0; t < Targets.Length; ++t)
                text.Append(t == 0 ? "\n" : ",\n").Append("        ").Append(Quote(Targets[t])).Append(": ").Append(Object(entry.Targets[t]));
            text.Append("\n      },\n      \"stages\": {");
            for (int i = 0; i < entry.Stages.Count; ++i)
                text.Append(i == 0 ? "\n" : ",\n").Append("        ").Append(Quote(entry.Stages[i].Name)).Append(": ").Append(Object(entry.Stages[i].Defines));
            text.Append("\n      },\n");
            text.Append("      \"stageTargets\": {");
            for (int i = 0; i < entry.StageTargets.Count; ++i)
            {
                text.Append(i == 0 ? "\n" : ",\n").Append("        ").Append(Quote(entry.StageTargets[i].Name)).Append(": {");
                for (int t = 0; t < Targets.Length; ++t)
                    text.Append(t == 0 ? "" : ", ").Append(Quote(Targets[t])).Append(": ").Append(Object(entry.StageTargets[i].Targets[t]));
                text.Append('}');
            }
            text.Append(entry.StageTargets.Count > 0 ? "\n      },\n" : "},\n");
            text.Append("      \"keywordTargets\": ").Append(Object(entry.KeywordTargets)).Append(",\n");
            if (entry.Compute != null)
                text.Append("      \"compute\": ").Append(Object(entry.Compute)).Append(",\n");
            text.Append("      \"settings\": ").Append(Object(entry.Settings)).Append("\n    }");
            return text.ToString();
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
        static SortedDictionary<string, string> Union(params SortedDictionary<string, string>[] sets)
        {
            var result = new SortedDictionary<string, string>(StringComparer.Ordinal);
            foreach (var set in sets)
            {
                foreach (var define in set)
                    result[define.Key] = define.Value;
            }
            return result;
        }
        // What `measured` has that `expected` doesn't, and the other way round, for a warning.
        static string Difference(SortedDictionary<string, string> measured, SortedDictionary<string, string> expected)
        {
            return "Measured only: " + string.Join(", ", Minus(measured, expected).Select(d => d.Key + "=" + d.Value)) +
                ". Expected only: " + string.Join(", ", Minus(expected, measured).Select(d => d.Key + "=" + d.Value));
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
