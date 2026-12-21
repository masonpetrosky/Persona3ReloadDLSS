# Persona 3 Reload DLSS: plan

Goal: NVIDIA DLSS in place of Persona 3 Reload's TAA, first as DLAA at native resolution, then as upscaling. A
ReShade add-on, free and open source (MIT), built like [EldenRingDLSS](https://github.com/masonpetrosky/EldenRingDLSS).

## 0.1.2 Enhanced beta 1, December 2026

Released as a [GitHub prerelease](https://github.com/masonpetrosky/Persona3ReloadDLSS/releases/tag/v0.1.2-beta.1)
and a separate [optional Nexus file](https://www.nexusmods.com/persona3reload/mods/109?tab=files)
(file 277). The GitHub latest release and Nexus primary download remain 0.1.1. The HUD fix remains
available separately. Both sites received `Persona3ReloadEnhanced-0.1.2-beta.1.zip` from
`tools/package.ps1 -EnhancedBeta 1`, 53,469,340 bytes. The GitHub download and local file matched
SHA-256 `a7e2031733f833b2a99323e8a82bf1006618e32248062d35fb395e0edeb4d44e`.
Use the tagged source for a beta report. Keep the original-lighting benchmarks separate.

This section supersedes the experiments below for the packaged builds. The Enhanced ZIP uses
Quality, Reflex, shadows, AO at 0.35 character share and Ray Reconstruction (RR). Standalone
archives preserve their defaults. FPS can go above 120 with a user cap. The HUD fix remains
independent. ReShade 6.9.1 full and RenoDX UE Extended are separate downloads. The render
path for shadows and AO is Unreal's. Only development experiments issue custom rays here.
Use ReShade's API 21 events, GPU addresses and dispatch helpers for those experiments.

### AO visibility regression, December 2026

Unreal was tracing AO with `r.RayTracing.AmbientOcclusion.EnableMaterials=0`. Its AO shader
forces all hits opaque. The global and shadow material settings were already 1. In Paulownia
Mall, toggling direct shadows left a curved line under Junpei's eye. Toggling AO removed it.
It was already in the raw mask, ahead of the toon correction, RR or HDR.

On the affected model sections, a ray from the rasterized surface toward the camera meets
another front-facing segment of the same instance. Its edge follows the line. This is
consistent with an inverted shell. The test does not identify the authoring purpose of each
triangle. The effect extends to clothing and the protagonist. With the game's AO mask
(0x0C), force-opaque hits and one sample, 99.2% of these paired pixels had zero visibility.
At eight samples 98.4% still did. Checking materials brought that last figure to 0.7%.
Two-sided tracing alone made no meaningful difference. See `src/pt_primary.hlsl` for the
geometry measurement. It never participates in the production image.

Excluding the entire 106×135 head crop from the eight-ray pair left 92,982 and 109,259
layered pixels in two poses. The fully blocked fraction outside that crop fell from
98.45% to 0.64%. Median separation was 4.2–4.4 mm. The checker groups covered samples
by instance within each frame, since IDs change between frames. Check every substantial
mesh separately. A good aggregate can hide a failed face or a piece of clothing.

Select the material-aware permutation before requesting AO. Restore the game's setting
after releasing AO or unloading the add-on. A missing switch leaves AO with the game.
Keep the toon range conversion and exact restoration. The two issues have separate causes.
At 3840×2160 HDR, RR F and both lighting effects, two runs per setting in reverse order
on a 5070 Ti averaged 42.18 → 41.52 FPS at native, 80.50 → 79.34 at Quality and
113.85 → 113.52 at Performance. These include the full frame. The camera was stationary,
NPCs were moving and six seconds of presents were measured per sample.

To check a development build, use a fresh dump directory in the mall with Junpei and
the player visible. Keep the normal 0.35 share, shadows, AO and RR enabled. Write
`1 shell` to `dev/dump.txt` and wait for the frame to finish. Repeat after setting
`aomaterials=0` in `dev/rt.txt` as a negative control, then `aomaterials=-1` to go back
to normal. Wait for the switch in the log before each capture. Run
`python tools/check_ao_materials.py <dev/frames> --with-control` and the RR check below.
The checker tests this view's paired geometry, static control, toon conversion and
bit-exact restoration. Omit the flag for a directory containing only fixed frames.
Do not apply the mall thresholds to unrelated views.

### DLSS models

SR Auto uses the D3D12 adapter's LUID. RTX 20 and 30 prefer K. Other cards use
the [bundled SDK](https://github.com/NVIDIA/DLSS/releases/tag/v310.9.16) recommendation.
Existing INIs keep their explicit choices. RR uses a separate hint, default 0 (F).
With the old AO path, native RR F ran around 42 FPS here, D/E around 39. At 50%,
F ran around 113 and D/E around 118. Prefer the current model at native and let
users choose the trade-off. On a developer build with dumps enabled, F22 and F23
step the active preset without saving it. Verify the reported NGX model before timing.

### Check RR before judging the picture

Build with `-Developer`, use a disposable INI with `DevDumps=1`, enable RR and get in game.
Request two frames by writing 2 to `Persona3ReloadDLSS/dev/dump.txt` beside the add-on.
After the readbacks finish run `python tools/check_rr_inputs.py <path-to-dev/frames>` with
NumPy. Use a fresh directory per session. Discard or keep the game captures locally.
Check the log for zero failed evaluations and missed AO restores. Capture timings separately
without readbacks or diagnostic callbacks.

In the Paulownia Mall test at 3840×2160 with HDR, four native frames and two each at
Quality and Performance passed across 44,697,600 input pixels. The verifier independently reconstructs motion, linear
albedos, normals, roughness and the unjittered camera. It also rejects the gray materials
seen with the broken native-resolution path. The check does not evaluate the model's output
or prove the absence of artifacts. Unreal's own reflections are present in this scene. A
separate trustworthy specular hit distance or reflection motion vector is still missing.
Do not fabricate one from camera depth.

### HDR interop and regression test

RenoDX UE Extended 0.2026.1212.1000 promotes output-sized BGRA material buffers. The original
bindings can then point at unwritten data, even though the texture dimensions and formats are
right. Disabling that promotion recovered the guides but clipped highlights to about 203 nits.
The bridge instead reads the live FP16 copies and the same highlights reach about 740 nits.
The exact build hash, release container ABI, runtime resource descriptors and shared handler
are checked. Never remove the guard to add support for another build. Recheck the headers and
test the actual guide data first. Keep the renodx-ue-extended.addon64 filename.

For the recovery test, use `TestUnknownHdr=1` with `DevDumps=1` in the diagnostic build. At
the default upgrade, Quality should run RR and RT AO. DLAA should return AO and denoisers
to Unreal and use the regular DLAA model. The 4K test switched four times each way. The log
showed four native features and five Quality RR features including initial creation. No missed
restores, failed evaluations or extra starts of Quality SR. If matching by ratio or all sizes
is forced in the HDR add-on, the guard covers smaller inputs too. No INI override is persisted.

### Extracted package check

The Enhanced 0.1.2 candidate was tested with the release DLLs on a 5070 Ti at 3840×2160,
ReShade 6.9.1, Steam build 22672075, 203 nit game and UI white and a 1000 nit peak.
With a personal 237 FPS cap, two 11-second PresentMon samples in the mall averaged 42.3
and 42.4 FPS at native DLAA, 77.8 and 79.9 FPS at Quality. Lateral movement ran at 80.8
FPS over 16 seconds with 14.84 ms p99 displayed intervals. The worst displayed interval
during eight F9 switches was 56.62 ms. The Quality run logged one feature creation,
9,000 successful DLSS frames, 7,261 AO corrections and as many restores at the last
checkpoint. The native run logged 3,000 frames and 2,031 matching corrections and
restores. Both logged zero failed evaluations and missed restores. These measurements
cover one area on one machine. They do not establish combat or cutscene stability.

## Why a new mod (survey of 2026-10-22)

- No DLSS, DLAA, FSR or XeSS mod for the game on Nexus (67 mods) or GameBanana.
- Luma's generic Unreal Engine mod replaces UE4's TAA with DLSS, but only in DX11 games; its wiki lists Persona 3
  Reload as "Doesn't boot in DX11".
- OptiScaler needs an upscaler the game already calls (DLSS, FSR 2+ or XeSS); the game ships none.
- HDR is covered by RenoDX's "Unreal Engine Extended" add-on, which lists the game as working and has settings and
  shader fixes made for it. This add-on must work next to it, in the same ReShade.

## The game

Steam app 2161700, build 22672075 (exe linked 2026-04-02), Unreal Engine 4.27.2, D3D12 only, ray traced reflections
and ambient occlusion, Denuvo. Details and sources in [recon.md](recon.md).

## Approach

A ReShade add-on (D3D12) that finds the main TAA dispatch of every frame and hands DLSS the same inputs:

| DLSS input | From the TAA dispatch (UE 4.27; confirmed in the captures, slots and offsets in [recon.md](recon.md)) |
| --- | --- |
| color | `InputSceneColor` (t1): linear HDR, pre-exposed by `View.PreExposure` (1.0 so far) |
| depth | `SceneDepthTexture` (t2): reverse Z, so DLSS's inverted-depth flag |
| motion vectors | our own pass: the velocity buffer (t3) where an object wrote it (0 = not written), otherwise camera motion from depth and `View.ClipToPrevClip`, the way the TAA does it; in pixels, not dilated; neither has jitter in it |
| jitter | `View.TemporalAAJitter` (the non-upsampling permutation has no `TemporalJitterPixels`) |
| reset | the TAA's `bCameraCut` (`$Globals` +8) |
| exposure | the eye adaptation texture (t0, 1.0 so far) and `View.PreExposure` |
| output | the TAA's output texture (u0: the new history, which the post-processing reads) |

Expected obstacles:
- **Jitter.** The game's per-area table `DT_FldTemporalAATable` sets `r.TemporalAASamples` (and the current frame
  weight) at each area load through console commands; Ultra+ notes it forces 2 samples. Two jitter positions are
  far too few for DLSS. The add-on keeps `r.TemporalAASamples` at a DLSS-friendly count (8 times the inverse square
  of the render scale) by writing the variable's storage, found from the code that registers it, as
  FF7RebirthNpcMotion does for FF7 Rebirth. `r.TemporalAA.Upsampling=1` may be useful even at 100%: in stock 4.27 it
  should switch the jitter from a Gaussian-weighted to a uniform Halton sequence, which is what DLSS expects (to
  check in the captures).
- **Other TAA dispatches.** A planar reflection view runs the same TAA permutation each frame (without jitter or
  velocity), and scene captures (menus, Persona previews: the game's OffscreenRendering plugin) may run their own
  TAA. Only the main view's pass is replaced: matched by shader hash, then by its velocity binding (a real buffer,
  not the 1x1 dummy).
- **Extra outputs.** None: the main pass writes only its history/output texture; the half-size bloom input is a
  separate draw that reads it.
- **Denuvo.** No code patches unless there is no other way. Console variables are data.

## Stages

1. **Recon** (RenderDoc captures plus the executable). Exit: the TAA dispatch's shader hashes, root signature and
   bindings; the constant buffer offsets of everything in the table above; velocity format and encoding; the
   jitter sequence over consecutive frames; which other passes read the TAA's outputs.
2. **DLAA.** DLSS at native resolution replaces the main TAA pass; the motion vector pass; the jitter override;
   camera cuts; pre-exposure; ReShade overlay settings and an ini; a toggle key. Exit: the user plays with it and
   prefers it to the game's TAA. Status 2026-10-22: built (`src/addon.cpp`, `src/motion_vectors.hlsl`; installs with
   `tools\deploy.ps1`) and running in game since ec95957 (DLAA at 3840x2160, F9 A/B). The user: better on thin hair,
   on a near pole and on a back wall (the TAA's horizontal lines are gone); moving ceiling fan blades look "a little
   wavy". 2026-11-03: an hour of play, about 420,000 DLSS frames without a failure. The fan check in the captures
   ([recon.md](recon.md)) found DLSS's inputs right: the fan writes velocity, the motion vectors and the jitter match
   the images, and no pixel has the responsive AA bit, so neither planned fix (that bit as the bias-current-color
   mask, `r.VertexDeformationOutputsVelocity`) applies, and NVIDIA advises against dilating the motion vectors
   ourselves. The one departure from NVIDIA's guidance is UE's 16-phase jitter pattern (a Gaussian disc that never
   samples the pixel's corners), which the engine's temporal upsampling path replaces with uniform Halton: stage 3.
3. **Upscaling.** `r.ScreenPercentage` with the engine's own temporal upsampling path, replaced by DLSS at that
   dispatch; check the texture mip bias; render scale in the overlay. Exit: in-game test at 50-67%. First step: a
   capture with `r.TemporalAA.Upsampling 1` at 100% (`tools\launch_rdc_upsampling.bat`: `[SystemSettings]` in the
   user's `%LOCALAPPDATA%\P3R\Saved\Config\WindowsNoEditor\Engine.ini` for that session only) for the upsampling
   permutation's bindings and its jitter; DLAA through that path then gets uniform Halton jitter too.
   2026-11-03: captured (recon.md, "The temporal upsampling permutation"): uniform Halton confirmed, same bindings and
   offsets. The add-on replaces that permutation too and, while DLSS runs, sets `r.TemporalAA.Upsampling` 1 (setting
   `UpsamplingPath`, default on); built, not installed yet. The engine's mip bias on that path is -0.3; the add-on
   sets NVIDIA's -1.0 for DLAA instead (`MipBias`, `r.ViewTextureMipBias.Offset`), to judge in game for shimmer on fine
   textures. Still open: whether the dorm's planar reflection behaves the same on this path.
   Upscaling, 2026-11-03 (9ef2d0d, installed 18:23 with Mode 1): DLSS replaces the permutation below 100%
   (a82d5ad9), "render 1920x1080 to 2560x1440, output 3840x2160", 9,000 frames without a failure. Paulownia Mall,
   PresentMon (`tools/pm_summary.py`, `captures/perf`): DLAA 88.2 fps (11.34 ms, GPU busy 99%), Quality 142.5 fps
   (7.02 ms, still GPU-bound): +62%. The user then ran every mode: all looked good except Ultra Performance, whose
   image came and went (good for a second, then worse, then good again). Cause ([recon.md](recon.md)): the engine
   multiplies the jitter phases by 1 / scale^2 (16 x 9 = 143) and keeps the sample index in a signed byte, so above 128
   phases the jitter sits at the pixel's corner for 127 frames of every 256. Fixed in 217b3cb (at most 127 phases:
   Ultra Performance 14 x 9 = 125); the overlay shows the engine's count.
   Installed 2026-11-03 17:10 (e5e3cbb); first start 17:27: all three variables found (the engine's mip bias offset
   -0.30), the engine built the upsampling permutation as soon as DLSS was available, "DLSS replaces the TAA pass of
   the engine's temporal upsampling", 9,000 frames without a failure, and the logged jitter positions are points of
   the 16-phase uniform Halton sequence (3, 5, 11, 14).
4. **Release.** README, GitHub, Nexus (each confirmed with the user). 2026-11-03: 0.1.0's zips are built locally
   (`tools\package.ps1`: DLSS and the HUD fix as two zips laid out like the game's folder, README.txt and licenses
   inside, versions in the DLLs and the load log line; `CHANGELOG.md`). Published the same evening with the user's
   OK: this repository went public with the release v0.1.0 (both zips), and the Nexus Mods page
   [persona3reload/mods/109](https://www.nexusmods.com/persona3reload/mods/109) has the DLSS zip as the main file
   and the HUD fix as an optional file. Before that the user ran Ultra Performance with the phase cap: the log
   showed 14 jitter phases and 0 corner jitter frames.

5. **After 0.1.0: the lattice on skin.** The user saw a fine dot lattice on Junpei's cheek under DLSS: Unreal's SSAO
   noise, whose 4x4 tile steps with the camera jitter ([recon.md](recon.md), "The lattice on skin"). A random step
   unlocked it from the jitter but kept the tile ("better, but not perfect"). Blue-noise SSAO (`SsaoBlueNoise`,
   default on) fills the game's noise texture with spatiotemporal blue noise every frame and sets the offset to 0.
   In game 2026-11-03 (test build 8fcaf886): the texture found and read back as Unreal's tile, the lattice gone from the
   SSAO output, irregular grain in its place on the cheek; the user: "looks good". Then cleaned up (one setting, the
   offset written only in the pixel shader's row 30): 5bc6a81, installed 2026-11-03 22:07 (the user's ini without the
   development lines). Its first start (22:16) logged as it should: the texture found, Unreal's tile read back, blue
   noise on, the offset row named once, no warnings, 21,000 DLSS frames. The user also pointed at a smudge under
   Junpei's sideburn tip and beaded edges on a stroller's thin tubes: both are the same with the game's noise, details
   under a rendered pixel at Performance's 50%; the user checked Quality and DLAA: "just because of the heavy
   upscaling. That's fine."
   Released 2026-11-03 with the user's OK: GitHub release v0.1.1 (both zips; the HUD fix's only carries the new
   version) and on Nexus the 0.1.1 zip as the update of the main file (0.1.0 archived), mod version 0.1.1, three
   changelog lines, and in the description a bullet, a changelog line and a sentence in "How it works".

6. **Ray tracing.** The user asked whether the game's ray tracing is state of the art. The game keeps Unreal 4.27's
   ray tracing on and ray traces the reflections of some areas itself (Paulownia Mall), with everything else off
   ([recon.md](recon.md), "The game's ray tracing"). The mall's reflections look clean under DLSS (no Ray
   Reconstruction needed); ray traced shadows cost 1.5 ms there at Performance and the user found them "very
   noticeable": setting `RayTracedShadows` (off by default; on in the user's ini), not installed yet.

Later, if wanted: DLSS Frame Generation and Reflex, as in EldenRingDLSS 0.4.0.

## HUD fix: RenoDX's minimap flash (a second add-on)

Cause ([recon.md](recon.md), "The minimap flash under RenoDX"): Unreal's Slate HUD builds a mask in the 8-bit back
buffer's alpha channel and blends content through it; RenoDX renders onto a float copy, where those blends leave 0..1.

What RenoDX does (its source, `clshortfuse/renodx` at 43c067b, read 2026-11-03): its Unreal add-on uses resource
cloning with the generic (non-D3D12) events, so right after each of the game's `OMSetRenderTargets` it binds its float
clone's views instead (`ApplyRenderTargetClones`); pipelines are not touched (its `create_pipeline` hook is commented
out), so the game's B8G8R8A8 pipelines blend into the float clone. Its shader module swaps pipelines and pushes its
settings at draw time, but only for the shaders it replaces (CRC32 of the bytecode): the HUD's Slate shaders (VS
`0xe2ef73db`, PS `0x30094104` and `0x50b157ec`) are not among its 810 runtime replacements, while the LUT builder
(`0xebb3e98c`) is, which confirms the hash.

Approach: `Persona3ReloadHudFix.addon64`, our own ReShade add-on, independent of the DLSS one and of RenoDX's code.
- At `init_pipeline`, for each graphics pipeline with an 8-bit color target whose alpha blend can leave 0..1 (an
  adding or subtracting equation, checked over a grid of source and destination alpha), it creates one or two
  "clamp" pipelines: the same state and vertex shader, its own pixel shader (alpha 0 or 1, DXIL like the game's), an
  alpha-only write mask and a Maximum (floor at 0) or Minimum (ceiling at 1) blend, depth and stencil writes off.
- At a draw with such a pipeline bound, it records the game's draw itself, then the same draw with the clamp
  pipelines, binds the game's pipeline again and skips the original call. Its draw callbacks register after every
  add-on has loaded, so they run after RenoDX's. Whatever render target is bound (RenoDX's clone) receives all three.
- On an 8-bit target the clamp changes nothing; on the float clone it does what the 8-bit target did.

Checks:
1. Build, load next to RenoDX and the DLSS add-on: ReShade.log lists the pipelines that got clamps; no errors.
2. Its own counters (log and overlay): clamped draws per frame; zero while no HUD is on screen.
3. In game (only the user can judge it): no bright shape over the minimap while the HUD slides in after unpausing,
   nothing else in the HUD changes; frame time unchanged.

Result 2026-11-03 (0d9fb62 installed 17:22, game started 17:27): loaded next to RenoDX and the DLSS add-on without
errors; 9 HUD pipelines got clamps, one reverse subtract (the mask's cut-out, "below 0") and eight adding ones
(SrcAlpha or One plus One, "above 1"), none failed; at most 99 clamped draws in a frame. The user after pausing and
unpausing: "The pause/unpause looks good now". Not measured: its GPU cost (expected in hundredths of a millisecond:
alpha-only redraws of the HUD's own pixels; the game is capped at 60 fps).

## Workflow

- Captures: `tools\launch_rdc.bat` (opened through explorer.exe) starts the game under RenderDoc with ReShade off for
  the session; `tools\rdc_trigger.py` (inside qrenderdoc) triggers captures; `tools\rdc.sh` runs analysis scripts
  headless. DLSS does not run under RenderDoc.
- Game folder changes (ReShade, the add-on) need the user's OK, the game closed, and a backup in
  `Documents\Backups\Persona3Reload\<date>-before-<change>`.
- The user plays and judges; measurements (motion vectors, flicker, timings) come from our own captures and logs.
