Persona 3 Reload Enhanced @VERSION@
Ray-traced shadows and ambient occlusion | @CHANNEL@

This archive combines Persona 3 Reload DLSS, the HUD fix and NVIDIA's DLSS
310.9.16 release runtimes. It starts in Quality with ray-traced shadows,
ray-traced ambient occlusion (AO), Ray Reconstruction and Reflex enabled.
The character AO setting is 0.35. The game keeps control of its existing
reflections. The add-on adds no global illumination or ray-traced glass.

This is an opt-in build for the Steam version. Testing focused on Paulownia
Mall at 4K HDR on one RTX 5070 Ti. Combat, cutscenes, long sessions and
lower-memory GPUs still need broader testing. For the stable 0.1.1 files,
visit https://github.com/masonpetrosky/Persona3ReloadDLSS/releases/tag/v0.1.1

Before installing
1. Close the game. Open the installation folder from Steam using Manage >
   Browse local files. Back up the files you plan to replace under
   P3R\Binaries\Win64, including your INIs.
2. Use the 64-bit ReShade 6.9.1 build with full add-on support from
   https://reshade.me for P3R.exe, DirectX 10/11/12. A single copy of
   dxgi.dll in P3R\Binaries\Win64 is enough. Remove duplicate loaders.
3. Copy the P3R folder in this ZIP into the game folder. Allow the two
   P3R folders to merge. The game needs an NVIDIA RTX card and a current
   driver. Keep the NVIDIA DLLs together in the Persona3ReloadDLSS folder.
4. Upgrading from 0.1.1? Use the included Persona3ReloadDLSS.ini first.
   An old INI can leave the new effects off. Copy your preferred frame cap
   and other custom settings back after testing. Do not install the separate
   DLSS or HUD fix packages over this one.

Display and performance
* For HDR, enable Windows HDR and install RenoDX UE Extended separately.
  Current builds are at https://github.com/marat569/renodx/releases/tag/snapshot
  Put renodx-ue-extended.addon64 beside the two Persona add-ons. Use one
  HDR conversion. Home > Add-ons opens the settings. The test display used
  203 nits for paper white and UI, with a 1000-nit peak. Set peak brightness
  to match your own display. The included HUD fix handles the minimap mask.
  The tested UE Extended build is 0.2026.1212.1000. See the DLSS manual for
  its exact hash. A different build can pause Ray Reconstruction and ray-traced
  AO at full resolution to protect the material inputs. Leave the default
  texture upgrades enabled and use Quality if you see this warning.
* For more than 120 FPS, enter a frame rate cap in the DLSS add-on. With VRR
  use a few frames below refresh, such as 237 at 240 Hz. The portable INI
  leaves FrameRateCap=0 so it starts with the game's own limit.
* F9 toggles DLSS and Ray Reconstruction together. Shadows and AO have
  independent controls. Keep Ray Reconstruction on with the enhanced lighting.
  Its default is F in the bundled SDK. Performance (50%) reduces GPU load.
* AO checks material visibility on every surface to avoid false shadows from
  hidden mesh layers. Switching AO off returns the material setting to the game.
* Check ReShade.log for [P3RDLSS], a created feature showing "RR" and
  frames with zero failures. On unsupported views the game can use TAA.
* To report a problem, include your GPU, driver, resolution, HDR and DLSS
  settings, location and steps to reproduce. Share relevant log lines with
  personal paths removed. No saves are needed.
  https://github.com/masonpetrosky/Persona3ReloadDLSS/issues

Removal
Close the game. In P3R\Binaries\Win64 remove Persona3ReloadDLSS.addon64,
Persona3ReloadHudFix.addon64, their two matching folders, Persona3ReloadDLSS.ini
and Persona3ReloadHudFix.ini if present. Restore your backup or reinstall
the 0.1.1 files. Remove the beta folders first to avoid leaving extra DLLs.
Keep shared ReShade and RenoDX files if other mods use them. Leave saves alone.
The individual manuals and license notices are in the two add-on folders.
