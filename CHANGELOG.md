# Changelog

## Unreleased

- Ray-traced shadows (`RayTracedShadows`, off by default): the game keeps Unreal's ray tracing on (its reflections use
  it in places such as Paulownia Mall) but its ray-traced shadows off. On, the shadows come from ray tracing instead of
  shadow maps: sharper and more defined, the characters' most of all, at about 1.5 ms a frame at Performance.
- Ray-traced AO (`RayTracedAO`, off by default): ambient occlusion from the game's ray tracing instead of SSAO. The
  game's own ray-traced AO breaks its characters (near-black bodies, glowing rims): its character pass divides their
  color by the square root of the AO, which only holds for SSAO's range, and the ray-traced AO reaches 0. The add-on
  corrects the AO texture right before the game uses it: the characters (and other movable objects) keep
  `RayTracedAOCharacters` of the occlusion (0.35 by default, about SSAO's strength on them; 0.5 at most), and the
  original goes back for the denoiser's next frame. About 0.8 ms a frame at Performance in Paulownia Mall.
- Ray-traced GI (`RayTracedGI`, off by default): global illumination from the game's ray tracing by final gather,
  at about 2.2 ms a frame at Performance (brute force costs 5.6 ms and looked no better). The game's own ray-traced GI
  made the characters glow: under it its composite takes the AO from another texture, which went through the same
  character pass division; the add-on's AO correction now runs there too, and the characters keep all of the GI.
- Ray-traced translucency (`RayTracedTranslucency`, off by default): glass and other see-through surfaces from the
  game's ray tracing, at about 0.6 ms a frame.
- DLSS Ray Reconstruction (`RayReconstruction`, off by default): DLSS's denoising upscaler in place of its super
  resolution, fed with guide buffers the add-on makes from the game's G-buffer (diffuse and specular albedo, normals
  and roughness). While it runs, Unreal's own denoisers of the ray-traced shadows, AO and reflections are off, as it
  takes their raw signal. Those denoisers flicker on foliage and floors; on the potted trees in Paulownia Mall Ray
  Reconstruction leaves about a third of that flicker, at about the same cost (9.10 against 9.25 ms a frame at
  Performance). It only changes something with the ray-traced settings on. The ray-traced GI keeps Unreal's
  denoiser: without it Unreal traces the GI at full resolution instead of half, 3.2 ms more for no visible
  difference. The zip includes NVIDIA's `nvngx_dlssd.dll`.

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
