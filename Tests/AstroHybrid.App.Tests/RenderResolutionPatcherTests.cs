using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using AstroHybrid.App.Models;
using AstroHybrid.App.Services;
using AstroHybrid.Tests;
using Xunit;

namespace AstroHybrid.App.Tests
{
    public sealed class RenderResolutionPatcherTests : IDisposable
    {
        private readonly string _root = Path.Combine(Path.GetTempPath(), "AstroHybrid-Resolution-" + Guid.NewGuid());
        private readonly string _runtime;

        public RenderResolutionPatcherTests()
        {
            _runtime = Path.Combine(_root, "Build", "RunHybrid");
            Directory.CreateDirectory(_runtime);
        }

        [Fact]
        public void FixedLaunchUsesEveryTierAndKeepsOriginalAndTemporalOutput()
        {
            var (original, patched) = RenderResolutionFixture.Create();
            string source = Path.Combine(_runtime, "AstroBot.exe");
            File.WriteAllBytes(source, original);
            DateTime sourceStamp = File.GetLastWriteTimeUtc(source);

            var fixedLaunch = LaunchEnvironment(fixed1080p: true);
            Assert.Equal("AstroBot-Fixed1080p.exe", fixedLaunch["ASTROHYBRID_EXE"]);
            string destination = Path.Combine(_runtime, fixedLaunch["ASTROHYBRID_EXE"]);
            Assert.Equal(patched, File.ReadAllBytes(destination));
            Assert.Equal(original, File.ReadAllBytes(source));
            Assert.Equal(sourceStamp, File.GetLastWriteTimeUtc(destination));

            Assert.Equal("AstroBot-Fixed1080p.exe", LaunchEnvironment(fixed1080p: true)["ASTROHYBRID_EXE"]);
            Assert.Equal(patched, File.ReadAllBytes(destination));
            Assert.Equal(sourceStamp, File.GetLastWriteTimeUtc(destination));

            var dynamicLaunch = LaunchEnvironment(fixed1080p: false);
            Assert.Equal("AstroBot.exe", dynamicLaunch["ASTROHYBRID_EXE"]);
            Assert.Equal(dynamicLaunch["KYTY_GPU_WIDTH"], fixedLaunch["KYTY_GPU_WIDTH"]);
            Assert.Equal(dynamicLaunch["KYTY_GPU_HEIGHT"], fixedLaunch["KYTY_GPU_HEIGHT"]);
        }

        [Theory]
        [InlineData(0)]
        [InlineData(4)]
        public void UnsupportedInputLeavesOriginalAndExistingVariantIntact(int tableCount)
        {
            var (original, _) = RenderResolutionFixture.Create(tableCount);
            string source = Path.Combine(_runtime, "AstroBot.exe");
            string destination = Path.Combine(_runtime, "AstroBot-Fixed1080p.exe");
            File.WriteAllBytes(source, original);
            File.WriteAllText(destination, "previous variant");

            var error = Assert.Throws<InvalidDataException>(() => RenderResolutionPatcher.CreateFixed1080pVariant(source));
            Assert.Contains("tier width tables", error.Message);
            Assert.Equal(original, File.ReadAllBytes(source));
            Assert.Equal("previous variant", File.ReadAllText(destination));
            Assert.Equal(2, Directory.GetFiles(_runtime).Length);
        }

        private Dictionary<string, string> LaunchEnvironment(bool fixed1080p)
        {
            var settings = new AppSettings { Lighting = 1, Size = 3, Fixed1080p = fixed1080p };
            var method = typeof(LauncherService).GetMethod("BuildEnvironmentVariables", BindingFlags.Instance | BindingFlags.NonPublic);
            return (Dictionary<string, string>)method!.Invoke(new LauncherService(_root), new object?[] { settings, null, null })!;
        }

        public void Dispose() => Directory.Delete(_root, recursive: true);
    }
}
