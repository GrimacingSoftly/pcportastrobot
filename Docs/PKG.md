# Using a PS5 fake package (.pkg)

Setup also accepts a PS5 fake/debug package (`.pkg`) of your own game, for example
`EP9000-PPSA21567_00-0000000000000000-A0118-V0118.pkg`.

- **Package left as it is:** it is read where it is. Nothing is unpacked, copied or changed. The game streams
  its files straight from it while you play.
- **Windows only:** the reader uses Windows' built-in cryptography.
- **Supported layouts:** PS5 "nwonly" packages (NAPS spans, Kraken-compressed) and packages with a plain or
  PFSC inner image.

## Selecting the package

Use **Browse .zar/.pkg...** in the setup wizard, or `AstroHybrid.exe --setup "<path to the .pkg>"`.

**Quick check:** lists the package and checks:
- `eboot.bin` and its size
- the original `sce_module/*.prx`
- `sce_sys`
- `data`
- the title ID and version from `param.json`

Opening a large package takes a few seconds. No game data is decoded yet.

## What setup does

1. **Extracts the startup files into `Build\ZarSource`:** `eboot.bin`, the original `sce_module/*.prx`,
   `sce_sys`, `param.sfx` and `args.txt`. These are about 260 MB for Astro Bot and take about 15 s.
   - A PS5 package usually keeps `param.json` only in its metadata, not in `sce_sys`. Setup copies it into the
     extracted `sce_sys`.
2. **Writes `Build\RunHybrid\app0-package.txt`:** one line with the package's full path.
3. **Passes it to the game:** the launcher (and `Run-AstroHybrid.bat`) sets `APS5_APP0_PKG` to that path. The
   runtime mounts the package read-only at `/app0`, below the loose startup files.
   - The package's metadata files (`pkg_metadata/...`) are not part of `/app0`.

**Keep the package where it is.** If its drive is disconnected, the launcher reports that the package can't be
found. Moving it means running setup again. **Uninstall** removes only the generated files.

## Runtime

AnyPS5's `/app0` archive layer (the same one `app0.zar` uses) gets a second backend for PS5 packages:
- **Patch:** `Source/anyps5/0041-feat-libc-read-app0-from-a-PS5-package.patch`.
- **Finding the package:** `APS5_APP0_PKG` if set, otherwise an `app0.pkg` file beside `app0`.
- **Both:** a `.zar` and a package together are refused.
- **Same rules as ZArchive:**
  - lookups are case-insensitive;
  - loose files take precedence;
  - the `.odx` → `.odxb` fallback applies;
  - libc stdio and the kernel file and APR APIs read package files the same way.

**Package reader:** the `3rdparty/ps5pkg` submodule, [far-ps5pkg](https://github.com/danzig666/far-ps5pkg).
- **Licence:** its package-reading core, built `PS5PKG_GPL2_ONLY`, is GPL-2.0-or-later. That covers the PFS
  reader, the NAPS span reader and a newly written Kraken decoder.
- **Speed:** spans are decoded on demand, with a cache of decoded spans. Reads from several threads decode in
  parallel.
- **Kraken:** about 1 GB/s of output per thread (GCC build, decoding from memory). Reads are usually limited by
  the drive the package is on.
- **Checks:** every Kraken span of the Astro Bot package decodes byte-identically to the reader it replaced.
  Files read through the runtime's archive API have the same hashes as when extracted with `ps5img`.

`ps5pkgx.exe`, the extraction tool setup runs, is built from the same submodule and shipped in `tools\`.

## Limits

- **Platform:** Windows only for now. The Linux runtime reports that PS5 packages need the Windows build.
- **Package types:** fake packages with the usual all-zero passcode only. Packages that need other keys,
  Kraken-compressed PFSC images, and retail packages are not supported.
- **Gameplay:** a package source has not yet been through a complete play session. Report any file-read
  error from `hybrid-run.err.log`.
