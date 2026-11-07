# Path tracing (plan)

Goal: an experimental option of this add-on that replaces the game's lighting of the opaque scene with ReSTIR path
tracing (direct light, bounce light, reflections), denoised and upscaled by DLSS Ray Reconstruction, to see how
Persona 3 Reload looks fully path traced. First the look, then the cost (target: 60 fps at Performance on an RTX
5070 Ti if it can get there).

## What the add-on has to work with

- Unreal 4.27's ray tracing runs in this game: every frame it rebuilds the scene's acceleration structures (in
  Paulownia Mall about 220 bottom-level refits and one top-level build) and traces its reflections, and on request
  shadows, AO, translucency and GI, against them (docs/recon.md).
- Its ray tracing pipelines carry a closest-hit (and for masked materials an any-hit) shader per material, which
  evaluates the material where a ray hits; its lighting at hit points reads a buffer of up to 256 lights
  (`r.RayTracing.GlobalIllumination.MaxLightCount` 256) and the sky light.
- The G-buffer at the base pass, depth, the game's motion vectors and the camera's matrices (already captured for
  Ray Reconstruction), and Ray Reconstruction itself.
- ReShade's add-on API describes ray tracing pipelines (ray generation, hit, miss shaders as DXIL, hit groups,
  payload and attribute sizes, recursion depth), lets an add-on change a pipeline before it is created, and has
  `dispatch_rays`, acceleration structure views and shader group handles. It does not describe local root
  signatures, the per-geometry bindings of the hit shaders.

## The crux: materials where secondary rays hit

A path tracer needs each hit's material: base color, normal, roughness, metallic, emissive, opacity.

- Route A, the game's own hit shaders: our ray generation shader inside the game's ray tracing pipeline (added to its
  sub-objects at creation), tracing with the game's payload layout through the game's hit group table, so every hit
  runs the game's material shader with its real bindings. Exact materials everywhere; needs the payload layout, the
  global bindings, and a pipeline change that keeps the game's local root signatures intact.
