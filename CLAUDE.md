# Persona3ReloadDLSS: state page

Start here. This page is for any agent and stays short: update it when the state changes, and put the detail in the
docs below. This repository is public: no personal or per-machine details here.

## State (2026-12-21)

- Two ReShade add-ons (D3D12, C++) for Persona 3 Reload (Unreal 4.27.2, Steam build 22672075):
  **Persona3ReloadDLSS** replaces the TAA with DLSS or Ray Reconstruction (RR) and adds Reflex, a frame cap, blue-noise
  SSAO, ray-traced shadows and ray-traced AO; **Persona3ReloadHudFix** stops RenoDX's bright shape over the minimap.
- Stable: **0.1.1** (GitHub latest, Nexus 109 main file). Optional: **Enhanced 0.1.2 beta 1** (GitHub prerelease
  `v0.1.2-beta.1` at 14f079d, Nexus file 277): both add-ons with Quality, shadows, AO and RR on.
- `main` is far ahead of `origin/main` (still at 0.1.1). The beta's tag is on GitHub, the branch is not. Pushing needs the
  owner's OK.
- Needs ReShade 6.9.1 with full add-on support (API 21); DLSS 310.9.16; tested with RenoDX UE Extended 0.2026.1212.1000.
- Path tracing is an experiment, last worked on 2026-11-07: the game's materials and lights are decoded and brute-force
  direct light works. It is not in any package.

## Where to look

Search the long documents by heading and read only the section you need.

| Need | Read |
| --- | --- |
| Beta contents, AO, RR and HDR checks, package results | `docs/plan.md`, first section ("0.1.2 Enhanced beta 1"); later sections are 2026-10 and 2026-11 history |
| TAA slots and offsets, jitter, SSAO noise, HUD flash, the game's ray tracing | `docs/recon.md` (38 KB) |
| Path tracing: findings, stages, the ReSTIR DI brief | `docs/pathtracing.md` |
| Settings, building, installing, rollback | `README.md` |

Code: `src/addon.cpp` holds the ReShade events and the frame flow; `console_variables` finds the engine's variables in memory;
`dlss`, `motion_vectors`, `rr_guides` feed NVIDIA; `rt_ao_fix` protects the toon characters; `hdr_materials` reads RenoDX's
promoted material buffers; `rt_capture` and `pt_*` are development only; `hud_fix/` is the second add-on.

## Build and test

```
pwsh build.ps1                                  # release build; the first run fetches the SDKs
pwsh build.ps1 -Developer                       # diagnostics (dumps, dev/rt.txt switches); never package this one
pwsh tools/deploy.ps1                           # DLSS add-on into the game folder, with a backup; -Uninstall
pwsh tools/deploy_hud_fix.ps1                   # HUD fix, the same way
python tools/check_rr_inputs.py <dev/frames>    # RR guides from a developer dump
python tools/check_ao_materials.py <dev/frames> --with-control    # AO visibility; Paulownia Mall view only
pwsh tools/package.ps1 -EnhancedBeta <n>        # three zips in dist/; only the Enhanced one gets the beta suffix
```

Installing needs the owner's OK, the game closed and a backup. A healthy log has 0 failed evaluations, 0 corner jitter
frames and 0 missed AO restores. How to take the dumps: `docs/plan.md`, "Check RR before judging the picture".

## Known traps

- **Jitter:** the engine keeps its sample index in a signed byte. Above 128 phases the image comes and goes, so Ultra
  Performance gets 14 x 9. Sampled jitter values alone prove nothing; read the corner jitter count.
- **AO on characters:** their toon pass divides by sqrt(AO), so raw ray-traced AO gives glowing rims. Correct a copy, then
  restore the original exactly after that pass, or the denoiser's history drifts.
- **AO false contours:** AO must respect material visibility (`r.RayTracing.AmbientOcclusion.EnableMaterials`), or hidden
  inner shells darken faces and clothes. This is separate from the toon problem.
- **RenoDX** swaps the game's buffers for float copies, so original bindings can point at unwritten data. The bridge
  accepts one exact RenoDX build. Never loosen that check for another build: verify its guide data first, and keep the file
  name `renodx-ue-extended.addon64`.
- Don't dilate motion vectors (NVIDIA advises against it). Don't invent a reflection hit distance from depth for RR.
- RenderDoc ran out of memory in most scenes with 32 GB, and DLSS doesn't run under it. Use developer dumps.
- GI keeps Unreal's denoiser even under RR: without it, the engine traces about four times the rays.
- Development ini lines (`DevDumps`, `TestUnknownHdr`) fill the disk with dumps: take them out after a session.

## Decisions that stand

- Standalone packages keep the game's lighting by default; only Enhanced turns the ray-traced effects on.
- Characters keep a 0.35 share of ray-traced AO (about SSAO's strength on them).
- Sub-pixel detail that breaks up at Performance's 50% is accepted as the cost of upscaling.

## Open

1. Beta coverage beyond Paulownia Mall: combat, cutscenes, long sessions, Tartarus, the dorm's planar reflection, cards
   with less memory. Then decide whether 0.1.2 becomes the stable release.
2. RR has no trustworthy specular hit distance or reflection motion vector.
3. The experimental bounce light (GI) was subtle in the mall; test somewhere dark before building our own.
4. Path tracing: the next step is ReSTIR DI, with its brief and checks in `docs/pathtracing.md`.
