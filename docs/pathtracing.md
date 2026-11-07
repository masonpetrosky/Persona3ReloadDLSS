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
1. Direct light from all lights with ray-traced shadows, then with ReSTIR DI. Check: a debug view of it against the
   game's own lighting on static surfaces (similar brightness where both shadow alike), shown to the user.
2. One bounce with ReSTIR GI. Check: added light within 10% of the brute-force reference of 2026-11-07
   (`captures/shots/2026-11-07-gi-reference`).
3. Composite and Ray Reconstruction. Check: in-game A/B with the user, frame time.
4. ReSTIR PT, glossy chains and emissive surfaces as lights (stretch).