- Route B, inline rays: our compute shaders trace against the game's top-level acceleration structure with
  `RayQuery` (no pipeline of the game's involved); materials and light for hits come from world-space hash caches
  filled from the G-buffer and the lit frame over time. Approximate for what was never on screen, no surgery.

Stage 0 decides.

## Stage 0 findings (2026-11-07, Paulownia Mall, trace_013545)

- Unreal 4.27 builds every ray tracing shader as a D3D12 collection of its own: 249 of them by the mall's first
  frames, each with one shader. Ray generation: reflections (`RayTracingReflectionsRGS`,
  `RayTracingDeferredReflectionsRGS`), GI (`GlobalIlluminationRGS`, the final gather's
  `RayTracingCreateGatherPointsTraceRGS`), `AmbientOcclusionRGS`, `SkyLightRGS`, `RayTracingPrimaryRaysRGS`,
  shadows (`OcclusionRGS`, 96 permutations). Hit: one `MaterialCHS` per material (about 120), `MaterialAHS` for the
  masked ones in the same library, `DeferredMaterialCHS`, `OpaqueShadowCHS`, `HiddenMaterialCHS`, `DefaultMainCHS`.
- One global root signature for all of them: tables t0-63, s0-15, u0-15 and root CBVs b0-b4, all in space 1.
- A material hit shader binds only local resources: space 0 (`View`, `LocalVF`, `MaterialCollection0`/`1` and
  `Material` constant buffers, the material's samplers and textures, `View_PrimitiveSceneData`,
  `View_SkyIrradianceEnvironmentMap`, the vertex fetch buffers) and space 2 (`HitGroupSystemRootConstants`, index and
  vertex buffers). It is self-contained through its hit table record: any ray generation shader that traces with
  its payload gets the material evaluated.
- The payload, `FPackedMaterialClosestHitPayload`, 64 bytes: `{float HitT; uint; float; uint[3]; uint[2]; uint;
  uint; uint[2]; uint; uint[2]; uint}` (from the DXIL's type; the fields' packing comes next).
- The pipelines the game dispatches with are invisible to add-ons: built from collections whose hit groups live
  inside them, they have no top-level hit groups, and ReShade 6.8 then skips its pipeline events
  (`d3d12_device.cpp`). ReShade also drops local root signatures when an add-on changes a pipeline. So route A means a
  pipeline of our own, created natively (`ID3D12Device5::CreateStateObject`) from the game's collections, which keep
  their local root signatures, plus our ray generation library and the game's global root signature.
- The dispatch tables come as GPU addresses. The main hit group table: 1048 records of 128 bytes (a 32-byte shader
  identifier, 96 bytes of local root arguments), probably material and shadow slots for about 524 geometries; the
  reflections' gather table 1048 records of 64 bytes; 2 miss records. The top level is built every frame from 361
  instances; its GPU address is what our shaders bind.
- Captured natively (`src/rt_capture.cpp`, a hook of `ID3D12Device5::CreateStateObject` in the native device's vtable;
  `dev\state_objects.txt`, 260 state objects by the mall): a material collection is a DXIL library exporting
  `CHS_<hash>` and `AHS_<hash>` (renamed from `MaterialCHS`, `MaterialAHS`), the 64-byte shader config, the hit group
  `HitGroup_<hash>`, recursion 1, state object flags 0x4 (additions allowed), the shared global root signature and its
  own local root signature associated with both shaders. Ray generation collections likewise (`RayGen_<hash>`, with a
  local root signature of their own). The combined pipelines hold only existing collections plus the same configs:
  3 to 224 collections; all allow additions, and the main material pipeline of the frame was not among those created,
  so the game grows it with `ID3D12Device7::AddToStateObject` (not hooked yet).
- The identifier test (trace of frame 10935): two of the game's pipelines rebuilt from their records, once as exact
  copies and once with a ray generation library of ours (`pt_test.hlsl`) added: every shader identifier identical
  (3 of 3, 8 of 8), ours present. So identifiers belong to the collections' exports: the game's own hit group tables
  work in a pipeline of ours that includes the same collections. Route A it is.
- 0b passed: one ray per pixel from the camera with `RayQuery` against the frame's top-level structure (352
  instances), its hit turned into device depth through the game's jittered view, against the game's depth: every
  pixel hit by both, median relative difference 0.0001%, 96.8% within 1%. The rest: alpha-tested leaves (forced
  opaque in this test) and see-through surfaces that are in the ray tracing scene but not in the depth buffer (the
  fountain's water, shop window glass). The camera: View's WorldToClip at offset 64 has exactly TranslatedWorldToClip's
  first rows, and its fourth gives the camera (residual 1e-14).

## Stage 1 findings (2026-11-07, Paulownia Mall)

- The game grows its main material pipeline with `ID3D12Device7::AddToStateObject` (hooked now). Ours is that
  pipeline's whole recipe (238 collections, 244 sub-objects by the mall) plus `pt_debug.hlsl`, created natively, with
  the game's global root signature; the rays use the frame's largest hit group table (the material dispatch) at its
  GPU address.
- The payload's packing, from the material shaders' DXIL: `HitT`; `PackedRayCone` half width | half spread << 16;
  `MipBias`; `RadianceAndNormal` half radiance r, g | b, normal x | normal y, z; `BaseColorAndOpacity` half r, g | b,
  opacity; `MetallicAndSpecularAndRoughness` metallic * 255 (bits 0-7), specular * 255 (8-15), half roughness
  (16-31); `IorAndShadingModelIDAndBlendingModeAndFlags` half ior, shading model in bits 16-19, flags from bit 24. Input
  flags: 24 the hit distance alone (minimal payload), 25 add the sky light to the radiance, 26 translucent materials'
  any-hit shaders ignore the hit, 27 they accept it as it is. Without 26 and 27 those any-hit shaders multiply
  `RadianceAndNormal`, read as a float3 throughput, by the surface's transmission and let the ray through while any
  is left: Unreal's shadows through glass, usable as is for our shadow rays.
- Descriptor heaps: the game has one 500,000-descriptor view heap for its rendering, and Unreal gives every ray
  tracing shader table a view heap of 250,000 and a sampler heap of its own (nine view heaps by the mall). A table's
  records index that pair, so our rays run with exactly the pair the game's dispatch had bound. Its view heap shows in
  the dispatch's descriptor tables; its sampler heap in none (the ray generation shader binds no samplers), and
  ReShade raises no event for `SetDescriptorHeaps`, so `rt_capture` hooks it in the runtime's command list vtable.
  Our own descriptors (the scene, our outputs) sit in 1024 descriptors `rt_capture` adds at the end of every
  shader-visible view heap of 4096 or more when the game creates it (Unreal allocates from the count it asked for).
- The runs: with ReShade's heaps bound, every base color 0 and every normal NaN. With the TAA's heaps (the game's
  main pair), the materials came back but tiling textures read through clamping samplers: streaked floors, a flat
  dome (median base color difference 0.0325). With the dispatch's own pair (frame 7775), passed: median base color
  difference 0.0023 (84.6% of pixels under 0.02; 95.5% of 16x16 blocks), median normal angle 0.07 degrees, mean base
  color within 1%. What is left: shop window glass hit instead of the shops behind it (fixed by input flag 26
  since); distant passers-by standing in the T-pose in the game's ray tracing scene (likely the skin cache's memory
  limit; it matters for bounces and shadows later); texture aliasing at a distance, since the game's hit shaders
  sample the full-resolution mip (no ray cone level of detail); silhouettes a pixel off.

