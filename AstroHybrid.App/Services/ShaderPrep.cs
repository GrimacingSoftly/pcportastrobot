using System;
using System.Collections.Generic;
using System.IO;
using System.Management;
using System.Linq;

namespace AstroHybrid.App.Services
{
    // Shader preparation before the first Play: the runtime ships a pipeline list
    // (Build\RunHybrid\PipelineLists\PPSA21567.kyplst, offsets and hashes only, no game code); Kyty builds every
    // shader and pipeline of it (KYTY_PIPELINE_LIST_PREPARE=1), saves its caches and exits. Without it a new
    // player meets hundreds of skipped draws and stutters while the game builds them on the fly.
    // Runs again when kyty_gpu.dll, a list or the graphics driver changes.
    public static class ShaderPrep
    {
        public enum Result { Done, NoList, Failed, Cancelled }

        private const string MarkerFile = "astrohybrid-prepared.txt";

        public static string ListPath(string runHybrid) => Path.Combine(runHybrid, "PipelineLists", "PPSA21567.kyplst");

        // A pipeline list recorded with this port's own Kyty build (Tools\hybrid\record_pipeline_list.ps1). The shipped
        // list was recorded by players on upstream Kyty int22: its shaders and compute pipelines are rebuilt here, but its
        // graphics pipelines never match the ones this build creates (another revision describes their state
        // differently), so on their own they leave every level's graphics pipelines to compile during play.
        public const string HybridListFile = "PPSA21567.hybrid.kyplst";

        public static string HybridListPath(string runHybrid) => Path.Combine(runHybrid, "PipelineLists", HybridListFile);

        // The KYTY_PIPELINE_LIST value of each preparation pass, in order: the shipped list ("1" names
        // PipelineLists\PPSA21567.kyplst), then the hybrid-recorded list. Kyty prepares one list per run, and its list
        // tool cannot merge lists stamped for different game versions.
        public static IReadOnlyList<string> ListSettings(string runHybrid)
        {
            var settings = new List<string>();
            if (File.Exists(ListPath(runHybrid))) settings.Add("1");
            if (File.Exists(HybridListPath(runHybrid))) settings.Add(Path.Combine("PipelineLists", HybridListFile));
            return settings;
        }

        private static string MarkerPath(string runHybrid) => Path.Combine(runHybrid, "_PipelineCache", MarkerFile);

        // Use the launcher's chosen executable, with the same fallback order as the batch file.
        public static string? ExecutablePath(string runHybrid, IReadOnlyDictionary<string, string> variables)
        {
            var chosen = EffectiveValue(variables, "ASTROHYBRID_EXE");
            if (!string.IsNullOrEmpty(chosen))
            {
                var path = Path.Combine(runHybrid, chosen);
                return File.Exists(path) ? path : null;
            }
            return new[] { "AstroBot-NonRT-SoftAssert.exe", "AstroBot-NonRT.exe", "AstroBot.exe" }
                .Select(name => Path.Combine(runHybrid, name))
                .FirstOrDefault(File.Exists);
        }

        private static string? EffectiveValue(IReadOnlyDictionary<string, string> variables, string name) =>
            variables.TryGetValue(name, out var value) ? value : Environment.GetEnvironmentVariable(name);

        public static bool Needed(string runHybrid, IReadOnlyDictionary<string, string> variables)
        {
            try
            {
                if (EffectiveValue(variables, "ASTROHYBRID_SHADER_PREP") == "0" ||
                    EffectiveValue(variables, "ASTROHYBRID_SHADER_LIST") == "0" ||
                    EffectiveValue(variables, "ASTROHYBRID_SHADER_CACHE") == "0")
                    return false;
                if (ListSettings(runHybrid).Count == 0 || ExecutablePath(runHybrid, variables) == null) return false;
                var marker = MarkerPath(runHybrid);
                return !File.Exists(marker) || File.ReadAllText(marker).Trim() != Key(runHybrid, variables);
            }
            catch
            {
                return false;
            }
        }

        public static void MarkDone(string runHybrid, IReadOnlyDictionary<string, string> variables)
        {
            try
            {
                Directory.CreateDirectory(Path.Combine(runHybrid, "_PipelineCache"));
                File.WriteAllText(MarkerPath(runHybrid), Key(runHybrid, variables));
            }
            catch { }
        }

        private static string Key(string runHybrid, IReadOnlyDictionary<string, string> variables)
        {
            var dll = new FileInfo(Path.Combine(runHybrid, "kyty_gpu.dll"));
            var list = new FileInfo(ListPath(runHybrid));
            var preset = new FileInfo(Path.Combine(runHybrid, "u59-preset.json"));
            string Stamp(FileInfo f) => f.Exists ? $"{f.Length}:{f.LastWriteTimeUtc.Ticks}" : "none";
            var executable = ExecutablePath(runHybrid, variables);
            var variant = executable == null ? "none" : $"{Path.GetFileName(executable)} {Stamp(new FileInfo(executable))}";
            var gpu = EffectiveValue(variables, "ANYPS5_GPU") ?? "auto";
            // The hybrid list's stamp only when it exists: markers written before it keep matching without one.
            var hybrid = new FileInfo(HybridListPath(runHybrid));
            var hybridPart = hybrid.Exists ? $" | hybrid list {Stamp(hybrid)}" : "";
            return $"renderer {Stamp(dll)} | list {Stamp(list)}{hybridPart} | preset {Stamp(preset)} | variant {variant} | gpu {gpu} | drivers {Drivers()}";
        }

        private static string Drivers()
        {
            try
            {
                var found = new List<string>();
                using var searcher = new ManagementObjectSearcher("SELECT Name, DriverVersion, PNPDeviceID FROM Win32_VideoController");
                foreach (ManagementObject card in searcher.Get())
                {
                    var pnp = card["PNPDeviceID"]?.ToString() ?? "";
                    if (!pnp.StartsWith("PCI", StringComparison.OrdinalIgnoreCase)) continue;
                    found.Add($"{card["Name"]} {card["DriverVersion"]}");
                }
                found.Sort(StringComparer.Ordinal);
                return found.Count == 0 ? "unknown" : string.Join(", ", found);
            }
            catch
            {
                return "unknown";
            }
        }

        public static string? Step(string line)
        {
            if (line.StartsWith("Pipeline list:", StringComparison.Ordinal) && line.Contains("shaders match"))
                return "Loading shader list...";
            if (line.StartsWith("Prepare shaders: building", StringComparison.Ordinal))
                return "Compiling shaders and pipelines...";
            if (line.StartsWith("Pipeline journal: replay done", StringComparison.Ordinal))
                return "Saving shader cache...";
            return null;
        }

        public static bool IsDone(string line) => line.StartsWith("Prepare shaders: done", StringComparison.Ordinal);

        public static bool IsNoList(string line) => line.StartsWith("Prepare shaders: no usable pipeline list", StringComparison.Ordinal);
    }
}
