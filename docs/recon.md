# Persona 3 Reload: recon log

## Offline findings (2026-10-22)

### Install

- Steam app 2161700, build 22672075, installed 2026-10-22 in `C:\Program Files (x86)\Steam\steamapps\common\P3R`.
  Steam starts `P3R\Binaries\Win64\P3R.exe` with no arguments.
- `P3R.exe` (366 MB) is linked 2026-04-02 and has no version resource. Its sections (`.arch`, `.xcode`, `.xtext`,
  `.srdata`, `.udata`, `.xpdata`, `.data2` beside a 254 MB `.text`) are Denuvo's.
- Unreal Engine 4.27.2 (Luma's wiki), D3D12 only: the game does not start in DX11 (same source). RenoDX's P3R
  shader fixes are `ps_6_0`, so the game's shaders are DXIL.
- No upscaler libraries in the install (no `nvngx_dlss.dll`, FSR or XeSS); the exe names only
  `FDefaultTemporalUpscaler`. Third-party DLLs: GeForce NOW runtime, Aftermath, PhysX/APEX, OpenImageDenoise, TBB.
- User config `%LOCALAPPDATA%\P3R\Saved\Config\WindowsNoEditor` (first written 2026-10-22 20:15):
  3840x2160, `FullscreenMode=0`, VSync on, `FrameRateLimit=60`, `sg.ResolutionQuality=100`,
  `sg.AntiAliasingQuality=3`, shadows 2, the rest 3. `WinGDK` holds the user's 2024 Game Pass config (same settings).
  The game writes no `D3DDriverByteCodeBlob_*` there, so it does not seem to use the driver PSO disk cache that
  made FF7 Rebirth assert under RenderDoc.

### Strings in P3R.exe (`tools/exe_strings.py`)

- Gen4 TAA shaders: `/Engine/Private/TemporalAA/TAAStandalone.usf`; the Gen5 set (`TAADilateVelocity.usf`,
  `TAAUpdateHistory.usf`, ...) and `r.TemporalAA.Algorithm` are present too (stock 4.27).
- `r.TemporalAA.Upsampling`, `r.TemporalAA.Upscaler` ("GTemporalUpscaler which may be overridden by a third party
  plugin"), `r.TemporalAA.HistoryScreenPercentage`, `r.TemporalAA.AllowDownsampling`,
  `r.TemporalAA.R11G11B10History`, `r.TemporalAAFilterSize`, `r.TemporalAACatmullRom`.
- Game code that drives the TAA per area: the data table `/Game/Xrd777/Field/Data/DataTable/DT_FldTemporalAATable`
  (`FldTemporalAATableRow`, `EFldDataTable::TemporalAAList`) and the console command formats
  `r.TemporalAASamples %d` and `r.TemporalAACurrentFrameWeight %.1f`. Ultra+ says the game forces 2 samples at each
  level load and ships an add-on that raises it to 8.
- `r.ScreenPercentage %f` is formatted somewhere too (the game sets the screen percentage itself).
- View uniform buffer members named in the exe: `TemporalAAJitter`, `TemporalAAParams`.

### Other mods (for reference, not used)

- [RenoDX](https://github.com/clshortfuse/renodx/wiki/Mods) "Unreal Engine Extended" (marat569's snapshot): the
  game is listed as working with `Upgrade Path: On`; its source has `P3R.exe` settings
  (`Upgrade_B8G8R8A8_TYPELESS` = output size) and P3R shader fixes (`godray_0xCB9976C8`, `mainmenu_text_0xBFE48347`,
  July 2026). The legacy generic UE mod listed it as in progress ("Map background is bright when animating in").
- [Luma](https://github.com/Filoppi/Luma-Framework/wiki): generic UE4 TAA -> DLSS replacement for DX11 only; P3R "Doesn't
  boot in DX11". Its approach (decode velocity and camera motion into DLSS motion vectors, DLSS before tonemapping in
  linear HDR) is the standard one; we write our own.
- [P3RFix](https://codeberg.org/Lyall/P3RFix) (Lyall): custom resolutions, ultrawide, developer console, render
  scale override, pause on focus loss control.
- [Ultra+](https://www.nexusmods.com/persona3reload/mods/71): engine.ini tuning; add-ons `EnableRT` and `TAASamples`.
- Stuttering Fix DX12 Async Compile (Nexus 82, a `d3d12.dll` proxy): confirms the game is D3D12 and that it
  "bypasses the usual private command-list vtable routes during active rendering".

## Captures (2026-10-22)

`captures/p3r_frame10211.rdc`, `10212` and `10213` (git-ignored, 1.2 GB each): three consecutive frames in the dorm
lounge ("4/17 Fri Evening"), the protagonist walking, the camera still. Taken with `tools/launch_rdc.bat` (ReShade,
RenoDX and SCSKiller's recorder switched off for the session) and `tools/rdc_trigger.py`. Analysis scripts:
`rdc_quick.py` (overview), `rdc_survey.py` (every action with its bindings: `captures/survey_10211`),
`rdc_inspect.py` (full state, constant buffers and disassembly of chosen events: `captures/inspect_10211`) and
`rdc_taa.py` (the TAA dispatches of several captures side by side: `captures/taa_frames.txt`).

### Frame layout (10211)

3198 actions (2809 draws, 145 dispatches, one present), no debug markers. The scene is rendered twice:

1. Events 1107-13843: a **planar reflection** view, 2880x1620 (75%) in the 3840x2160 scene textures: its own
   shadows, G-buffer, velocity, lights and TAA (13829), copied (13843) into a 2880x1620 target that the main view
   composites into its reflections at 21135 (after the screen space reflections at 21125).
2. Events 13847-21585: the **main view** at 3840x2160: shadows, G-buffer (258 draws), velocity (91 draws into
   `tex29598`), lights, translucency, separate translucency composite (21563), a post-process material (21578, a
   UE "before tonemapping" material, which 4.27 runs before TAA) and the **main TAA at 21585**.
3. After the TAA: a half-size copy for bloom (21597, 1920x1080 R11G11B10), the eye adaptation readback (21599
   copies the 1x1 eye adaptation texture into a 16-byte buffer), eye adaptation (21674), bloom, the tonemapper
   (21908, which reads the TAA output, the bloom and a 32x32x32 LUT), the back buffer (21923), the UI at 1920x1080,
   present.

### The TAA dispatch

Compute shader `TAAStandalone.usf` `MainCS`, DXIL hash `203152694ac6f5d3b98e5464598f5669` (SM 6.0, 8x8 threads,
wave intrinsics). Both views use this permutation; the dispatch is 480x270 groups for the main view. Root
signature (UE's compute root signature): `[0]` SRV table t0-t63, `[1]` sampler table s0-s15, `[2]` UAV table u0-u15,
`[3]` root CBV b0 (`$Globals`, 412 bytes), `[4]` root CBV b1 (`View`, 5220 bytes). Resource names are stripped from
the DXIL, but the constant buffer layouts are kept, and they match UE 4.27.

| Slot | Main view (21585) | Planar reflection (13829) | UE parameter |
| --- | --- | --- | --- |
| t0 | 1x1 R32G32B32A32_FLOAT, value 1.0 | 1x1 B8G8R8A8 dummy | eye adaptation (rotates over three textures) |
| t1 | 3840x2160 R16G16B16A16_FLOAT | scene color itself | `InputSceneColor` (linear HDR, max ~4.6 here) |
| t2 | 3840x2160 D32S8, depth plane | same | `SceneDepthTexture` (reverse Z, near plane 10) |
| t3 | 3840x2160 R16G16B16A16_UNORM | 1x1 B8G8R8A8 dummy | `GBufferVelocityTexture` |
| t4 | same D32S8, stencil plane (`uint2`) | same | stencil; the shader tests bit 3 (value 8), responsive AA |
| t5 | 3840x2160 R16G16B16A16_FLOAT | same | `HistoryBuffer[0]` (the previous frame's output) |
| u0 | 3840x2160 R16G16B16A16_FLOAT | same | `OutComputeTex[0]`, the new history and the TAA output |

There is no second output (the half-size bloom input is a separate draw), so DLSS can write straight into u0. The
history textures are pooled: three 3840x2160 RGBA16F textures rotate between the two views' histories and outputs
from frame to frame, so the add-on must take the bindings at each dispatch. The planar reflection pass is told apart
by its dummy velocity texture (and by its zero jitter).

`$Globals` (b0, 412 bytes, offsets in bytes): `HistoryPreExposureCorrection` +0 (1.0), `CurrentFrameWeight` +4
(0.2, the game's table), `bCameraCut` +8 (int), `SampleWeights[9]` +16 (unused here), `PlusWeights[5]` +160 (one per
16-byte row), `ViewportUVToInputBufferUV` +240, `MaxViewportUVAndSvPositionToViewportUV` +256, `ScreenPosAbsMax`
+272, `ScreenPosToHistoryBufferUV` +288, `InputSceneColorSize` +304, `InputMinPixelCoord`/`InputMaxPixelCoord`
+320/+328, `HistoryBufferSize` +336, `HistoryBufferUVMinMax` +352, `OutputViewportSize` +368, `OutputViewportRect`
+384, `OutputQuantizationError` +400.

`View` (b1, 5220 bytes, UE 4.27's `FViewUniformShaderParameters`, laid out from the DXIL type and confirmed by the
values): `ViewToClip` +448 (jitter in its third row), `ViewToClipNoAA` +512, `ScreenPositionScaleBias` +1056,
`ClipToPrevClip` +1952 (without jitter), `TemporalAAJitter` +2016 (xy this frame, zw the previous one, in clip
units: pixels = x * width / 2 and -y * height / 2), `ViewRectMin` +2064, `ViewSizeAndInvSize` +2080,
`BufferSizeAndInvSize` +2112, `NumSceneColorMSAASamples` +2160, `PreExposure` +2164 (1.0 here),
`OneOverPreExposure` +2168 (the TAA multiplies the eye adaptation value by it).

### Values over three frames (`captures/taa_frames.txt`)

- Jitter alternates between (-0.25, -0.25) and (+0.25, +0.25) pixels: `r.TemporalAASamples` is 2 (UE's 2x MSAA
  pattern). The planar reflection has no jitter.
- `bCameraCut` 0, `PreExposure` 1, eye adaptation 1.0, `CurrentFrameWeight` 0.2 in all three.
- `ClipToPrevClip` is the identity within 1e-7 (the camera did not move), so it carries no jitter: it is built from
  the unjittered matrices.

### Velocity (`tex29598`, R16G16B16A16_UNORM)

The velocity pixel shaders (for example 19366) write UE 4.27's encoding with `VELOCITY_ENCODE_DEPTH`:
`xy = V * 0.2495 + 32767/65535` with `V = (this frame's screen position - the previous one) - (jitter - previous
jitter)`, in clip units (y up), so the velocity has no jitter in it; `z` and `w` are the high and low 16 bits of the
change in device depth. Pixels that no object wrote are 0 (the TAA then uses camera motion from depth and
`ClipToPrevClip`). So DLSS's motion vectors, in pixels and from this frame to the previous one, are
`-V.x * width / 2`, `+V.y * height / 2`, with `V` from the velocity buffer where `x > 0` and from depth otherwise.

### Who reads the TAA output

The bloom downsample (21597) and the tonemapper (21908) in the same frame; in the next frame the screen space
reflections (21125, as the previous frame's color) and the TAA itself (as history). The UI is drawn later at
1920x1080 and is not part of the TAA input.

### The ceiling fan and DLSS's inputs (2026-11-03)

With DLAA the user saw the lounge's moving ceiling fan blades "a little wavy". Checked in the three captures with
`tools/rdc_taa_inputs.py` (raw dumps of the main TAA's inputs in `captures/taa_inputs`), `tools/taa_inputs_region.py`,
`tools/taa_motion_check.py` and `tools/rdc_stencil_probe.py`. The fan is at about x 1130-1850, y 180-320.

- The fan writes velocity, on 26% of that rectangle (its blades). From 10211 to 10212 they move 0.6 px at the median
  (2.6 px at the tips); from 10212 to 10213, 37 px (115 px), probably a long game frame while RenderDoc saved the
  previous capture.
- The add-on's motion vectors are right. Following them from the later frame lands each blade pixel on the same
  surface in the earlier frame's scene color (with the jitter shift below). Median color error relative to the
  median luma: 0.026 against 0.48-1.50 for none, mirrored, half or double at 37 px; 0.024 against 0.032-0.068 at
  0.6 px.
- The jitter the add-on hands DLSS matches the images. Static pixels with detail move by +1 times the difference of
  the two frames' jitter as the add-on computes it (x right, y down): error 0.073 against 0.104 unshifted and 0.142
  the other way (10211 to 10212; 0.076, 0.172 and 0.265 for 10212 to 10213). That is the projection's jitter in
  pixels, as NVIDIA asks (DLSS Programming Guide of 31 March 2026, 3.7.3).
- No responsive AA: the stencil is 0 on every pixel of the frame, in the raw dump and through RenderDoc's pixel
  picker (2,916 pixels, the fan included). There is no mask for DLSS's bias-current-color input to take from it.
- No dilation. The guide (3.6.2): render-resolution motion vectors "do not need to be dilated, DLSS dilates them
  internally"; dilated display-resolution ones are "not the preferred option". The game's TAA does dilate (depth and
  velocity from the nearest of the four diagonal neighbors two pixels away, UE's `AA_CROSS` 2, as its DXIL shows), but
  DLSS keeps getting the plain ones. The D32S8 depth is fine (3.3: "any depth-stencil format").
- The one input that departs from the guide is the jitter pattern. All 16 positions the add-on logged on 2026-11-03
  are UE 4.27's 16-phase sequence for TAA without upsampling: Halton (2, 3) bent into a Gaussian
  (`r.TemporalAAFilterSize` 1) inside a disc of radius 0.5, so the pixel's corners (21.5% of its area) are never
  sampled. DLSS is trained on Halton over the whole pixel (3.7.1). Stock 4.27 jitters that way (`Halton(i, 2) - 0.5`,
  `Halton(i, 3) - 0.5`) only with temporal upsampling, `r.TemporalAA.Upsampling 1` (in the exe), which also switches
  the TAA to its upsampling permutation: to confirm in a capture.

### The temporal upsampling permutation (2026-11-03)

`captures/p3r_frame9458`-`9460`: three consecutive frames at the School Entranceway (4/21 After School), the
protagonist running and the camera following, taken with `tools\launch_rdc_upsampling.bat`, which sets
`r.TemporalAA.Upsampling 1` for the session in the user's Engine.ini (the game honors `[SystemSettings]` there).

- The main TAA dispatch (event 8122 in 9458, 480x270 groups) is another TAAStandalone permutation: DXIL hash
  `979c50e34b7323ab38a40f496667bffd` (container digest `9abf99a7...`). Same bindings (t0-t5, u0, root CBVs b0 and
  b1, same formats) and the same View. `$Globals` is 464 bytes instead of 412: the same fields at +0 to +8
  (`bCameraCut` +8) and +240 to +400; other values at +32 to +223 (no `SampleWeights`, `PlusWeights`); +448
  `TemporalJitterPixels` (-0.25, +0.1667 in 9458, equal to the add-on's jitter from `View.TemporalAAJitter`), then
  1.0 and 1.0.
- Its jitter is the uniform Halton sequence, `Halton(i, 2) - 0.5`, `Halton(i, 3) - 0.5`: 9458 to 9460 alternate
  (-0.250, +0.167) and (0.000, -0.167), its first two points (this area's `r.TemporalAASamples` is 2).
- `View.MaterialTextureMipBias` (+2292) is -0.3 on this path (0 on the other), UE's default
  `r.ViewTextureMipBias.Offset`; `MaterialTextureDerivativeMultiply` (+2296) follows (2^-0.3). Then `Random` +2300,
  `FrameNumber` +2304, `StateFrameIndexMod8` +2308. NVIDIA's guide (3.5) asks for -1.0 with DLAA.
- Camera motion vectors (`tools/taa_motion_check.py` on the dumps in `captures/taa_inputs_up`, which now keep the
  View values): from 9458 to 9459 the camera moves pixels without velocity by 8.2 px at the median (18.5 px at 90%);
  the add-on's camera motion from depth and `ClipToPrevClip` has a median color error of 0.243 against 0.909 for
  none, 0.444-0.975 mirrored and 0.81-0.84 half or double. The running students' velocity (29.5 px): 0.025 against
  0.043 and more. From 9459 to 9460, the game's long step after RenderDoc saved two frames (569 px): 0.599 against
  1.108 and more (camera), 0.116 against 0.934 and more (velocity). The jitter sign is +1 again.

### Temporal upsampling below 100% (2026-11-03, from the add-on's own log)

A RenderDoc capture at 67% ran the PC out of memory twice (the game holds 18 GB of the 32 GB under RenderDoc), so the
add-on's development setting `RenderScale` (3f8b0ed) set `r.ScreenPercentage` 67 and logged the pass instead.

- The engine runs a third TAAStandalone permutation, DXIL `a82d5ad988f34ae25a191b7f4cf3478c` (stock 4.27 has one
  per screen percentage range), 480x270 groups: the output's 8x8 tiles.
- The same slots: t0 eye adaptation, t1 color, t2 depth, t3 velocity, t4 stencil at the render buffer size
  (2576x1448; the view is 2573x1448 at 0,0), t5 history and u0 output at 3840x2160.
- `$Globals`: `bCameraCut` +8, `ViewportUVToInputBufferUV` +240 (0.9988, 1), `InputSceneColorSize` +304
  (2576x1448), `InputMinPixelCoord`/`InputMaxPixelCoord` +320 (0,0 and 2572,1447), `HistoryBufferSize` +336 and
  `OutputViewportSize` +368 (3840x2160), the input view size +432 (2573x1448), `TemporalJitterPixels` +448
  (-0.0625, +0.3148: Halton point 14), `ScreenPercentage` +456 (0.67005), `UpscaleFactor` +460 (1.4924);
  `CurrentFrameWeight` +4 is 0.04 here.
- View: `ViewSizeAndInvSize` +2080 is the render view (2573x1448), `BufferSizeAndInvSize` +2112 the input buffers
  (2576x1448); `TemporalAAJitter` +2016 is in clip units of the render view, so DLSS's jitter is it times half the
  render size (x: -4.858e-5 x 2573 / 2 = -0.0625 px). `MaterialTextureMipBias` +2292 is -1.5777 = log2(0.67005) - 1:
  with `r.ViewTextureMipBias.Offset` at -1 (`MipBias`) the engine applies NVIDIA's formula by itself.

- The jitter's phase count on this path is `r.TemporalAASamples` times 1 / scale^2, and above 128 phases the
  sequence breaks. At Ultra Performance (16 x 9: 143 phases) 5 of 9 logged frames had a jitter of exactly
  (-0.5, -0.5), the others Halton points 32, 68 and 104, and the image came and went (the user: good for a second,
  then worse, then good again). The game's code (P3R.exe build 22672075, the one read of `r.TemporalAASamples`, rva
  0x28c4901): phases = trunc(samples x max(1, 1 / fraction^2)) in float, clamped to 1..255, with fraction the view
  rect's width over the output's (1280 / 3840 gives 143, not 144); then `movsx ebx, byte ptr [ViewState+0x572]`,
  `inc ebx`, `cmp ebx, phases` (0 at or past the end, or on a camera cut) and `mov byte ptr [ViewState+0x572], bl`
  (0x28c49c5-0x28c49ef). The sample index is a signed byte: with more than 128 phases it passes 127, the stored byte
  turns negative, both Halton loops skip an index at or below 0 (`test r8d, r8d; jle`, 0x28c4aa4 and 0x28c4ae4), and
  the jitter sits at the pixel's corner for 127 frames of every 256. The add-on keeps the product at 127 or less
  (`ApplyEngineVariables`): Ultra Performance gets 14 x 9 = 125 phases, above NVIDIA's 72; the other modes keep 16
  (Quality 35, Balanced 47, Performance 64).

### The minimap flash under RenoDX (2026-11-03)

RenoDX's known P3R issue: a bright hard-edged shape over the minimap while the HUD slides in after unpausing.
Captures `p3r_frame38307` to `39218` (ReShade and RenoDX off) at 0.15, 0.30, 0.45, 0.60 and 0.80 s after the button
that closes the pause menu (`tools/rdc_trigger.py` with `RDC_INPUT_DELAYS`); 0.45 to 0.80 show the slide-in.

- No HUD draw writes colors outside 0..1 near the minimap (`tools/rdc_hud_outputs.py`). The only out-of-range
  writer there is a full-screen pass onto the back buffer (PS `e1c5ad0f...`, red up to 1.13 at every timing, likely
  sharpening overshoot on the bright cherry blossoms).
- The HUD (Slate: VS `1b4c1084...`, PS `083ce4bf...` and `1a12378d...`) draws straight onto the 3840x2160
  B8G8R8A8_UNORM back buffer and uses its alpha channel as a mask (`tools/rdc_ui_blends.py`). Draws that leave the
  color alone set alpha (One, Zero), subtract a shape (alpha = dst - src.a^2, ReversedSubtract), add one
  (dst + src.a^2), intersect (Minimum) or clear it; the content is then blended through the mask (color =
  src * dstAlpha + dst * (1 - dstAlpha)). The 0.60 s frame has five subtracting draws (the wedges that animate in),
  the finished 0.80 s frame one.
- On the 8-bit back buffer every blend result is clamped to 0..1. RenoDX renders the HUD onto a float copy, where
  the subtraction leaves alpha at -1 and the additions at 1.25 to 2 (`tools/rdc_hud_blends.py` recomputes the
  blends without the clamp: 35 to 355 of the sampled writes per draw). Content drawn through alpha -1 comes out as
  src * -1 + dst * 2, a bright shape with the mask's hard edges; additions followed by a subtraction also leave content
  where the game masks it out.
- Fix, to build as our own add-on: make the float copy behave like the 8-bit buffer by clamping alpha to 0..1 right
  after each of these mask draws, drawing the same geometry again with alpha-only Maximum(0) and Minimum(1) blends. It
  has to match how RenoDX binds its float copy (render target format, pipelines): read in its source first.

Still to capture: a battle.

### The lattice on skin: SSAO's noise (2026-11-03)

Under DLSS a fine dot lattice showed on Junpei's cheek in Paulownia Mall, not under the game's TAA. RenderDoc runs
out of memory in this game (32 GB, even at an empty shrine), so the add-on dumps what it needs itself (`DevDumps=1`:
shaders, DLSS's input and output, the SSAO pass's output, a one-frame pass trace; `tools/dev_frames.py`,
`tools/ssao_noise.py`, `tools/ssao_session.py`).

- Not the cause: the mip bias (0 and -1 alike), 15 jitter phases instead of 16, `r.SSS.Checkerboard`, a random
  `View.TemporalAAParams.x` or frame counter. With SSAO off (`r.AmbientOcclusionLevels` 0) the lattice is gone
  (`captures/devdump/2026-11-03-ssao-on`, `-ssao-off`).
- The pass: one indexed full-screen triangle (PS `8fad8225...`) into an R8_UNORM target at the render size, after a
  clear and before a tiled pass that writes the same target (8160 instances: 16x16-pixel tiles, by the count). It
  rotates its samples by vectors from t3, a 64x64 R8G8 texture, point sampled at
  `ScreenSpaceAOParams[3].xy + ScreenSpaceAOParams[1].xy * uv` ([1].xy = render size / 64: one texel a pixel) and
  decoded as `rg * 2 - 1`. ScreenSpaceAOParams[0..5] are rows 27 to 32 of the pixel shader's $Globals (b0, 936 bytes,
  root parameter 5); [3] = (TemporalOffset.xy, StaticFraction, 1 / tan(fov / 2)). The vertex shader's $Globals (root
  parameter 7) holds DrawRectangle's parameters in rows 0 to 2 and a copy of [0..4] in rows 11 to 15.
- The texture is Unreal's SSAORandomization (FSystemTextures): read back in game, it is exactly the 4x4 tile of 16
  rotations over half a turn (lengths 0.77 to 1) that the engine's formula gives, resting as a pixel and non-pixel
  shader resource. TemporalOffset = (TAA sample index % 8) * (2.48, 7.52) / 64 shifts the tile by one of 8 texel
  offsets each frame, and the sample index also picks the camera jitter, so every jitter position always meets the same
  rotations. The game's TAA blurs the 8 steps together; DLSS puts each frame's samples at their jitter positions and
  keeps the tile as a lattice.
- A random step each frame (a test build) unlocked the noise from the jitter, but every frame still holds the tile: in
  DLSS's output a square dot grid on the cheek (`captures/devdump/2026-11-03-stbn`). Averaged in a TAA-like history,
  random steps even leave more error than the game's own cycle (`tools/make_stbn.py --check`).
- Spatiotemporal blue noise (Wolfe et al., "Spatiotemporal Blue Noise Masks", EGSR 2022; made by
  `tools/make_stbn.py`, 64x64 pixels x 64 frames) in the same texture, a new frame each frame, with the offset at 0:
  the lattice's share of the SSAO output's fine detail falls from 4-13% to 0.04-0.5% in crops of characters, and the
  cheek in DLSS's output shows irregular grain instead of a lattice. The grain's energy is about what it was: DLSS
  keeps per-frame noise rather than averaging it out as the game's TAA does. The user: "looks good" (`SsaoBlueNoise`,
  on by default). The add-on writes each frame at the present, on the swap chain's queue between frames.

### The game's ray tracing (2026-11-03)

- Unreal 4.27's ray tracing is on (`r.RayTracing` at startup; nothing in the user's configs): the RenderDoc captures'
  recorded calls (no replay needed) have 21 to 24 `BuildRaytracingAccelerationStructure` calls a frame in the dorm
  lounge (10211), the school entrance (9458) and the HUD capture (38307), and no `DispatchRays`. In Paulownia Mall at
  Performance the add-on counts 219 bottom-level updates (refits of the animated characters, mostly one geometry each)
  and one top-level build a frame.
- The game's own switches: `DT_FldRaytraceTable` (a per-area table, under `/Game/Xrd777/` and `/Game/Astrea/`),
  `RaytraceFieldData`, `RaytraceActorData`, `RaytracePlanarReflectionActorData`, the console command
  `AtlRayTraceEnable` among the `Atl*` exec commands, and a parameter list "quality, percent, raytrace,
  planarReflection". The add-on finds `r.RayTracing.Shadows` (the game's 0), `GlobalIllumination` and `Translucency`
  (-1); its lookup misses `r.RayTracing.Reflections` and `AmbientOcclusion` (registered another way). Ultra+ (Nexus
  71) turns ray traced reflections and AO on; its EnableRT add-on stops the game from turning the reflections off at
  each level load.
- Paulownia Mall's floor gets ray traced reflections from the game itself (`tools/ab_screenshots.py --rt ... --trace`,
  dev\trace_018585): a ray pass at the render size (1920x1088 at Performance), a sort by material (CS `5797618e`, 510
  groups), a second ray pass over all 2,088,960 sorted rays (deferred material shading), Unreal's reflection denoiser
  (three 240x135 compute passes: `b9b914c7`, `a9437076`, `95f1f761`) and a full-screen composite (PS `a9bea77f`). The
  dorm lounge uses the planar reflection instead (a second render of the scene at 75% of the output). The user: the
  mall's floor reflections look clean under DLSS, so Ray Reconstruction is not needed for them. (2026-11-07, with ray
  traced shadows and AO on: the floor around the lit tile flickers under Unreal's denoisers and Ray Reconstruction
  calms it; see Ray Reconstruction below.)
- `r.RayTracing.Shadows` 1: 20 ray passes, one per shadowed light over its screen rectangle (one 1920x1080, the
  directional light; 19 local lights from 138x950 to 1147x1056), and the shadow maps' draws go (2233 draws in the traced
  frame, 1860 with ray traced shadows). PresentMon in the mall at Performance (`captures/shots/2026-11-03-rt`): the
  game's state 140.8 fps (GPU busy 6.39 ms), ray traced shadows 124.4 fps (7.88 ms), with ray traced translucency too
  115.6 fps (8.50 ms), the game's state again 142.9 fps. The user: ray traced shadows are "very noticeable", the player
  character's shadow "way more defined"; only one shadow of him shows although the 19 local lights' shadows are traced
  too (faint around him). Setting `RayTracedShadows` (off by default). Many shadowed lights at a fixed cost is what
  Unreal 5.5's MegaLights does; it is part of UE5's renderer and cannot be moved into this game.
- `r.RayTracing.Reflections` and `.AmbientOcclusion` are `FAutoConsoleVariableRef<int32>` (the int the engine reads,
  `lea r8` of it before the name's load, then `call [rax+0x38]`); the add-on finds them since bfdeaa6. Both are 0 at
  startup; loading Paulownia Mall the game sets the reflections to 1. Second session there (23:14, Performance, ray traced
  shadows and translucency on through the settings; `captures/shots/2026-11-03-rt2`; each state kept the one before):
  the game's state 114.3 fps (GPU busy 8.53 ms); reflections off (screen space instead) 128.2 fps (7.53 ms), so the
  game's ray traced reflections cost 1.0 ms; plus ray traced AO 118.4 fps (8.22 ms, +0.7); plus ray traced GI 71.1 fps
  (13.86 ms, +5.6); the game's state again 112.8 fps (8.61 ms). Ray traced AO and GI break the characters' toon
  shading: with AO, bright rims on Junpei's cap and coat edges and a dark blotchy face; with GI, his coat and the
  protagonist glow orange-gold. No settings for those two.
- Why ray traced AO breaks the characters (2026-11-05, Paulownia Mall, `captures/shots/2026-11-05-rtao` and
  `-rtao2`, frame dumps and pass traces with the AO texture's readers marked):
  - Unreal applies the frame's AO, SSAO or the ray traced one in its place, in a composite (PS `b9a947d6`, a
    full-screen triangle, before the lights): alpha = 1 + Intensity × (AO.x − 1) for every lit pixel, blended as
    color × alpha (blend ONE, SRC_ALPHA; Intensity 1). It runs under SSAO too. The ray traced AO texture is RGBA16F
    (.x the AO, .y and .z hit data, .w 0) and alternates between two textures every frame: it is also the denoiser's
    history.
  - Its readers: the denoiser's last pass (CS `8a83f898`), the composite (t1), the ray traced reflections' composite
    (PS `a9bea77f`, t14) and the game's **character pass** (PS `0ce72bea`, t2), the last of them. Under SSAO the light
    passes (`7da0bd62`, `f0a5f0fd`) read the AO too.
  - The character pass, on the pixels of characters (custom stencil 1 to 5 where the custom depth is the scene's),
    divides the color, by then the composite's base × AO plus the lights and reflections, by max(√AO, 1e-4), then
    draws the toon outline from four neighbors. SSAO never goes below 0.5 (at most ×1.41); the ray traced AO reaches 0
    on 5% of character pixels, so the division multiplies the lit parts by up to 10,000: the glowing rims (final
    luminance up to 29,752). Where the composite left the characters alone (the add-on's composite skipping them),
    the whole character blew up and bloom spread a white haze over the screen.
  - Every lit pixel is shading model 1 (default lit), so no shading model mask can single out the characters.
    GBufferB.a's flags: the static scene has 0xC0, the characters and the other movable objects (benches, shutters,
    the stroller, doors) 0x80. Roughness, specular and metallic do not separate characters from shutters.
  - The fix (AoFix, `src/rt_ao_fix.hlsl`): at the composite's draw a compute pass changes the AO texture in place,
    before any reader: clamped to 0..1, and on pixels without flag 0x40, AO' = 1 − share × (1 − AO). With share 0 the
    characters look as under SSAO (frame dump: final luminance mean 0.097 and max 4.8 against SSAO's 0.086 and 3.5;
    the static scene keeps the ray traced AO). On the characters SSAO averages 0.83 (5th percentile 0.64) and the ray
    traced AO 0.52 (0): share 0.35 gives 0.83 (0.65), SSAO's strength, and a division of at most ×1.24. As the texture
    is the denoiser's history, the change fed back (the characters' raw AO rose from 0.52 to 0.76 within seconds); the
    original is copied away before the change and copied back after the character pass (or at the TAA if that pass
    does not come). The pass costs about 0.03 ms; the ray traced AO itself 0.8 ms (105 against 114 fps). Clamping
    alone changes nothing.
  - Ray traced AO against SSAO on the static scene (luminance ratio of frame dumps, characters masked out): median
    1.00, 5th percentile 0.62, 95th 1.26; darker in creases, ledges, window frames and pillar edges, lighter on open
    walls where SSAO darkens a little.
- Ray traced GI (2026-11-05, Paulownia Mall, `captures/shots/2026-11-05-gi`; ray traced AO, shadows, translucency and
  the game's reflections on):
  - `r.RayTracing.GlobalIllumination`: -1 the post process volume's, 0 off, 1 brute force, 2 final gather (the help
    text in the executable); the 4.27 set of `.SamplesPerPixel`, `.MaxBounces`, `.ScreenPercentage` (50),
    `.MaxLightCount`, `.Lights.*` and `.FinalGather.*` is there too.
  - It adds a 960x540 ray pass (brute force; final gather three), three denoiser passes (`aeec89b8`, `e1442b85`,
    `15e25ad9`) and swaps the AO composite for its GI permutation (PS `97b1c439`): scene color × AO (t2, RGBA16F
    1920x1080) + GI (t3, RGBA16F 1920x1080) × diffuse color (base color × (1 − metallic), from GBufferB t0 and
    GBufferC t1). The add-on's AO correction did not run there, so the characters went through the character pass's
    division with the raw AO again: the orange-gold glow of the first session was that, amplifying the bounce light.
  - With the correction at the GI composite too, the characters look right with all of the GI (the GI is 1 to 2% of
    their brightness on average); a share for them (`gichars=` in dev\rt.txt) is not needed.
  - Cost at Performance (GPU busy): GI off 9.33 ms (105 fps), final gather 11.56 ms (85 fps, +2.2 ms), brute force
    14.97 ms (66 fps, +5.6 ms). The static scene against GI off: median 1.012 to 1.014; 3.5% of 32x32 blocks 10% or more
    brighter; the strongest are dim surfaces facing away from the lights (the fountain's upper bowl, 1.5x; a pillar
    beside a lit sign, 1.9x with final gather). Single GI fireflies (up to 10) come out of DLSS at ordinary values.
  - Setting `RayTracedGI` (final gather, off by default).
- DLSS Ray Reconstruction (2026-11-05 to 11-07, Paulownia Mall, Performance; `captures/shots/2026-11-05-rr`,
  `captures/shots/2026-11-07-rr-trees`, `captures/clips/2026-11-07-rr-trees`):
  - NGX feature DLSSD (`nvngx_dlssd.dll` 310.9.1), created with the unified denoiser, the roughness packed in the
    normals' .w, hardware depth and the flags MVLowRes, DepthInverted and IsHDR. It takes no exposure texture and no
    auto-exposure (the integration guide, 3.7), only the pre-exposure; NVIDIA's default preset for every mode. Each
    feature has its own NGX parameter block: with a shared one, super resolution after a switch back read Ray
    Reconstruction's stale matrix pointers and NGX warned "WorldToScreenMatrix not invertible" every frame (2a3d828).
  - Guides (`src/rr_guides.hlsl`, RGBA16F at the input size). The base pass binds six render targets; GBufferA
    (R10G10B10A2, normal × 0.5 + 0.5), GBufferB (B8G8R8A8: metallic, specular, roughness, shading model | flags << 4)
    and GBufferC (B8G8R8A8 sRGB, base color) are captured at that bind, their states followed through the barriers.
    Diffuse albedo base × (1 − metallic), as Unreal's DiffuseColor; specular albedo the guide's EnvBRDFApprox2 of
    F0 = lerp(0.08 × specular, base, metallic), roughness² and N·V (view space, the view ray from the projection);
    world-space normals with the linear roughness. Sky (reverse-Z depth 0) and unlit pixels get NVIDIA's defaults
    (albedo 0.5, specular 0, normal and roughness 0).
  - Matrices from the View uniform buffer: rows 0-3 TranslatedWorldToClip (jittered), rows 12-15
    TranslatedWorldToView (the rotation, no translation); ViewToClip = (that rotation)ᵀ × TranslatedWorldToClip
    (P00 1.3032, P11 2.3168 at 16:9, near plane 10, the jitter in row 2).
  - Jitter: at least 32 phases (the guide), within the game's signed-byte limit of 127 × scale²: 31 at Performance.
  - Unreal's denoisers: `r.Reflections.Denoiser`, `r.AmbientOcclusion.Denoiser` and `r.Shadow.Denoiser` are 2 in the
    game (Unreal's screen space denoiser), `r.DiffuseIndirect.Denoiser` and `r.RayTracing.GlobalIllumination.Denoiser`
    (a reference) 1. GPU busy (2026-11-05): super resolution 9.37 ms; Ray Reconstruction with all of Unreal's
    denoisers 11.24; without the reflections' 10.94; without the shadows' too 9.60; without the AO's too 9.12. The
    ray traced GI without its denoiser cost 4.5 ms more (13.64).
  - Why (2026-11-07, `captures/shots/2026-11-07-gi-rr` with its pass traces; Ray Reconstruction on, final gather
    GI): Unreal applies the GI's screen percentage (`r.RayTracing.GlobalIllumination.ScreenPercentage`, 50) only
    while its GI denoiser runs, as that denoiser upsamples. With it the final gather's three ray passes are 960x540,
    960x576 and 552,960 sorted rays (1.62 M rays); without it 1920x1080, 1920x1088 and 2,088,960 (6.25 M, 3.9 times);
    nothing else changes. GPU busy: GI off 9.21 ms, GI with Unreal's denoiser 11.42 (+2.2), raw GI 14.62 (+5.4), GI
    off again 9.23. The screenshots' static parts: raw against denoised GI 0.65 of 255 mean difference (two shots of
    one state 0.41, GI against none 1.44), the raw GI 0.3 brighter. So under Ray Reconstruction the GI keeps Unreal's
    denoiser; its stability in motion was not measured.
  - How much bounce light the final gather leaves out (2026-11-07, `captures/shots/2026-11-07-gi-reference`, a busy
    view of the mall's arcade; dev\rt.txt `gibounces= gispp= gisky= gilights=`; the game's own values -1, -1, 0, 256).
    A near-reference: brute force with 3 bounces, 4 samples per pixel, the sky light evaluated and up to 256 lights
    (27.1 ms against 9.15 with GI off). Displayed luminance against GI off, 32x32 blocks of static scenery only (79%
    of the frame): final gather median +1.1%, mean +2.1%, 90th percentile +5.5%, 99th +22.6%; brute force at the
    game's settings +1.3, +2.5, +6.0, +24.1%; the reference +2.0, +2.8, +8.0, +28.0%. The reference adds 5% or more
    over the final gather on 3.1% of the static frame, 10% or more on 0.7%: a faint sky bounce on the arched upper
    facade, a little more in recesses. Here the light is direct light and the game's own fill, lit for a game without
    GI, so a better GI (ReSTIR GI with a radiance cache converges to the same reference) would mostly be cleaner, not
    brighter. Darker places (Tartarus, night) not measured yet.
  - The setting (`RayReconstruction`, 174128a): while Ray Reconstruction runs (DLSS and the setting on, and it ran
    within the last 30 frames) the first three are held at 0; the setting off or F9 give them back at once. Menus and
    loading screens skip DLSS for single frames; before the 30-frame grace that flipped them six times in six seconds
    on the way to the title screen.
  - The image (2026-11-07, the potted trees beside the shutter, still camera; ray traced shadows, AO and translucency
    on, the game's reflections on). The user: the trees "look terribly noisy with ray reconstruction off and perfect
    with it on". Screenshots on, off, on: under Unreal's denoisers the trees' fine luminance variation (std of a 3x3
    Laplacian) is 16 to 18% higher and the gaps between leaves lighter (50% of pixels under 40 of 255 against 57%);
    under Ray Reconstruction flat textures are about 10% softer by the same measure (the shutter). Recorded with
    ffmpeg's ddagrab (scRGB, the game capped at 60 fps, every frame) and mapped to SDR like the screenshots, the
    per-pixel temporal standard deviation of the luminance over 120 frames: right tree 1.12 and 1.17 (off, twice)
    against 0.41, the middle tree's top 1.28 and 1.26 against 0.43, the shutter, which has no ray traced noise, 0.26 to
    0.28 in all three. The floor around the lit tile flickers under Unreal's denoisers too. PresentMon: 9.10 ms
    (109.6 fps) against 9.25 ms (107.7 fps).
  - Distribution: the guide's chapter 4.2 says the SDK package's DLLs must not be distributed and to ask NVIDIA for a
    distributable one; that text is from the NDA package and about its debug overlays. The public SDK's release
    `nvngx_dlssd.dll` is under the same NVIDIA RTX SDKs license as `nvngx_dlss.dll` (1c: the SDK's software may be
    distributed in object code as part of an application with material additional functionality), so the release
    zip carries both.
  - Recording HDR with ffmpeg (9.0.1): ddagrab's 10-bit format is the SDR picture (sRGB of scRGB clipped at 80 nits,
    while half of this scene is brighter), its 16-bit format scRGB. ffmpeg's converter clamps that float input to 0..1
    (to any planar float format), so the frames go to disk raw, about 1 GB/s at 1920x1080 and 60 fps: 5 s bursts keep
    up; 28 s in one go fell to 36 fps, and a fourth burst in a row lost three of every four frames once Windows' write
    cache had filled. `-fps_mode passthrough` with `dup_frames=0` writes each new frame once.