### The lights and direct light (2026-11-07, same place, build 72f491c)

- Our passes now run right before the game's deferred reflection shading dispatch (Unreal's
  `RayTracingReflectionsRGS`, the one dispatch through the material table that sets b0-b6), recorded in its
  `dispatch_rays` event: its global bindings are what ours read (b1 View, b2 the light data's header
  `{Count, IESLightProfileInvCount, CellCount, CellScale}`, t0 `LightDataBuffer`, t1 `LightIndices`,
  t2 `LightCullingVolume`, t4 the sky light cubemap, t8 depth, t9-t13 G-buffer A-D and F, t14 the scene), with its
  heaps, tables and resource states live. Ours swap in only their pipeline, a UAV table (u0-u5) and constants (b8),
  then put the game's pipeline and UAV table back. The translucency pass (`RayTracingPrimaryRaysRGS`) binds the
  lights at the same registers but the rest differently (no G-buffer, the scene at t7).
- 0c passed: the light records are Unreal 4.27's `FRTLightingData`, 8 uint4 (type | position, 1 / radius | direction
  toward the light, falloff exponent | color, specular scale | tangent, source radius | spot angles, source length,
  soft source radius | distance fade, barn door | unused). The mall's list: 20 lights (14 spots, 4 rect, 2 point),
  all 20 at positions the stage-0 shadow passes had in their constants.
- The debug rays from there match as before (base color median 0.0023, normals 0.07 degrees). The game's GBufferC
  view decodes sRGB. The shop windows' interiors stay flat gray in ray tracing with translucency ignored too: the
  game's ray tracing version of that material is simpler (as its own reflections see it).
