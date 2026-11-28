# Open Upscaler Plugin

A drop-in replacement for `PDPerfPlugin.dll`, the upscaler backend that REFramework's
`TemporalUpscaler` (praydog's `pd-upscaler` branch) loads. It offers the same functions, built on the
current NVIDIA, AMD and Intel kits:

| Method | Kit | Runs from |
| --- | --- | --- |
| DLSS | NVIDIA NGX (DLSS SDK 310.9.16) | `nvngx_dlss.dll` (NVIDIA, signed) |
| FSR | AMD FidelityFX API (FSR SDK 2.4.0) | `amd_fidelityfx_loader_dx12.dll` + `amd_fidelityfx_upscaler_dx12.dll` (AMD, signed) |
| XeSS | Intel XeSS SDK 3.0.2 | `libxess.dll` (Intel, signed) |

Direct3D 12 only. A method is offered when its files sit next to the plugin; missing files just
mean that method is not listed.

Status: version 1.0.0. Tested outside a game (see "Testing") and in Street Fighter 6.

## What it does and does not do

It takes the textures and the command queue the host hands over, records the upscale on its own
command list and writes its own output texture. That is all.

- No hooks, no patches, no reading of game memory.
- No network access. No files written; log lines go through the host's log.
- It does not change the state of the game's textures.
- Loaded by REFramework the same way the original plugin is. No new way into the game.

## Layout

- `src/interface.h`: the C interface the host is built against. Do not change layouts or names.
- `src/plugin.cpp`: the interface functions, command lists, output texture, jitter sequence.
- `src/dlss.cpp`, `src/fsr.cpp`, `src/xess.cpp`: one upscaler each.
- `test/harness.cpp`: test tool, see below.
- `deps/`: the three vendor kits. Not part of the repository.

## Building

Fetch the kits into `deps/` (official sources only):

- `deps/dlss`: https://github.com/NVIDIA/DLSS at tag `v310.9.16` (`include`, `lib/Windows_x86_64`)
- `deps/fsr`: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK at tag `v2.4.0` (`Kits/FidelityFX`)
- `deps/xess`: `XeSS_SDK_3.0.2.zip` from https://github.com/intel/xess/releases

Then:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

Output: `build\Release\PDPerfPlugin.dll` and `build\Release\harness.exe`.

## Testing

`harness.exe` drives a plugin with a made-up moving scene the way REFramework would, outside any
game, and saves the result. Run it from a folder that holds the plugin and the vendor DLLs.

```powershell
.\harness.exe run .\PDPerfPlugin.dll out.raw --method 0 --quality 1 --jitter-sign -1
.\harness.exe compare a.raw b.raw
```

`--method` 0 DLSS, 1 FSR, 2 XeSS. `--quality` 0 Performance, 1 Balanced, 2 Quality, 3 Ultra
Performance. `--native` renders one pixel short of the output size, as the host does for DLAA.

Results on an RTX 4080 SUPER, 2026-11-28:

- DLSS: output identical, pixel for pixel, to the original `PDPerfPlugin.dll` 1.1.2 with the same
  `nvngx_dlss.dll`, at all four quality levels and at native resolution, with the default preset.
  Preset requests (K, L, M) each give a different result, and M equals the default at Performance.
- XeSS (2.0.2): output identical, pixel for pixel, to the original plugin given the same
  `libxess.dll`, at all four quality levels and at native resolution. This needs auto exposure on,
  which the original always sets; see the comment in `src/xess.cpp`.
- FSR (3.1.6 on this card): runs, survives repeated release and re-creation, and agrees with DLSS
  on which way round jitter and motion vectors go. There is no original to compare against,
  because the original only knows FSR2.
- The render sizes reported for each quality level are the same as the original's.
- Native resolution combined with Ultra Performance: the original has DLSS reject every frame
  (0xBAD00005), which leaves a frozen picture. Here the DLSS feature is made for the size the game
  really renders at, as DLAA when that is the output size, so every combination works. Native with
  Balanced or Quality still matches the original pixel for pixel.
- With no vendor files beside it the plugin loads and reports no method available.

In Street Fighter 6 (2026-11-28, 3840x2160, RTX 4080 SUPER): DLSS, FSR (3.1.6) and XeSS all run and
produce a picture with the same tone as the game's own.

Not covered: FSR 4 (needs a recent AMD card), Direct3D 11 games, VR.

## Installing into a game for a test

`tools\Install-ToGame.ps1 -GameDir "<game folder>"` backs up the original plugin and copies this one
in with the AMD and Intel files. `-Restore` puts everything back. The game must be closed.

## Licence

MIT, see `LICENSE`. The NVIDIA, AMD and Intel kits and their DLLs come under their makers' own
licences.
