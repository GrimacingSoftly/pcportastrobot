using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;

namespace AstroHybrid.App.Services
{
    internal static class RenderResolutionPatcher
    {
        private const int FixedWidth = 1920;
        private const int FixedHeight = 1080;

        // PR #231 identified the tier-0 switches and tables. Cover the shared case
        // for tiers 1 and 2 as well as tiers 3 and 4, while leaving the temporal
        // output and its history arrays under the game's control.
        private static readonly Site[] Sites =
        {
            new Site("return switch cases 0, 3 and 4",
                "C70780070000C70638040000C3C707000D0000C70650070000C3C707000F0000C70670080000C3",
                2, new[] { 2, 15, 28 }, new[] { 8, 21, 34 }),
            new Site("jump switch cases 0, 3 and 4",
                "C70780070000C70638040000EB1AC707000D0000C70650070000EB0CC707000F0000C70670080000",
                1, new[] { 2, 16, 30 }, new[] { 8, 22, 36 }),
            new Site("return switch cases 1 and 2",
                "486304814801C8FFE0C70780090000C70658050000C3", 2, new[] { 11 }, new[] { 17 }),
            new Site("jump switch cases 1 and 2",
                "486304814801C8FFE0C70780090000C70658050000EB5D", 1, new[] { 11 }, new[] { 17 }),
            new Site("tier width tables", "800700008009000080090000000D0000000F0000",
                3, new[] { 0, 4, 8, 12, 16 }, Array.Empty<int>()),
            new Site("tier height tables", "3804000058050000580500005007000070080000",
                3, Array.Empty<int>(), new[] { 0, 4, 8, 12, 16 })
        };

        internal static string CreateFixed1080pVariant(string sourcePath)
        {
            var sourceFile = new FileInfo(sourcePath);
            string name = Path.GetFileNameWithoutExtension(sourceFile.Name) + "-Fixed1080p" + sourceFile.Extension;
            string destination = Path.Combine(sourceFile.DirectoryName!, name);

            using var source = sourceFile.Open(FileMode.Open, FileAccess.Read, FileShare.Read);
            var found = FindSites(source);
            var temporary = destination + "." + Guid.NewGuid().ToString("N") + ".tmp";
            try
            {
                source.Position = 0;
                using (var variant = new FileStream(temporary, FileMode.CreateNew, FileAccess.Write, FileShare.None))
                {
                    source.CopyTo(variant);
                    using var writer = new BinaryWriter(variant);
                    foreach (var pair in found)
                    {
                        foreach (long match in pair.Value)
                        {
                            WriteDimensions(variant, writer, match, pair.Key.Widths, FixedWidth);
                            WriteDimensions(variant, writer, match, pair.Key.Heights, FixedHeight);
                        }
                    }
                    variant.Flush(flushToDisk: true);
                }
#if NET8_0_OR_GREATER
                if (!OperatingSystem.IsWindows())
                    File.SetUnixFileMode(temporary, File.GetUnixFileMode(sourceFile.FullName));
#endif
                // Shader preparation keys the executable by name, length and modification time.
                File.SetLastWriteTimeUtc(temporary, sourceFile.LastWriteTimeUtc);
                if (File.Exists(destination))
                    File.Replace(temporary, destination, null);
                else
                    File.Move(temporary, destination);

                return name;
            }
            finally
            {
                File.Delete(temporary);
            }
        }

        private static Dictionary<Site, List<long>> FindSites(FileStream source)
        {
            var offsets = Sites.ToDictionary(site => site, site => new List<long>(site.Count));
            int overlap = Sites.Max(site => site.Signature.Length) - 1;
            const int blockSize = 256 * 1024;
            var buffer = new byte[blockSize + overlap];
            long baseOffset = 0;

            while (baseOffset < source.Length)
            {
                int length = 0;
                while (length < buffer.Length)
                {
                    int count = source.Read(buffer, length, buffer.Length - length);
                    if (count == 0) break;
                    length += count;
                }
                foreach (var site in Sites)
                {
                    int limit = Math.Min(blockSize, length - site.Signature.Length + 1);
                    int next = 0;
                    while (next < limit)
                    {
                        int match = Array.IndexOf(buffer, site.Signature[0], next, limit - next);
                        if (match < 0) break;
                        next = match + 1;
                        if (!site.Matches(buffer, match)) continue;
                        offsets[site].Add(baseOffset + match);
                        if (offsets[site].Count > site.Count)
                            throw Unsupported(site, "more");
                    }
                }
                baseOffset += blockSize;
                source.Position = baseOffset;
            }
            foreach (var site in Sites)
            {
                if (offsets[site].Count != site.Count)
                    throw Unsupported(site, offsets[site].Count.ToString(CultureInfo.InvariantCulture));
            }
            return offsets;
        }

        private static InvalidDataException Unsupported(Site site, string found) =>
            new InvalidDataException($"This executable does not support Fixed 1080p internal resolution. Expected {site.Count} {site.Name} match(es), found {found}. Turn off Fixed 1080p to use the game's dynamic resolution.");

        private static void WriteDimensions(Stream variant, BinaryWriter writer, long match,
            int[] slots, int size)
        {
            foreach (int slot in slots)
            {
                variant.Position = match + slot;
                writer.Write(size);
            }
        }

        private sealed class Site
        {
            internal readonly string Name;
            internal readonly byte[] Signature;
            internal readonly int Count;
            internal readonly int[] Widths;
            internal readonly int[] Heights;

            internal Site(string name, string hex, int count, int[] widths, int[] heights)
            {
                Name = name;
                Count = count;
                Widths = widths;
                Heights = heights;
                Signature = new byte[hex.Length / 2];
                for (int i = 0; i < Signature.Length; i++)
                    Signature[i] = Convert.ToByte(hex.Substring(i * 2, 2), 16);
            }

            internal bool Matches(byte[] buffer, int match)
            {
                for (int i = 1; i < Signature.Length; i++)
                {
                    if (buffer[match + i] != Signature[i]) return false;
                }
                return true;
            }
        }
    }
}