- Direct light, brute force (`PtDirectRayGen`: every light, Unreal's default lit shading, a shadow ray each with the
  game's shadow conventions; rect lights as points for now), frame 17135 in the rotunda: light reaches 74% of the
  surfaces, 10% of those fully shadowed (the characters' shadows sharp and in place). Against the scene color at
  the TAA it never overshoots (0.03% of pixels by 2x), and where it dominates it explains 72% (median) to 93% (90th
  percentile) of it: the units hold. But it is 5-15% of the rotunda's light overall. The rest is baked: Unreal leaves
  static lights with valid precomputed lighting out of the ray tracing light list (their light is in the
  lightmaps), plus sky, emissive surfaces and the game's GI.
- So in baked areas, path tracing from the game's light list adds to the baked lighting (the dynamic lights'
  shadows, bounce light, and emissive surfaces such as the shop signs as lights) rather than replacing it; the
  material shaders' `PackedIndirectIrradiance` (the lightmaps at a hit) can light secondary hits. Areas lit
  dynamically (Tartarus, generated per floor, likely) are where all of the game's light is in the list.

## Rendering, once the crux is solved

- Primary visibility from the G-buffer (no primary rays).
- Direct light: ReSTIR DI over the game's lights (and, later, emissive surfaces): candidates per pixel, reservoirs
  reused across neighbours and frames, one shadow ray.
- Indirect light: ReSTIR GI (one bounce sample per pixel, reconnection reuse); later ReSTIR PT for full paths.
- Sampling as Ray Reconstruction wants it (integration guide 3.5): independent samples per pixel (a good hash),
  randomized reuse, no checkerboarding; its optional diffuse and specular ray direction and hit distance inputs.
- Composite: radiance into the scene color for the opaque scene before translucency; the toon-shaded characters
  (custom stencil 1 to 5) keep the game's lighting at first.

## Stages and their checks

0. Feasibility, no visible change:
   - a. The game's ray tracing pipelines dumped (all shader stages, hit groups, payload and attribute sizes, global
     bindings) and its shader tables logged at each `dispatch_rays`. Check: the material hit groups, the payload
     layout and the reflection pass's bindings are known; route A or B chosen with reasons.
   - b. The frame's top-level acceleration structure captured and traced from our own compute shader, one primary
     ray per pixel from the camera. Check: the hit distance view matches the game's depth (median relative
     difference under 1% where both hit).
   - c. The light buffer found in the reflection pass's bindings. Check: its decoded positions and colors match the
     scene's lights (the shadowed lights' screen rectangles in the traces).
1. First, the game's materials at secondary hits: `AddToStateObject` recorded too; our own pipeline from the game's
   material collections plus our ray generation and miss shaders; the payload's packing decoded from the material
   shaders; a debug view of the base color the game's hit shaders return for a primary ray. Check: it matches the
   G-buffer's base color on opaque surfaces (passed 2026-11-07, see the findings above). Then the light buffer (0c,
   passed), then direct light from all lights with ray-traced shadows (brute force, done: the reference), then with
   ReSTIR DI. Check: a debug view of it against the
   game's own lighting on static surfaces (similar brightness where both shadow alike), shown to the user.
   ReSTIR DI brief (next): per pixel, resampled importance sampling over 16 candidates from the game's list (picked
   in proportion to an unshadowed estimate; points on rect lights and on spheres of source radius, so area lights are
   integrated rather than treated as points), one shadow ray for the chosen sample, then temporal reuse (the previous
   frame's reservoir through the game's motion vectors, history capped at 20) and spatial reuse (a few neighbours
   within 30 pixels whose depth and normal agree), with weights that keep it unbiased; random numbers from a hash of
   pixel and frame (independent per pixel, as Ray Reconstruction wants). The brute-force pass stays as the reference,
   integrating area lights by stratified sampling. Checks: without reuse, the mean of 64 frames matches the reference
   (median relative difference per 16x16 block under 2%); with reuse, a still camera's frame after 30 frames is
   within 5% per block and its frame-to-frame noise at least 4 times lower than without reuse; its cost under 2 ms at
   1920x1080 (GPU timestamps).
2. One bounce with ReSTIR GI. Check: added light within 10% of the brute-force reference of 2026-11-07
   (`captures/shots/2026-11-07-gi-reference`).
3. Composite and Ray Reconstruction. Check: in-game A/B with the user, frame time.
4. ReSTIR PT, glossy chains and emissive surfaces as lights (stretch).
