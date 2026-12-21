Persona 3 Reload DLSS @VERSION@
https://github.com/masonpetrosky/Persona3ReloadDLSS

A ReShade add-on that replaces Persona 3 Reload's temporal anti-aliasing with NVIDIA DLSS: DLAA at native
resolution, or DLSS upscaling from a lower render resolution (Quality, Balanced, Performance, Ultra Performance).
It also adds NVIDIA Reflex and can lift the game's 120 FPS limit.

Requirements
------------
- An NVIDIA RTX graphics card (RTX 20 series or newer) and a current driver.
- Persona 3 Reload on Steam (tested with Steam build 22672075 in December 2026). Other stores are untested.
- ReShade 6.9.1 *with full add-on support* (https://reshade.me, the "with full add-on support" download),
  installed for P3R.exe in P3R\Binaries\Win64 with DirectX 10/11/12. It goes there as dxgi.dll.

Installing
----------
1. Open the game's folder: in Steam, right-click Persona 3 Reload > Manage > Browse local files.
2. Extract this zip there, so its P3R folder merges with the game's. P3R\Binaries\Win64 then holds
   Persona3ReloadDLSS.addon64, Persona3ReloadDLSS.ini and the Persona3ReloadDLSS folder (NVIDIA's nvngx_dlss.dll and
   nvngx_dlssd.dll, this file and the licenses), next to ReShade's dxgi.dll.

When updating the standalone version you can keep Persona3ReloadDLSS.ini. To try the Enhanced beta,
back up the old file and use the included INI first. See START HERE.txt in the Enhanced archive.

Using it
--------
The defaults below are for the standalone DLSS archive. The enhanced ZIP starts in Quality with shadows, AO and
Ray Reconstruction enabled. See START HERE.txt in that ZIP for the complete setup.
- F9 switches between DLSS and the game's TAA and remembers the choice (not while Alt, Ctrl or Shift is held).
- The Home key opens the ReShade overlay; its Add-ons tab has the settings, which apply at once and are saved to
  Persona3ReloadDLSS.ini (each one is described there):
  - Mode: DLAA (100%, the default) for image quality; Quality (67%), Balanced (58%), Performance (50%) or Ultra
    Performance (33%) render at a lower resolution and let DLSS upscale, for more frames.
  - Leave Super Resolution on Auto. It prefers K on RTX 20 and 30. On newer cards the bundled SDK picks
    K for DLAA, Quality and Balanced, M for Performance and L for Ultra Performance. E is a manual legacy option.
  - Reflex: NVIDIA Reflex low-latency mode, on by default.
  - Frame rate cap: the game's own options stop at 120 FPS. A cap here replaces the game's limit, for example 237 on
    a 240 Hz display with G-SYNC or FreeSync; 0 keeps the game's.
  - Texture mip bias and jitter phases: set as NVIDIA's DLSS guide asks, by default.
  - Blue-noise SSAO: on by default. The game's ambient occlusion noise would leave a fine lattice on skin and in
    corners under DLSS; this replaces it with blue noise that changes every frame.
  - Ray-traced shadows: off by default. The game has ray tracing on but leaves its shadows off; this turns them on
    for sharper, more defined shadows, at about 1.5 ms a frame (more at higher render scales). Needs an RTX card.
  - Ray-traced AO is off by default. On RTX cards, it checks material visibility to prevent false contours
    on layered meshes. Character shading keeps 35% of the occlusion by default to fit the game's toon shading.
    If material checks are unavailable, the game keeps its original AO.
  - DLSS Ray Reconstruction replaces DLSS Super Resolution and denoises the game's shadows, AO and reflections
    while active. Its separate preset defaults to NVIDIA's choice (F in 310.9.16). D, E and F can be selected
    manually. Try a higher render scale if fine detail looks soft.
    This requires nvngx_dlssd.dll. The enhanced archive enables this, shadows, AO and Quality together.
- ReShade.log in P3R\Binaries\Win64 has the add-on's messages, prefixed [P3RDLSS].

HDR
---
Install the RenoDX UE Extended add-on separately for HDR. The Persona 3 Reload HUD fix corrects a brief bright
shape over the minimap when resuming the game. The enhanced ZIP includes the HUD fix.
For native DLAA with Ray Reconstruction or ray-traced AO, use the tested UE Extended build
(0.2026.1212.1000, SHA-256 6fd4a8fc6214361ef26acf302aa55343156da563ca6fd0e9b3e0225d631ebd94).
Keep the name renodx-ue-extended.addon64 and its default format upgrades. The log should say
"RenoDX UE Extended material lookup active." If the version is unrecognized, the overlay explains
when the add-on falls back to regular DLSS, the game's AO and its denoisers. At the default upgrade
setting, Quality and lower resolutions can still use both effects. The requested settings are retained.

Not getting more frames?
------------------------
- DLAA is for image quality and costs a little more than the game's TAA. For frames, choose an upscaling mode.
- At 120 FPS the game's limit is reached; set a frame rate cap to go higher.
- Where the CPU is the limit, a lower render resolution cannot help much.
- Presets M and L cost more than K, much more on RTX 20 and 30 cards.

Troubleshooting
---------------
- The game does not start or the overlay does not list the add-on: make sure ReShade is the "full add-on support"
  version, 6.9.1, and that no other DLSS or upscaler mod is installed in P3R\Binaries\Win64.
- Include the relevant ReShade.log lines, GPU, driver and settings when reporting problems. Remove personal paths.

Uninstalling
------------
Delete Persona3ReloadDLSS.addon64, Persona3ReloadDLSS.ini and the Persona3ReloadDLSS folder from
P3R\Binaries\Win64.

Known limitations
-----------------
- Tested on one machine: RTX 5070 Ti, 4K, HDR with RenoDX. A game update can break it; it then leaves the game's TAA
  in place (the overlay shows what it could not find).

Licenses
--------
The add-on's own code is MIT licensed (licenses\LICENSE.txt). Persona3ReloadDLSS.addon64 contains NVIDIA's DLSS SDK
library, and nvngx_dlss.dll and nvngx_dlssd.dll are NVIDIA's DLSS and DLSS Ray Reconstruction runtimes; all are under
NVIDIA's RTX SDKs license (licenses\NVIDIA-RTX-SDKs-LICENSE.txt). The add-on also contains NVIDIA's NVAPI library (licenses\NVAPI-LICENSE.txt)
and code from ReShade (licenses\ReShade-LICENSE.md), and uses Dear ImGui's headers (licenses\ImGui-LICENSE.txt).
The HDR material lookup includes code from RenoDX, gtl and Abseil. See licenses\MaterialNotices.txt.
This software contains source code provided by NVIDIA Corporation.
The project is independent of ATLUS, SEGA and NVIDIA. Persona is a trademark of ATLUS.
NVIDIA, DLSS and Reflex are trademarks of NVIDIA Corporation.
