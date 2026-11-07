# Persona 3 Reload DLSS

A [ReShade](https://reshade.me) add-on that replaces Persona 3 Reload's temporal anti-aliasing with NVIDIA DLSS on
Direct3D 12: DLAA at native resolution, or upscaling from a lower render resolution (Quality, Balanced, Performance,
Ultra Performance) through the engine's own temporal upsampling path. It also adds NVIDIA Reflex and can lift the
game's 120 FPS limit. A second, separate add-on fixes a HUD glitch that RenoDX's HDR shows over the minimap. Free and
open source (MIT).

Download: the ready-to-use zips are on the [Releases](https://github.com/masonpetrosky/Persona3ReloadDLSS/releases)
page and on [Nexus Mods](https://www.nexusmods.com/persona3reload/mods/109); each one's README.txt says how to
install it. Developed and tested on one machine (RTX 5070 Ti, 4K, HDR with
RenoDX, Steam build 22672075, ReShade 6.8). The reverse engineering behind it is in [docs/recon.md](docs/recon.md),
the plan and its results in [docs/plan.md](docs/plan.md), the versions in [CHANGELOG.md](CHANGELOG.md).

## How it works

At the main view's TAA dispatch (Unreal Engine 4.27's `TAAStandalone.usf`, found by its shader hash) the add-on
reads the pass's bindings and constants, turns the game's velocity buffer into DLSS motion vectors (camera motion
from depth where no object wrote velocity, as the TAA does), hands DLSS the scene color, depth, camera jitter and
the eye adaptation exposure, writes DLSS's image into the pass's output and skips the original dispatch. Bloom, the
tonemapper and the next frame then read DLSS's image. The game moves its camera jitter between only two positions;
while DLSS runs, the add-on raises `r.TemporalAASamples` to 16, switches the engine to its temporal upsampling path
(`r.TemporalAA.Upsampling` 1), whose jitter is the uniform Halton sequence DLSS is trained on, and sets the mode's
render scale (`r.ScreenPercentage`); all three are found in memory from the code that registers them. Below 100% the
engine multiplies the jitter phases by 1 / scale², and the game keeps its place in the sequence in a signed byte, so
Ultra Performance gets 14 (125 phases, under the 128 where it breaks). The planar reflection view's own TAA pass is
left alone.

Unreal's SSAO rotates its samples by a 4x4 tile of noise that steps with the camera jitter, so DLSS would keep it as
a fine lattice on skin and in corners. While DLSS runs, the add-on fills that noise texture with spatiotemporal blue
noise instead (64 frames made by `tools/make_stbn.py`, a new one every frame) and zeroes the step.

With `RayReconstruction` the add-on creates DLSS Ray Reconstruction instead of super resolution. Its guide buffers
come from the game's G-buffer, captured where the base pass binds it (`src/rr_guides.hlsl`): the diffuse albedo
(base color × (1 − metallic)), the specular albedo (NVIDIA's `EnvBRDFApprox2` of Unreal's F0, the roughness and
N·V) and the world-space normals with the roughness, plus the camera's world-to-view and view-to-clip matrices from
the view's constants. While it runs, Unreal's own denoisers of the ray-traced shadows, AO and reflections are off
(`r.Shadow.Denoiser`, `r.AmbientOcclusion.Denoiser`, `r.Reflections.Denoiser` 0), as Ray Reconstruction takes their
raw signal, and the jitter gets at least 32 phases (31 at Performance).

## Requirements

An NVIDIA RTX GPU and ReShade 6.8 or newer with full add-on support, as `dxgi.dll` in `P3R\Binaries\Win64`. Works
next to RenoDX's HDR add-on.

## Building

`build.ps1`: Visual Studio with the C++ x64 tools (its CMake and Ninja). The first run fetches NVIDIA's DLSS SDK
into `third_party\dlss` (`tools\fetch_dlss_sdk.ps1`). `tools\package.ps1` then packs the release zips into `dist\`
(the version comes from `CMakeLists.txt`): `Persona3ReloadDLSS-<version>.zip` and `Persona3ReloadHudFix-<version>.zip`,
each laid out like the game's folder, with a README.txt (`package\`) and the licenses.

## Installing

From a release zip: extract it into the game's folder (Steam: Manage, Browse local files) so that its `P3R` folder
merges with the game's; the README.txt it puts in `P3R\Binaries\Win64\Persona3ReloadDLSS` has the details.

From the build, with the game closed: `tools\deploy.ps1` copies `Persona3ReloadDLSS.addon64`, the default
`Persona3ReloadDLSS.ini` (`package\`, only when there is none) and NVIDIA's `nvngx_dlss.dll` and `nvngx_dlssd.dll`
(Ray Reconstruction) into the game's `P3R\Binaries\Win64` folder (the DLLs in `Persona3ReloadDLSS\`), after copying
anything it replaces to a backup folder; `-Dev` installs NVIDIA's developer DLL instead (watermark, more logging) and
`-Uninstall` removes the add-on's files again.

## Settings

`Persona3ReloadDLSS.ini` next to the add-on; the ReShade overlay (Add-ons tab) has the same settings and shows
what the add-on is doing. The add-on logs to `ReShade.log`, prefixed `[P3RDLSS]`.

| Key | Default | |
| --- | --- | --- |
| `Enabled` | 1 | DLSS in place of the game's TAA |
| `Mode` | 0 | 0 DLAA (100%), 1 Quality (67%), 2 Balanced (58%), 3 Performance (50%), 4 Ultra Performance (33%): the render scale while DLSS runs (`r.ScreenPercentage`, on the upsampling path); DLSS upscales to the output |
| `ToggleKey` | 120 (F9) | switches between DLSS and the game's TAA in game (not while Alt, Ctrl or Shift is held) |
| `Preset` | 0 | 0 = NVIDIA's default per mode (DLSS 310: K for DLAA, Quality and Balanced, M for Performance, L for Ultra Performance); 5 = E, 10 = J, 11 = K, 12 = L, 13 = M for every mode |
| `JitterPhases` | 16 | the camera jitter's phases while DLSS runs; 0 keeps the game's. Below 100% the engine multiplies them by 1 / scale², and the game's jitter breaks above 128 phases, so Ultra Performance gets at most 14 (x 9) |
| `UpsamplingPath` | 1 | while DLSS runs, the engine's temporal upsampling path: Halton jitter over the whole pixel and the texture mip bias below; 0 keeps the game's TAA path (jitter in a disc, mip bias 0) |
| `MipBias` | -1.0 | the texture mip bias on that path (`r.ViewTextureMipBias.Offset`, the engine's default -0.3): NVIDIA's recommendation for DLAA is -1.0; toward 0 if fine textures shimmer |
| `Reflex` | 1 | NVIDIA Reflex low-latency mode, injected at the present (the game has none), with or without DLSS |
| `FrameRateCap` | 0 | 0 keeps the game's frame rate limit; otherwise the game presents on every refresh (`rhi.SyncInterval` 1 instead of the game's 2 at 120 fps) and Reflex's sleep holds this cap (`t.MaxFPS` without Reflex); with a variable refresh rate display a few frames under its refresh rate, such as 237 at 240 Hz |
| `GameExposure` | 1 | DLSS gets the game's eye adaptation exposure; 0 lets DLSS estimate one |
| `SsaoBlueNoise` | 1 | while DLSS runs, SSAO's noise is spatiotemporal blue noise, new every frame, instead of the game's 4x4 tile that steps with the jitter (a fine lattice on skin under DLSS); 0 keeps the game's noise |
| `RayTracedShadows` | 0 | 1: shadows from the game's own ray tracing (`r.RayTracing.Shadows`, which the game leaves at 0) instead of its shadow maps, with or without DLSS: sharper, more defined shadows. About 1.5 ms a frame in Paulownia Mall at Performance on an RTX 5070 Ti, more at higher render scales; needs a ray tracing card |
| `RayTracedAO` | 0 | 1: ambient occlusion from the game's own ray tracing (`r.RayTracing.AmbientOcclusion`, which the game leaves at 0) instead of SSAO: deeper in creases and corners, none on open surfaces. Under it the game's toon shading would turn its characters near black with glowing rims (it divides their color by the square root of the AO, which holds for SSAO's range only), so the add-on corrects the AO for them first. About 0.8 ms a frame in Paulownia Mall at Performance on an RTX 5070 Ti; needs a ray tracing card |
| `RayTracedAOCharacters` | 0.35 | The share of that occlusion the characters (and the other movable objects, such as benches and shutters) keep, 0 to 0.5: 0.35 is about SSAO's strength on them; past 0.5 their toon shading would brighten their lit parts too much |
| `RayTracedGI` | 0 | 1: global illumination from the game's own ray tracing (`r.RayTracing.GlobalIllumination` 2, final gather; the game leaves it to its post process settings): light bouncing off lit surfaces onto what faces away from the lights. Subtle in brightly lit places. Under it the game's composite takes the AO from another texture, which the add-on corrects for the characters too (see `RayTracedAOCharacters`); the characters keep all of the GI. About 2.2 ms a frame in Paulownia Mall at Performance on an RTX 5070 Ti (the brute force method, 2.5 times as expensive, looked no better); needs a ray tracing card |
| `RayTracedTranslucency` | 0 | 1: glass and other see-through surfaces from the game's own ray tracing (`r.RayTracing.Translucency`, which the game leaves to its post process settings), with ray traced reflections and refraction. About 0.6 ms a frame there; needs a ray tracing card |
| `RayReconstruction` | 0 | 1: DLSS Ray Reconstruction in place of super resolution: DLSS's upscaler that also denoises the ray-traced lighting, from guide buffers made from the game's G-buffer. While it runs, Unreal's own denoisers of the ray-traced shadows, AO and reflections are off; they flicker on foliage and floors, and on the potted trees in Paulownia Mall Ray Reconstruction leaves about a third of that flicker, at about the same cost (9.10 against 9.25 ms a frame at Performance on an RTX 5070 Ti). Flat textures come out a little softer. The ray-traced GI keeps Unreal's denoiser (without it Unreal traces the GI at full resolution instead of half: 3.2 ms more for no visible difference). Always NVIDIA's default preset, and it takes no exposure (`Preset` and `GameExposure` are for super resolution). Only changes something with the ray-traced settings on; needs `Persona3ReloadDLSS\nvngx_dlssd.dll` |
| `MotionVectors` | 0 | development: 1 camera motion only, 2 none |

## HUD fix (a second add-on)

`Persona3ReloadHudFix.addon64` is for HDR mods that render the game's 8-bit back buffer onto a float copy, as RenoDX
does: with them, a bright hard-edged shape appears over the minimap while the HUD slides in after unpausing. Unreal's
HUD builds masks in the back buffer's alpha channel and blends content through them; an 8-bit target keeps every
step in 0..1, a float copy does not. After each draw whose alpha blend can leave 0..1, the add-on draws the same
geometry again, alpha only, with a Maximum(0) and a Minimum(1) blend, which is what the 8-bit target did; on a real
8-bit target that changes nothing. It is independent of the DLSS add-on and does not change RenoDX. The overlay (Add-ons
tab) switches it off for a comparison and shows how many draws it clamps; `Persona3ReloadHudFix.ini` keeps that
switch. Install with `tools\deploy_hud_fix.ps1` (backup first, `-Uninstall` to remove). Details in
[docs/recon.md](docs/recon.md) and [docs/plan.md](docs/plan.md).

## Credits and licenses

This add-on: MIT. NVIDIA's DLSS SDK under NVIDIA's license (not in the repository; `tools\fetch_dlss_sdk.ps1`
downloads it). ReShade's add-on headers and state tracking helper (BSD-3-Clause OR MIT, `third_party/reshade`),
Dear ImGui's headers (MIT, `third_party/imgui`).
