# Changelog

## 0.1.2 Enhanced beta 1 (2026-12-21)

The Enhanced ZIP is an opt-in test for the Steam version. The two 0.1.1 downloads remain stable.
Back up the previous files and use the beta INI to enable the new lighting.

- Added an Enhanced package with both add-ons, DLSS Quality, Reflex, ray-traced shadows, ambient occlusion and Ray Reconstruction. Standalone archives keep the original lighting defaults.
- Fixed false contours on faces and clothing. Ray-traced AO now respects material visibility before toon shading. Turning AO off restores the game's material setting.
- Separated SR and RR presets. Auto prefers SR K on RTX 20 and 30. Other GPUs and RR use NVIDIA's defaults. The log distinguishes requests from reported models, including detected driver overrides.
- Updated ReShade to 6.9.1 with full add-on support and NVIDIA DLSS to 310.9.16. Packages verify the signed release runtimes. ReShade and the optional HDR add-on are separate downloads.
- Limited the added ray-tracing features to shadows and AO. Unreal still controls its existing reflections. Kept experimental lighting and diagnostic controls out of the public interface.
- Fixed character AO restoration across auxiliary views. Shadows and AO work with or without DLSS on supported material layouts.
- Fixed the full-resolution material lookup with RenoDX UE Extended 0.2026.1212.1000. If an unknown build promotes the material textures, the add-on pauses RR and ray-traced AO for those sizes and preserves the user's choices.
- Pass the active render dimensions, unjittered camera projection, world-space view transform, motion, material guides and measured frame interval to Ray Reconstruction. Avoid rebuilding a feature for intermediate sizes when switching modes. Added an independent capture verifier in `tools/check_rr_inputs.py`.

## 0.1.1 (2026-11-03)

- Blue-noise SSAO (`SsaoBlueNoise`, on by default): the game's ambient occlusion rotates its samples by a 4x4 tile of
  noise that steps with the camera jitter, which DLSS kept as a fine lattice on skin and in corners. While DLSS runs,
  that texture holds spatiotemporal blue noise instead, new every frame, and the lattice is gone.

## 0.1.0 (2026-11-03)

First release.

- DLSS in place of Persona 3 Reload's TAA: DLAA, or upscaling with the Quality (67%), Balanced (58%), Performance
  (50%) and Ultra Performance (33%) modes (`Mode`, also in the overlay; switches at once). In Paulownia Mall at 4K on
  an RTX 5070 Ti: 88.2 fps with DLAA, 142.5 fps with Quality.
- DLSS gets what NVIDIA's guide asks for: motion vectors from the game's velocity buffer, with camera motion from
  depth where nothing wrote velocity; the engine's own temporal upsampling path with its uniform Halton jitter (16
  phases instead of the game's 2, at most 14 at Ultra Performance, where the engine multiplies them by 9 and the
  game's jitter breaks above 128); the texture mip bias for the render scale; the game's eye adaptation exposure.
- NVIDIA's default preset per mode (K; M for Performance, L for Ultra Performance), or one preset for every mode.
- NVIDIA Reflex (on by default) and a frame rate cap (`FrameRateCap`) that replaces the game's 120 FPS limit.
- F9 switches between DLSS and the game's TAA; the ReShade overlay's Add-ons tab has every setting and shows what the
  add-on is doing.
- A separate add-on, Persona 3 Reload HUD fix, removes the bright shape over the minimap that RenoDX's HDR shows
  while the HUD slides in after unpausing.
