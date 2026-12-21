// Persona 3 Reload DLSS
// ReShade add-on that replaces Persona 3 Reload's temporal anti-aliasing, Unreal Engine 4.27's TAA compute pass, with
// NVIDIA DLSS. At the TAA dispatch it hands DLSS the pass's own scene color and depth, motion vectors made from the
// game's velocity buffer, the camera jitter and the eye adaptation exposure, writes the result into the pass's output
// (which bloom, the tonemapper and the next frame read) and skips the original dispatch. While DLSS runs, the
// engine's camera jitter gets more phases (r.TemporalAASamples). docs/recon.md has the pass's bindings and constants.
// SPDX-License-Identifier: MIT

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <locale.h>
#include <share.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "console_variables.hpp"
#include "descriptors.hpp"
#include "dlss.hpp"
#include "dlss_models.hpp"
#include "hdr_materials.hpp"
#include "reflex.hpp"
#include "rt_capture.hpp"
#include "state_tracking.hpp"
#include "kMotionVectorsCs.h"
#include "kRtAoCompositePs.h"
#include "kRtAoFixCs.h"
#include "kRrGuidesCs.h"
#include "kPtPrimaryCs.h"
#include "kPtTestLib.h"
#include "kPtDebugLib.h"

extern "C" __declspec(dllexport) const char* NAME = "Persona 3 Reload DLSS";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Adds DLSS, DLAA, Reflex, a frame rate cap, ray-traced shadows and ambient occlusion. Uses the NVIDIA DLSS SDK.";

using namespace reshade::api;
using p3rdlss::RegisterKind;

namespace {

namespace fs = std::filesystem;

// --- The game's TAA pass (docs/recon.md) -----------------------------------------------------------------------

// TAAStandalone.usf MainCS, by the digest in its DXIL container's HASH part. Two permutations with the same bindings
// and the same constants at the offsets below: the game's own, and the engine's temporal upsampling pass, which runs
// with r.TemporalAA.Upsampling 1 (here at 100%) and jitters the camera with a uniform Halton sequence.
struct TaaPermutation {
  uint8_t hash[16];
  const char* name;
};
constexpr TaaPermutation kTaaPermutations[] = {
    {{0x20, 0x31, 0x52, 0x69, 0x4a, 0xc6, 0xf5, 0xd3, 0xb9, 0x8e, 0x54, 0x64, 0x59, 0x8f, 0x56, 0x69}, "the game's TAA"},
    {{0x97, 0x9c, 0x50, 0xe3, 0x4b, 0x73, 0x23, 0xab, 0x38, 0xa4, 0x0f, 0x49, 0x66, 0x67, 0xbf, 0xfd},
     "the engine's temporal upsampling"},
    // The upsampling permutation for a render scale below 100% (logged at 67%: docs/recon.md); stock 4.27 picks the
    // permutation by the screen percentage's range.
    {{0xa8, 0x2d, 0x5a, 0xd9, 0x88, 0xf3, 0x4a, 0xe2, 0x5a, 0x19, 0x1b, 0x7f, 0x4c, 0xf3, 0x47, 0x8c},
     "the engine's temporal upsampling below 100%"},
};
constexpr int kNotTaa = -1;

// Its registers.
constexpr uint32_t kEyeAdaptationSrv = 0;  // 1x1 R32G32B32A32_FLOAT; x = the exposure the tonemapper applies
constexpr uint32_t kSceneColorSrv = 1;     // InputSceneColor, linear HDR
constexpr uint32_t kDepthSrv = 2;          // the scene depth (its depth plane), reverse Z
constexpr uint32_t kVelocitySrv = 3;       // GBufferVelocityTexture; a 1x1 dummy in the planar reflection's TAA
constexpr uint32_t kHistorySrv = 5;        // HistoryBuffer[0], at the output size
constexpr uint32_t kOutputUav = 0;         // the new history, which is the pass's output
constexpr uint32_t kGlobalsCbv = 0;        // $Globals, a root constant buffer
constexpr uint32_t kViewCbv = 1;           // View (FViewUniformShaderParameters), a root constant buffer

// Offsets in bytes.
constexpr uint32_t kCameraCut = 8;              // $Globals: int bCameraCut
constexpr uint32_t kClipToPrevClip = 1952;      // View: float4x4 ClipToPrevClip, rows, without jitter
constexpr uint32_t kTemporalAAJitter = 2016;    // View: float4, xy = this frame's jitter in clip units
constexpr uint32_t kViewRectMin = 2064;         // View: float4
constexpr uint32_t kViewSizeAndInvSize = 2080;  // View: float4
constexpr uint32_t kPreExposure = 2164;         // View: float, the exposure the scene color is stored with
// View: float4 TemporalAAParams, x = the TAA sample index, y = the sample count (the engine's parameter metadata
// registers it at 0x980, as it registers TemporalAAJitter at 0x7E0 = 2016).
constexpr uint32_t kTemporalAAParams = 2432;
constexpr uint32_t kViewBegin = kClipToPrevClip;  // the part of View the add-on reads
constexpr uint32_t kViewEnd = kTemporalAAParams + 16;

// What the add-on reads from the TAA's constant buffers.
struct TaaConstants {
  bool camera_cut = false;
  float clip_to_prev_clip[16] = {};
  float jitter[2] = {};  // clip units
  float view_rect_min[2] = {};
  float view_size[4] = {};  // width, height, 1 / width, 1 / height
  float pre_exposure = 1.0f;
  float taa_params[4] = {};  // TemporalAAParams: sample index (as the passes saw it), sample count
  // View's first rows (the 2026-11-05 traces: rows 0-3 TranslatedWorldToClip, with the jitter; rows 12-15
  // TranslatedWorldToView, a rotation without translation), row major for row vectors, for Ray Reconstruction.
  float translated_world_to_clip[16] = {};
  float translated_world_to_view[16] = {};
  // Unreal 4.27's next View member, WorldToClip: Translate(PreViewTranslation) * TranslatedWorldToClip, so its first
  // three rows are TranslatedWorldToClip's and its fourth gives the camera (path tracing, stage 0: checked there).
  float world_to_clip[16] = {};
};
constexpr uint32_t kTranslatedWorldToClip = 0;     // View: float4x4, bytes 0-63
constexpr uint32_t kWorldToClip = 64;              // View: float4x4, bytes 64-127
constexpr uint32_t kTranslatedWorldToView = 192;   // View: float4x4, bytes 192-255

// motion_vectors.hlsl's root constants (b0).
struct MotionConstants {
  float clip_to_prev_clip[16];
  float view_size_and_inv_size[4];
  float view_rect_min[2];
  uint32_t mode;
  uint32_t unused;
};
static_assert(sizeof(MotionConstants) == 24 * 4);

struct __declspec(uuid("6d2f8a41-93c7-4e5b-a0d6-1f4b7c9e2a58")) CmdData {
  pipeline current = {0};  // the pipeline state the game set last
  int taa = kNotTaa;       // its TAA permutation (kTaaPermutations), if it is one
  bool taa_like = false;   // development: its shader declares TAAStandalone's registers (DeclaresTaaRegisters)
  // The root constant buffers the game set (SetComputeRootConstantBufferView) for the compute root signature
  // `cbv_layout`, by root parameter. The descriptor tracking only covers descriptor tables.
  pipeline_layout cbv_layout = {0};
  std::vector<buffer_range> cbvs;
  uint32_t cbv_set = 0;  // which of them (bits by root parameter) were set since the list's last ray dispatch
  // The same for the graphics root signature (the SSAO pass's constants; the development pass trace).
  pipeline_layout gfx_cbv_layout = {0};
  std::vector<buffer_range> gfx_cbvs;
  // Development: the SSAO pass's output to copy at this list's next command (DevAoCopy), and its frame.
  resource ao_dump = {0};
  uint64_t ao_dump_frame = 0;
  // Development: the AO composite's render target, the same way (the scene color after the composite).
  resource aoc_after = {0};
  uint64_t aoc_after_frame = 0;
  bool in_render_pass = false;  // between the game's BeginRenderPass and EndRenderPass (no dispatches of ours there)
  bool ao_restore_next = false;  // the game's character pass was this list's last draw: the AO goes back (AoRestore)
};

// --- Settings (Persona3ReloadDLSS.ini next to the add-on) ------------------------------------------------------

struct Config {
  std::atomic<bool> enabled{true};
  std::atomic<int> preset{dlss_models::kAuto};
  std::atomic<int> rr_preset{dlss_models::kSdk};
  int toggle_key = VK_F9;
  // The engine's camera jitter phases (r.TemporalAASamples) while DLSS runs; 0 keeps the game's. The game sets 2 in
  // the places seen so far, too few for DLSS, which wants 8 or more.
  int jitter_phases = 16;
  // While DLSS runs, the engine renders through its temporal upsampling path (r.TemporalAA.Upsampling 1, at 100%),
  // which jitters the camera with a uniform Halton sequence over the whole pixel, the pattern NVIDIA trains DLSS on.
  // The game's own TAA path bends Halton into a Gaussian disc that never samples the pixel's corners.
  bool upsampling_path = true;
  // The texture mip bias on that path while DLSS runs (r.ViewTextureMipBias.Offset; the engine's default there is
  // -0.3, the game's own path uses 0). NVIDIA's DLSS guide (3.5): native bias + log2(render / display width) - 1, so
  // -1 for DLAA; less negative if fine textures shimmer, never above 0.
  float mip_bias = -1.0f;
  // NVIDIA Reflex low-latency mode (reflex.hpp), whether DLSS runs or not.
  bool reflex = true;
  // A frame rate cap in place of the game's, 0 to keep the game's. The game's frame rate option sets
  // rhi.SyncInterval (VSync on every other refresh: 120 on a 240 Hz screen) and t.MaxFPS; with a cap the add-on
  // presents on every refresh and caps through Reflex's sleep (or t.MaxFPS without Reflex).
  float frame_rate_cap = 0.0f;
  // DLSS's quality mode, the render scale while DLSS runs (r.ScreenPercentage, on the upsampling path): kModes.
  int mode = 0;
  // Development: a render scale of its own in place of the mode's (0: the mode's), and the log of TAA-like passes
  // (LogTaaPass). Both read at load.
  float render_scale = 0.0f;
  bool log_taa_passes = false;
  bool game_exposure = true;  // give DLSS the game's eye adaptation instead of letting it estimate an exposure
  int motion_mode = 0;        // development: 0 the game's velocity and camera motion, 1 camera motion only, 2 zero
  // While DLSS runs, SSAO's noise is spatiotemporal blue noise instead of the game's 4x4 tile (SSAO below).
  std::atomic<bool> ssao_blue_noise{true};
  // Shadows from the game's ray tracing instead of its shadow maps: r.RayTracing.Shadows held at 1 (the game keeps
  // its ray tracing on but this at 0).
  std::atomic<bool> rt_shadows{false};
  // The same for ambient occlusion (r.RayTracing.AmbientOcclusion held at 1; the game leaves it at 0).
  std::atomic<bool> rt_ao{false};
  // The share of the ray traced occlusion the characters (and the other movable objects) keep, 0 to 0.5: the game's
  // character pass divides their color by the square root of the AO, made for SSAO's 0.5 to 1 (AoFix below). 0.35
  // matches SSAO's strength on them in Paulownia Mall.
  std::atomic<float> rt_ao_characters{0.35f};
  // Global illumination from ray tracing, by final gather (r.RayTracing.GlobalIllumination held at 2; 1 would be the
  // brute force method, 2.5 times as expensive for no visible gain in Paulownia Mall). The characters keep all of it:
  // what broke them under it was the AO (AoFix runs at the GI composite too).
  std::atomic<bool> rt_gi{false};
  // The same for translucency (r.RayTracing.Translucency held at 1; the game's -1 leaves it to the post process).
  std::atomic<bool> rt_translucency{false};
  // DLSS Ray Reconstruction in place of super resolution: it also denoises the ray traced lighting, from guide buffers
  // made from the G-buffer (rr_guides.hlsl), so while it runs Unreal's own denoisers of the ray traced reflections, AO
  // and shadows are off (ApplyEngineVariables). The ray traced GI keeps Unreal's: without its denoiser Unreal traces the
  // GI at full resolution instead of half (r.RayTracing.GlobalIllumination.ScreenPercentage only applies with it), 3.9
  // times the rays and 3.2 ms more in Paulownia Mall, for no visible difference (docs/recon.md).
  std::atomic<bool> ray_reconstruction{false};
  // Development: frame and shader dumps for offline analysis (DevDump below), read at load.
  bool dev_dumps = false;
};

Config g_config;

// DLSS's quality modes as render scales (NVIDIA's ratios).
struct QualityMode {
  const char* name;
  float scale;
};
constexpr QualityMode kModes[] = {
    {"DLAA (100%)", 1.0f},          {"Quality (67%)", 2.0f / 3.0f},          {"Balanced (58%)", 0.58f},
    {"Performance (50%)", 0.5f}, {"Ultra Performance (33%)", 1.0f / 3.0f},
};
constexpr int kModeCount = static_cast<int>(std::size(kModes));

// The render scale while DLSS runs: the development override, else the mode's.
float RenderScale() {
  return g_config.render_scale > 0.0f ? g_config.render_scale : kModes[g_config.mode].scale;
}
HMODULE g_module = nullptr;
fs::path g_addon_dir;  // the game's Binaries\Win64
fs::path g_data_dir;   // Persona3ReloadDLSS in it: nvngx_dlss.dll and NGX's logs
fs::path g_ini_path;

device* g_device = nullptr;
p3rdlss::Dlss g_dlss;
std::mutex g_dlss_mutex;  // g_dlss once NGX started, and the add-on's resources below

// NGX starts on a thread of its own once the game's swap chain exists (StartNvidia): Unreal first creates a device
// only to test the adapter and releases it again, which unloads the add-on. Until g_nvidia_ready, g_dlss belongs to
// that thread and the game keeps its TAA.
std::thread g_nvidia_thread;
std::atomic<bool> g_nvidia_started{false};
std::atomic<bool> g_nvidia_ready{false};
std::atomic<bool> g_dlss_available{false};
std::atomic<uint64_t> g_nvidia_start_ms{0};

// r.TemporalAASamples' values ([0] the game thread's, [1] the render thread's, which the jitter uses), found by the
// NVIDIA thread; g_jitter_detail says how, readable once g_nvidia_ready.
std::atomic<int32_t*> g_taa_samples{nullptr};
std::string g_jitter_detail;
// r.TemporalAA.Upsampling's values in the same layout, and what they were when found (put back whenever DLSS does not
// run, so F9 compares with the game's own TAA path); g_upsampling_detail says how, readable once g_nvidia_ready.
std::atomic<int32_t*> g_taa_upsampling{nullptr};
int32_t g_upsampling_game[2] = {0, 0};
std::string g_upsampling_detail;
// r.ViewTextureMipBias.Offset (a float variable) in the same layout and the same way.
std::atomic<float*> g_mip_bias_offset{nullptr};
float g_mip_bias_game[2] = {0.0f, 0.0f};
std::string g_mip_bias_detail;

// An engine variable the add-on overrides at times while the game may change it too (from its options): the game's
// own values are followed (a value the add-on did not write is the game's) and put back when the override ends.
template <typename T>
struct EngineVariable {
  std::atomic<T*> values{nullptr};  // [0] the game thread's copy, [1] the render thread's
  T game[2] = {};                   // the game's values
  T written[2] = {};                // what the values were after the last Apply
  bool overriding = false;
  uint64_t game_writes = 0;         // how often the game wrote it (while overridden: how often it fought the override)
  std::string detail;               // how it was found, readable once g_nvidia_ready

  int copies = 2;  // 1 for a variable registered by reference: the one value the engine reads

  void Found(T* v, int n = 2) {
    copies = n;
    for (int i = 0; i < copies; ++i) game[i] = written[i] = v[i];
    values = v;
  }
  T Game() const { return game[copies - 1]; }  // the game's value (the render thread's copy)
  T Value() const {
    T* const v = values.load();
    return v != nullptr ? v[copies - 1] : T{};
  }
  // `want` while `ours`, the game's values otherwise. True when the game changed its values since the last call.
  bool Apply(bool ours, T want) {
    T* const v = values.load();
    if (v == nullptr) return false;
    bool changed = false;
    for (int i = 0; i < copies; ++i) {
      if (v[i] != written[i]) {  // the game wrote it
        changed = changed || v[i] != game[i];
        game[i] = v[i];
        ++game_writes;
      }
      const T target = ours ? want : game[i];
      if (v[i] != target) v[i] = target;
      written[i] = target;
    }
    overriding = ours;
    return changed;
  }
  void Restore() {
    if (T* const v = values.exchange(nullptr))
      for (int i = 0; i < copies; ++i) v[i] = game[i];
  }
};
// Unreal uses both TAutoConsoleVariable<int32> (two copies) and FAutoConsoleVariableRef (one).
// Resolve once, keeping exactly the storage the engine registered for each variable.
std::string BindEngineInt(const wchar_t* name, EngineVariable<int32_t>& variable, bool boolean = false) {
  int32_t* v = p3rdlss::FindIntConsoleVariable(name, &variable.detail);
  int copies = 2;
  if (v == nullptr) {
    std::string ref_detail;
    v = p3rdlss::FindIntConsoleVariableRef(name, &ref_detail);
    if (v == nullptr) {
      variable.detail += "; " + ref_detail;
      return "not found";
    }
    copies = 1;
    variable.detail = ref_detail;
  }
  if (boolean && (v[0] < 0 || v[0] > 1 || v[copies - 1] < 0 || v[copies - 1] > 1)) {
    variable.detail += "; unexpected boolean value";
    return "unsupported";
  }
  variable.Found(v, copies);
  return std::to_string(variable.Game()) + (copies == 1 ? " (by reference)" : "");
}

EngineVariable<float> g_max_fps;       // t.MaxFPS: the engine's frame rate limit, 0 for none
EngineVariable<int32_t> g_sync_interval;  // rhi.SyncInterval: present on every n-th refresh while VSync is on
EngineVariable<float> g_screen_percentage;  // r.ScreenPercentage: the render scale in percent (development, stage 3)
// r.AmbientOcclusionLevels: SSAO's levels (-1 automatic, 0 off). Development: off from the overlay, to test whether
// the 4x4 grid DLSS shows on skin and in corners comes from SSAO's noise (DevDumps=1).
EngineVariable<int32_t> g_ao_levels;

// Development: the game's ray tracing. Unreal 4.27's ray tracing is on in this game (it builds acceleration structures
// every frame), but every ray traced effect is off; the game also switches them per area (DT_FldRaytraceTable,
// AtlRayTraceEnable; docs/recon.md). Each effect's variable is held at the game's value (-1), off (0) or on (1) from
// the overlay or dev\rt.txt, not saved. The counters are the last frame's ray dispatches and acceleration structure
// builds.
constexpr int kRtCount = 5;
constexpr const wchar_t* kRtVariables[kRtCount] = {L"r.RayTracing.Reflections", L"r.RayTracing.AmbientOcclusion",
                                                   L"r.RayTracing.Shadows", L"r.RayTracing.GlobalIllumination",
                                                   L"r.RayTracing.Translucency"};
constexpr const char* kRtLabels[kRtCount] = {"RT reflections", "RT ambient occlusion", "RT shadows",
                                             "RT global illumination", "RT translucency"};
constexpr const char* kRtKeys[kRtCount] = {"refl", "ao", "shadows", "gi", "transl"};
constexpr int kRtAo = 1;            // r.RayTracing.AmbientOcclusion, also the RayTracedAO setting
constexpr int kRtShadows = 2;       // r.RayTracing.Shadows, also the RayTracedShadows setting
constexpr int kRtGi = 3;            // r.RayTracing.GlobalIllumination: 1 brute force, 2 final gather
constexpr int kRtTranslucency = 4;  // r.RayTracing.Translucency, also the RayTracedTranslucency setting
EngineVariable<int32_t> g_rt_vars[kRtCount];
// Unreal's fast AO forces all hits opaque. It sees the inward-facing outer geometry of toon models
// as solid. Select the engine's material-aware AO permutation whenever we enable the effect.
constexpr const wchar_t* kAoMaterials = L"r.RayTracing.AmbientOcclusion.EnableMaterials";
EngineVariable<int32_t> g_ao_materials;
std::atomic<int> g_dev_ao_materials{-1};  // dev/rt.txt, aomaterials=0 reproduces the fast path
std::atomic<int> g_rt_modes[kRtCount] = {-1, -1, -1, -1, -1};
// Development, for Ray Reconstruction: Unreal's denoisers (dev\rt.txt dnreflections= dnocclusion= dnshadowing=
// dnindirect= dngiray=: -1 the game's, 0 off, 1 the default denoiser, 2 Unreal's screen space one; keys that hold no
// other key, as the parser finds keys anywhere in the text) and the ray traced GI's screen percentage (gipct=, -1 the
// game's).
constexpr int kDenoiserCount = 5;
constexpr const wchar_t* kDenoiserVariables[kDenoiserCount] = {
    L"r.Reflections.Denoiser", L"r.AmbientOcclusion.Denoiser", L"r.Shadow.Denoiser", L"r.DiffuseIndirect.Denoiser",
    L"r.RayTracing.GlobalIllumination.Denoiser"};
constexpr const char* kDenoiserKeys[kDenoiserCount] = {"dnreflections", "dnocclusion", "dnshadowing", "dnindirect",
                                                       "dngiray"};
EngineVariable<int32_t> g_denoisers[kDenoiserCount];
std::atomic<int> g_denoiser_modes[kDenoiserCount] = {-1, -1, -1, -1, -1};
EngineVariable<float> g_gi_percent;  // r.RayTracing.GlobalIllumination.ScreenPercentage
std::atomic<float> g_gi_percent_mode{-1.0f};
// Development: the ray traced GI's quality (dev\rt.txt gibounces= gispp= gisky= gilights=, -1 the game's), for a
// near-reference render (brute force, several bounces, many samples) to measure how much bounce light the final
// gather leaves out.
constexpr int kGiQualityCount = 4;
constexpr const wchar_t* kGiQualityVariables[kGiQualityCount] = {
    L"r.RayTracing.GlobalIllumination.MaxBounces", L"r.RayTracing.GlobalIllumination.SamplesPerPixel",
    L"r.RayTracing.GlobalIllumination.EvalSkyLight", L"r.RayTracing.GlobalIllumination.MaxLightCount"};
constexpr const char* kGiQualityKeys[kGiQualityCount] = {"gibounces", "gispp", "gisky", "gilights"};
EngineVariable<int32_t> g_gi_quality[kGiQualityCount];
std::atomic<int> g_gi_quality_modes[kGiQualityCount] = {-1, -1, -1, -1};
// The RayReconstruction setting (the ini's, then the overlay's), as dev\rt.txt rr= overrides it until "game".
std::atomic<bool> g_rr_from_ini{false};
// While Ray Reconstruction runs, the first kRrDenoisers of Unreal's denoisers above (reflections, AO, shadows) are off
// unless dev\rt.txt or the overlay's development switches say otherwise (ApplyEngineVariables).
constexpr int kRrDenoisers = 3;
std::atomic<bool> g_rr_available{false};    // NGX offers it (nvngx_dlssd.dll, an RTX GPU, a recent driver)
std::atomic<uint64_t> g_rr_last_frame{0};   // g_frame when Ray Reconstruction last ran
std::atomic<uint32_t> g_rt_rays_now{0}, g_rt_builds_now{0}, g_rt_top_now{0};
std::atomic<uint32_t> g_rt_rays_last{0}, g_rt_builds_last{0}, g_rt_top_last{0};
std::atomic<uint32_t> g_rt_ray_width{0}, g_rt_ray_height{0};  // the last ray dispatch's size
std::atomic<bool> g_rt_rays_logged{false};
// Development: the add-on's AO composite in place of the game's (AocDraw below; off unless dev\rt.txt or the overlay
// turns it on): the shading models it skips (bit n: shading model n gets no AO; every lit pixel in the game is default
// lit, 1), and a test of GBufferB.a's upper flag bits (bits 8-15: the flags to test, bits 0-7: the value that skips a
// pixel; 0x4000 skips pixels without flag 0x40, the characters and other movable objects).
constexpr uint32_t kAocSkipDefault = 0, kAocFlagsDefault = 0;
std::atomic<bool> g_aoc_on{false};
std::atomic<uint32_t> g_aoc_skip{kAocSkipDefault};
std::atomic<uint32_t> g_aoc_flags{kAocFlagsDefault};
std::atomic<uint64_t> g_aoc_mask{0};  // the AO texture the composite read last (its t1), for the pass trace
// Whenever the frame's AO is the ray traced one (RayTracedAO, or anything else that turns it on), AoFix corrects that
// texture in place right before the game's composite reads it: clamped to 0..1, and on the characters (pixels without
// GBufferB flag 0x40) only RayTracedAOCharacters of the occlusion, so the game's character pass, which divides their
// color by the square root of the AO, stays within SSAO's range. The original goes back after the character pass
// (AoRestore), as the texture is also the AO denoiser's history for the next frame. Off for development only.
constexpr uint32_t kAoFixControl = 0x4000u << 16;  // rt_ao_fix.hlsl: the pixels without flag 0x40
std::atomic<bool> g_aofix_on{true};
std::atomic<bool> g_aofix_ran{false};  // it ran at the last composite draw
// Development: under ray traced GI, the share of the GI the characters (and other movable objects) keep; 1 leaves the
// GI alone (dev\rt.txt gichars=).
std::atomic<float> g_gi_characters{1.0f};
std::atomic<int> g_ao_restore_armed{0};  // command lists whose next command puts the AO texture back
std::atomic<bool> g_dev_no_ssao{false};

p3rdlss::Reflex g_reflex;  // started by the NVIDIA thread; g_reflex_ready once it has run
std::atomic<bool> g_reflex_ready{false};
std::atomic<int> g_last_permutation{kNotTaa};  // the TAA permutation DLSS replaced last

std::atomic<uint64_t> g_frame{0};
std::atomic<float> g_frame_time_ms{0.0f};
std::atomic<bool> g_reset{true};

// Unreal queues the old screen percentage after a toggle. Leave those few frames to TAA
// without releasing the previous, still useful RR feature and creating a temporary one.
// Bound the grace period so a game override can still settle at an unexpected size.
std::atomic<float> g_requested_scale{0.0f};
std::atomic<uint64_t> g_scale_change_frame{0};
constexpr bool ScalePending(float requested, float observed, uint64_t age) {
  return requested > 0.0f && age < 4 && (observed < requested - 0.01f || observed > requested + 0.01f);
}
static_assert(ScalePending(2.0f / 3.0f, 1.0f, 1));
static_assert(!ScalePending(2.0f / 3.0f, 1366.0f / 2048.0f, 1));
static_assert(!ScalePending(0.5f, 1.0f, 4) && !ScalePending(0.0f, 1.0f, 0));
// At a native -> scaled switch, UE may shrink the render rect several frames
// before reallocating its material buffers. Don't create a throwaway SR feature.
constexpr bool WaitingForMaterials(float requested, bool available, p3rdlss::hdr::Mode mode, uint64_t age) {
  return mode == p3rdlss::hdr::Mode::Unknown && !available && requested > 0.0f && requested < 0.999f && age < 8;
}
static_assert(WaitingForMaterials(0.67f, false, p3rdlss::hdr::Mode::Unknown, 3));
static_assert(!WaitingForMaterials(0.67f, true, p3rdlss::hdr::Mode::Unknown, 3));
static_assert(!WaitingForMaterials(1.0f, false, p3rdlss::hdr::Mode::Unknown, 3));
static_assert(!WaitingForMaterials(0.67f, false, p3rdlss::hdr::Mode::Unknown, 8));
static_assert(!WaitingForMaterials(0.67f, false, p3rdlss::hdr::Mode::UnknownAll, 3));
std::atomic<bool> g_recreate{false};  // release the DLSS feature at the next present, once the GPU is idle
std::atomic<uint64_t> g_failures{0};
constexpr uint64_t kMaxFailures = 5;  // failed evaluations (each recreates the feature) before DLSS turns itself off
std::atomic<uint64_t> g_taa_dispatches{0};  // the main view's TAA dispatches seen
std::atomic<uint64_t> g_dlss_frames{0};
std::atomic<uint64_t> g_last_dlss_frame{0};  // g_frame when DLSS last ran
std::atomic<uint32_t> g_out_width{0}, g_out_height{0};
std::atomic<uint32_t> g_render_width{0}, g_render_height{0};  // DLSS's input size last time it ran
std::atomic<float> g_last_jitter_x{0.0f}, g_last_jitter_y{0.0f};
// DLSS frames whose jitter sat at the pixel's corner (-0.5, -0.5), which no Halton point or the game's disc reaches:
// the engine's signed-byte sample index wrapped past 127 (more than 128 phases, docs/recon.md).
std::atomic<uint64_t> g_corner_jitter_frames{0};

std::shared_mutex g_taa_mutex;
std::unordered_map<uint64_t, int> g_taa_pipelines;  // pipeline handle -> TAA permutation
// Development (RenderScale > 0 at load): the digests of the compute pipelines whose shaders declare TAAStandalone's
// registers (DeclaresTaaRegisters), the only ones whose dispatches LogTaaPass looks at.
using Digest = std::array<uint8_t, 16>;
bool g_diagnostics = false;
std::unordered_map<uint64_t, Digest> g_compute_digests;
std::mutex g_logged_passes_mutex;
std::unordered_set<std::string> g_logged_passes;  // the TAA-like passes logged already (digest and sizes)

// The motion vector pass and its textures, under g_dlss_mutex.
resource g_motion = {0};  // R16G16_FLOAT, render pixels from this frame's position to the previous one
resource_view g_motion_uav = {0};
resource g_exposure = {0};  // 1x1 R32_FLOAT, the exposure DLSS reads
resource_view g_exposure_uav = {0};
pipeline_layout g_mv_layout = {0};
pipeline g_mv_pipeline = {0};
bool g_mv_failed = false;

// Ray Reconstruction's guides (rr_guides.hlsl): RGBA16F at the TAA input's size, under g_dlss_mutex, in
// shader_resource between frames.
resource g_rr_guides[3] = {};  // diffuse albedo, specular albedo, normals with roughness
resource_view g_rr_guide_uavs[3] = {};
pipeline_layout g_rr_layout = {0};
pipeline g_rr_pipeline = {0};

// Path tracing, stage 0 (docs/pathtracing.md), development only: the frame's top-level acceleration structure (its GPU
// address, as ReShade gives acceleration structures), and the primary-ray test against it (pt_primary.hlsl) on
// request (dev\ptprimary.txt), dumped as <frame>_ptprimary_<w>x<h>.bin (the game's depth, ours).
struct SceneBuild {
  uint64_t address = 0;
  uint64_t frame = 0;
  uint32_t instances = 0;
};
std::mutex g_scene_mutex;
SceneBuild g_scene;
std::atomic<bool> g_pt_shell{false};  // dev/dump.txt: "1 shell" records the AO geometry with the frame
std::atomic<int> g_pt_requests{0};  // frames left to try the primary-ray test in
pipeline_layout g_pt_layout = {0};
pipeline g_pt_pipeline = {0};
bool g_pt_failed = false;
resource g_pt_texture = {0};
resource_view g_pt_uav = {0};
struct PtConstants {
  float clip_to_translated_world[16];
  float translated_world_to_clip[16];
  float camera_world[3];
  uint32_t probe_shell;
  uint32_t size[2];
  uint32_t pad1[2];
};
static_assert(sizeof(PtConstants) == 40 * 4);

// Path tracing, stage 1 (development, docs/pathtracing.md): passes of ours (pt_debug.hlsl, in our pipeline: the game's
// plus that library, rt_capture::BuildPipeline) recorded right before the game's deferred reflection shading dispatch,
// Unreal 4.27's RayTracingReflectionsRGS: the one dispatch through the material hit group table that sets root
// constant buffers b0-b6, and its global bindings hold what ours read (the ray tracing lights: b2, t0-t2; the
// G-buffer: t8-t13; the scene: t14). On request (dev\ptdebug.txt, ptlights.txt, ptdirect.txt), dumped at that
// frame's TAA with the G-buffer and the scene color (RunPt1Passes).
enum PtPass : uint32_t {
  kPtDebug = 1,   // the game's materials at our primary rays: _ptbase, _ptnormal, and _ptgbuffer (the G-buffer as read)
  kPtLights = 2,  // the game's ray tracing lights as stored: _ptlights, a light a row of 8 uint4
  kPtDirect = 4,  // direct light from all of them, with and without a shadow ray each: _ptdirect, _ptdirect0
};
constexpr uint32_t kReflectionCbvs = 0x7Fu << 3;  // root parameters 3-9 of the global root signature: b0-b6
constexpr UINT kPt1CbvParam = 3 + 8;              // b8: ours
constexpr UINT kPt1UavParam = 2;                  // the u0-15 table
constexpr int kPt1Outputs = 6;                    // u0-u5
constexpr uint32_t kPt1FirstUav = 16;             // their descriptors in our block of the bound view heap
std::atomic<uint32_t> g_pt1_requests{0};          // PtPass bits
std::atomic<int> g_pt1_wait{0};                   // frames left to find the dispatch in
std::atomic<uint64_t> g_pt1_dump_frame{0};        // the frame whose TAA dumps what the passes wrote
std::atomic<uint32_t> g_pt1_dump_passes{0};
void* g_pt1_pipeline = nullptr;   // ours (an ID3D12StateObject)
uint64_t g_pt1_from = 0;          // the game's pipeline it was built from
void* g_pt1_global_rs = nullptr;  // the game's global root signature
std::vector<void*> g_pt1_old;     // earlier ones, released with the device (the GPU may still use them)
resource g_pt1_sbt = {0};         // our ray generation records (at 0, 64, 128) and miss record (192)
resource g_pt1_cb = {0};          // Pt1Constants
resource g_pt1_out[kPt1Outputs] = {};
resource_view g_pt1_uav[kPt1Outputs] = {};
struct Pt1Constants {
  float clip_to_translated_world[16];
  float camera_world[3];
  float pre_exposure;
  uint32_t view_rect_min[2];
  uint32_t view_size[2];
};
static_assert(sizeof(Pt1Constants) == 24 * 4);

// Development: the game's buffers by GPU virtual address (D3D12 hands shader tables and instance descriptions over as
// addresses), to find what an address points into.
struct GpuBuffer {
  resource res;
  uint64_t size;
};
std::shared_mutex g_va_mutex;
std::map<uint64_t, GpuBuffer> g_va_buffers;

bool FindBuffer(uint64_t va, resource* res, uint64_t* offset) {
  std::shared_lock lock(g_va_mutex);
  auto it = g_va_buffers.upper_bound(va);
  if (it == g_va_buffers.begin()) return false;
  --it;
  if (va >= it->first + it->second.size) return false;
  *res = it->second.res;
  *offset = va - it->first;
  return true;
}
bool g_rr_failed = false;

// Development: the pass that corrects the ray traced AO texture in place (AoFix, rt_ao_fix.hlsl), under g_aofix_mutex.
std::mutex g_aofix_mutex;
pipeline_layout g_aofix_layout = {0};
pipeline g_aofix_pipeline = {0};
bool g_aofix_failed = false;

// Textures replaced while the GPU may still use them, destroyed a few frames later.
struct Retired {
  resource res;
  resource_view view;
  uint64_t frame;
};
std::vector<Retired> g_retired;

// Shader resource views of the game's textures in the formats the motion vector pass reads, until the game destroys
// the texture.
std::mutex g_view_mutex;
std::unordered_map<uint64_t, resource_view> g_views;
std::unordered_map<uint64_t, resource_view> g_uavs;  // the same for unordered access views (development: AoFix)

std::mutex g_info_mutex;
std::string g_taa_info = "TAA pass not seen yet.";
std::string g_logged_info;

void Log(reshade::log::level level, const std::string& message) {
  reshade::log::message(level, ("[P3RDLSS] " + message).c_str());
}

int ReadInt(const wchar_t* key, int fallback) {
  return static_cast<int>(GetPrivateProfileIntW(L"Persona3ReloadDLSS", key, fallback, g_ini_path.c_str()));
}

void WriteInt(const wchar_t* key, int value) {
  WritePrivateProfileStringW(L"Persona3ReloadDLSS", key, std::to_wstring(value).c_str(), g_ini_path.c_str());
}

// Decimal numbers in the ini always use a point, whatever the locale.
_locale_t CLocale() {
  static const _locale_t locale = _create_locale(LC_NUMERIC, "C");
  return locale;
}

float ReadFloat(const wchar_t* key, float fallback) {
  wchar_t text[32] = {};
  GetPrivateProfileStringW(L"Persona3ReloadDLSS", key, L"", text, 32, g_ini_path.c_str());
  wchar_t* end = nullptr;
  const float value = _wcstof_l(text, &end, CLocale());
  return end != text && std::isfinite(value) ? value : fallback;
}

void WriteFloat(const wchar_t* key, float value) {
  wchar_t text[32];
  _swprintf_s_l(text, 32, L"%.2f", CLocale(), value);
  WritePrivateProfileStringW(L"Persona3ReloadDLSS", key, text, g_ini_path.c_str());
}

void LoadConfig() {
  g_config.enabled = ReadInt(L"Enabled", 1) != 0;
  g_config.preset = dlss_models::SrSetting(ReadInt(L"Preset", dlss_models::kAuto));
  g_config.rr_preset = dlss_models::RrSetting(ReadInt(L"RayReconstructionPreset", 0));
  g_config.toggle_key = ReadInt(L"ToggleKey", VK_F9);
  g_config.jitter_phases = std::clamp(ReadInt(L"JitterPhases", 16), 0, 64);
  g_config.upsampling_path = ReadInt(L"UpsamplingPath", 1) != 0;
  g_config.mip_bias = std::clamp(ReadFloat(L"MipBias", -1.0f), -2.0f, 0.0f);
  g_config.reflex = ReadInt(L"Reflex", 1) != 0;
  g_config.frame_rate_cap = ReadFloat(L"FrameRateCap", 0.0f);
  if (g_config.frame_rate_cap != 0.0f) g_config.frame_rate_cap = std::clamp(g_config.frame_rate_cap, 30.0f, 1000.0f);
  g_config.mode = std::clamp(ReadInt(L"Mode", 0), 0, kModeCount - 1);
  g_config.render_scale = ReadFloat(L"RenderScale", 0.0f);
  if (g_config.render_scale != 0.0f) g_config.render_scale = std::clamp(g_config.render_scale, 0.33f, 1.0f);
  g_config.log_taa_passes = ReadInt(L"LogTaaPasses", 0) != 0;
  // A stale developer INI must not install the experimental capture hooks in a public build.
#ifdef P3R_DEVELOPER
  g_config.dev_dumps = ReadInt(L"DevDumps", 0) != 0;
#else
  g_config.dev_dumps = false;
#endif
  g_config.ssao_blue_noise = ReadInt(L"SsaoBlueNoise", 1) != 0;
  g_config.rt_shadows = ReadInt(L"RayTracedShadows", 0) != 0;
  g_config.rt_ao = ReadInt(L"RayTracedAO", 0) != 0;
  g_config.rt_ao_characters = std::clamp(ReadFloat(L"RayTracedAOCharacters", 0.35f), 0.0f, 0.5f);
  g_config.rt_gi = g_config.dev_dumps && ReadInt(L"RayTracedGI", 0) != 0;
  g_config.rt_translucency = g_config.dev_dumps && ReadInt(L"RayTracedTranslucency", 0) != 0;
  g_config.ray_reconstruction = ReadInt(L"RayReconstruction", 0) != 0;
  g_rr_from_ini = g_config.ray_reconstruction.load();
  g_config.game_exposure = ReadInt(L"GameExposure", 1) != 0;
  g_config.motion_mode = g_config.dev_dumps ? std::clamp(ReadInt(L"MotionVectors", 0), 0, 2) : 0;
}

void SaveConfig() {
  WriteInt(L"Enabled", g_config.enabled);
  WriteInt(L"Preset", g_config.preset);
  WriteInt(L"RayReconstructionPreset", g_config.rr_preset);
  WriteInt(L"ToggleKey", g_config.toggle_key);
  WriteInt(L"JitterPhases", g_config.jitter_phases);
  WriteInt(L"UpsamplingPath", g_config.upsampling_path);
  WriteFloat(L"MipBias", g_config.mip_bias);
  WriteInt(L"Reflex", g_config.reflex);
  WriteFloat(L"FrameRateCap", g_config.frame_rate_cap);
  WriteInt(L"Mode", g_config.mode);
  WriteInt(L"GameExposure", g_config.game_exposure);
  if (g_config.dev_dumps) WriteInt(L"MotionVectors", g_config.motion_mode);
  WriteInt(L"SsaoBlueNoise", g_config.ssao_blue_noise);
  WriteInt(L"RayTracedShadows", g_config.rt_shadows);
  WriteInt(L"RayTracedAO", g_config.rt_ao);
  WriteFloat(L"RayTracedAOCharacters", g_config.rt_ao_characters);
  if (g_config.dev_dumps) WriteInt(L"RayTracedGI", g_config.rt_gi);
  if (g_config.dev_dumps) WriteInt(L"RayTracedTranslucency", g_config.rt_translucency);
  WriteInt(L"RayReconstruction", g_rr_from_ini);  // not dev\rt.txt's rr=
  for (const wchar_t* const test_key : {L"SsaoNoise", L"SsaoNoiseFix"})  // test builds' keys
    WritePrivateProfileStringW(L"Persona3ReloadDLSS", test_key, nullptr, g_ini_path.c_str());
}

void SetDlssEnabled(bool enabled) {
  g_config.enabled = enabled;
  g_reset = true;
}

std::string KeyName(int vk) {
  char text[16];
  if (vk >= VK_F1 && vk <= VK_F24)
    std::snprintf(text, sizeof(text), "F%d", vk - VK_F1 + 1);
  else
    std::snprintf(text, sizeof(text), "key 0x%02X", vk);
  return text;
}

// --- Pass detection --------------------------------------------------------------------------------------------

// A DXIL container: "DXBC", its digest, version, size, part count and part offsets; each part starts with its
// four-character code and size. The HASH part holds flags and the shader's digest, which goes to `out`.
bool DxilDigest(const shader_desc* cs, Digest* out) {
  if (cs == nullptr || cs->code == nullptr || cs->code_size < 32) return false;
  const auto* const code = static_cast<const uint8_t*>(cs->code);
  if (std::memcmp(code, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  std::memcpy(&parts, code + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4 * (size_t{i} + 1) <= cs->code_size; ++i) {
    uint32_t offset = 0;
    std::memcpy(&offset, code + 32 + 4 * i, 4);
    if (offset > cs->code_size || cs->code_size - offset < 28) continue;
    if (std::memcmp(code + offset, "HASH", 4) != 0) continue;
    std::memcpy(out->data(), code + offset + 12, 16);
    return true;
  }
  return false;
}

// Whether a DXIL compute shader declares TAAStandalone's registers: typed SRVs t0 to t5 (eye adaptation, color, depth,
// velocity, stencil, history), a typed UAV u0 and constant buffers b0 and b1, all in space 0 (LogTaaPass reads all of
// them). From the container's PSV0 part (pipeline state
// validation): its runtime info size and info, the resource count, the size of one binding and the bindings (type,
// space, lower and upper register). Only such shaders' bindings are looked at in the log: the registers a shader
// does not declare can hold stale descriptors of textures that no longer exist.
bool DeclaresTaaRegisters(const shader_desc* cs) {
  if (cs == nullptr || cs->code == nullptr || cs->code_size < 32) return false;
  const auto* const code = static_cast<const uint8_t*>(cs->code);
  if (std::memcmp(code, "DXBC", 4) != 0) return false;
  uint32_t parts = 0;
  std::memcpy(&parts, code + 28, 4);
  for (uint32_t i = 0; i < parts && 32 + 4 * (size_t{i} + 1) <= cs->code_size; ++i) {
    uint32_t offset = 0, size = 0;
    std::memcpy(&offset, code + 32 + 4 * i, 4);
    if (offset > cs->code_size || cs->code_size - offset < 8 || std::memcmp(code + offset, "PSV0", 4) != 0) continue;
    std::memcpy(&size, code + offset + 4, 4);
    const uint8_t* p = code + offset + 8;
    const uint8_t* const end = p + (std::min)(static_cast<size_t>(size), cs->code_size - offset - 8);
    const auto read = [&](uint32_t* v) {
      if (end - p < 4) return false;
      std::memcpy(v, p, 4);
      p += 4;
      return true;
    };
    uint32_t info_size = 0, count = 0, bind_size = 0;
    if (!read(&info_size) || static_cast<size_t>(end - p) < info_size) return false;
    p += info_size;
    if (!read(&count) || count == 0 || !read(&bind_size) || bind_size < 16 ||
        static_cast<size_t>(end - p) < static_cast<size_t>(count) * bind_size)
      return false;
    constexpr uint32_t kCbv = 2, kSrvTyped = 3, kUavTyped = 6;
    bool srv[6] = {}, uav0 = false, cbv[2] = {};
    for (uint32_t r = 0; r < count; ++r, p += bind_size) {
      uint32_t type, space, lower, upper;
      std::memcpy(&type, p, 4);
      std::memcpy(&space, p + 4, 4);
      std::memcpy(&lower, p + 8, 4);
      std::memcpy(&upper, p + 12, 4);
      if (space != 0) continue;
      const auto covers = [&](uint32_t reg) { return lower <= reg && reg <= upper; };
      if (type == kSrvTyped)
        for (uint32_t t = 0; t < 6; ++t) srv[t] = srv[t] || covers(t);
      if (type == kUavTyped) uav0 = uav0 || covers(0);
      if (type == kCbv) {
        cbv[0] = cbv[0] || covers(0);
        cbv[1] = cbv[1] || covers(1);
      }
    }
    return srv[0] && srv[1] && srv[2] && srv[3] && srv[4] && srv[5] && uav0 && cbv[0] && cbv[1];
  }
  return false;
}

// The TAA permutation of a compute shader, by its digest.
int FindTaaPermutation(const Digest& digest) {
  for (int p = 0; p < static_cast<int>(std::size(kTaaPermutations)); ++p)
    if (std::memcmp(digest.data(), kTaaPermutations[p].hash, 16) == 0) return p;
  return kNotTaa;
}

std::string Hex(const Digest& digest) {
  char text[33];
  for (int i = 0; i < 16; ++i) std::snprintf(text + 2 * i, 3, "%02x", digest[i]);
  return text;
}

// --- Development: frame and shader dumps (DevDumps=1) ----------------------------------------------------------

// For offline analysis without a graphics debugger (RenderDoc runs out of memory in this game): every pixel and
// compute shader the game creates goes once to Persona3ReloadDLSS\dev\shaders\<ps|cs>_<digest>.dxil, and when a file
// Persona3ReloadDLSS\dev\dump.txt appears (holding a frame count, default 4; looked for every 30 frames), the next
// DLSS frames' TAA input color (render size) and DLSS output are copied to readback buffers and written to dev\frames
// as raw RGBA16F rows (<frame>_color_<w>x<h>.bin, <frame>_output_<w>x<h>.bin), with a line of frames.jsonl each
// (sizes, jitter, pre-exposure, jitter phases, reset). The copies use the states DLSS needs those resources in: the
// color as a non-pixel shader resource, the output as an unordered access view.
fs::path g_dev_dir;
std::mutex g_dev_mutex;
std::unordered_set<std::string> g_dev_shaders;  // shaders written so far
std::atomic<int> g_dev_frames_left{0};          // DLSS frames still to dump

struct DevCopy {
  resource buffer = {0};
  uint32_t width = 0, height = 0, row_pixels = 0;
  uint64_t size = 0;
  std::string name;
  uint32_t pixel_bytes = 8;
};
struct DevFrame {
  uint64_t frame = 0;
  std::vector<DevCopy> copies;
  std::string json;
};
std::vector<DevFrame> g_dev_pending;  // copies recorded, not yet read back

FILE* DevOpen(const fs::path& path, const wchar_t* mode) {
  return _wfsopen(path.c_str(), mode, _SH_DENYNO);  // shared: tools read frames.jsonl while it grows
}

std::unordered_map<uint64_t, std::string> g_dev_pipeline_shaders;  // pipeline -> "ps_<digest>" / "cs_<digest>"

// The file name prefix of a shader stage's dumps; ray tracing stages too (path tracing, docs/pathtracing.md).
const char* DevStageTag(pipeline_subobject_type type) {
  switch (type) {
    case pipeline_subobject_type::pixel_shader: return "ps";
    case pipeline_subobject_type::compute_shader: return "cs";
    case pipeline_subobject_type::raygen_shader: return "rg";
    case pipeline_subobject_type::any_hit_shader: return "ah";
    case pipeline_subobject_type::closest_hit_shader: return "ch";
    case pipeline_subobject_type::miss_shader: return "ms";
    case pipeline_subobject_type::intersection_shader: return "is";
    case pipeline_subobject_type::callable_shader: return "cl";
    default: return nullptr;
  }
}

// Writes each shader of a new pipeline to dev\shaders once (by digest; a ray tracing library holds several entry
// points), and notes the pipeline's shaders for the pass trace: "ps_<digest>" or, for ray tracing stages,
// "rg_<digest>:<entry point>".
void DevDumpShaders(uint32_t count, const pipeline_subobject* subobjects, pipeline p) {
  for (uint32_t i = 0; i < count; ++i) {
    const char* const stage = DevStageTag(subobjects[i].type);
    if (stage == nullptr || subobjects[i].data == nullptr) continue;
    const bool ray_tracing = std::strcmp(stage, "ps") != 0 && std::strcmp(stage, "cs") != 0;
    for (uint32_t k = 0; k < (std::max)(subobjects[i].count, 1u); ++k) {
      const auto* const desc = static_cast<const shader_desc*>(subobjects[i].data) + k;
      Digest digest = {};
      if (!DxilDigest(desc, &digest)) continue;
      const std::string name = std::string(stage) + "_" + Hex(digest) + ".dxil";
      {
        std::lock_guard lock(g_dev_mutex);
        std::string& shaders = g_dev_pipeline_shaders[p.handle];
        if (!ray_tracing || shaders.size() < 2048) {  // a material pipeline can hold thousands of hit shaders
          shaders += (shaders.empty() ? "" : ",") + name.substr(0, name.size() - 5);
          if (ray_tracing && desc->entry_point != nullptr) shaders += std::string(":") + desc->entry_point;
        }
        if (!g_dev_shaders.insert(name).second) continue;
      }
      if (FILE* const f = DevOpen(g_dev_dir / L"shaders" / name, L"wb")) {
        std::fwrite(desc->code, 1, desc->code_size, f);
        std::fclose(f);
      }
    }
  }
}

// Development (path tracing, stage 0): describes each new ray tracing pipeline in dev\rt_pipelines.txt: its global
// layout, every shader with its digest and entry point, the shader groups, the payload, attribute and recursion
// limits and the libraries it adds.
void DevDescribeRtPipeline(device* dev, pipeline_layout layout, uint32_t count, const pipeline_subobject* subobjects,
                           pipeline p) {
  bool ray_tracing = false;
  for (uint32_t i = 0; i < count; ++i)
    ray_tracing = ray_tracing || subobjects[i].type == pipeline_subobject_type::shader_groups ||
                  subobjects[i].type == pipeline_subobject_type::raygen_shader ||
                  subobjects[i].type == pipeline_subobject_type::closest_hit_shader ||
                  subobjects[i].type == pipeline_subobject_type::libraries;
  if (!ray_tracing) return;
  std::string text;
  char line[256];
  std::snprintf(line, sizeof(line), "pipeline %llx layout %llx frame %llu\n", static_cast<unsigned long long>(p.handle),
                static_cast<unsigned long long>(layout.handle), static_cast<unsigned long long>(g_frame.load()));
  text += line;
  if (const auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>(); descriptors && layout != 0)
    text += "  layout: " + descriptors->Describe(layout) + "\n";
  for (uint32_t i = 0; i < count; ++i) {
    const pipeline_subobject& s = subobjects[i];
    if (const char* const stage = DevStageTag(s.type); stage != nullptr && s.data != nullptr) {
      for (uint32_t k = 0; k < (std::max)(s.count, 1u); ++k) {
        const auto* const desc = static_cast<const shader_desc*>(s.data) + k;
        Digest digest = {};
        const bool hashed = DxilDigest(desc, &digest);
        std::snprintf(line, sizeof(line), "  %s[%u] %s %s (%zu bytes)\n", stage, k, hashed ? Hex(digest).c_str() : "?",
                      desc->entry_point != nullptr ? desc->entry_point : "-", desc->code_size);
        text += line;
      }
    } else if (s.type == pipeline_subobject_type::shader_groups && s.data != nullptr) {
      const auto* const groups = static_cast<const shader_group*>(s.data);
      for (uint32_t k = 0; k < s.count; ++k) {
        const shader_group& g = groups[k];
        if (g.type == shader_group_type::hit_group_triangles || g.type == shader_group_type::hit_group_aabbs)
          std::snprintf(line, sizeof(line), "  group[%u] hit%s ch %d ah %d is %d\n", k,
                        g.type == shader_group_type::hit_group_aabbs ? " (aabbs)" : "",
                        static_cast<int>(g.hit_group.closest_hit_shader_index),
                        static_cast<int>(g.hit_group.any_hit_shader_index),
                        static_cast<int>(g.hit_group.intersection_shader_index));
        else
          std::snprintf(line, sizeof(line), "  group[%u] %s %d\n", k,
                        g.type == shader_group_type::raygen ? "raygen"
                        : g.type == shader_group_type::miss ? "miss"
                                                            : "callable",
                        static_cast<int>(g.raygen.shader_index));
        text += line;
      }
    } else if ((s.type == pipeline_subobject_type::max_payload_size ||
                s.type == pipeline_subobject_type::max_attribute_size ||
                s.type == pipeline_subobject_type::max_recursion_depth) &&
               s.data != nullptr) {
      std::snprintf(line, sizeof(line), "  %s %u\n",
                    s.type == pipeline_subobject_type::max_payload_size     ? "max payload size"
                    : s.type == pipeline_subobject_type::max_attribute_size ? "max attribute size"
                                                                            : "max recursion depth",
                    *static_cast<const uint32_t*>(s.data));
      text += line;
    } else if (s.type == pipeline_subobject_type::libraries && s.data != nullptr) {
      text += "  libraries:";
      for (uint32_t k = 0; k < s.count; ++k) {
        std::snprintf(line, sizeof(line), " %llx",
                      static_cast<unsigned long long>(static_cast<const pipeline*>(s.data)[k].handle));
        text += line;
      }
      text += "\n";
    } else if (s.type == pipeline_subobject_type::flags && s.data != nullptr) {
      std::snprintf(line, sizeof(line), "  flags 0x%x\n", static_cast<uint32_t>(*static_cast<const pipeline_flags*>(s.data)));
      text += line;
    }
  }
  std::lock_guard lock(g_dev_mutex);
  if (FILE* const f = DevOpen(g_dev_dir / L"rt_pipelines.txt", L"ab")) {
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
  }
}

// Records copies of this DLSS frame's input color and output while a dump is under way.
void DevDumpFrame(command_list* cmd, resource color, uint32_t render_width, uint32_t render_height, resource output,
                  uint32_t width, uint32_t height, const std::string& json) {
  if (g_dev_frames_left.fetch_sub(1) <= 0) {
    g_dev_frames_left = 0;
    return;
  }
  device* const dev = cmd->get_device();
  DevFrame frame;
  frame.frame = g_frame.load();
  frame.json = json;
  const auto copy = [&](resource src, resource_usage state, uint32_t w, uint32_t h, const char* name) {
    const uint32_t row = (w + 31) / 32 * 32;  // 8 bytes a pixel: rows of a multiple of 256 bytes, as D3D12 wants
    const uint64_t size = uint64_t{row} * h * 8;
    resource buffer = {0};
    if (!dev->create_resource(resource_desc(size, memory_heap::readback, resource_usage::copy_dest), nullptr,
                              resource_usage::copy_dest, &buffer))
      return;
    cmd->barrier(src, state, resource_usage::copy_source);
    const subresource_box box = {0, 0, 0, w, h, 1};
    cmd->copy_texture_to_buffer(src, 0, &box, buffer, 0, row, h);
    cmd->barrier(src, resource_usage::copy_source, state);
    frame.copies.push_back({buffer, w, h, row, size, name});
  };
  copy(color, resource_usage::shader_resource_non_pixel, render_width, render_height, "color");
  copy(output, resource_usage::unordered_access, width, height, "output");
  std::lock_guard lock(g_dev_mutex);
  g_dev_pending.push_back(std::move(frame));
}

bool ReadBuffer(device* dev, const buffer_range& range, uint32_t offset, uint32_t size, void* out);  // below
void SsaoDraw(command_list* cmd, uint32_t vertices, uint32_t instances);                       // below
void DevAoCopy(command_list* cmd);                                                             // below
void AocDraw(command_list* cmd, uint32_t vertices, uint32_t instances);                        // below
void AocPipeline(device* dev, pipeline_layout layout, uint32_t count, const pipeline_subobject* subobjects,
                 pipeline p);                                                                  // below
void ForgetAocPipeline(device* dev, pipeline p);                                               // below
std::string DevAoBindings(command_list* cmd, bool compute);                                    // below
// A texture AoFix corrects in place.
struct FixTarget {
  resource texture = {0};
  float share = 1.0f;
  uint32_t mode = 0;  // rt_ao_fix.hlsl: 0 ambient occlusion, 1 global illumination
};
bool AoFix(command_list* cmd, CmdData& data, resource gbuffer, const FixTarget* targets, uint32_t count,
           uint32_t control);                                                                  // below
void AoRestoreAtNextCommand(command_list* cmd);                                                // below
void AoCharacterPassDraw(command_list* cmd);                                                   // below

// A trace of one frame's passes (dev\trace.txt arms it for the next frame; dev\trace_<frame>.txt): every draw and
// dispatch with its pipeline's shaders, render targets (format, size) and root constant buffers; for dispatches and
// full-screen draws (at most 4 vertices, one instance) also the first 16 rows of each constant buffer, as floats; and
// where it binds the AO texture the AO composite read last (" ao=t<n>" or " ao=u<n>", pixel or compute registers).
std::atomic<uint64_t> g_trace_frame{0};
std::atomic<uint64_t> g_trace_seq{0};
std::mutex g_trace_mutex;
std::vector<std::pair<uint64_t, std::string>> g_trace_lines;

// `kind`: "draw" (graphics), or "dispatch", "rays", "build_as" (compute root signature). `extra` follows the counts.
void DevTrace(command_list* cmd, const char* kind, uint32_t a, uint32_t b, uint32_t c, const std::string& extra = {}) {
  const bool dispatch = std::strcmp(kind, "draw") != 0;
  if (g_trace_frame.load(std::memory_order_relaxed) != g_frame.load(std::memory_order_relaxed)) return;
  device* const dev = cmd->get_device();
  auto* const data = cmd->get_private_data<CmdData>();
  auto* const state = cmd->get_private_data<state_tracking>();
  if (data == nullptr) return;
  const uint64_t seq = g_trace_seq++;
  char head[96];
  std::snprintf(head, sizeof(head), "%llu t%lu %s %u %u %u", static_cast<unsigned long long>(seq), GetCurrentThreadId(),
                kind, a, b, c);
  std::string line = head;
  line += extra;
  {
    std::lock_guard lock(g_dev_mutex);
    const auto it = g_dev_pipeline_shaders.find(data->current.handle);
    line += " " + (it != g_dev_pipeline_shaders.end() ? it->second : std::string("?"));
  }
  if (!dispatch && state != nullptr) {
    for (const resource_view rtv : state->render_targets) {
      if (rtv == 0) continue;
      const resource res = dev->get_resource_from_view(rtv);
      const resource_desc desc = dev->get_resource_desc(res);
      char rt[64];
      std::snprintf(rt, sizeof(rt), " rt=%d:%ux%u", static_cast<int>(dev->get_resource_view_desc(rtv).format),
                    desc.texture.width, desc.texture.height);
      line += rt;
    }
  }
  line += DevAoBindings(cmd, dispatch);
  const bool contents = dispatch || (a <= 4 && b == 1);
  const std::vector<buffer_range>& cbvs = dispatch ? data->cbvs : data->gfx_cbvs;
  for (size_t i = 0; i < cbvs.size(); ++i) {
    if (cbvs[i].buffer == 0) continue;
    char cb[64];
    std::snprintf(cb, sizeof(cb), " cb%zu=%llx+%llu", i, static_cast<unsigned long long>(cbvs[i].buffer.handle),
                  static_cast<unsigned long long>(cbvs[i].offset));
    line += cb;
    float rows[64];
    if (contents && ReadBuffer(dev, cbvs[i], 0, sizeof(rows), rows)) {
      line += "[";
      for (int k = 0; k < 64; ++k) {
        char v[24];
        std::snprintf(v, sizeof(v), k == 0 ? "%.6g" : " %.6g", rows[k]);
        line += v;
      }
      line += "]";
    }
  }
  std::lock_guard lock(g_trace_mutex);
  g_trace_lines.emplace_back(seq, std::move(line));
}

bool OnDevDraw(command_list* cmd, uint32_t vertices, uint32_t instances, uint32_t, uint32_t) {
  DevAoCopy(cmd);
  AocDraw(cmd, vertices, instances);
  AoCharacterPassDraw(cmd);
  SsaoDraw(cmd, vertices, instances);
  if (g_config.dev_dumps) DevTrace(cmd, "draw", vertices, instances, 0);
  return false;
}
bool OnDevDrawIndexed(command_list* cmd, uint32_t indices, uint32_t instances, uint32_t, int32_t, uint32_t) {
  DevAoCopy(cmd);
  AocDraw(cmd, indices, instances);  // the composite is an indexed full-screen triangle
  AoCharacterPassDraw(cmd);          // and so is the character pass
  SsaoDraw(cmd, indices, instances);  // the SSAO pass is an indexed full-screen triangle
  if (g_config.dev_dumps) DevTrace(cmd, "draw", indices, instances, 1);
  return false;
}

// Development (path tracing, stage 0): a shader table's bytes to dev\sbt_<frame>_<n>_<kind>.bin when the game keeps it
// in an upload heap (at most 8 MB); otherwise the trace line says where it lives.
std::string DevDumpShaderTable(device* dev, const char* kind, uint64_t address, uint64_t size, uint32_t n) {
  if (size == 0) return {};
  // API 21 supplies GPU virtual addresses. Resolve one only when a CPU read is actually requested.
  resource res{};
  uint64_t offset = 0;
  if (address == 0 || !FindBuffer(address, &res, &offset)) return std::string(" ") + kind + " at an unknown address";
  const resource_desc desc = dev->get_resource_desc(res);
  if (desc.type != resource_type::buffer || offset > desc.buffer.size || size > desc.buffer.size - offset)
    return std::string(" ") + kind + " outside buffer";
  if (desc.heap != memory_heap::upload)
    return std::string(" ") + kind + " in a buffer of " + std::to_string(desc.buffer.size) + " bytes, heap " +
           std::to_string(static_cast<int>(desc.heap));
  std::vector<uint8_t> bytes(static_cast<size_t>((std::min)(size, uint64_t{8} << 20)));
  if (!ReadBuffer(dev, buffer_range{res, offset, bytes.size()}, 0, static_cast<uint32_t>(bytes.size()), bytes.data()))
    return std::string(" ") + kind + " unreadable";
  char name[64];
  std::snprintf(name, sizeof(name), "sbt_%06llu_%02u_%s.bin", static_cast<unsigned long long>(g_frame.load()), n, kind);
  if (FILE* const f = DevOpen(g_dev_dir / name, L"wb")) {
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
  }
  return {};
}

void RunPt1Passes(command_list* cmd, const CmdData& data, uint64_t hit_va, uint64_t hit_size,
                  uint64_t hit_stride);  // below

// Development: the game's ray dispatches and acceleration structure builds, counted per frame and traced (with the
// shader tables: path tracing, stage 0); path tracing, stage 1: our passes before its reflection shading dispatch.
bool OnDispatchRays(command_list* cmd, uint64_t raygen, uint64_t raygen_size, uint64_t miss, uint64_t miss_size,
                    uint64_t miss_stride, uint64_t hit, uint64_t hit_size, uint64_t hit_stride, uint64_t, uint64_t,
                    uint64_t, uint32_t width, uint32_t height, uint32_t depth) {
  ++g_rt_rays_now;
  g_rt_ray_width = width;
  g_rt_ray_height = height;
  if (!g_rt_rays_logged.exchange(true)) {
    char text[120];
    std::snprintf(text, sizeof(text), "Ray tracing: the game traces rays (the first dispatch %ux%ux%u, frame %llu).",
                  width, height, depth, static_cast<unsigned long long>(g_frame.load()));
    Log(reshade::log::level::info, text);
  }
  auto* const cmd_data = cmd->get_private_data<CmdData>();
  const uint32_t cbvs_set = cmd_data != nullptr ? std::exchange(cmd_data->cbv_set, 0u) : 0u;
  if (g_config.dev_dumps) {
    // Path tracing, stage 1: the reflection shading dispatch (b0-b6 set for it, through a material hit group table of
    // 128-byte records). The game and our dispatch use the same GPU address.
    if (g_pt1_requests.load(std::memory_order_relaxed) != 0 && cmd_data != nullptr &&
        (cbvs_set & kReflectionCbvs) == kReflectionCbvs && hit != 0 && hit_stride >= 64 && hit_size / hit_stride >= 64)
      RunPt1Passes(cmd, *cmd_data, hit, hit_size, hit_stride);
    std::string tables;
    if (g_trace_frame.load(std::memory_order_relaxed) == g_frame.load(std::memory_order_relaxed)) {
      static std::atomic<uint32_t> dumps{0};
      static std::atomic<uint64_t> dumps_frame{0};
      if (dumps_frame.exchange(g_frame.load()) != g_frame.load()) dumps = 0;
      const uint32_t n = dumps++;
      char text[320];
      std::snprintf(text, sizeof(text), " rg=%llx/%llu ms=%llx/%llu:%llu hg=%llx/%llu:%llu sbt=%02u",
                    static_cast<unsigned long long>(raygen), static_cast<unsigned long long>(raygen_size),
                    static_cast<unsigned long long>(miss), static_cast<unsigned long long>(miss_size),
                    static_cast<unsigned long long>(miss_stride), static_cast<unsigned long long>(hit),
                    static_cast<unsigned long long>(hit_size),
                    static_cast<unsigned long long>(hit_stride), n);
      tables = text;
      device* const dev = cmd->get_device();
      tables += DevDumpShaderTable(dev, "rg", raygen, raygen_size, n);
      tables += DevDumpShaderTable(dev, "ms", miss, miss_size, n);
      tables += DevDumpShaderTable(dev, "hg", hit, hit_size, n);
      // The identifier test, once per pipeline bound in the traced frame (rt_capture.cpp): do the game's shader
      // identifiers hold in a copy of its pipeline, and in one with a ray generation shader of ours added?
      static std::mutex tested_mutex;
      static std::unordered_set<uint64_t> tested;
      static uint64_t tested_frame = 0;
      const auto* const data = cmd->get_private_data<CmdData>();
      const uint64_t bound = data != nullptr ? data->current.handle : 0;
      bool run = false;
      {
        std::lock_guard lock(tested_mutex);
        if (tested_frame != g_frame.load()) {
          tested.clear();
          tested_frame = g_frame.load();
        }
        run = bound != 0 && tested.insert(bound).second;
      }
      if (run) {
        std::string summary;
        char head[96];
        std::snprintf(head, sizeof(head), "Development: identifier test, pipeline %llx",
                      static_cast<unsigned long long>(bound));
        if (p3rdlss::rtcapture::Known(reinterpret_cast<void*>(bound), &summary)) {
          const std::string report = p3rdlss::rtcapture::CompareIdentifiers(
              reinterpret_cast<void*>(dev->get_native()), reinterpret_cast<void*>(bound), kPtTestLib,
              sizeof(kPtTestLib), L"PtTestRayGen");
          Log(reshade::log::level::info, std::string(head) + " (" + summary + "): " + report + ".");
        } else {
          Log(reshade::log::level::info, std::string(head) + ": not seen being created.");
        }
      }
    }
    DevTrace(cmd, "rays", width, height, depth, tables);
  }
  return false;
}
bool OnBuildAccelerationStructure(command_list* cmd, acceleration_structure_type type, acceleration_structure_build_flags,
                                  uint32_t input_count, const acceleration_structure_build_input* inputs, resource,
                                  uint64_t, resource_view, resource_view dest, acceleration_structure_build_mode mode) {
  ++g_rt_builds_now;
  if (type == acceleration_structure_type::top_level) {
    ++g_rt_top_now;
    // Only the developer's primary-ray probe consumes this address. A top-level build takes
    // one instance description. Do not read the union for an empty build or a different type.
    if (g_config.dev_dumps && dest != 0 && inputs != nullptr && input_count == 1 &&
        inputs[0].type == acceleration_structure_build_input_type::instances &&
        inputs[0].instances.gpu_address != 0 && inputs[0].instances.count != 0) {
      std::lock_guard lock(g_scene_mutex);
      g_scene = {dest.handle, g_frame.load(), inputs[0].instances.count};
    }
  }
  if (g_config.dev_dumps) {
    std::string extra;
    if (g_trace_frame.load(std::memory_order_relaxed) == g_frame.load(std::memory_order_relaxed) && inputs != nullptr &&
        input_count != 0) {
      // Path tracing, stage 0: where the structure goes and what it is built from; the top level's instances to
      // dev\tlas_<frame>.bin when readable (D3D12_RAYTRACING_INSTANCE_DESC, 64 bytes each).
      device* const dev = cmd->get_device();
      const resource dest_res = dest != 0 ? dev->get_resource_from_view(dest) : resource{0};
      char text[320];
      const acceleration_structure_build_input& in = inputs[0];
      if (in.type == acceleration_structure_build_input_type::instances) {
        std::snprintf(text, sizeof(text), " dest=%llx view=%llx instances=%llx n=%u%s",
                      static_cast<unsigned long long>(dest_res.handle), static_cast<unsigned long long>(dest.handle),
                      static_cast<unsigned long long>(in.instances.gpu_address), in.instances.count,
                      in.instances.array_of_pointers ? " (pointers)" : "");
        extra = text;
        resource instances{};
        uint64_t instances_offset = 0;
        if (!FindBuffer(in.instances.gpu_address, &instances, &instances_offset)) {
          extra += " instances at an unknown address";
        } else if (in.instances.count != 0 && !in.instances.array_of_pointers) {
          const resource_desc idesc = dev->get_resource_desc(instances);
          const size_t size = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * size_t{in.instances.count};
          std::vector<uint8_t> bytes;
          if (idesc.heap == memory_heap::upload && idesc.type == resource_type::buffer &&
              instances_offset <= idesc.buffer.size && size <= idesc.buffer.size - instances_offset &&
              size <= (size_t{64} << 20))
            bytes.resize(size);
          if (!bytes.empty() &&
              ReadBuffer(dev, buffer_range{instances, instances_offset, bytes.size()}, 0,
                         static_cast<uint32_t>(bytes.size()), bytes.data())) {
            char name[48];
            std::snprintf(name, sizeof(name), "tlas_%06llu.bin", static_cast<unsigned long long>(g_frame.load()));
            if (FILE* const f = DevOpen(g_dev_dir / name, L"wb")) {
              std::fwrite(bytes.data(), 1, bytes.size(), f);
              std::fclose(f);
            }
          } else {
            extra += " instances in heap " + std::to_string(static_cast<int>(idesc.heap)) + ", not readable";
          }
        }
      } else if (in.type == acceleration_structure_build_input_type::triangles) {
        std::snprintf(text, sizeof(text), " dest=%llx vb=%llx n=%u stride=%llu fmt=%d ib=%llx n=%u fmt=%d",
                      static_cast<unsigned long long>(dest_res.handle),
                      static_cast<unsigned long long>(in.triangles.vertex_gpu_address), in.triangles.vertex_count,
                      static_cast<unsigned long long>(in.triangles.vertex_stride),
                      static_cast<int>(in.triangles.vertex_format),
                      static_cast<unsigned long long>(in.triangles.index_gpu_address), in.triangles.index_count,
                      static_cast<int>(in.triangles.index_format));
        extra = text;
      }
    }
    DevTrace(cmd, "build_as", static_cast<uint32_t>(type), input_count, static_cast<uint32_t>(mode), extra);
  }
  return false;
}

// At the present: arms a dump when the trigger file appears, and writes the dumps whose frames the GPU has finished.
void DevDumpPresent(command_queue* queue, uint64_t frame) {
  if (g_trace_frame.load() != 0 && g_trace_frame.load() < frame) {  // the traced frame has ended
    std::vector<std::pair<uint64_t, std::string>> lines;
    {
      std::lock_guard lock(g_trace_mutex);
      lines.swap(g_trace_lines);
    }
    std::sort(lines.begin(), lines.end());
    char name[48];
    std::snprintf(name, sizeof(name), "trace_%06llu.txt", static_cast<unsigned long long>(g_trace_frame.load()));
    if (FILE* const out = DevOpen(g_dev_dir / name, L"wb")) {
      for (const auto& [seq, line] : lines) {
        std::fputs(line.c_str(), out);
        std::fputc('\n', out);
      }
      std::fclose(out);
    }
    Log(reshade::log::level::info, "Development: traced frame " + std::to_string(g_trace_frame.load()) + ": " +
                                       std::to_string(lines.size()) + " draws and dispatches.");
    g_trace_frame = 0;
  }
  if (frame % 30 == 20) {  // dev\ssao.txt holding 0 or 1: SsaoBlueNoise until the next start, not saved
    const fs::path trigger = g_dev_dir / L"ssao.txt";
    std::error_code error;
    if (fs::exists(trigger, error)) {
      if (FILE* const f = DevOpen(trigger, L"rb")) {
        char text[16] = {};
        if (std::fgets(text, sizeof(text), f) != nullptr) g_config.ssao_blue_noise = std::atoi(text) != 0;
        std::fclose(f);
      }
      fs::remove(trigger, error);
      Log(reshade::log::level::info, std::string("Development: blue-noise SSAO ") +
                                         (g_config.ssao_blue_noise ? "on" : "off") + " (dev\\ssao.txt).");
    }
  }
  if (frame % 30 == 25) {  // dev\rt.txt: "game", or keys refl ao shadows gi transl = -1 (the game's), 0 or 1
    const fs::path trigger = g_dev_dir / L"rt.txt";
    std::error_code error;
    if (fs::exists(trigger, error)) {
      char text[160] = {};
      if (FILE* const f = DevOpen(trigger, L"rb")) {
        std::fread(text, 1, sizeof(text) - 1, f);
        std::fclose(f);
      }
      fs::remove(trigger, error);
      if (std::strstr(text, "game") != nullptr) {  // and the AO switches below back to their defaults
        for (auto& mode : g_rt_modes) mode = -1;
        g_aoc_on = false;
        g_aoc_skip = kAocSkipDefault;
        g_aoc_flags = kAocFlagsDefault;
        g_aofix_on = true;
        g_gi_characters = 1.0f;
        for (auto& mode : g_denoiser_modes) mode = -1;
        for (auto& mode : g_gi_quality_modes) mode = -1;
        g_gi_percent_mode = -1.0f;
        g_dev_ao_materials = -1;
        g_config.ray_reconstruction = g_rr_from_ini.load();
      }
      for (int i = 0; i < kRtCount; ++i) {  // gi also takes 2, final gather (1 is brute force)
        const std::string key = std::string(kRtKeys[i]) + "=";
        if (const char* const at = std::strstr(text, key.c_str()))
          g_rt_modes[i] = std::clamp(std::atoi(at + key.size()), -1, i == kRtGi ? 2 : 1);
      }
      if (const char* const at = std::strstr(text, "gichars="))
        g_gi_characters = std::clamp(static_cast<float>(std::atof(at + 8)), 0.0f, 1.0f);
      if (const char* const at = std::strstr(text, "rr=")) g_config.ray_reconstruction = std::atoi(at + 3) != 0;
      // Unreal's denoisers (-1 the game's, 0 off, 1 its default denoiser, 2 Unreal's screen space one) and the ray
      // traced GI's screen percentage (-1 the game's).
      for (int i = 0; i < kDenoiserCount; ++i) {
        const std::string key = std::string(kDenoiserKeys[i]) + "=";
        if (const char* const at = std::strstr(text, key.c_str()))
          g_denoiser_modes[i] = std::clamp(std::atoi(at + key.size()), -1, 2);
      }
      if (const char* const at = std::strstr(text, "gipct="))
        g_gi_percent_mode = std::clamp(static_cast<float>(std::atof(at + 6)), -1.0f, 100.0f);
      for (int i = 0; i < kGiQualityCount; ++i) {  // the GI's quality, -1 the game's
        const std::string key = std::string(kGiQualityKeys[i]) + "=";
        if (const char* const at = std::strstr(text, key.c_str()))
          g_gi_quality_modes[i] = std::clamp(std::atoi(at + key.size()), -1, 1024);
      }
      if (const char* const at = std::strstr(text, "aomaterials="))
        g_dev_ao_materials = std::clamp(std::atoi(at + 12), -1, 1);
      if (const char* const at = std::strstr(text, "aoc=")) g_aoc_on = std::atoi(at + 4) != 0;
      if (const char* const at = std::strstr(text, "aoskip="))
        g_aoc_skip = static_cast<uint32_t>(std::strtoul(at + 7, nullptr, 0)) & 0xFFFEu;
      if (const char* const at = std::strstr(text, "aoflags="))
        g_aoc_flags = static_cast<uint32_t>(std::strtoul(at + 8, nullptr, 0)) & 0xF0F0u;
      if (const char* const at = std::strstr(text, "aofix=")) g_aofix_on = std::atoi(at + 6) != 0;
      if (const char* const at = std::strstr(text, "aochars="))  // RayTracedAOCharacters until the next start
        g_config.rt_ao_characters = std::clamp(static_cast<float>(std::atof(at + 8)), 0.0f, 0.5f);
      std::string modes;
      for (int i = 0; i < kRtCount; ++i)
        modes += std::string(i ? ", " : "") + kRtKeys[i] + " " + std::to_string(g_rt_modes[i].load());
      char aoc[200];
      std::snprintf(aoc, sizeof(aoc),
                    ", the add-on's AO composite %s, skipping 0x%04x, flag test 0x%04x, fix %s, characters' AO %.2f "
                    "and GI %.2f",
                    g_aoc_on ? "on" : "off", g_aoc_skip.load(), g_aoc_flags.load(), g_aofix_on ? "on" : "off",
                    g_config.rt_ao_characters.load(), g_gi_characters.load());
      Log(reshade::log::level::info, "Development: ray tracing " + modes + aoc + " (dev\\rt.txt).");
    }
  }
  if (frame % 30 == 5) {  // dev\ptprimary.txt: the primary-ray test (path tracing, stage 0b) in the next DLSS frame
    std::error_code error;
    if (fs::exists(g_dev_dir / L"ptprimary.txt", error)) {
      fs::remove(g_dev_dir / L"ptprimary.txt", error);
      g_pt_requests = 60;
      Log(reshade::log::level::info, "Development: primary rays requested (dev\\ptprimary.txt).");
    }
    // Stage 1: our passes before the game's reflection shading dispatch (RunPt1Passes).
    static const struct {
      const wchar_t* file;
      const char* name;
      uint32_t pass;
    } kPt1Files[] = {{L"ptdebug.txt", "ptdebug", kPtDebug},
                     {L"ptlights.txt", "ptlights", kPtLights},
                     {L"ptdirect.txt", "ptdirect", kPtDirect}};
    for (const auto& request : kPt1Files)
      if (fs::exists(g_dev_dir / request.file, error)) {
        fs::remove(g_dev_dir / request.file, error);
        g_pt1_wait = 120;
        g_pt1_requests |= request.pass;
        Log(reshade::log::level::info, std::string("Development: path tracing pass requested (dev\\") + request.name +
                                           ".txt).");
      }
  }
  if (g_pt1_requests.load(std::memory_order_relaxed) != 0 && g_pt1_wait.fetch_sub(1) <= 1 &&
      g_pt1_requests.exchange(0) != 0)
    Log(reshade::log::level::warning,
        "Development: path tracing passes not run: no reflection shading dispatch in 120 frames.");
  if (frame % 30 == 15) {
    std::error_code error;
    if (fs::exists(g_dev_dir / L"trace.txt", error)) {
      fs::remove(g_dev_dir / L"trace.txt", error);
      g_trace_seq = 0;
      g_trace_frame = frame;  // the frame that starts now
    }
  }
  if (frame % 30 == 0) {
    const fs::path trigger = g_dev_dir / L"dump.txt";
    std::error_code error;
    if (fs::exists(trigger, error)) {
      int count = 4;
      if (FILE* const f = DevOpen(trigger, L"rb")) {
        char text[16] = {};
        const int n = std::fgets(text, sizeof(text), f) != nullptr ? std::atoi(text) : 0;
        if (n > 0 && n <= 32) count = n;
        g_pt_shell = std::strstr(text, "shell") != nullptr;
        std::fclose(f);
      }
      fs::remove(trigger, error);
      g_dev_frames_left = count;
      Log(reshade::log::level::info, "Development: dumping the next " + std::to_string(count) + " DLSS frames.");
    }
  }
  std::vector<DevFrame> ready;
  {
    std::lock_guard lock(g_dev_mutex);
    for (auto it = g_dev_pending.begin(); it != g_dev_pending.end();) {
      if (frame > it->frame + 2) {
        ready.push_back(std::move(*it));
        it = g_dev_pending.erase(it);
      } else {
        ++it;
      }
    }
  }
  if (ready.empty()) return;
  queue->wait_idle();
  device* const dev = queue->get_device();
  for (DevFrame& f : ready) {
    for (DevCopy& c : f.copies) {
      void* data = nullptr;
      if (dev->map_buffer_region(c.buffer, 0, c.size, map_access::read_only, &data) && data != nullptr) {
        char name[96];
        std::snprintf(name, sizeof(name), "%06llu_%s_%ux%u.bin", static_cast<unsigned long long>(f.frame),
                      c.name.c_str(), c.width, c.height);
        if (FILE* const out = DevOpen(g_dev_dir / L"frames" / name, L"wb")) {
          for (uint32_t y = 0; y < c.height; ++y)
            std::fwrite(static_cast<const uint8_t*>(data) + size_t{y} * c.row_pixels * c.pixel_bytes, c.pixel_bytes,
                        c.width, out);
          std::fclose(out);
        }
        dev->unmap_buffer_region(c.buffer);
      }
      dev->destroy_resource(c.buffer);
    }
    if (f.json.empty()) continue;  // the SSAO pass's output, written with its frame
    if (FILE* const out = DevOpen(g_dev_dir / L"frames" / L"frames.jsonl", L"ab")) {
      std::fputs((f.json + "\n").c_str(), out);
      std::fclose(out);
    }
    Log(reshade::log::level::info, "Development: dumped DLSS frame " + std::to_string(f.frame) + ".");
  }
}

void OnInitPipeline(device* dev, pipeline_layout layout, uint32_t count, const pipeline_subobject* subobjects,
                    pipeline p) {
  if (g_config.dev_dumps) {
    DevDumpShaders(count, subobjects, p);
    DevDescribeRtPipeline(dev, layout, count, subobjects, p);
  }
  AocPipeline(dev, layout, count, subobjects, p);
  for (uint32_t i = 0; i < count; ++i) {
    if (subobjects[i].type != pipeline_subobject_type::compute_shader) continue;
    const auto* const cs = static_cast<const shader_desc*>(subobjects[i].data);
    Digest digest = {};
    if (!DxilDigest(cs, &digest)) return;
    if (g_diagnostics && DeclaresTaaRegisters(cs)) {
      std::unique_lock lock(g_taa_mutex);
      g_compute_digests[p.handle] = digest;
    }
    const int permutation = FindTaaPermutation(digest);
    if (permutation == kNotTaa) return;
    size_t total = 0;
    {
      std::unique_lock lock(g_taa_mutex);
      g_taa_pipelines[p.handle] = permutation;
      total = g_taa_pipelines.size();
    }
    char text[160];
    std::snprintf(text, sizeof(text), "Found the TAA shader of %s (pipeline %llx, %zu so far).",
                  kTaaPermutations[permutation].name, static_cast<unsigned long long>(p.handle), total);
    Log(reshade::log::level::info, text);
    return;
  }
}

void OnDestroyPipeline(device* dev, pipeline p) {
  ForgetAocPipeline(dev, p);
  std::unique_lock lock(g_taa_mutex);
  g_taa_pipelines.erase(p.handle);
  g_compute_digests.erase(p.handle);
}

void OnInitCommandList(command_list* cmd_list) { cmd_list->create_private_data<CmdData>(); }

void ForgetAoCopy(command_list* cmd_list);  // below

void OnDestroyCommandList(command_list* cmd_list) {
  ForgetAoCopy(cmd_list);
  cmd_list->destroy_private_data<CmdData>();
}

void OnResetCommandList(command_list* cmd_list) {
  ForgetAoCopy(cmd_list);
  if (auto* data = cmd_list->get_private_data<CmdData>()) *data = CmdData();
}

void OnBindPipeline(command_list* cmd_list, pipeline_stage, pipeline p) {
  DevAoCopy(cmd_list);
  auto* const data = cmd_list->get_private_data<CmdData>();
  if (data == nullptr) return;
  data->current = p;
  std::shared_lock lock(g_taa_mutex);
  const auto it = g_taa_pipelines.find(p.handle);
  data->taa = it != g_taa_pipelines.end() ? it->second : kNotTaa;
  data->taa_like = g_diagnostics && g_compute_digests.count(p.handle) != 0;
}

void OnPushDescriptors(command_list* cmd_list, shader_stage stages, pipeline_layout layout, uint32_t param,
                       const descriptor_table_update& update) {
  if ((stages & shader_stage::all_graphics) != 0 &&
      update.type == descriptor_type::constant_buffer && update.count == 1 && update.descriptors != nullptr) {
    if (auto* const data = cmd_list->get_private_data<CmdData>()) {
      if (data->gfx_cbv_layout != layout) {
        data->gfx_cbv_layout = layout;
        data->gfx_cbvs.clear();
      }
      if (param >= data->gfx_cbvs.size()) data->gfx_cbvs.resize(param + 1);
      data->gfx_cbvs[param] = static_cast<const buffer_range*>(update.descriptors)[0];
    }
  }
  if ((stages & shader_stage::compute) == 0 || update.type != descriptor_type::constant_buffer || update.count != 1 ||
      update.descriptors == nullptr)
    return;
  auto* const data = cmd_list->get_private_data<CmdData>();
  if (data == nullptr) return;
  if (data->cbv_layout != layout) {  // a new root signature resets the root arguments
    data->cbv_layout = layout;
    data->cbvs.clear();
    data->cbv_set = 0;
  }
  if (param >= data->cbvs.size()) data->cbvs.resize(param + 1);
  data->cbvs[param] = static_cast<const buffer_range*>(update.descriptors)[0];
  if (param < 32) data->cbv_set |= 1u << param;
}

// --- Binding lookups -------------------------------------------------------------------------------------------

using Tables = std::pair<pipeline_layout, std::vector<descriptor_table>>;

// The compute root signature and the descriptor tables bound with it.
const Tables* ComputeTables(const state_tracking& state) {
  for (const auto& [stages, tables] : state.descriptor_tables)
    if ((stages & shader_stage::compute) != 0) return &tables;
  return nullptr;
}

// The graphics root signature and the descriptor tables bound with it.
const Tables* GraphicsTables(const state_tracking& state) {
  for (const auto& [stages, tables] : state.descriptor_tables)
    if ((stages & shader_stage::pixel) != 0) return &tables;
  return nullptr;
}

resource BoundResource(device* dev, const p3rdlss::Descriptors& descriptors, const Tables& tables, RegisterKind kind,
                       uint32_t reg, shader_stage stage = shader_stage::compute) {
  descriptor_heap heap = {0};
  uint32_t offset = 0;
  if (!descriptors.Find(dev, tables.first, tables.second, stage, kind, reg, 0, &heap, &offset))
    return {0};
  const resource_view view = descriptors.View(heap, offset);
  return view == 0 ? resource{0} : dev->get_resource_from_view(view);
}

// Copies `size` bytes at `offset` in a constant buffer the game bound (Unreal keeps them in upload heaps).
bool ReadBuffer(device* dev, const buffer_range& range, uint32_t offset, uint32_t size, void* out) {
  if (range.buffer == 0) return false;
  const resource_desc desc = dev->get_resource_desc(range.buffer);
  if (desc.type != resource_type::buffer || desc.heap != memory_heap::upload ||
      range.offset + offset + size > desc.buffer.size)
    return false;
  void* mapped = nullptr;
  if (!dev->map_buffer_region(range.buffer, range.offset + offset, size, map_access::read_only, &mapped) ||
      mapped == nullptr)
    return false;
  std::memcpy(out, mapped, size);
  dev->unmap_buffer_region(range.buffer);
  return true;
}

bool ReadView(device* dev, const buffer_range& view, TaaConstants* out);  // below

bool ReadTaaConstants(device* dev, const p3rdlss::Descriptors& descriptors, const CmdData& data,
                      pipeline_layout layout, TaaConstants* out, std::string* why) {
  uint32_t globals = UINT32_MAX, view = UINT32_MAX;
  const std::vector<p3rdlss::Descriptors::ParamInfo> params = descriptors.Params(layout);
  for (uint32_t i = 0; i < params.size(); ++i) {
    // A root CBV: push_descriptors in root signature 1.0, push_descriptors_with_ranges_and_flags in 1.1 (Unreal's).
    const p3rdlss::Descriptors::ParamInfo& p = params[i];
    if ((p.type != pipeline_layout_param_type::push_descriptors &&
         p.type != pipeline_layout_param_type::push_descriptors_with_ranges &&
         p.type != pipeline_layout_param_type::push_descriptors_with_ranges_and_flags) ||
        p.ranges.size() != 1 || p.ranges[0].type != descriptor_type::constant_buffer ||
        p.ranges[0].dx_register_space != 0)
      continue;
    if (p.ranges[0].dx_register_index == kGlobalsCbv) globals = i;
    if (p.ranges[0].dx_register_index == kViewCbv) view = i;
  }
  if (globals == UINT32_MAX || view == UINT32_MAX) {
    *why = "its root signature has no root constant buffers b0 and b1";
    return false;
  }
  if (data.cbv_layout != layout || globals >= data.cbvs.size() || view >= data.cbvs.size() ||
      data.cbvs[globals].buffer == 0 || data.cbvs[view].buffer == 0) {
    size_t seen = 0;
    for (const buffer_range& range : data.cbvs) seen += range.buffer != 0;
    *why = "its constant buffers b0 and b1 (root parameters " + std::to_string(globals) + " and " +
           std::to_string(view) + ") were not seen; " + std::to_string(seen) + " root constant buffer(s) set" +
           (data.cbv_layout == layout ? "" : " for another root signature");
    return false;
  }
  int32_t camera_cut = 0;
  if (!ReadBuffer(dev, data.cbvs[globals], kCameraCut, sizeof(camera_cut), &camera_cut) ||
      !ReadView(dev, data.cbvs[view], out)) {
    *why = "its constant buffers could not be read (heap type " +
           std::to_string(static_cast<int>(dev->get_resource_desc(data.cbvs[view].buffer).heap)) + ")";
    return false;
  }
  out->camera_cut = camera_cut != 0;
  return true;
}

// What the add-on reads from Unreal's View uniform buffer (in an upload heap, as Unreal keeps its uniform buffers).
bool ReadView(device* dev, const buffer_range& view, TaaConstants* out) {
  float v[(kViewEnd - kViewBegin) / 4];
  if (!ReadBuffer(dev, view, kViewBegin, sizeof(v), v)) return false;
  const auto at = [&v](uint32_t offset) { return v + (offset - kViewBegin) / 4; };
  std::memcpy(out->clip_to_prev_clip, at(kClipToPrevClip), sizeof(out->clip_to_prev_clip));
  std::memcpy(out->jitter, at(kTemporalAAJitter), sizeof(out->jitter));
  std::memcpy(out->view_rect_min, at(kViewRectMin), sizeof(out->view_rect_min));
  std::memcpy(out->view_size, at(kViewSizeAndInvSize), sizeof(out->view_size));
  out->pre_exposure = *at(kPreExposure);
  std::memcpy(out->taa_params, at(kTemporalAAParams), sizeof(out->taa_params));
  return ReadBuffer(dev, view, kTranslatedWorldToClip, sizeof(out->translated_world_to_clip),
                    out->translated_world_to_clip) &&
         ReadBuffer(dev, view, kTranslatedWorldToView, sizeof(out->translated_world_to_view),
                    out->translated_world_to_view) &&
         ReadBuffer(dev, view, kWorldToClip, sizeof(out->world_to_clip), out->world_to_clip);
}

void SolveCamera(const TaaConstants& c, float camera[3], double* rows_error, double* residual);

// Match Unreal's ViewToClipNoAA and full WorldToView. The input projection already contains the current
// jitter in clip units. NGX gets that shift separately in render pixels. Matrices use row vectors.
bool RayReconstructionMatrices(const TaaConstants& c, float world_to_view[16], float view_to_clip[16]) {
  for (int i = 0; i < 16; ++i) {
    if (!std::isfinite(c.translated_world_to_view[i]) || !std::isfinite(c.translated_world_to_clip[i]) ||
        !std::isfinite(c.world_to_clip[i]))
      return false;
  }
  float camera[3] = {};
  double rows_error = 0, residual = 0;
  SolveCamera(c, camera, &rows_error, &residual);
  if (!(rows_error < 0.001 && residual < 0.1)) return false;
  std::memcpy(world_to_view, c.translated_world_to_view, 16 * sizeof(float));
  float inverse[16] = {};  // the transposed rotation, (0, 0, 0, 1) in the last row
  for (int r = 0; r < 3; ++r)
    for (int k = 0; k < 3; ++k) inverse[r * 4 + k] = c.translated_world_to_view[k * 4 + r];
  inverse[15] = 1.0f;
  for (int r = 0; r < 4; ++r)
    for (int k = 0; k < 4; ++k) {
      float sum = 0.0f;
      for (int j = 0; j < 4; ++j) sum += inverse[r * 4 + j] * c.translated_world_to_clip[j * 4 + k];
      view_to_clip[r * 4 + k] = sum;
    }
  for (int row = 0; row < 4; ++row) {
    float* const p = view_to_clip + row * 4;
    p[0] -= p[3] * c.jitter[0];
    p[1] -= p[3] * c.jitter[1];
    for (int k = 0; k < 4; ++k)
      if (!std::isfinite(p[k])) return false;
  }
  for (int k = 0; k < 3; ++k) {
    for (int r = 0; r < 3; ++r) world_to_view[12 + k] -= camera[r] * world_to_view[r * 4 + k];
    if (!std::isfinite(world_to_view[12 + k])) return false;
    for (int j = 0; j < 3; ++j) {
      float dot = 0.0f;
      for (int r = 0; r < 3; ++r) dot += world_to_view[r * 4 + k] * world_to_view[r * 4 + j];
      if (!(std::fabs(dot - (k == j ? 1.0f : 0.0f)) < 0.002f)) return false;
    }
  }
  return std::fabs(view_to_clip[0]) > 1e-5f && std::fabs(view_to_clip[5]) > 1e-5f &&
         std::fabs(view_to_clip[11]) > 1e-5f && std::fabs(view_to_clip[14]) > 1e-5f;
}

// --- SSAO's noise ----------------------------------------------------------------------------------------------

// The game's SSAO pass (one full-screen triangle into an R8 target at the render size) rotates its samples by vectors
// from a 64x64 R8G8 noise texture (its pixel shader's t3, point sampled, one texel a pixel: ScreenSpaceAOParams[1].xy
// is the render size / 64). It is Unreal's SSAORandomization: 16 rotations over half a turn, the same in every 4x4
// tile. Each frame the lookup shifts by TemporalOffset = (TAA sample index % 8) * (2.48, 7.52) / 64
// (ScreenSpaceAOParams[3].xy: row 30 of the pixel shader's $Globals, b0, with 1 / tan(fov / 2) in .w). The sample
// index also picks the camera jitter, so every jitter position meets the same rotations: the game's TAA blurs the 8
// steps together, DLSS keeps them as a fine lattice on skin and in corners (Junpei's cheek; docs/recon.md).
// While DLSS runs (SsaoBlueNoise), the texture holds spatiotemporal blue noise instead, the next of its 64 frames at
// every present, and the offset is 0: every frame's rotations are blue noise with no tile, and every pixel walks
// through well-spread rotations over the frames. The noise (src/stbn_64x64x64.bin, made by tools/make_stbn.py) gives
// the angle over half a turn; the vector's length, which scales the sample radius, is 1 - 0.23 v with v the noise
// half the volume away (Unreal's lengths also run from 0.77 to 1). The game's noise is read back first and goes back
// into the texture when DLSS or the setting is off.
constexpr float kAoStepX = 2.48f / 64.0f, kAoStepY = 7.52f / 64.0f;  // TemporalOffset's step
constexpr uint32_t kAoOffsetRow = 30;     // ScreenSpaceAOParams[3] in the pixel shader's $Globals (b0)
constexpr uint32_t kAoNoiseSrv = 3;       // the pixel shader's noise texture (t3)
constexpr uint32_t kNoiseSize = 64;       // texels a side
constexpr uint32_t kNoiseFrames = 64;     // blue noise frames
constexpr uint32_t kNoiseRowPitch = 256;  // bytes a texel row in the add-on's buffer (64 texels of 2 bytes, padded)
constexpr uint64_t kNoiseSliceBytes = uint64_t{kNoiseRowPitch} * kNoiseSize;
constexpr uint32_t kNoiseGameSlice = kNoiseFrames;  // the game's noise, read back, after the blue noise frames
constexpr int kStbnResource = 101;        // src/stbn_64x64x64.bin (version.rc.in)
constexpr float kPi = 3.14159265358979f;

std::atomic<uint64_t> g_ao_seen_frame{0};  // g_frame at the last SSAO pass seen while DLSS ran
std::atomic<int> g_ao_step{-1};            // the step the game gave that pass's offset, -1 if not found
std::atomic<bool> g_ao_zeroed{false};      // its offset was set to 0
std::atomic<bool> g_ao_logged_found{false}, g_ao_logged_missing{false};
std::atomic<int> g_dev_ao_waiting{0};      // development: command lists with a copy of the pass's output to make

// Every 64x64 R8G8 texture the game creates, with the state its last barrier left it in (a resource_usage). Unreal
// uploads the noise texture's contents once and never moves it again, so that is the state it rests in.
struct TrackedTexture {
  std::atomic<uint64_t> handle{0};
  std::atomic<uint32_t> state{0};
};
constexpr uint32_t kTrackedTextures = 16;
std::array<TrackedTexture, kTrackedTextures> g_rg8;
std::atomic<uint32_t> g_rg8_count{0};  // slots in use or used before
std::mutex g_rg8_mutex;                // their creation and destruction

// The noise texture and the add-on's buffer, at the present (g_noise_mutex; the atomics are read without it).
std::atomic<uint64_t> g_noise_bound{0};    // the noise texture the SSAO pass bound last (set at the pass)
std::atomic<uint64_t> g_noise_texture{0};  // g_noise
std::atomic<bool> g_noise_active{false};   // the texture holds blue noise: the pass's offset is 0
std::atomic<uint64_t> g_noise_written{0};  // blue noise frames written
std::mutex g_noise_mutex;
resource g_noise = {0};
resource_usage g_noise_state = resource_usage::undefined;
bool g_noise_known = false;    // g_noise_state was followed from the texture's creation (0 is D3D12's common state)
resource g_noise_upload = {0};  // kNoiseFrames frames of blue noise, then the game's noise, as the copies read them
bool g_noise_saved = false;     // the game's noise is in g_noise_upload
bool g_noise_failed = false;    // the buffer could not be made or filled: blue noise stays off
std::string g_noise_status = "Blue-noise SSAO: the SSAO pass's noise texture has not been seen yet.";

// The step k of a row (x, y, z, w) = (k * 2.48 / 64, k * 7.52 / 64, ..., 1 / tan(fov / 2)), or -1.
int AoOffsetStep(const float* row) {
  if (!(row[3] > 0.2f && row[3] < 10.0f)) return -1;
  const float kx = row[0] / kAoStepX, ky = row[1] / kAoStepY;
  const long k = std::lround(kx);
  if (k < 0 || k > 7 || std::fabs(kx - static_cast<float>(k)) > 1e-3f ||
      std::fabs(ky - static_cast<float>(k)) > 1e-3f)
    return -1;
  return static_cast<int>(k);
}

// Sets the SSAO pass's offset to 0: row 30 of its pixel shader's b0, a root constant buffer the game filled in an
// upload heap, before the GPU reads it; only when the row holds an offset.
void ZeroSsaoOffset(command_list* cmd, const CmdData& data) {
  device* const dev = cmd->get_device();
  auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
  if (descriptors == nullptr) return;
  const std::vector<p3rdlss::Descriptors::ParamInfo> params = descriptors->Params(data.gfx_cbv_layout);
  uint32_t param = UINT32_MAX;
  for (uint32_t i = 0; i < params.size(); ++i) {
    const p3rdlss::Descriptors::ParamInfo& p = params[i];
    if (p.ranges.size() == 1 && p.ranges[0].type == descriptor_type::constant_buffer &&
        p.ranges[0].dx_register_index == 0 && p.ranges[0].dx_register_space == 0 &&
        p.ranges[0].visibility == shader_stage::pixel) {
      param = i;
      break;
    }
  }
  float row[4] = {};
  int step = -1;
  if (param < data.gfx_cbvs.size() && data.gfx_cbvs[param].buffer != 0 &&
      ReadBuffer(dev, data.gfx_cbvs[param], kAoOffsetRow * 16, sizeof(row), row))
    step = AoOffsetStep(row);
  bool zeroed = false;
  if (step >= 0) {
    const buffer_range& range = data.gfx_cbvs[param];
    void* mapped = nullptr;
    if (dev->map_buffer_region(range.buffer, range.offset + kAoOffsetRow * 16, 2 * sizeof(float),
                               map_access::write_only, &mapped) &&
        mapped != nullptr) {
      std::memset(mapped, 0, 2 * sizeof(float));
      dev->unmap_buffer_region(range.buffer);
      zeroed = true;
    }
  }
  g_ao_step = step;
  g_ao_zeroed = zeroed;
  char text[220];
  if (zeroed && !g_ao_logged_found.exchange(true)) {
    std::snprintf(text, sizeof(text),
                  "SSAO: its noise offset is row 30 of the pixel shader's b0 (root parameter %u), 0 while the "
                  "blue noise runs.",
                  param);
    Log(reshade::log::level::info, text);
  } else if (!zeroed && !g_ao_logged_missing.exchange(true)) {
    std::snprintf(text, sizeof(text),
                  "SSAO: row 30 of the pixel shader's b0 (root parameter %d) holds no noise offset (%g %g %g %g); "
                  "the blue noise keeps the game's offset there.",
                  param == UINT32_MAX ? -1 : static_cast<int>(param), row[0], row[1], row[2], row[3]);
    Log(reshade::log::level::warning, text);
  }
}

// Unreal's FMath::Quantize8SignedByte: -1..1 to 0..255.
uint8_t Quantize8Signed(float v) {
  return static_cast<uint8_t>(std::clamp(static_cast<int>((v * 0.5f + 0.5f) * 255.999f), 0, 255));
}

// A texel of Unreal's SSAORandomization (FSystemTextures): 16 rotations over half a turn with lengths 0.77 to 1, in
// a 4x4 tile.
void UnrealNoiseTexel(uint32_t x, uint32_t y, uint8_t rg[2]) {
  static constexpr int kReorder[16] = {0, 11, 7, 3, 10, 4, 15, 12, 6, 8, 1, 14, 13, 2, 9, 5};
  const float w = static_cast<float>(kReorder[(x % 4) + (y % 4) * 4]);
  const float angle = w / 16.0f * kPi;
  const float length = 1.0f - (std::sin(198.0f * w * 0.01f) * 0.5f + 0.5f) * 23.0f * 0.01f;
  rg[0] = Quantize8Signed(std::cos(angle) * length);
  rg[1] = Quantize8Signed(std::sin(angle) * length);
}

bool IsNoiseTexture(const resource_desc& desc) {
  return desc.type == resource_type::texture_2d && desc.texture.width == kNoiseSize &&
         desc.texture.height == kNoiseSize && desc.texture.depth_or_layers == 1 && desc.texture.levels == 1 &&
         (desc.texture.format == format::r8g8_unorm || desc.texture.format == format::r8g8_typeless);
}

void OnInitResource(device* dev, const resource_desc& desc, const subresource_data*, resource_usage state,
                    resource res) {
  if (g_config.dev_dumps && desc.type == resource_type::buffer && dev->get_api() == device_api::d3d12 && res != 0) {
    if (const uint64_t va = dev->get_resource_gpu_address(res); va != 0) {
      std::unique_lock lock(g_va_mutex);
      g_va_buffers[va] = {res, desc.buffer.size};
    }
  }
  if (!IsNoiseTexture(desc)) return;
  std::lock_guard lock(g_rg8_mutex);
  const uint32_t count = g_rg8_count.load();
  uint32_t slot = count;
  for (uint32_t i = 0; i < count; ++i) {
    if (g_rg8[i].handle.load() == 0) {
      slot = i;
      break;
    }
  }
  if (slot >= kTrackedTextures) return;
  g_rg8[slot].state = static_cast<uint32_t>(state);
  g_rg8[slot].handle = res.handle;
  if (slot == count) g_rg8_count = count + 1;
}

bool TrackedState(resource res, resource_usage* state) {
  const uint32_t count = g_rg8_count.load();
  for (uint32_t i = 0; i < count; ++i) {
    if (g_rg8[i].handle.load() == res.handle) {
      *state = static_cast<resource_usage>(g_rg8[i].state.load());
      return true;
    }
  }
  return false;
}

// --- Ray Reconstruction's G-buffer ---------------------------------------------------------------------------------

// The G-buffer targets of the base pass drawn last (Unreal's scene textures, alive for the whole frame): 0 GBufferA
// (R10G10B10A2: the world normal * 0.5 + 0.5), 1 GBufferB (BGRA8: metallic, specular, roughness, shading model and
// flags), 2 GBufferC (BGRA8 sRGB: the base color). Noted where the game binds the base pass's six targets (scene color
// and GBufferA to E; the planar reflection's base pass comes first in a frame, the main view's last), with the states
// the game's barriers leave them in, for the guides pass at the TAA.
struct GBufferTexture {
  std::atomic<uint64_t> handle{0};
  std::atomic<uint32_t> state{0};  // resource_usage
};
std::array<GBufferTexture, 3> g_gbuffer;

void OnBindRenderTargets(command_list* cmd_list, uint32_t count, const resource_view* rtvs, resource_view) {
  DevAoCopy(cmd_list);
  if (count != 6 || rtvs == nullptr || rtvs[1] == 0 || rtvs[2] == 0 || rtvs[3] == 0) return;
  device* const dev = cmd_list->get_device();
  if (dev->get_resource_view_desc(rtvs[1]).format != format::r10g10b10a2_unorm ||
      dev->get_resource_view_desc(rtvs[2]).format != format::b8g8r8a8_unorm ||
      dev->get_resource_view_desc(rtvs[3]).format != format::b8g8r8a8_unorm_srgb)
    return;
  for (int i = 0; i < 3; ++i) {
    g_gbuffer[i].handle = dev->get_resource_from_view(rtvs[i + 1]).handle;
    g_gbuffer[i].state = static_cast<uint32_t>(resource_usage::render_target);
  }
}

void OnBarrier(command_list* cmd_list, uint32_t count, const resource* resources, const resource_usage*,
               const resource_usage* new_states) {
  DevAoCopy(cmd_list);
  for (uint32_t i = 0; i < count; ++i)
    for (GBufferTexture& g : g_gbuffer)
      if (resources[i].handle != 0 && g.handle.load(std::memory_order_relaxed) == resources[i].handle)
        g.state = static_cast<uint32_t>(new_states[i]);
  const uint32_t tracked = g_rg8_count.load(std::memory_order_acquire);
  if (tracked == 0) return;
  for (uint32_t i = 0; i < count; ++i) {
    if (resources[i] == 0) continue;
    for (uint32_t j = 0; j < tracked; ++j)
      if (g_rg8[j].handle.load(std::memory_order_relaxed) == resources[i].handle)
        g_rg8[j].state = static_cast<uint32_t>(new_states[i]);
  }
}

// From OnDestroyResource.
void ForgetNoiseTexture(resource res) {
  const uint32_t count = g_rg8_count.load();
  for (uint32_t i = 0; i < count; ++i) {
    if (g_rg8[i].handle.load() != res.handle) continue;
    std::lock_guard lock(g_rg8_mutex);
    if (g_rg8[i].handle.load() == res.handle) g_rg8[i].handle = 0;
  }
  uint64_t bound = res.handle;
  g_noise_bound.compare_exchange_strong(bound, 0);
  if (g_noise_texture.load() != res.handle) return;
  std::lock_guard lock(g_noise_mutex);
  if (g_noise != res) return;
  g_noise = {0};
  g_noise_known = false;
  g_noise_texture = 0;
  g_noise_saved = false;
  g_noise_active = false;
  g_noise_status = "Blue-noise SSAO: the game released its noise texture.";
}

// The add-on's buffer: kNoiseFrames frames of blue noise as Unreal encodes its rotation vectors, then room for the
// game's noise. Rows of kNoiseRowPitch bytes, as copies between buffers and textures want them.
bool CreateNoiseUpload(device* dev) {
  const HRSRC info = FindResourceW(g_module, MAKEINTRESOURCEW(kStbnResource), RT_RCDATA);
  const HGLOBAL handle = info != nullptr ? LoadResource(g_module, info) : nullptr;
  const auto* const stbn = handle != nullptr ? static_cast<const uint8_t*>(LockResource(handle)) : nullptr;
  if (stbn == nullptr || SizeofResource(g_module, info) != kNoiseSize * kNoiseSize * kNoiseFrames) {
    g_noise_status = "Blue-noise SSAO: the add-on's noise data is missing.";
    return false;
  }
  const uint64_t size = kNoiseSliceBytes * (kNoiseFrames + 1);
  if (!dev->create_resource(resource_desc(size, memory_heap::upload, resource_usage::copy_source), nullptr,
                            resource_usage::cpu_access, &g_noise_upload)) {
    g_noise_status = "Blue-noise SSAO: the add-on's buffer could not be created.";
    return false;
  }
  void* mapped = nullptr;
  if (!dev->map_buffer_region(g_noise_upload, 0, size, map_access::write_only, &mapped) || mapped == nullptr) {
    dev->destroy_resource(g_noise_upload);
    g_noise_upload = {0};
    g_noise_status = "Blue-noise SSAO: the add-on's buffer could not be written.";
    return false;
  }
  auto* const out = static_cast<uint8_t*>(mapped);
  std::memset(out, 0, size);
  const auto value = [stbn](uint32_t t, uint32_t y, uint32_t x) {
    const uint8_t v = stbn[(t % kNoiseFrames * kNoiseSize + y % kNoiseSize) * kNoiseSize + x % kNoiseSize];
    return (static_cast<float>(v) + 0.5f) / 256.0f;
  };
  for (uint32_t t = 0; t < kNoiseFrames; ++t) {
    for (uint32_t y = 0; y < kNoiseSize; ++y) {
      for (uint32_t x = 0; x < kNoiseSize; ++x) {
        const float angle = kPi * value(t, y, x);
        const float length = 1.0f - 0.23f * value(t + kNoiseFrames / 2, y + kNoiseSize / 2, x + kNoiseSize / 2);
        uint8_t* const texel = out + t * kNoiseSliceBytes + y * kNoiseRowPitch + x * 2;
        texel[0] = Quantize8Signed(length * std::cos(angle));
        texel[1] = Quantize8Signed(length * std::sin(angle));
      }
    }
  }
  dev->unmap_buffer_region(g_noise_upload);
  return true;
}

// Reads the game's noise into the add-on's buffer, once, waiting for the GPU; logs whether it is Unreal's tile.
bool SaveGameNoise(command_queue* queue) {
  device* const dev = queue->get_device();
  resource readback = {0};
  if (!dev->create_resource(resource_desc(kNoiseSliceBytes, memory_heap::readback, resource_usage::copy_dest), nullptr,
                            resource_usage::copy_dest, &readback)) {
    g_noise_status = "Blue-noise SSAO: the game's noise could not be read back.";
    return false;
  }
  command_list* const cmd = queue->get_immediate_command_list();
  cmd->barrier(g_noise, g_noise_state, resource_usage::copy_source);
  cmd->copy_texture_to_buffer(g_noise, 0, nullptr, readback, 0, kNoiseRowPitch / 2, kNoiseSize);
  cmd->barrier(g_noise, resource_usage::copy_source, g_noise_state);
  queue->flush_immediate_command_list();
  queue->wait_idle();
  bool saved = false;
  int differ = -1;
  void* data = nullptr;
  if (dev->map_buffer_region(readback, 0, kNoiseSliceBytes, map_access::read_only, &data) && data != nullptr) {
    void* slot = nullptr;
    if (dev->map_buffer_region(g_noise_upload, kNoiseGameSlice * kNoiseSliceBytes, kNoiseSliceBytes,
                               map_access::write_only, &slot) &&
        slot != nullptr) {
      std::memcpy(slot, data, kNoiseSliceBytes);
      dev->unmap_buffer_region(g_noise_upload);
      saved = true;
    }
    differ = 0;
    for (uint32_t y = 0; y < kNoiseSize; ++y) {
      for (uint32_t x = 0; x < kNoiseSize; ++x) {
        uint8_t rg[2];
        UnrealNoiseTexel(x, y, rg);
        const uint8_t* const texel = static_cast<const uint8_t*>(data) + y * kNoiseRowPitch + x * 2;
        if (std::abs(texel[0] - rg[0]) > 1 || std::abs(texel[1] - rg[1]) > 1) ++differ;
      }
    }
    dev->unmap_buffer_region(readback);
  }
  dev->destroy_resource(readback);
  if (!saved) {
    g_noise_status = "Blue-noise SSAO: the game's noise could not be saved.";
    return false;
  }
  Log(reshade::log::level::info,
      differ == 0 ? std::string("SSAO: read the game's noise back: Unreal's 4x4 tile of rotations.")
                  : "SSAO: read the game's noise back; " + std::to_string(differ) +
                        " of 4096 texels differ from Unreal's tile (it goes back as read).");
  return true;
}

void WriteNoise(command_queue* queue, uint32_t slice) {
  command_list* const cmd = queue->get_immediate_command_list();
  cmd->barrier(g_noise, g_noise_state, resource_usage::copy_dest);
  cmd->copy_buffer_to_texture(g_noise_upload, slice * kNoiseSliceBytes, kNoiseRowPitch / 2, kNoiseSize, g_noise, 0);
  cmd->barrier(g_noise, resource_usage::copy_dest, g_noise_state);
  queue->flush_immediate_command_list();
}

// At every present: takes over the noise texture the SSAO pass bound, then writes the next blue noise frame into it
// while DLSS and the pass run with SsaoBlueNoise, or the game's noise once that ends. The copies run on the present's
// queue between frames, where the texture rests in its usual state.
void SsaoNoisePresent(command_queue* queue, uint64_t frame) {
  const bool blue = g_config.ssao_blue_noise && g_config.enabled && g_last_dlss_frame.load() + 2 >= frame &&
                    g_ao_seen_frame.load() + 2 >= frame;
  std::lock_guard lock(g_noise_mutex);
  const resource bound = {g_noise_bound.load()};
  if (bound != 0 && bound != g_noise) {
    if (g_noise_active && g_noise != 0) WriteNoise(queue, kNoiseGameSlice);  // a texture the game still has
    g_noise = bound;
    g_noise_texture = bound.handle;
    g_noise_saved = false;
    g_noise_active = false;
    g_noise_known = TrackedState(bound, &g_noise_state);
    char text[200];
    if (!g_noise_known)
      std::snprintf(text, sizeof(text),
                    "SSAO: its noise texture (t3, 64x64 R8G8) is %llx, made before the add-on could follow its "
                    "state; blue noise stays off.",
                    static_cast<unsigned long long>(bound.handle));
    else
      std::snprintf(text, sizeof(text), "SSAO: its noise texture (t3, 64x64 R8G8) is %llx, resting in state 0x%x.",
                    static_cast<unsigned long long>(bound.handle), static_cast<unsigned>(g_noise_state));
    Log(reshade::log::level::info, text);
    g_noise_status = !g_noise_known
                         ? "Blue-noise SSAO: the noise texture's state is unknown (it was made before the add-on loaded)."
                         : "Blue-noise SSAO: waiting for DLSS and the SSAO pass.";
  }
  if (g_noise == 0 || !g_noise_known || g_noise_failed) return;
  resource_usage state = g_noise_state;
  if (TrackedState(g_noise, &state) && state != g_noise_state) {
    if (state == resource_usage::copy_dest) return;  // the game is writing it
    char text[120];
    std::snprintf(text, sizeof(text), "SSAO: its noise texture moved from state 0x%x to 0x%x.",
                  static_cast<unsigned>(g_noise_state), static_cast<unsigned>(state));
    Log(reshade::log::level::warning, text);
    g_noise_state = state;
  }
  if (blue) {
    if (g_noise_upload == 0 && !CreateNoiseUpload(queue->get_device())) {
      g_noise_failed = true;
      Log(reshade::log::level::warning, g_noise_status);
      return;
    }
    if (!g_noise_saved) {
      if (!SaveGameNoise(queue)) {
        g_noise_failed = true;
        Log(reshade::log::level::warning, g_noise_status);
        return;
      }
      g_noise_saved = true;
    }
    WriteNoise(queue, static_cast<uint32_t>(g_noise_written++ % kNoiseFrames));
    if (!g_noise_active.exchange(true))
      Log(reshade::log::level::info, "SSAO: blue noise from frame " + std::to_string(frame) + " on.");
  } else if (g_noise_active) {
    WriteNoise(queue, kNoiseGameSlice);
    g_noise_active = false;
    g_noise_status = "Blue-noise SSAO: the game's noise is back (DLSS, the SSAO pass or the setting is off).";
    Log(reshade::log::level::info, "SSAO: the game's noise is back (frame " + std::to_string(frame) + ").");
  }
}

// The SSAO pass: a full-screen triangle (3 indices, one instance) into one R8 target at DLSS's render size, while
// DLSS runs.
void SsaoDraw(command_list* cmd, uint32_t vertices, uint32_t instances) {
  if (vertices != 3 || instances != 1 || !g_config.enabled || g_last_dlss_frame.load() + 2 < g_frame.load()) return;
  auto* const state = cmd->get_private_data<state_tracking>();
  auto* const data = cmd->get_private_data<CmdData>();
  if (state == nullptr || data == nullptr || state->render_targets.size() != 1 || state->render_targets[0] == 0) return;
  device* const dev = cmd->get_device();
  const format f = dev->get_resource_view_desc(state->render_targets[0]).format;
  if (f != format::r8_unorm && f != format::r8_typeless) return;
  const resource target = dev->get_resource_from_view(state->render_targets[0]);
  const resource_desc desc = dev->get_resource_desc(target);
  if (desc.texture.width != g_render_width.load() || desc.texture.height != g_render_height.load()) return;
  g_ao_seen_frame = g_frame.load();
  if (g_config.ssao_blue_noise) {
    const Tables* const tables = GraphicsTables(*state);
    auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
    if (tables != nullptr && descriptors != nullptr) {
      const resource noise =
          BoundResource(dev, *descriptors, *tables, RegisterKind::kShaderResource, kAoNoiseSrv, shader_stage::pixel);
      if (noise != 0 && IsNoiseTexture(dev->get_resource_desc(noise))) g_noise_bound = noise.handle;
    }
    if (g_noise_active) ZeroSsaoOffset(cmd, *data);
  }
  // Development: the pass's output of a frame being dumped, copied once the pass is recorded.
  if (g_config.dev_dumps && g_dev_frames_left.load() > 0 && data->ao_dump == 0) {
    data->ao_dump = target;
    data->ao_dump_frame = g_frame.load();
    ++g_dev_ao_waiting;
  }
}

// Development: copies a 2D texture in state `state` (top mip) to a readback buffer, to be written with frame `frame`'s
// dump as <frame>_<name>_<w>x<h>.bin, rows of the format's pixels (1 to 16 bytes each, uncompressed formats only).
void DevTextureCopy(command_list* cmd, resource texture, resource_usage state, uint64_t frame_index, const char* name) {
  device* const dev = cmd->get_device();
  const resource_desc desc = dev->get_resource_desc(texture);
  if (desc.type != resource_type::texture_2d) return;
  // Subresource zero of a D32S8 texture is the four-byte depth plane. D3D12 requires
  // a whole-subresource copy with no source box for depth-stencil formats.
  const bool depth32 = format_to_typeless(desc.texture.format) == format::r32_g8_typeless;
  const uint32_t pixel = depth32 ? 4u : format_row_pitch(desc.texture.format, 1);
  if (pixel != 1 && pixel != 2 && pixel != 4 && pixel != 8 && pixel != 16) return;
  const uint32_t w = desc.texture.width, h = desc.texture.height;
  const uint32_t row = (w * pixel + 255) / 256 * 256 / pixel;  // in pixels: rows of a multiple of 256 bytes
  const uint64_t size = uint64_t{row} * h * pixel;
  resource buffer = {0};
  if (!dev->create_resource(resource_desc(size, memory_heap::readback, resource_usage::copy_dest), nullptr,
                            resource_usage::copy_dest, &buffer))
    return;
  cmd->barrier(texture, state, resource_usage::copy_source);
  const subresource_box box = {0, 0, 0, w, h, 1};
  if (depth32)
    cmd->copy_texture_to_buffer(texture, 0, nullptr, buffer, 0);
  else
    cmd->copy_texture_to_buffer(texture, 0, &box, buffer, 0, row, h);
  cmd->barrier(texture, resource_usage::copy_source, state);
  DevFrame frame;
  frame.frame = frame_index;
  frame.copies.push_back({buffer, w, h, row, size, name, pixel});
  std::lock_guard lock(g_dev_mutex);
  g_dev_pending.push_back(std::move(frame));
}

// Development: copies the SSAO pass's output (still a render target) at the next command recorded after the pass, as
// <frame>_ao_<w>x<h>.bin (one byte a pixel), and the AO composite's target after the composite as
// <frame>_afteraoc_<w>x<h>.bin.
void DevAoCopy(command_list* cmd) {
  if (g_ao_restore_armed.load(std::memory_order_relaxed) != 0) AoRestoreAtNextCommand(cmd);
  if (g_dev_ao_waiting.load(std::memory_order_relaxed) == 0) return;
  auto* const data = cmd->get_private_data<CmdData>();
  if (data == nullptr) return;
  if (data->ao_dump != 0) {
    const resource target = data->ao_dump;
    data->ao_dump = {0};
    --g_dev_ao_waiting;
    DevTextureCopy(cmd, target, resource_usage::render_target, data->ao_dump_frame, "ao");
  }
  if (data->aoc_after != 0) {
    const resource target = data->aoc_after;
    data->aoc_after = {0};
    --g_dev_ao_waiting;
    DevTextureCopy(cmd, target, resource_usage::render_target, data->aoc_after_frame, "afteraoc");
  }
}

void ForgetAoCopy(command_list* cmd_list) {
  auto* const data = cmd_list->get_private_data<CmdData>();
  if (data == nullptr) return;
  if (data->ao_restore_next) {
    data->ao_restore_next = false;
    --g_ao_restore_armed;
  }
  if (data->ao_dump != 0) {
    data->ao_dump = {0};
    --g_dev_ao_waiting;
  }
  if (data->aoc_after != 0) {
    data->aoc_after = {0};
    --g_dev_ao_waiting;
  }
}

// --- Development: ray traced AO without the characters ------------------------------------------------------------

// The game's ray traced AO (r.RayTracing.AmbientOcclusion, which the game leaves off) breaks its toon-shaded characters
// (near black bodies, glowing rims; docs/recon.md, "The game's ray tracing"). Unreal applies the frame's AO (SSAO, or
// the ray traced AO in its place) to the scene color in a composite (pixel shader b9a947d6..., a full-screen triangle
// that writes 1 + Intensity * (AO - 1) into alpha for every pixel that is not unlit), and other passes read the AO
// texture too. The add-on's version (rt_ao_composite.hlsl, same inputs and bindings) can skip pixels by shading model
// and by GBufferB's flag bits, from a control word written into the int of the pass's $Globals that the original leaves
// unread, and clamps the AO to 0..1. Each game pipeline with that pixel shader gets a copy with the add-on's when the
// game creates it; at its draw the copy is bound in its place. 2026-11-05 in the mall: the characters are default lit
// like everything else (the shading model mask cannot single them out), but they and other movable objects lack
// GBufferB.a's flag 0x40, which the static scene has.
constexpr Digest kRtAoCompositeDigest = {0xb9, 0xa9, 0x47, 0xd6, 0xa9, 0xf1, 0x63, 0x6c,
                                         0x39, 0xe3, 0xab, 0x73, 0x38, 0xb6, 0xb7, 0x3d};
constexpr uint32_t kAocSlots = 8;
struct AocSlot {
  std::atomic<uint64_t> game{0};  // the game's composite pipeline
  std::atomic<uint64_t> ours{0};  // its copy with the add-on's pixel shader
};
std::array<AocSlot, kAocSlots> g_aoc;
std::atomic<uint32_t> g_aoc_count{0};    // slots in use or used before
std::mutex g_aoc_mutex;                  // their creation and destruction
std::atomic<uint64_t> g_aoc_frame{0};    // g_frame at the last composite draw seen
std::atomic<bool> g_aoc_replaced{false};  // the add-on's composite ran at that draw
std::atomic<bool> g_aoc_logged{false};
std::atomic<uint64_t> g_aoc_mask_logged{0};  // the AO texture's size and format, as last logged

// The game's character pass (pixel shader 0ce72bea..., a full-screen triangle after the lights and the reflections):
// on the pixels of its characters (custom stencil 1 to 5 where the custom depth is the scene's) it divides the color by
// the square root of the AO (at least 1e-4) and draws the toon outline. The last reader of the AO texture in a frame.
constexpr Digest kCharacterPassDigest = {0x0c, 0xe7, 0x2b, 0xea, 0x24, 0x72, 0x95, 0x54,
                                         0xf6, 0x39, 0xb2, 0x78, 0xc4, 0x63, 0xb5, 0xde};
std::array<std::atomic<uint64_t>, kAocSlots> g_charpass;  // its pipelines
std::atomic<uint32_t> g_charpass_count{0};

// The ray traced textures as their denoisers made them (the AO, and the GI under ray traced GI), copied at the composite
// before AoFix changes them, and copied back after the character pass (AoRestore): each is also its denoiser's history
// for the next frame, which would otherwise drift on the characters. One copy per role, size and format (the dorm's
// planar reflection renders the scene a second time at another size). Ours, kept in copy_source between uses.
constexpr uint32_t kRoleAo = 0, kRoleGi = 1;
struct AoBackupTexture {
  resource res = {0};
  uint32_t width = 0, height = 0;
  format fmt = format::unknown;
  uint32_t role = kRoleAo;
  uint64_t used = 0;  // g_frame when last used
};
struct PendingRestore {
  resource target = {0};  // the game's texture
  resource from = {0};    // its copy
#ifdef P3R_DEVELOPER
  uint64_t dump_frame = 0;  // capture the same AO history again after restoring it
#endif
};
std::mutex g_ao_backup_mutex;
std::array<AoBackupTexture, 4> g_ao_backups;
std::array<PendingRestore, 2> g_ao_pending;  // under g_ao_backup_mutex
std::atomic<uint32_t> g_ao_restore{0};       // how many of g_ao_pending wait to go back
std::atomic<uint64_t> g_ao_restored_after{0}, g_ao_restored_at_taa{0}, g_ao_restore_missed{0};  // counts
std::atomic<uint64_t> g_ao_fixes{0};  // composites AoFix ran before

// The game's composite under ray traced GI (pixel shader 97b1c439..., the same pass's GI permutation): it multiplies
// the scene color by the AO (t2) like the AO-only one, and adds the denoised GI (t3) times the diffuse color (from
// GBufferB t0 and GBufferC t1). Its pipelines.
constexpr Digest kGiCompositeDigest = {0x97, 0xb1, 0xc4, 0x39, 0x71, 0xdf, 0x1d, 0x78,
                                       0x38, 0x65, 0xe3, 0x74, 0x79, 0x91, 0x91, 0x9e};
std::array<std::atomic<uint64_t>, kAocSlots> g_gic;
std::atomic<uint32_t> g_gic_count{0};
std::atomic<uint64_t> g_gic_mask{0};  // the GI texture the GI composite read last, for the pass trace

using PipelineSlots = std::array<std::atomic<uint64_t>, kAocSlots>;

// Notes a game pipeline in `slots` (the character pass's, the GI composite's), logged as `what`.
void NotePipeline(PipelineSlots& slots, std::atomic<uint32_t>& count, pipeline p, const char* what) {
  std::lock_guard lock(g_aoc_mutex);
  const uint32_t used = count.load();
  uint32_t slot = used < kAocSlots ? used : kAocSlots;
  for (uint32_t s = 0; s < used; ++s) {
    if (slots[s].load() == 0) {
      slot = s;
      break;
    }
  }
  char text[120];
  if (slot == kAocSlots) {
    std::snprintf(text, sizeof(text), "Ray traced lighting: no slot left for another %s pipeline.", what);
    Log(reshade::log::level::warning, text);
    return;
  }
  slots[slot] = p.handle;
  if (slot == used) count = used + 1;
  std::snprintf(text, sizeof(text), "Ray traced lighting: the game's %s is pipeline %llx.", what,
                static_cast<unsigned long long>(p.handle));
  Log(reshade::log::level::info, text);
}

bool InSlots(const PipelineSlots& slots, const std::atomic<uint32_t>& count, pipeline p) {
  if (p == 0) return false;
  const uint32_t used = count.load(std::memory_order_relaxed);
  for (uint32_t s = 0; s < used; ++s)
    if (slots[s].load(std::memory_order_relaxed) == p.handle) return true;
  return false;
}

void ForgetInSlots(PipelineSlots& slots, const std::atomic<uint32_t>& count, pipeline p) {
  const uint32_t used = count.load();
  for (uint32_t s = 0; s < used; ++s) {
    uint64_t handle = p.handle;
    slots[s].compare_exchange_strong(handle, 0);
  }
}

// From OnInitPipeline: the game's character pass and GI composite pipelines noted, and a copy of the game's AO composite
// pipeline with the add-on's pixel shader (development).
void AocPipeline(device* dev, pipeline_layout layout, uint32_t count, const pipeline_subobject* subobjects, pipeline p) {
  for (uint32_t i = 0; i < count; ++i) {
    if (subobjects[i].type != pipeline_subobject_type::pixel_shader || subobjects[i].data == nullptr) continue;
    Digest digest = {};
    if (!DxilDigest(static_cast<const shader_desc*>(subobjects[i].data), &digest)) return;
    if (digest == kCharacterPassDigest) return NotePipeline(g_charpass, g_charpass_count, p, "character pass");
    if (digest == kGiCompositeDigest) return NotePipeline(g_gic, g_gic_count, p, "GI composite");
    if (digest != kRtAoCompositeDigest) return;
    std::vector<pipeline_subobject> objects(subobjects, subobjects + count);
    shader_desc ps = {};
    ps.code = kRtAoCompositePs;
    ps.code_size = sizeof(kRtAoCompositePs);
    objects[i].count = 1;
    objects[i].data = &ps;
    pipeline copy = {0};
    const bool made = dev->create_pipeline(layout, count, objects.data(), &copy);
    std::lock_guard lock(g_aoc_mutex);
    const uint32_t used = g_aoc_count.load();
    uint32_t slot = used < kAocSlots ? used : kAocSlots;
    for (uint32_t s = 0; s < used; ++s) {
      if (g_aoc[s].game.load() == 0) {
        slot = s;
        break;
      }
    }
    char text[160];
    if (!made || slot == kAocSlots) {
      if (made) dev->destroy_pipeline(copy);
      std::snprintf(text, sizeof(text), "Ray traced AO: no copy of the game's composite pipeline %llx (%s).",
                    static_cast<unsigned long long>(p.handle), made ? "no free slot" : "create_pipeline failed");
      Log(reshade::log::level::warning, text);
      return;
    }
    g_aoc[slot].ours = copy.handle;
    g_aoc[slot].game = p.handle;
    if (slot == used) g_aoc_count = used + 1;
    // How the game blends the composite's output into its target (target 0): the factors and ops as ReShade numbers.
    std::string blend = "no blend state";
    for (uint32_t k = 0; k < count; ++k) {
      if (subobjects[k].type != pipeline_subobject_type::blend_state || subobjects[k].data == nullptr) continue;
      const auto* const b = static_cast<const blend_desc*>(subobjects[k].data);
      char t[160];
      std::snprintf(t, sizeof(t), "blend %d: color src %u dst %u op %u, alpha src %u dst %u op %u, write mask 0x%x",
                    b->blend_enable[0] ? 1 : 0, static_cast<uint32_t>(b->source_color_blend_factor[0]),
                    static_cast<uint32_t>(b->dest_color_blend_factor[0]), static_cast<uint32_t>(b->color_blend_op[0]),
                    static_cast<uint32_t>(b->source_alpha_blend_factor[0]),
                    static_cast<uint32_t>(b->dest_alpha_blend_factor[0]), static_cast<uint32_t>(b->alpha_blend_op[0]),
                    b->render_target_write_mask[0]);
      blend = t;
    }
    std::snprintf(text, sizeof(text), "Ray traced AO: the add-on's composite is ready for the game's pipeline %llx (",
                  static_cast<unsigned long long>(p.handle));
    Log(reshade::log::level::info, text + blend + ").");
    return;
  }
}

// From OnDestroyPipeline (the game releases its pipelines once the GPU is done with them, so with them the copies).
void ForgetAocPipeline(device* dev, pipeline p) {
  const uint32_t used = g_aoc_count.load();
  for (uint32_t s = 0; s < used; ++s) {
    if (g_aoc[s].game.load() != p.handle) continue;
    std::lock_guard lock(g_aoc_mutex);
    if (g_aoc[s].game.load() != p.handle) continue;
    const pipeline ours = {g_aoc[s].ours.exchange(0)};
    g_aoc[s].game = 0;
    if (ours != 0) dev->destroy_pipeline(ours);
  }
  ForgetInSlots(g_charpass, g_charpass_count, p);
  ForgetInSlots(g_gic, g_gic_count, p);
}

// Copies a ray traced texture `texture` (a pixel shader resource at the composite) into a backup of its role, size and
// format, for AoRestore. The backup, or 0 when there is none.
resource AoBackup(command_list* cmd, resource texture, uint32_t role) {
  device* const dev = cmd->get_device();
  const resource_desc md = dev->get_resource_desc(texture);
  const uint64_t frame = g_frame.load();
  std::lock_guard lock(g_ao_backup_mutex);
  AoBackupTexture* slot = nullptr;
  for (AoBackupTexture& b : g_ao_backups)
    if (b.res != 0 && b.role == role && b.width == md.texture.width && b.height == md.texture.height &&
        b.fmt == md.texture.format)
      slot = &b;
  if (slot == nullptr) {  // a new size or format: the copy used least recently makes way
    slot = &g_ao_backups[0];
    for (AoBackupTexture& b : g_ao_backups)
      if (b.used < slot->used) slot = &b;
    if (slot->res != 0) {
      std::lock_guard dlss_lock(g_dlss_mutex);
      g_retired.push_back({slot->res, {0}, frame});  // the GPU may still copy from it
    }
    *slot = AoBackupTexture();
    resource_desc desc = md;
    desc.heap = memory_heap::default_;
    desc.usage = resource_usage::copy_source | resource_usage::copy_dest;
    desc.flags = resource_flags::none;
    if (!dev->create_resource(desc, nullptr, resource_usage::copy_source, &slot->res)) {
      slot->res = {0};
      return {0};
    }
    dev->set_resource_name(slot->res, role == kRoleAo ? "Persona3ReloadDLSS ray traced AO backup"
                                                      : "Persona3ReloadDLSS ray traced GI backup");
    slot->width = md.texture.width;
    slot->height = md.texture.height;
    slot->fmt = md.texture.format;
    slot->role = role;
  }
  slot->used = frame;
  cmd->barrier(slot->res, resource_usage::copy_source, resource_usage::copy_dest);
  cmd->barrier(texture, resource_usage::shader_resource, resource_usage::copy_source);
  cmd->copy_resource(texture, slot->res);
  cmd->barrier(texture, resource_usage::copy_source, resource_usage::shader_resource);
  cmd->barrier(slot->res, resource_usage::copy_dest, resource_usage::copy_source);
  return slot->res;
}

// The textures AoFix changed at this composite, to put back after their last reader.
void AoAddPending(const PendingRestore* restores, uint32_t count) {
  std::lock_guard lock(g_ao_backup_mutex);
  const uint32_t n = std::min<uint32_t>(count, static_cast<uint32_t>(g_ao_pending.size()));
  for (uint32_t i = 0; i < n; ++i) g_ao_pending[i] = restores[i];
  g_ao_restore = n;
}

// Puts the textures AoFix changed back from their backups (pixel shader resources after their last reader).
bool AoRestore(command_list* cmd) {
#ifdef P3R_DEVELOPER
  PendingRestore capture;
#endif
  std::unique_lock lock(g_ao_backup_mutex);
  const uint32_t n = g_ao_restore.exchange(0);
  for (uint32_t i = 0; i < n && i < g_ao_pending.size(); ++i) {
    const PendingRestore r = g_ao_pending[i];
    g_ao_pending[i] = PendingRestore();
    if (r.target == 0 || r.from == 0) continue;
    cmd->barrier(r.target, resource_usage::shader_resource, resource_usage::copy_dest);
    cmd->copy_resource(r.from, r.target);
    cmd->barrier(r.target, resource_usage::copy_dest, resource_usage::shader_resource);
#ifdef P3R_DEVELOPER
    if (r.dump_frame) capture = r;
#endif
  }
#ifdef P3R_DEVELOPER
  lock.unlock();
  if (capture.dump_frame)
    DevTextureCopy(cmd, capture.target, resource_usage::shader_resource, capture.dump_frame, "aorestored");
#endif
  return n != 0;
}

// At a draw: the character pass marks its command list, whose next command puts the textures back.
void AoCharacterPassDraw(command_list* cmd) {
  if (g_ao_restore.load(std::memory_order_relaxed) == 0) return;
  auto* const data = cmd->get_private_data<CmdData>();
  if (data == nullptr || data->ao_restore_next || !InSlots(g_charpass, g_charpass_count, data->current)) return;
  data->ao_restore_next = true;
  ++g_ao_restore_armed;
}

// From DevAoCopy, at the command after the character pass's draw.
void AoRestoreAtNextCommand(command_list* cmd) {
  auto* const data = cmd->get_private_data<CmdData>();
  if (data == nullptr || !data->ao_restore_next) return;
  data->ao_restore_next = false;
  --g_ao_restore_armed;
  if (AoRestore(cmd)) ++g_ao_restored_after;
}

// Writes `size` bytes at `offset` into the root constant buffer the game bound at register `reg` for the pixel shader
// (an upload heap filled for this draw), before the GPU reads it.
bool WritePixelShaderCbv(device* dev, const CmdData& data, uint32_t reg, uint32_t offset, const void* bytes,
                         uint32_t size) {
  auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
  if (descriptors == nullptr) return false;
  const std::vector<p3rdlss::Descriptors::ParamInfo> params = descriptors->Params(data.gfx_cbv_layout);
  for (uint32_t i = 0; i < params.size() && i < data.gfx_cbvs.size(); ++i) {
    const p3rdlss::Descriptors::ParamInfo& p = params[i];
    if (p.ranges.size() != 1 || p.ranges[0].type != descriptor_type::constant_buffer ||
        p.ranges[0].dx_register_index != reg || p.ranges[0].dx_register_space != 0 ||
        p.ranges[0].visibility != shader_stage::pixel || data.gfx_cbvs[i].buffer == 0)
      continue;
    const buffer_range& range = data.gfx_cbvs[i];
    const resource_desc desc = dev->get_resource_desc(range.buffer);
    if (desc.type != resource_type::buffer || desc.heap != memory_heap::upload ||
        range.offset + offset + size > desc.buffer.size)
      return false;
    void* mapped = nullptr;
    if (!dev->map_buffer_region(range.buffer, range.offset + offset, size, map_access::write_only, &mapped) ||
        mapped == nullptr)
      return false;
    std::memcpy(mapped, bytes, size);
    dev->unmap_buffer_region(range.buffer);
    return true;
  }
  return false;
}

// Development: the composite's inputs and target of a frame being dumped (at its draw, before it runs):
// <frame>_gbufferb_* (GBufferB: shading model ID and flags in .a), <frame>_aomask_* (the AO it applies),
// <frame>_gimask_* (under ray traced GI, the GI it adds) and <frame>_beforeaoc_* (its render target, the scene color
// before the composite), each in its own format; the target again after the composite (<frame>_afteraoc_*, DevAoCopy
// at the next command).
void DevCompositeCopies(command_list* cmd, CmdData& data, resource gbuffer, resource mask, resource gitex) {
  const uint64_t frame = g_frame.load();
  if (gbuffer != 0) DevTextureCopy(cmd, gbuffer, resource_usage::shader_resource, frame, "gbufferb");
  if (mask != 0) DevTextureCopy(cmd, mask, resource_usage::shader_resource, frame, "aomask");
  if (gitex != 0) DevTextureCopy(cmd, gitex, resource_usage::shader_resource, frame, "gimask");
  auto* const state = cmd->get_private_data<state_tracking>();
  if (state == nullptr || state->render_targets.empty() || state->render_targets[0] == 0) return;
  const resource target = cmd->get_device()->get_resource_from_view(state->render_targets[0]);
  DevTextureCopy(cmd, target, resource_usage::render_target, frame, "beforeaoc");
  if (data.aoc_after == 0) {
    data.aoc_after = target;
    data.aoc_after_frame = frame;
    ++g_dev_ao_waiting;
  }
}

// Development, for the pass trace: the registers where this draw (pixel shader) or dispatch (compute or ray tracing
// root signature) binds the AO texture the composite read last, as " ao=t<n>" (shader resource) or " ao=u<n>", and
// the GI texture the GI composite read last, as " gi=t<n>" or " gi=u<n>".
std::string DevAoBindings(command_list* cmd, bool compute) {
  const uint64_t mask = g_aoc_mask.load(std::memory_order_relaxed);
  const uint64_t gitex = g_gic_mask.load(std::memory_order_relaxed);
  if (mask == 0 && gitex == 0) return {};
  device* const dev = cmd->get_device();
  auto* const state = cmd->get_private_data<state_tracking>();
  auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
  const Tables* const tables = state == nullptr ? nullptr : compute ? ComputeTables(*state) : GraphicsTables(*state);
  if (tables == nullptr || descriptors == nullptr) return {};
  const shader_stage stage = compute ? shader_stage::compute : shader_stage::pixel;
  std::string out;
  const auto mark = [&](RegisterKind kind, uint32_t regs, const char* letter) {
    for (uint32_t reg = 0; reg < regs; ++reg) {
      const uint64_t bound = BoundResource(dev, *descriptors, *tables, kind, reg, stage).handle;
      if (bound == 0) continue;
      if (bound == mask) out += std::string(" ao=") + letter + std::to_string(reg);
      if (bound == gitex) out += std::string(" gi=") + letter + std::to_string(reg);
    }
  };
  mark(RegisterKind::kShaderResource, 64, "t");
  mark(RegisterKind::kUnorderedAccess, 16, "u");
  return out;
}

// The six 128x128 capture faces on a level load reuse the main AO allocation. They have
// neither a character pass nor TAA to restore it. Test the draw, not just the allocation.
// A real view may use only part of a pooled texture (e.g. during a render-scale change).
constexpr bool IsLightingView(float width, float height, uint32_t mask_width, uint32_t mask_height) {
  return width > 128 && height > 128 && width * 4 >= mask_width && height * 4 >= mask_height;
}
static_assert(!IsLightingView(128, 128, 2560, 1440));
static_assert(!IsLightingView(128, 128, 128, 128));
static_assert(!IsLightingView(0, 0, 1920, 1080));
static_assert(IsLightingView(2560, 1440, 3840, 2160));
static_assert(IsLightingView(640, 360, 1920, 1080));
static_assert(IsLightingView(3840, 2160, 3840, 2160));

// At a full-screen draw of one of the game's AO composites (the AO-only one, or the GI one under ray traced GI): the
// ray traced textures corrected for the characters first (AoFix), and for development the add-on's copy of the
// AO-only one in its place, with its control word (the shading models to skip in bits 0-15, the flag test in bits
// 16-31) written into the pass's $Globals.
void AocDraw(command_list* cmd, uint32_t vertices, uint32_t instances) {
  if (vertices != 3 || instances != 1) return;
  const uint32_t used = g_aoc_count.load(std::memory_order_relaxed);
  if (used == 0 && g_gic_count.load(std::memory_order_relaxed) == 0) return;
  auto* const data = cmd->get_private_data<CmdData>();
  if (data == nullptr) return;
  pipeline ours = {0};
  for (uint32_t s = 0; s < used; ++s)
    if (g_aoc[s].game.load(std::memory_order_relaxed) == data->current.handle) ours = {g_aoc[s].ours.load()};
  const bool gi = ours == 0 && InSlots(g_gic, g_gic_count, data->current);
  if (ours == 0 && !gi) return;
  g_aoc_frame = g_frame.load();
  // Textures to put back still, from an earlier composite: neither the character pass nor the TAA came after it.
  if (g_ao_restore.exchange(0) != 0 && ++g_ao_restore_missed <= 3) {
    char text[200];
    std::snprintf(text, sizeof(text),
                  "Ray traced lighting: a texture did not get its original back (no character pass or TAA after its "
                  "composite; frame %llu, %llu so far).",
                  static_cast<unsigned long long>(g_frame.load()),
                  static_cast<unsigned long long>(g_ao_restore_missed.load()));
    Log(reshade::log::level::warning, text);
  }
  const uint32_t control = (g_aoc_skip.load() & 0xFFFEu) | (g_aoc_flags.load() << 16);
  bool fixed = false;
  if (g_config.dev_dumps || g_aofix_on) {
    device* const dev = cmd->get_device();
    auto* const state = cmd->get_private_data<state_tracking>();
    auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
    const Tables* const tables = state != nullptr ? GraphicsTables(*state) : nullptr;
    if (tables != nullptr && descriptors != nullptr) {
      const auto bound = [&](uint32_t reg) {
        return BoundResource(dev, *descriptors, *tables, RegisterKind::kShaderResource, reg, shader_stage::pixel);
      };
      const resource original = bound(0);
      const auto material_mode = p3rdlss::hdr::Current();
      resource gbuffer = p3rdlss::hdr::Material(dev, original);
      if (gbuffer != 0 && !p3rdlss::hdr::CanUse(material_mode, true)) {
        const auto desc = dev->get_resource_desc(gbuffer);
        const bool native = !g_out_width.load() || (desc.texture.width == g_out_width.load() &&
                                                     desc.texture.height == g_out_height.load());
        if (!p3rdlss::hdr::CanUse(material_mode, native)) gbuffer = {0};
      }
      const resource mask = bound(gi ? 2 : 1);  // the AO
      const resource gitex = gi ? bound(3) : resource{0};
      g_aoc_mask = mask.handle;
      if (gi) g_gic_mask = gitex.handle;
      const resource_desc md = mask != 0 ? dev->get_resource_desc(mask) : resource_desc();
      const resource_desc gd = gitex != 0 ? dev->get_resource_desc(gitex) : resource_desc();
#ifdef P3R_DEVELOPER
      // One line per view size or secondary composite during scene transitions.
      if (!state->viewports.empty()) {
        static std::atomic<uint64_t> prior_view{0}, prior_frame{0};
        static std::atomic<unsigned> views_logged{0};
        const auto& vp = state->viewports.front();
        const auto frame = g_frame.load();
        const auto dims = (uint64_t(uint32_t(vp.width)) << 32) | uint32_t(vp.height);
        const bool repeat = prior_frame.exchange(frame) == frame;
        if ((prior_view.exchange(dims) != dims || repeat) && views_logged++ < 60) {
          char message[240];
          std::snprintf(message, sizeof(message),
                        "AO view %llu%s: viewport %.0f,%.0f %.0fx%.0f, mask %ux%u, render %ux%u, "
                        "character pipelines %u, list %llx.",
                        static_cast<unsigned long long>(frame), repeat ? " repeated" : "", vp.x, vp.y,
                        vp.width, vp.height, md.texture.width, md.texture.height, g_render_width.load(),
                        g_render_height.load(), g_charpass_count.load(), static_cast<unsigned long long>(cmd->get_native()));
          Log(reshade::log::level::info, message);
        }
      }
#endif
      // Logged when a size or format changes (the ray traced textures alternate every frame).
      const uint64_t key = (uint64_t{md.texture.width} << 40) | (uint64_t{md.texture.height} << 16) |
                           (static_cast<uint64_t>(md.texture.format) << 2) | (gi ? 1 : 0);
      if (mask != 0 && g_aoc_mask_logged.exchange(key) != key) {
        char text[200];
        std::snprintf(text, sizeof(text),
                      gi ? "Ray traced lighting: the GI composite reads a %ux%u AO texture of format %u and a %ux%u "
                           "GI texture of format %u."
                         : "Ray traced AO: the AO composite reads a %ux%u texture of format %u.",
                      md.texture.width, md.texture.height, static_cast<uint32_t>(md.texture.format), gd.texture.width,
                      gd.texture.height, static_cast<uint32_t>(gd.texture.format));
        Log(reshade::log::level::info, text);
      }
      if (g_config.dev_dumps && g_dev_frames_left.load() > 0) DevCompositeCopies(cmd, *data, gbuffer, mask, gitex);
      // The ray traced AO only (SSAO's texture is R8), and under ray traced GI its GI.
      const bool ssao = format_to_typeless(md.texture.format) == format::r8_typeless;
      const float gi_share = g_gi_characters.load();
      FixTarget targets[2];
      PendingRestore restores[2];
      uint32_t n = 0;
      // Startup and title captures can run several composites without a character draw or TAA.
      // Leave their denoiser history untouched until a character pipeline exists. The count is a
      // high-water mark, so also check for live entries after a pipeline has been destroyed.
      const bool characters = std::any_of(g_charpass.begin(), g_charpass.end(), [](const auto& slot) {
        return slot.load(std::memory_order_relaxed) != 0;
      });
      const bool main_view = !state->viewports.empty() &&
                             IsLightingView(state->viewports.front().width, state->viewports.front().height,
                                            md.texture.width, md.texture.height);
      if (g_aofix_on && gbuffer != 0 && characters && main_view) {
        if (mask != 0 && !ssao) {
          if (const resource backup = AoBackup(cmd, mask, kRoleAo); backup != 0) {
            targets[n] = {mask, g_config.rt_ao_characters.load(), 0};
            restores[n++] = {mask, backup};
          }
        }
        if (gitex != 0 && gi_share < 1.0f) {
          if (const resource backup = AoBackup(cmd, gitex, kRoleGi); backup != 0) {
            targets[n] = {gitex, gi_share, 1};
            restores[n++] = {gitex, backup};
          }
        }
      }
      if (n != 0) {
        fixed = AoFix(cmd, *data, gbuffer, targets, n, kAoFixControl);
        if (fixed) {
#ifdef P3R_DEVELOPER
          if (g_config.dev_dumps && g_dev_frames_left.load() > 0 && targets[0].mode == 0) {
            const uint64_t frame = g_frame.load();
            restores[0].dump_frame = frame;
            DevTextureCopy(cmd, mask, resource_usage::shader_resource, frame, "aofixed");
          }
#endif
          AoAddPending(restores, n);
          ++g_ao_fixes;
        }
      }
    }
  }
  if (fixed != g_aofix_ran.exchange(fixed)) {
    char text[200];
    std::snprintf(text, sizeof(text),
                  fixed ? "Ray traced lighting fix: runs before the %s composite (the characters keep %.2f of the "
                          "occlusion and %.2f of the GI)."
                        : "Ray traced lighting fix: not running.",
                  gi ? "GI" : "AO", g_config.rt_ao_characters.load(), g_gi_characters.load());
    Log(reshade::log::level::info, text);
  }
  bool replaced = false;
  if (ours != 0 && g_aoc_on) {
    if (WritePixelShaderCbv(cmd->get_device(), *data, 0, 0, &control, sizeof(control))) {
      cmd->bind_pipeline(pipeline_stage::all_graphics, ours);
      replaced = true;
    }
  }
  g_aoc_replaced = replaced;
  if (!g_aoc_logged.exchange(true)) {
    char text[200];
    std::snprintf(text, sizeof(text),
                  replaced ? "Ray traced AO: the add-on's composite runs in place of the game's (shading models "
                             "skipped: 0x%04x, flag test 0x%04x)."
                           : "Ray traced AO: the game's composite runs (the add-on's is off, or its constants could not "
                             "be written; mask 0x%04x, flag test 0x%04x).",
                  g_aoc_skip.load(), g_aoc_flags.load());
    Log(reshade::log::level::info, text);
  }
}

// The format that reads a depth texture's depth plane, or unknown.
format DepthViewFormat(format f) {
  switch (format_to_typeless(f)) {
    case format::r32_g8_typeless: return format::r32_float_x8_uint;
    case format::r24_g8_typeless: return format::r24_unorm_x8_uint;
    case format::r32_typeless: return format::r32_float;
    case format::r16_typeless: return format::r16_unorm;
    default: return format::unknown;
  }
}

bool IsTexture(device* dev, resource res, uint32_t width, uint32_t height, format typeless) {
  if (res == 0) return false;
  const resource_desc d = dev->get_resource_desc(res);
  return d.type == resource_type::texture_2d && d.texture.width == width && d.texture.height == height &&
         (typeless == format::unknown || format_to_typeless(d.texture.format) == typeless);
}

const char* FormatName(format f) {
  switch (f) {
    case format::r16g16b16a16_float: return "R16G16B16A16_FLOAT";
    case format::r16g16b16a16_unorm: return "R16G16B16A16_UNORM";
    case format::r16g16b16a16_typeless: return "R16G16B16A16_TYPELESS";
    case format::r32g32b32a32_float: return "R32G32B32A32_FLOAT";
    case format::r32g32b32a32_typeless: return "R32G32B32A32_TYPELESS";
    case format::r32_g8_typeless: return "R32G8X24_TYPELESS";
    case format::d32_float_s8_uint: return "D32_FLOAT_S8X24_UINT";
    case format::r32_typeless: return "R32_TYPELESS";
    case format::r11g11b10_float: return "R11G11B10_FLOAT";
    case format::b8g8r8a8_unorm: return "B8G8R8A8_UNORM";
    default: return "other";
  }
}

std::string Describe(device* dev, resource res) {
  if (res == 0) return "none";
  const resource_desc d = dev->get_resource_desc(res);
  char text[96];
  std::snprintf(text, sizeof(text), "%ux%u %s (%d)", d.texture.width, d.texture.height, FormatName(d.texture.format),
                static_cast<int>(d.texture.format));
  return text;
}

// The overlay's line about the pass; logged whenever it changes.
void SetInfo(const std::string& info) {
  std::lock_guard lock(g_info_mutex);
  g_taa_info = info;
  if (info == g_logged_info) return;
  g_logged_info = info;
  Log(reshade::log::level::info, info);
}

// --- DLSS ------------------------------------------------------------------------------------------------------

void Retire(resource* res, resource_view* view) {
  if (*res != 0 || *view != 0) g_retired.push_back({*res, *view, g_frame.load()});
  *res = {0};
  *view = {0};
}

bool CreateTexture(device* dev, uint32_t width, uint32_t height, format fmt, const char* name, resource* res,
                   resource_view* uav) {
  const resource_desc desc(width, height, 1, 1, fmt, 1, memory_heap::default_,
                           resource_usage::unordered_access | resource_usage::shader_resource);
  if (!dev->create_resource(desc, nullptr, resource_usage::shader_resource, res)) {
    *res = {0};
    return false;
  }
  if (!dev->create_resource_view(*res, resource_usage::unordered_access, resource_view_desc(fmt), uav)) {
    dev->destroy_resource(*res);
    *res = {0};
    *uav = {0};
    return false;
  }
  dev->set_resource_name(*res, name);
  return true;
}

// The motion vector pass and its textures for a render size.
bool EnsurePass(device* dev, uint32_t width, uint32_t height) {
  if (g_mv_failed) return false;
  if (g_mv_pipeline == 0) {
    const pipeline_layout_param params[] = {
        constant_range{0, 0, 0, sizeof(MotionConstants) / 4, shader_stage::compute},
        descriptor_range{0, 0, 0, 3, shader_stage::compute, 1, descriptor_type::texture_shader_resource_view},
        descriptor_range{0, 0, 0, 2, shader_stage::compute, 1, descriptor_type::texture_unordered_access_view},
    };
    shader_desc cs = {};
    cs.code = kMotionVectorsCs;
    cs.code_size = sizeof(kMotionVectorsCs);
    const pipeline_subobject subobject = {pipeline_subobject_type::compute_shader, 1, &cs};
    if (!dev->create_pipeline_layout(3, params, &g_mv_layout) ||
        !dev->create_pipeline(g_mv_layout, 1, &subobject, &g_mv_pipeline)) {
      Log(reshade::log::level::error, "Could not create the motion vector shader; DLSS stays off.");
      g_mv_pipeline = {0};
      g_mv_failed = true;
      return false;
    }
  }
  if (g_motion != 0) {
    const resource_desc d = dev->get_resource_desc(g_motion);
    if (d.texture.width != width || d.texture.height != height) Retire(&g_motion, &g_motion_uav);
  }
  if ((g_motion == 0 && !CreateTexture(dev, width, height, format::r16g16_float, "Persona3ReloadDLSS motion vectors",
                                       &g_motion, &g_motion_uav)) ||
      (g_exposure == 0 &&
       !CreateTexture(dev, 1, 1, format::r32_float, "Persona3ReloadDLSS exposure", &g_exposure, &g_exposure_uav))) {
    Log(reshade::log::level::error, "Could not create the motion vector textures; DLSS stays off.");
    g_mv_failed = true;
    return false;
  }
  return true;
}

// A shader resource view of one of the game's textures.
resource_view GameView(device* dev, resource res, format fmt) {
  std::lock_guard lock(g_view_mutex);
  resource_view& view = g_views[res.handle];
  if (view == 0 && !dev->create_resource_view(res, resource_usage::shader_resource, resource_view_desc(fmt), &view)) {
    g_views.erase(res.handle);
    return {0};
  }
  return view;
}

// rr_guides.hlsl's root constants (b0).
struct GuidesConstants {
  float world_to_view[3][4];  // TranslatedWorldToView's rows
  float projection_scale[2];  // ViewToClip[0][0], [1][1]
  uint32_t size[2];           // the render size
};
static_assert(sizeof(GuidesConstants) == 16 * 4);

// The game owns its cached views. RenoDX's float copies have a separate lifetime and can
// disappear without a game destroy_resource event. Only retain their CPU descriptors while
// recording this dispatch. D3D12 push_descriptors copies them into the shader-visible heap.
struct MaterialView {
  device* dev;
  resource_view view = {0};
  bool temporary;
  MaterialView(device* device, resource texture, format original) : dev(device) {
    temporary = format_to_typeless(dev->get_resource_desc(texture).texture.format) == format::r16g16b16a16_typeless;
    if (temporary)
      dev->create_resource_view(texture, resource_usage::shader_resource, resource_view_desc(format::r16g16b16a16_float),
                                &view);
    else
      view = GameView(dev, texture, original);
  }
  ~MaterialView() {
    if (temporary && view != 0) dev->destroy_resource_view(view);
  }
  MaterialView(const MaterialView&) = delete;
  MaterialView& operator=(const MaterialView&) = delete;
};

// Ray Reconstruction's guides for this frame from the G-buffer of the base pass drawn last, into g_rr_guides (under
// g_dlss_mutex, in the TAA's command list). False, with the reason, when the G-buffer is not there at the color's
// size. The G-buffer textures go from the states the game's barriers left them in to readable by compute shaders and
// back; the game's compute state is the caller's to put back (RestoreState).
bool RunGuidesPass(command_list* cmd, resource depth, format depth_format, uint32_t in_width, uint32_t in_height,
                   uint32_t render_width, uint32_t render_height, const float view_to_clip[16],
                   const float translated_world_to_view[16], std::string* why) {
  device* const dev = cmd->get_device();
  resource gbuffer[3];
  for (int i = 0; i < 3; ++i) {
    const resource original{g_gbuffer[i].handle.load()};
    gbuffer[i] = i == 0 ? original : p3rdlss::hdr::Material(dev, original);
    if (gbuffer[i] == 0) {
      *why = "no G-buffer seen yet";
      return false;
    }
    const resource_desc d = dev->get_resource_desc(gbuffer[i]);
    if (d.texture.width != in_width || d.texture.height != in_height) {
      *why = "the G-buffer is " + std::to_string(d.texture.width) + "x" + std::to_string(d.texture.height) +
             ", the color " + std::to_string(in_width) + "x" + std::to_string(in_height);
      return false;
    }
  }
  if (g_rr_failed) {
    *why = "the guides pass could not be created";
    return false;
  }
  if (g_rr_pipeline == 0) {
    const pipeline_layout_param params[] = {
        constant_range{0, 0, 0, sizeof(GuidesConstants) / 4, shader_stage::compute},
        descriptor_range{0, 0, 0, 4, shader_stage::compute, 1, descriptor_type::texture_shader_resource_view},
        descriptor_range{0, 0, 0, 3, shader_stage::compute, 1, descriptor_type::texture_unordered_access_view},
    };
    shader_desc cs = {};
    cs.code = kRrGuidesCs;
    cs.code_size = sizeof(kRrGuidesCs);
    const pipeline_subobject subobject = {pipeline_subobject_type::compute_shader, 1, &cs};
    if (!dev->create_pipeline_layout(3, params, &g_rr_layout) ||
        !dev->create_pipeline(g_rr_layout, 1, &subobject, &g_rr_pipeline)) {
      g_rr_pipeline = {0};
      g_rr_failed = true;
      *why = "the guides pass could not be created";
      return false;
    }
  }
  if (g_rr_guides[0] != 0) {
    const resource_desc d = dev->get_resource_desc(g_rr_guides[0]);
    if (d.texture.width != in_width || d.texture.height != in_height)
      for (int i = 0; i < 3; ++i) Retire(&g_rr_guides[i], &g_rr_guide_uavs[i]);
  }
  static const char* const kNames[3] = {"Persona3ReloadDLSS diffuse albedo", "Persona3ReloadDLSS specular albedo",
                                        "Persona3ReloadDLSS normals and roughness"};
  for (int i = 0; i < 3; ++i)
    if (g_rr_guides[i] == 0 && !CreateTexture(dev, in_width, in_height, format::r16g16b16a16_float, kNames[i],
                                              &g_rr_guides[i], &g_rr_guide_uavs[i])) {
      *why = "the guide textures could not be created";
      return false;
    }
  const MaterialView b(dev, gbuffer[1], format::b8g8r8a8_unorm);
  const MaterialView c_material(dev, gbuffer[2], format::b8g8r8a8_unorm_srgb);
  if (b.temporary || c_material.temporary) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true))
      Log(reshade::log::level::info, "Reading Ray Reconstruction materials from RenoDX's float textures.");
  }
  const resource_view srvs[4] = {GameView(dev, gbuffer[0], format::r10g10b10a2_unorm),
                                 b.view, c_material.view, GameView(dev, depth, depth_format)};
  for (const resource_view v : srvs)
    if (v == 0) {
      *why = "no views of the G-buffer";
      return false;
    }

  GuidesConstants c = {};
  for (int r = 0; r < 3; ++r)
    for (int k = 0; k < 4; ++k) c.world_to_view[r][k] = translated_world_to_view[r * 4 + k];
  c.projection_scale[0] = view_to_clip[0];
  c.projection_scale[1] = view_to_clip[5];
  c.size[0] = render_width;
  c.size[1] = render_height;

  // The G-buffer readable by compute shaders (it is a pixel shader resource after the lights, if the game's barriers
  // say otherwise it goes there and back).
  resource_usage states[3];
  for (int i = 0; i < 3; ++i) {
    states[i] = static_cast<resource_usage>(g_gbuffer[i].state.load());
    if ((states[i] & resource_usage::shader_resource_non_pixel) == 0)
      cmd->barrier(gbuffer[i], states[i], resource_usage::shader_resource);
  }
  const resource_usage readable[3] = {resource_usage::shader_resource, resource_usage::shader_resource,
                                      resource_usage::shader_resource};
  const resource_usage writable[3] = {resource_usage::unordered_access, resource_usage::unordered_access,
                                      resource_usage::unordered_access};
  cmd->barrier(3, g_rr_guides, readable, writable);
  cmd->bind_pipeline(pipeline_stage::all_compute, g_rr_pipeline);
  cmd->push_constants(shader_stage::compute, g_rr_layout, 0, 0, sizeof(c) / 4, &c);
  cmd->push_descriptors(shader_stage::compute, g_rr_layout, 1,
                        descriptor_table_update{{}, 0, 0, 4, descriptor_type::texture_shader_resource_view, srvs});
  cmd->push_descriptors(shader_stage::compute, g_rr_layout, 2,
                        descriptor_table_update{{}, 0, 0, 3, descriptor_type::texture_unordered_access_view,
                                                g_rr_guide_uavs});
  cmd->dispatch((render_width + 7) / 8, (render_height + 7) / 8, 1);
  cmd->barrier(3, g_rr_guides, writable, readable);
  for (int i = 0; i < 3; ++i)
    if ((states[i] & resource_usage::shader_resource_non_pixel) == 0)
      cmd->barrier(gbuffer[i], resource_usage::shader_resource, states[i]);
  return true;
}

// A 4x4 inverse (row major), false when singular.
bool Invert4x4(const float m[16], float out[16]) {
  double a[16], inv[16];
  for (int i = 0; i < 16; ++i) a[i] = m[i];
  inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
           a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
  inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
           a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
  inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
           a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
  inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
            a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
  inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
           a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
  inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
           a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
  inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
           a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
  inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
            a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
  inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
           a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
  inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
           a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
  inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
            a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
  inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
            a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
  inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
           a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
  inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
           a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
  inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
            a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
  inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
            a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
  const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
  if (std::fabs(det) < 1e-30) return false;
  for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(inv[i] / det);
  return true;
}

// The camera's world position from View: WorldToClip = Translate(PreViewTranslation) * TranslatedWorldToClip (row
// vectors), so WorldToClip's fourth row minus TranslatedWorldToClip's is PreViewTranslation times the latter's first
// three rows; solved by least squares, the camera is -PreViewTranslation. `rows_error`: how far WorldToClip's first
// three rows are from TranslatedWorldToClip's (relative; ~0 when the member really is WorldToClip), `residual`: of the
// solve.
void SolveCamera(const TaaConstants& c, float camera[3], double* rows_error, double* residual) {
  const float* const t = c.translated_world_to_clip;
  const float* const w = c.world_to_clip;
  double scale = 1e-12, diff = 0;
  for (int k = 0; k < 12; ++k) {
    scale = (std::max)(scale, std::fabs(static_cast<double>(t[k])));
    diff = (std::max)(diff, std::fabs(static_cast<double>(w[k]) - t[k]));
  }
  *rows_error = diff / scale;
  double m[3][3] = {}, rhs[3] = {}, b[4];
  for (int k = 0; k < 4; ++k) b[k] = static_cast<double>(w[12 + k]) - t[12 + k];
  for (int r = 0; r < 3; ++r) {
    for (int s = 0; s < 3; ++s)
      for (int k = 0; k < 4; ++k) m[r][s] += static_cast<double>(t[r * 4 + k]) * t[s * 4 + k];
    for (int k = 0; k < 4; ++k) rhs[r] += static_cast<double>(t[r * 4 + k]) * b[k];
  }
  const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                     m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                     m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  double p[3] = {};
  if (std::fabs(det) > 1e-30) {
    for (int i = 0; i < 3; ++i) {  // Cramer's rule
      double mi[3][3];
      for (int r = 0; r < 3; ++r)
        for (int s = 0; s < 3; ++s) mi[r][s] = s == i ? rhs[r] : m[r][s];
      p[i] = (mi[0][0] * (mi[1][1] * mi[2][2] - mi[1][2] * mi[2][1]) -
              mi[0][1] * (mi[1][0] * mi[2][2] - mi[1][2] * mi[2][0]) +
              mi[0][2] * (mi[1][0] * mi[2][1] - mi[1][1] * mi[2][0])) /
             det;
    }
  }
  double res = 0;
  for (int k = 0; k < 4; ++k) {
    const double fit = p[0] * t[k] + p[1] * t[4 + k] + p[2] * t[8 + k];
    res = (std::max)(res, std::fabs(fit - b[k]));
  }
  *residual = res;
  for (int i = 0; i < 3; ++i) camera[i] = static_cast<float>(-p[i]);
}

// Path tracing, stage 0b: pt_primary.hlsl into g_pt_texture for this frame (in the TAA's command list, before DLSS;
// the game's compute state is the caller's to put back). False, with the reason, when there is no acceleration structure
// of this frame or the pass cannot be created.
bool RunPrimaryRays(command_list* cmd, resource depth, format depth_format, uint32_t in_width, uint32_t in_height,
                    uint32_t render_width, uint32_t render_height, const TaaConstants& c, std::string* why) {
  device* const dev = cmd->get_device();
  SceneBuild scene;
  {
    std::lock_guard lock(g_scene_mutex);
    scene = g_scene;
  }
  const uint64_t tlas = scene.address;
  if (tlas == 0 || scene.frame != g_frame.load()) {
    *why = "no top-level acceleration structure built this frame";
    return false;
  }
  if (g_pt_failed) {
    *why = "the pass could not be created";
    return false;
  }
  if (g_pt_pipeline == 0) {
    const pipeline_layout_param params[] = {
        constant_range{0, 0, 0, sizeof(PtConstants) / 4, shader_stage::compute},
        descriptor_range{0, 0, 0, 1, shader_stage::compute, 1, descriptor_type::acceleration_structure},
        descriptor_range{0, 1, 0, 1, shader_stage::compute, 1, descriptor_type::texture_shader_resource_view},
        descriptor_range{0, 0, 0, 1, shader_stage::compute, 1, descriptor_type::texture_unordered_access_view},
    };
    shader_desc cs = {};
    cs.code = kPtPrimaryCs;
    cs.code_size = sizeof(kPtPrimaryCs);
    const pipeline_subobject subobject = {pipeline_subobject_type::compute_shader, 1, &cs};
    if (!dev->create_pipeline_layout(4, params, &g_pt_layout) ||
        !dev->create_pipeline(g_pt_layout, 1, &subobject, &g_pt_pipeline)) {
      g_pt_pipeline = {0};
      g_pt_failed = true;
      *why = "the pass could not be created";
      return false;
    }
  }
  if (g_pt_texture != 0) {
    const resource_desc d = dev->get_resource_desc(g_pt_texture);
    if (d.texture.width != in_width || d.texture.height != in_height) Retire(&g_pt_texture, &g_pt_uav);
  }
  if (g_pt_texture == 0 && !CreateTexture(dev, in_width, in_height, format::r32g32_float,
                                          "Persona3ReloadDLSS primary rays", &g_pt_texture, &g_pt_uav)) {
    *why = "its texture could not be created";
    return false;
  }
  const resource_view depth_view = GameView(dev, depth, depth_format);
  if (depth_view == 0) {
    *why = "no view of the depth";
    return false;
  }
  PtConstants k = {};
  k.probe_shell = g_pt_shell && g_dev_frames_left.load() > 0;
  if (!Invert4x4(c.translated_world_to_clip, k.clip_to_translated_world)) {
    *why = "TranslatedWorldToClip is singular";
    return false;
  }
  std::memcpy(k.translated_world_to_clip, c.translated_world_to_clip, sizeof(k.translated_world_to_clip));
  double rows_error = 0, residual = 0;
  SolveCamera(c, k.camera_world, &rows_error, &residual);
  k.size[0] = render_width;
  k.size[1] = render_height;
  char text[320];
  std::snprintf(text, sizeof(text),
                "Development: primary rays, frame %llu: WorldToClip's first rows off by %.2g (relative), camera at "
                "(%.2f, %.2f, %.2f), solve residual %.2g, top level %llx with %u instances.",
                static_cast<unsigned long long>(g_frame.load()), rows_error, k.camera_world[0], k.camera_world[1],
                k.camera_world[2], residual, static_cast<unsigned long long>(tlas), scene.instances);
  Log(reshade::log::level::info, text);

  const resource_view as_view = {tlas};
  cmd->barrier(g_pt_texture, resource_usage::shader_resource, resource_usage::unordered_access);
  cmd->bind_pipeline(pipeline_stage::all_compute, g_pt_pipeline);
  cmd->push_constants(shader_stage::compute, g_pt_layout, 0, 0, sizeof(k) / 4, &k);
  cmd->push_descriptors(shader_stage::compute, g_pt_layout, 1,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::acceleration_structure, &as_view});
  cmd->push_descriptors(shader_stage::compute, g_pt_layout, 2,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::texture_shader_resource_view, &depth_view});
  cmd->push_descriptors(shader_stage::compute, g_pt_layout, 3,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::texture_unordered_access_view, &g_pt_uav});
  cmd->dispatch((render_width + 7) / 8, (render_height + 7) / 8, 1);
  cmd->barrier(g_pt_texture, resource_usage::unordered_access, resource_usage::shader_resource);
  return true;
}

// Path tracing, stage 1 (development): the requested passes (PtPass), recorded right before the game's reflection
// shading dispatch, with everything they read bound by the game: its shader table's heap pair, the global root
// signature with the ray tracing lights, the G-buffer and the scene, the View (b1) and the light data's header (b2).
// Ours: our pipeline, our UAV table (u0-u5, in the block rt_capture reserved in the bound view heap) and constants
// (b8); afterwards the game's pipeline and UAV table go back, natively, as they were (the rest stays bound). False,
// with the reason, when they cannot run. That frame's TAA dumps what they wrote (g_pt1_dump_frame).
bool RunPt1(command_list* cmd, const CmdData& data, uint32_t passes, uint64_t hit_va, uint64_t hit_size,
            uint64_t hit_stride, std::string* why) {
  device* const dev = cmd->get_device();
  const uint64_t frame = g_frame.load();
  const uint64_t game = data.current.handle;
  if (game == 0) {
    *why = "no pipeline bound for the dispatch";
    return false;
  }
  if (g_pt1_from != game) {  // ours, from the game's pipeline of this frame (it grows as materials stream in)
    if (g_pt1_pipeline != nullptr) g_pt1_old.push_back(g_pt1_pipeline);
    std::string report;
    g_pt1_pipeline = p3rdlss::rtcapture::BuildPipeline(reinterpret_cast<void*>(dev->get_native()),
                                                       reinterpret_cast<void*>(game), kPtDebugLib,
                                                       sizeof(kPtDebugLib), &g_pt1_global_rs, &report);
    g_pt1_from = game;
    char text[160];
    std::snprintf(text, sizeof(text), "Development: our pipeline from the game's %llx: ",
                  static_cast<unsigned long long>(game));
    Log(g_pt1_pipeline != nullptr ? reshade::log::level::info : reshade::log::level::warning, text + report + ".");
  }
  if (g_pt1_pipeline == nullptr) {
    *why = "our pipeline could not be built";
    return false;
  }

  // The view heap bound for the dispatch (rt_capture follows SetDescriptorHeaps), with our block at its end.
  auto* const native = reinterpret_cast<ID3D12GraphicsCommandList4*>(cmd->get_native());
  void* bound[2] = {};
  ID3D12DescriptorHeap* view_heap = nullptr;
  if (p3rdlss::rtcapture::BoundHeaps(native, bound))
    for (void* b : bound)
      if (auto* const h = static_cast<ID3D12DescriptorHeap*>(b);
          h != nullptr && h->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        view_heap = h;
  uint32_t first_ours = 0;
  for (const p3rdlss::rtcapture::GrownHeap& g : p3rdlss::rtcapture::GrownHeaps())
    if (g.heap == view_heap && g.reserved >= kPt1FirstUav + kPt1Outputs) first_ours = g.game_count;
  if (view_heap == nullptr || first_ours == 0) {
    *why = view_heap == nullptr ? "no view heap bound for the dispatch" : "no block of ours in its view heap";
    return false;
  }
  // The dispatch's UAV table, to put back.
  const auto* const state = cmd->get_private_data<state_tracking>();
  const Tables* const tables = state != nullptr ? ComputeTables(*state) : nullptr;
  if (tables == nullptr || tables->second.size() <= kPt1UavParam || tables->second[kPt1UavParam] == 0) {
    *why = "the dispatch's UAV table is not known";
    return false;
  }
  const descriptor_table game_uavs = tables->second[kPt1UavParam];

  // The View (b1: root parameter 4) and the light data's header (b2: 5: Count, IESLightProfileInvCount, CellCount,
  // CellScale).
  TaaConstants view;
  uint32_t header[4] = {};
  if (data.cbvs.size() <= 5 || !ReadView(dev, data.cbvs[4], &view) ||
      !ReadBuffer(dev, data.cbvs[5], 0, sizeof(header), header)) {
    *why = "its View or light data could not be read";
    return false;
  }
  const uint32_t width = static_cast<uint32_t>(view.view_size[0]);
  const uint32_t height = static_cast<uint32_t>(view.view_size[1]);
  if (width == 0 || height == 0 || width > 8192 || height > 8192) {
    *why = "its View has no plausible size";
    return false;
  }
  Pt1Constants k = {};
  if (!Invert4x4(view.translated_world_to_clip, k.clip_to_translated_world)) {
    *why = "its TranslatedWorldToClip is singular";
    return false;
  }
  double rows_error = 0, residual = 0;
  SolveCamera(view, k.camera_world, &rows_error, &residual);
  k.pre_exposure = view.pre_exposure;
  k.view_rect_min[0] = static_cast<uint32_t>(view.view_rect_min[0]);
  k.view_rect_min[1] = static_cast<uint32_t>(view.view_rect_min[1]);
  k.view_size[0] = width;
  k.view_size[1] = height;

  // Our buffers and outputs (u0-u5).
  for (resource* buffer : {&g_pt1_sbt, &g_pt1_cb})
    if (*buffer == 0 &&
        !dev->create_resource(resource_desc(256, memory_heap::upload,
                                            resource_usage::constant_buffer | resource_usage::shader_resource),
                              nullptr, resource_usage::cpu_access, buffer)) {
      *buffer = {0};
      *why = "its buffers could not be created";
      return false;
    }
  static const struct {
    format fmt;
    DXGI_FORMAT dxgi;
    bool view_sized;  // else 8 x 256, the lights
    const char* name;
  } kOutputs[kPt1Outputs] = {
      {format::r32g32b32a32_float, DXGI_FORMAT_R32G32B32A32_FLOAT, true, "Persona3ReloadDLSS traced base color"},
      {format::r16g16b16a16_float, DXGI_FORMAT_R16G16B16A16_FLOAT, true, "Persona3ReloadDLSS traced normal"},
      {format::r16g16b16a16_float, DXGI_FORMAT_R16G16B16A16_FLOAT, true, "Persona3ReloadDLSS G-buffer as read"},
      {format::r32g32b32a32_uint, DXGI_FORMAT_R32G32B32A32_UINT, false, "Persona3ReloadDLSS lights"},
      {format::r32g32b32a32_float, DXGI_FORMAT_R32G32B32A32_FLOAT, true, "Persona3ReloadDLSS direct light"},
      {format::r32g32b32a32_float, DXGI_FORMAT_R32G32B32A32_FLOAT, true,
       "Persona3ReloadDLSS direct light without shadows"}};
  for (int i = 0; i < kPt1Outputs; ++i) {
    const uint32_t w = kOutputs[i].view_sized ? width : 8, h = kOutputs[i].view_sized ? height : 256;
    if (g_pt1_out[i] != 0) {
      const resource_desc d = dev->get_resource_desc(g_pt1_out[i]);
      if (d.texture.width != w || d.texture.height != h) Retire(&g_pt1_out[i], &g_pt1_uav[i]);
    }
    if (g_pt1_out[i] == 0 &&
        !CreateTexture(dev, w, h, kOutputs[i].fmt, kOutputs[i].name, &g_pt1_out[i], &g_pt1_uav[i])) {
      *why = "its textures could not be created";
      return false;
    }
  }

  // Our records: ray generation at 0 (PtDebugRayGen), 64 (PtLightsRayGen) and 128 (PtDirectRayGen), miss at 192
  // (shader tables start 64-byte aligned, records 32).
  static const wchar_t* const kExports[4] = {L"PtDebugRayGen", L"PtLightsRayGen", L"PtDirectRayGen", L"PtMiss"};
  uint8_t ids[4][D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES] = {};
  for (int i = 0; i < 4; ++i)
    if (!p3rdlss::rtcapture::ShaderIdentifier(g_pt1_pipeline, kExports[i], ids[i])) {
      *why = "our shaders have no identifiers";
      return false;
    }
  void* mapped = nullptr;
  if (!dev->map_buffer_region(g_pt1_sbt, 0, 256, map_access::write_only, &mapped) || mapped == nullptr) {
    *why = "its records could not be written";
    return false;
  }
  std::memset(mapped, 0, 256);
  for (int i = 0; i < 4; ++i) std::memcpy(static_cast<uint8_t*>(mapped) + 64 * i, ids[i], sizeof(ids[i]));
  dev->unmap_buffer_region(g_pt1_sbt);
  if (!dev->map_buffer_region(g_pt1_cb, 0, 256, map_access::write_only, &mapped) || mapped == nullptr) {
    *why = "its constants could not be written";
    return false;
  }
  std::memcpy(mapped, &k, sizeof(k));
  dev->unmap_buffer_region(g_pt1_cb);

  // The outputs' descriptors, in our block.
  auto* const native_device = reinterpret_cast<ID3D12Device*>(dev->get_native());
  const UINT increment = native_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = view_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE uav_table = view_heap->GetGPUDescriptorHandleForHeapStart();
  cpu.ptr += SIZE_T{first_ours + kPt1FirstUav} * increment;
  uav_table.ptr += UINT64{first_ours + kPt1FirstUav} * increment;
  for (int i = 0; i < kPt1Outputs; ++i) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
    desc.Format = kOutputs[i].dxgi;
    desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE at = cpu;
    at.ptr += SIZE_T(i) * increment;
    native_device->CreateUnorderedAccessView(reinterpret_cast<ID3D12Resource*>(g_pt1_out[i].handle), nullptr, &desc,
                                             at);
  }

  resource_usage readable[kPt1Outputs], writable[kPt1Outputs];
  for (int i = 0; i < kPt1Outputs; ++i) {
    readable[i] = resource_usage::shader_resource;
    writable[i] = resource_usage::unordered_access;
  }
  // API 21 uses actual GPU addresses for all shader tables. Do these checks before changing the game state.
  const uint64_t constants = dev->get_resource_gpu_address(g_pt1_cb);
  const uint64_t records = dev->get_resource_gpu_address(g_pt1_sbt);
  if (constants == 0 || records == 0 || records % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT != 0 ||
      hit_va == 0 || hit_va % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT != 0 ||
      hit_stride == 0 || hit_stride % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT != 0 ||
      hit_size < hit_stride || hit_size % hit_stride != 0) {
    *why = "invalid GPU address or hit record layout";
    return false;
  }
  cmd->barrier(kPt1Outputs, g_pt1_out, readable, writable);
  native->SetPipelineState1(static_cast<ID3D12StateObject*>(g_pt1_pipeline));
  native->SetComputeRootDescriptorTable(kPt1UavParam, uav_table);
  native->SetComputeRootConstantBufferView(kPt1CbvParam, constants);
  static const char* const kPassNames[3] = {"debug rays", "lights", "direct light"};
  std::string ran;
  for (uint32_t i = 0; i < 3; ++i) {
    if ((passes & (1u << i)) == 0) continue;
    const bool lights = (1u << i) == kPtLights;
    constexpr uint32_t id_size = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    cmd->dispatch_rays(records + 64 * i, id_size, records + 192, id_size, id_size, hit_va, hit_size,
                       hit_stride, 0, 0, 0, lights ? 8 : width, lights ? 256 : height, 1);
    ran += std::string(ran.empty() ? "" : ", ") + kPassNames[i];
  }
  // The game's dispatch follows: its pipeline and UAV table back (its heaps, root signature and other arguments stay).
  native->SetPipelineState1(reinterpret_cast<ID3D12StateObject*>(game));
  native->SetComputeRootDescriptorTable(kPt1UavParam, D3D12_GPU_DESCRIPTOR_HANDLE{game_uavs.handle});
  cmd->barrier(kPt1Outputs, g_pt1_out, writable, readable);
  g_pt1_dump_passes = passes;
  g_pt1_dump_frame = frame;

  float cell_scale = 0;
  std::memcpy(&cell_scale, &header[3], sizeof(cell_scale));
  char text[480];
  std::snprintf(text, sizeof(text),
                "Development: path tracing passes before the game's reflection shading, frame %llu: %s; %u lights "
                "(%u cells, cell scale %g), view %ux%u at %u,%u, pre-exposure %g, camera %.1f %.1f %.1f (residual "
                "%.1e), hit table %llx (%llu bytes, stride %llu), our descriptors from %u.",
                static_cast<unsigned long long>(frame), ran.c_str(), header[0], header[2],
                static_cast<double>(cell_scale), width, height, k.view_rect_min[0], k.view_rect_min[1],
                static_cast<double>(k.pre_exposure), static_cast<double>(k.camera_world[0]),
                static_cast<double>(k.camera_world[1]), static_cast<double>(k.camera_world[2]), residual,
                static_cast<unsigned long long>(hit_va), static_cast<unsigned long long>(hit_size),
                static_cast<unsigned long long>(hit_stride), first_ours + kPt1FirstUav);
  Log(reshade::log::level::info, text);
  return true;
}

void RunPt1Passes(command_list* cmd, const CmdData& data, uint64_t hit_va, uint64_t hit_size, uint64_t hit_stride) {
  const uint32_t passes = g_pt1_requests.exchange(0);
  if (passes == 0) return;
  std::string why;
  if (!RunPt1(cmd, data, passes, hit_va, hit_size, hit_stride, &why))
    Log(reshade::log::level::warning, "Development: path tracing passes not run: " + why + ".");
}

void OnDestroyResource(device* dev, resource res) {
  ForgetNoiseTexture(res);
  if (g_config.dev_dumps && dev->get_api() == device_api::d3d12 && res != 0 &&
      dev->get_resource_desc(res).type == resource_type::buffer) {
    if (const uint64_t va = dev->get_resource_gpu_address(res); va != 0) {
      std::unique_lock lock(g_va_mutex);
      if (const auto it = g_va_buffers.find(va); it != g_va_buffers.end() && it->second.res == res)
        g_va_buffers.erase(it);
    }
  }
  for (GBufferTexture& g : g_gbuffer) {
    uint64_t handle = res.handle;
    g.handle.compare_exchange_strong(handle, 0);
  }
  std::lock_guard lock(g_view_mutex);
  if (const auto it = g_uavs.find(res.handle); it != g_uavs.end()) {
    dev->destroy_resource_view(it->second);
    g_uavs.erase(it);
  }
  const auto it = g_views.find(res.handle);
  if (it == g_views.end()) return;
  dev->destroy_resource_view(it->second);
  g_views.erase(it);
}

// Development: an unordered access view of one of the game's textures (AoFix), until the game destroys the texture.
resource_view GameUav(device* dev, resource res, format fmt) {
  std::lock_guard lock(g_view_mutex);
  resource_view& view = g_uavs[res.handle];
  if (view == 0 && !dev->create_resource_view(res, resource_usage::unordered_access, resource_view_desc(fmt), &view)) {
    g_uavs.erase(res.handle);
    return {0};
  }
  return view;
}

ID3D12DescriptorHeap* HeapOf(device* dev, descriptor_table table) {
  descriptor_heap heap = {0};
  dev->get_descriptor_heap_offset(table, 0, 0, &heap, nullptr);
  return reinterpret_cast<ID3D12DescriptorHeap*>(heap.handle);
}

// NGX and the motion vector pass bind descriptor heaps, a compute root signature, root arguments and a pipeline state
// of their own. Put the game's back: the heaps and the compute root signature directly (ReShade does not see what NGX
// binds), then through ReShade, which then tracks them again, every descriptor table the game has bound, the TAA's
// root constant buffers and its pipeline state.
void RestoreState(command_list* cmd_list, const CmdData& data, bool graphics_first = false) {
  auto* const state = cmd_list->get_private_data<state_tracking>();
  if (state == nullptr) return;
  device* const dev = cmd_list->get_device();
  auto* const native = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());

  // The heaps of the tables of the pass under way first (the TAA's compute tables, or a draw's graphics tables): they
  // are the ones bound now.
  ID3D12DescriptorHeap* heaps[2] = {};  // CBV/SRV/UAV, sampler
  const auto slot = [](ID3D12DescriptorHeap* h) {
    return h->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0;
  };
  for (const bool compute : {!graphics_first, graphics_first}) {
    for (const auto& [stages, tables] : state->descriptor_tables) {
      if (((stages & shader_stage::compute) != 0) != compute) continue;
      for (const descriptor_table table : tables.second) {
        if (table == 0) continue;
        ID3D12DescriptorHeap* const h = HeapOf(dev, table);
        if (h != nullptr && heaps[slot(h)] == nullptr) heaps[slot(h)] = h;
      }
    }
  }
  ID3D12DescriptorHeap* bound[2];
  UINT count = 0;
  for (ID3D12DescriptorHeap* h : heaps)
    if (h != nullptr) bound[count++] = h;
  if (count != 0) native->SetDescriptorHeaps(count, bound);

  pipeline_layout compute_layout = {0};
  for (const auto& [stages, tables] : state->descriptor_tables) {
    if (tables.first == 0) continue;
    if ((stages & shader_stage::compute) != 0) {
      compute_layout = tables.first;
      native->SetComputeRootSignature(reinterpret_cast<ID3D12RootSignature*>(tables.first.handle));
    }
    for (uint32_t i = 0; i < tables.second.size(); ++i) {
      const descriptor_table table = tables.second[i];
      if (table == 0) continue;
      ID3D12DescriptorHeap* const h = HeapOf(dev, table);
      if (h == nullptr || heaps[slot(h)] != h) continue;  // from a heap the game has since replaced
      cmd_list->bind_descriptor_tables(stages, tables.first, i, 1, &table);
    }
  }
  if (compute_layout != 0 && data.cbv_layout == compute_layout) {
    for (uint32_t i = 0; i < data.cbvs.size(); ++i)
      if (data.cbvs[i].buffer != 0)
        cmd_list->push_descriptors(shader_stage::all_compute, compute_layout, i,
                                   descriptor_table_update{{}, 0, 0, 1, descriptor_type::constant_buffer,
                                                           &data.cbvs[i]});
  }
  if (data.current != 0) cmd_list->bind_pipeline(pipeline_stage::all, data.current);
}

// rt_ao_fix.hlsl's root constants (b0).
struct AoFixConstants {
  uint32_t control;
  float share;
  uint32_t size[2];
  float gbuffer_scale[2];
  uint32_t mode;  // 0 the ambient occlusion, 1 the global illumination
  uint32_t padding;
};
static_assert(sizeof(AoFixConstants) == 8 * 4);

// At a composite's draw, before it reads the ray traced textures (pixel shader resources there, as GBufferB `gbuffer`
// is), corrects each target in place with rt_ao_fix.hlsl, then puts the game's state back once (RestoreState: heaps,
// root signatures, tables, the compute root constant buffers and the composite's pipeline; the graphics root constant
// buffers again too). False when it did not run; then no target changed.
bool AoFix(command_list* cmd, CmdData& data, resource gbuffer, const FixTarget* targets, uint32_t count,
           uint32_t control) {
  static std::atomic<bool> logged_why{false};
  const auto fail = [](const char* why) {
    if (!logged_why.exchange(true)) Log(reshade::log::level::warning, std::string("Ray traced lighting fix: ") + why + ".");
    return false;
  };
  if (data.in_render_pass) return fail("the composite is inside a render pass, where no dispatch can run");
  device* const dev = cmd->get_device();
  const resource_desc gd = dev->get_resource_desc(gbuffer);
  if (gd.type != resource_type::texture_2d) return fail("unexpected G-buffer texture");
  for (uint32_t t = 0; t < count; ++t) {
    const resource_desc md = dev->get_resource_desc(targets[t].texture);
    if (md.type != resource_type::texture_2d) return fail("unexpected textures");
    if ((md.usage & resource_usage::unordered_access) == 0) return fail("a texture takes no unordered access view");
  }
  {
    std::lock_guard lock(g_aofix_mutex);
    if (g_aofix_failed) return false;
    if (g_aofix_pipeline == 0) {
      const pipeline_layout_param params[] = {
          constant_range{0, 0, 0, sizeof(AoFixConstants) / 4, shader_stage::compute},
          descriptor_range{0, 0, 0, 1, shader_stage::compute, 1, descriptor_type::texture_shader_resource_view},
          descriptor_range{0, 0, 0, 1, shader_stage::compute, 1, descriptor_type::texture_unordered_access_view},
      };
      shader_desc cs = {};
      cs.code = kRtAoFixCs;
      cs.code_size = sizeof(kRtAoFixCs);
      const pipeline_subobject subobject = {pipeline_subobject_type::compute_shader, 1, &cs};
      if (!dev->create_pipeline_layout(3, params, &g_aofix_layout) ||
          !dev->create_pipeline(g_aofix_layout, 1, &subobject, &g_aofix_pipeline)) {
        g_aofix_pipeline = {0};
        g_aofix_failed = true;
        return fail("could not create its shader");
      }
    }
  }
  const MaterialView material(dev, gbuffer, format_to_default_typed(gd.texture.format, 0));
  const resource_view srv = material.view;
  if (material.temporary) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true))
      Log(reshade::log::level::info, "Reading the character AO mask from RenoDX's float texture.");
  }
  resource_view uavs[4] = {};
  if (count > 4) return fail("too many textures");
  for (uint32_t t = 0; t < count; ++t) {
    const resource_desc md = dev->get_resource_desc(targets[t].texture);
    uavs[t] = GameUav(dev, targets[t].texture, format_to_default_typed(md.texture.format, 0));
    if (uavs[t] == 0) return fail("could not make a view of a texture");
  }
  if (srv == 0) return fail("could not make a view of the G-buffer");
  cmd->bind_pipeline(pipeline_stage::all_compute, g_aofix_pipeline);
  cmd->push_descriptors(shader_stage::compute, g_aofix_layout, 1,
                        descriptor_table_update{{}, 0, 0, 1, descriptor_type::texture_shader_resource_view, &srv});
  for (uint32_t t = 0; t < count; ++t) {
    const resource_desc md = dev->get_resource_desc(targets[t].texture);
    AoFixConstants c = {};
    c.control = control;
    c.share = targets[t].share;
    c.size[0] = md.texture.width;
    c.size[1] = md.texture.height;
    c.gbuffer_scale[0] = static_cast<float>(gd.texture.width) / static_cast<float>(md.texture.width);
    c.gbuffer_scale[1] = static_cast<float>(gd.texture.height) / static_cast<float>(md.texture.height);
    c.mode = targets[t].mode;
    cmd->barrier(targets[t].texture, resource_usage::shader_resource, resource_usage::unordered_access);
    cmd->push_constants(shader_stage::compute, g_aofix_layout, 0, 0, sizeof(c) / 4, &c);
    cmd->push_descriptors(shader_stage::compute, g_aofix_layout, 2,
                          descriptor_table_update{{}, 0, 0, 1, descriptor_type::texture_unordered_access_view, &uavs[t]});
    cmd->dispatch((md.texture.width + 7) / 8, (md.texture.height + 7) / 8, 1);
    cmd->barrier(targets[t].texture, resource_usage::unordered_access, resource_usage::shader_resource);
  }
  RestoreState(cmd, data, true);
  if (data.gfx_cbv_layout != 0)
    for (uint32_t i = 0; i < data.gfx_cbvs.size(); ++i)
      if (data.gfx_cbvs[i].buffer != 0)
        cmd->push_descriptors(shader_stage::all_graphics, data.gfx_cbv_layout, i,
                              descriptor_table_update{{}, 0, 0, 1, descriptor_type::constant_buffer, &data.gfx_cbvs[i]});
  return true;
}

// Records DLSS in place of the TAA dispatch. False keeps the game's dispatch.
bool ReplaceTaa(command_list* cmd_list, CmdData& data) {
  device* const dev = cmd_list->get_device();
  auto* const state = cmd_list->get_private_data<state_tracking>();
  auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
  if (state == nullptr || descriptors == nullptr) return false;
  const Tables* const tables = ComputeTables(*state);
  if (tables == nullptr || tables->first == 0) return false;
  const auto bound = [&](RegisterKind kind, uint32_t reg) {
    return BoundResource(dev, *descriptors, *tables, kind, reg);
  };
  const resource velocity = bound(RegisterKind::kShaderResource, kVelocitySrv);
  if (velocity == 0 || dev->get_resource_desc(velocity).texture.width <= 1) return false;  // the planar reflection's

  const uint64_t dispatch = ++g_taa_dispatches;
  const resource eye = bound(RegisterKind::kShaderResource, kEyeAdaptationSrv);
  const resource color = bound(RegisterKind::kShaderResource, kSceneColorSrv);
  const resource depth = bound(RegisterKind::kShaderResource, kDepthSrv);
  const resource history = bound(RegisterKind::kShaderResource, kHistorySrv);
  const resource output = bound(RegisterKind::kUnorderedAccess, kOutputUav);
  const resource_desc od = output != 0 ? dev->get_resource_desc(output) : resource_desc();
  const uint32_t width = od.texture.width, height = od.texture.height;  // the output size
  // The inputs' size: the render view sits in their top-left corner (the scene textures can be a little larger).
  const resource_desc cd = color != 0 ? dev->get_resource_desc(color) : resource_desc();
  const uint32_t in_width = cd.texture.width, in_height = cd.texture.height;
  const format depth_format = depth != 0 ? DepthViewFormat(dev->get_resource_desc(depth).texture.format) : format::unknown;
  g_out_width = width;
  g_out_height = height;

  TaaConstants c{};
  std::string why;
  bool valid = ReadTaaConstants(dev, *descriptors, data, tables->first, &c, &why);
  // The render size, and the jitter in render pixels, x right and y down (TemporalAAJitter is in clip units of the
  // render view).
  const auto extent = [](float size) { return size >= 1.0f && size <= 16384.0f ? static_cast<uint32_t>(size) : 0u; };
  const auto render_width = extent(c.view_size[0]), render_height = extent(c.view_size[1]);
  const float jitter_x = c.jitter[0] * 0.5f * c.view_size[0];
  const float jitter_y = -c.jitter[1] * 0.5f * c.view_size[1];
  if (valid && !(IsTexture(dev, output, width, height, format::r16g16b16a16_typeless) &&
                 IsTexture(dev, history, width, height, format::r16g16b16a16_typeless) &&
                 IsTexture(dev, color, in_width, in_height, format::r16g16b16a16_typeless) &&
                 IsTexture(dev, velocity, in_width, in_height, format::r16g16b16a16_typeless) &&
                 IsTexture(dev, depth, in_width, in_height, format::unknown) && depth_format != format::unknown &&
                 IsTexture(dev, eye, 1, 1, format::r32g32b32a32_typeless))) {
    valid = false;
    why = "unexpected textures";
  }
  if (valid && !(c.view_rect_min[0] == 0.0f && c.view_rect_min[1] == 0.0f && render_width >= 64 &&
                 render_height >= 64 && render_width <= in_width && render_height <= in_height &&
                 render_width <= width && render_height <= height &&
                 static_cast<float>(render_width) == c.view_size[0] &&
                 static_cast<float>(render_height) == c.view_size[1])) {
    valid = false;
    why = "the render view is not in the inputs' top-left corner or larger than the output";
  }
  const float scale = valid ? static_cast<float>(render_width) / static_cast<float>(width) : 1.0f;
  if (valid && !(std::fabs(jitter_x) <= 1.0f && std::fabs(jitter_y) <= 1.0f && c.pre_exposure > 0.0f &&
                 std::isfinite(c.pre_exposure) && std::fabs(c.view_size[2] * render_width - 1.0f) < 0.001f &&
                 std::fabs(c.view_size[3] * render_height - 1.0f) < 0.001f &&
                 std::all_of(c.clip_to_prev_clip, c.clip_to_prev_clip + 16, [](float v) { return std::isfinite(v); }))) {
    valid = false;
    why = "unexpected constants";
  }
  {
    char view[64];
    std::snprintf(view, sizeof(view), "%.0fx%.0f at (%.0f, %.0f)", c.view_size[0], c.view_size[1],
                  c.view_rect_min[0], c.view_rect_min[1]);
    SetInfo("TAA: color " + Describe(dev, color) + ", depth " + Describe(dev, depth) + ", velocity " +
            Describe(dev, velocity) + ", eye adaptation " + Describe(dev, eye) + ", output " + Describe(dev, output) +
            ", view " + view + (valid ? "" : "; keeping the game's TAA: " + why));
  }
  if (!g_config.enabled || !valid || !g_nvidia_ready) return false;
  if (ScalePending(g_requested_scale.load(), scale, g_frame.load() - g_scale_change_frame.load())) {
    g_reset = true;
    return false;
  }

  std::lock_guard lock(g_dlss_mutex);
  if (!g_dlss.available() || g_recreate.load() || !EnsurePass(dev, render_width, render_height)) return false;
  auto* const native = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());
  const bool game_exposure = g_config.game_exposure;
  // Upgrades match allocated dimensions, not the active rect. Check the actual input even during scale changes.
  const bool materials = p3rdlss::hdr::CanUse(p3rdlss::hdr::Current(), in_width == width && in_height == height);
  const bool rr_requested = g_config.ray_reconstruction && g_dlss.ray_reconstruction_available();
  if (rr_requested && WaitingForMaterials(g_requested_scale.load(), materials, p3rdlss::hdr::Current(),
                                           g_frame.load() - g_scale_change_frame.load())) {
    g_rr_last_frame = 0;
    g_reset = true;
    return false;
  }
  const bool want_rr = materials && rr_requested;
  const int active_preset = want_rr ? g_config.rr_preset.load() : g_config.preset.load();
  if (g_config.ray_reconstruction && !g_dlss.ray_reconstruction_available()) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
      Log(reshade::log::level::warning,
          "Ray Reconstruction is not available (nvngx_dlssd.dll next to nvngx_dlss.dll, an RTX GPU and a recent "
          "driver); DLSS super resolution instead.");
  }
  if (g_dlss.has_feature() &&
      (g_dlss.feature_width() != width || g_dlss.feature_height() != height ||
       !g_dlss.accepts(render_width, render_height) || std::fabs(g_dlss.feature_scale() - scale) > 0.01f ||
       g_dlss.feature_preset() != active_preset ||
       (!want_rr && g_dlss.feature_auto_exposure() == game_exposure) ||  // Ray Reconstruction takes no exposure
       g_dlss.feature_ray_reconstruction() != want_rr)) {
    g_recreate = true;  // the old feature may still be in flight; it is released at the present once the GPU is idle
    return false;
  }
  if (!g_dlss.has_feature()) {
    const bool created = g_dlss.Create(native, width, height, render_width, render_height, scale, active_preset,
                                       true, !game_exposure, want_rr);
    RestoreState(cmd_list, data);
    if (created) {
      Log(reshade::log::level::info, "Created the DLSS feature: " + g_dlss.status());
    } else {
      g_config.enabled = false;
      Log(reshade::log::level::error, g_dlss.status() + "; DLSS off until the next start.");
    }
    g_reset = true;
    return false;  // DLSS takes over from the next frame
  }

  const resource_view srvs[3] = {GameView(dev, velocity, format::r16g16b16a16_unorm), GameView(dev, depth, depth_format),
                                 GameView(dev, eye, format::r32g32b32a32_float)};
  if (srvs[0] == 0 || srvs[1] == 0 || srvs[2] == 0) return false;
  MotionConstants constants = {};
  std::memcpy(constants.clip_to_prev_clip, c.clip_to_prev_clip, sizeof(constants.clip_to_prev_clip));
  std::memcpy(constants.view_size_and_inv_size, c.view_size, sizeof(constants.view_size_and_inv_size));
  constants.mode = static_cast<uint32_t>(g_config.motion_mode);
  const resource_view uavs[2] = {g_motion_uav, g_exposure_uav};
  const resource ours[2] = {g_motion, g_exposure};
  const resource_usage readable[2] = {resource_usage::shader_resource, resource_usage::shader_resource};
  const resource_usage writable[2] = {resource_usage::unordered_access, resource_usage::unordered_access};
  cmd_list->barrier(2, ours, readable, writable);
  cmd_list->bind_pipeline(pipeline_stage::all_compute, g_mv_pipeline);
  cmd_list->push_constants(shader_stage::compute, g_mv_layout, 0, 0, sizeof(constants) / 4, &constants);
  cmd_list->push_descriptors(shader_stage::compute, g_mv_layout, 1,
                             descriptor_table_update{{}, 0, 0, 3, descriptor_type::texture_shader_resource_view, srvs});
  cmd_list->push_descriptors(shader_stage::compute, g_mv_layout, 2,
                             descriptor_table_update{{}, 0, 0, 2, descriptor_type::texture_unordered_access_view, uavs});
  cmd_list->dispatch((render_width + 7) / 8, (render_height + 7) / 8, 1);
  cmd_list->barrier(2, ours, writable, readable);

  // Ray Reconstruction's guides and camera.
  float world_to_view[16] = {}, view_to_clip[16] = {};
  if (g_dlss.feature_ray_reconstruction()) {
    std::string guides_why = "invalid camera transforms";
    if (!RayReconstructionMatrices(c, world_to_view, view_to_clip) ||
        !RunGuidesPass(cmd_list, depth, depth_format, in_width, in_height, render_width, render_height, view_to_clip,
                       c.translated_world_to_view, &guides_why)) {
      RestoreState(cmd_list, data);
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true))
        Log(reshade::log::level::warning, "Ray Reconstruction skipped a frame (the game's TAA instead): " + guides_why +
                                              ".");
      g_reset = true;
      return false;
    }
  }

  // Path tracing, stage 0b (development): on request, primary rays against the game's own acceleration structure,
  // dumped beside the game's depth.
  const bool shell = g_pt_shell && g_dev_frames_left.load() > 0;
  if (g_config.dev_dumps && (shell || g_pt_requests.load() > 0)) {
    std::string pt_why;
    if (RunPrimaryRays(cmd_list, depth, depth_format, in_width, in_height, render_width, render_height, c, &pt_why)) {
      DevTextureCopy(cmd_list, g_pt_texture, resource_usage::shader_resource, g_frame.load(), shell ? "aoshell" : "ptprimary");
      g_pt_requests = 0;
    } else if (shell || --g_pt_requests == 0) {
      Log(reshade::log::level::warning, "Development: primary rays not run: " + pt_why + ".");
    }
    RestoreState(cmd_list, data);
  }
  // Stage 1 (development): what our passes wrote before this frame's reflection shading (RunPt1Passes), dumped with
  // the G-buffer and the scene color.
  if (const uint64_t pass_frame = g_pt1_dump_frame.load();
      g_config.dev_dumps && pass_frame != 0 && pass_frame <= g_frame.load() && g_pt1_dump_passes.load() != 0) {
    const uint32_t passes = g_pt1_dump_passes.exchange(0);
    const uint64_t dump_frame = pass_frame;  // the G-buffer and scene color are this TAA's frame's
    if (pass_frame != g_frame.load())
      Log(reshade::log::level::warning, "Development: the path tracing passes' outputs dumped a frame late (frame " +
                                            std::to_string(g_frame.load()) + "'s G-buffer and scene color).");
    static const char* const kNames[kPt1Outputs] = {"ptbase",   "ptnormal", "ptgbuffer",
                                                     "ptlights", "ptdirect", "ptdirect0"};
    static const uint32_t kPassOf[kPt1Outputs] = {kPtDebug, kPtDebug, kPtDebug, kPtLights, kPtDirect, kPtDirect};
    for (int i = 0; i < kPt1Outputs; ++i)
      if ((passes & kPassOf[i]) != 0 && g_pt1_out[i] != 0)
        DevTextureCopy(cmd_list, g_pt1_out[i], resource_usage::shader_resource, dump_frame, kNames[i]);
    if ((passes & (kPtDebug | kPtDirect)) != 0) {
      static const char* const kGBufferNames[3] = {"gbuffera", "gbufferb", "gbufferc"};
      for (int i = 0; i < 3; ++i)
        if (const resource g = {g_gbuffer[i].handle.load()}; g != 0)
          DevTextureCopy(cmd_list, g, static_cast<resource_usage>(g_gbuffer[i].state.load()), dump_frame,
                         kGBufferNames[i]);
      DevTextureCopy(cmd_list, color, resource_usage::shader_resource_non_pixel, dump_frame, "scenecolor");
    }
  }

  const uint64_t frame = g_frame.load();
  p3rdlss::DlssInputs in;
  in.color = reinterpret_cast<ID3D12Resource*>(color.handle);
  in.depth = reinterpret_cast<ID3D12Resource*>(depth.handle);
  in.motion = reinterpret_cast<ID3D12Resource*>(g_motion.handle);
  in.output = reinterpret_cast<ID3D12Resource*>(output.handle);
  in.exposure = game_exposure ? reinterpret_cast<ID3D12Resource*>(g_exposure.handle) : nullptr;
  in.width = render_width;
  in.height = render_height;
  in.jitter_x = jitter_x;
  in.jitter_y = jitter_y;
  in.pre_exposure = c.pre_exposure;
  // A camera cut, a toggle, or frames without DLSS since it last ran (its history is stale then).
  const bool resumed = g_last_dlss_frame.load() + 1 < frame;
  in.reset = g_reset.exchange(false) || c.camera_cut || resumed;
  in.frame_time_ms = g_frame_time_ms.load();
  if (g_dlss.feature_ray_reconstruction()) {
    in.exposure = nullptr;  // Ray Reconstruction takes the pre-exposure only
    in.diffuse_albedo = reinterpret_cast<ID3D12Resource*>(g_rr_guides[0].handle);
    in.specular_albedo = reinterpret_cast<ID3D12Resource*>(g_rr_guides[1].handle);
    in.normals_roughness = reinterpret_cast<ID3D12Resource*>(g_rr_guides[2].handle);
    std::memcpy(in.world_to_view, world_to_view, sizeof(world_to_view));
    std::memcpy(in.view_to_clip, view_to_clip, sizeof(view_to_clip));
  }
  const bool ok = g_dlss.Evaluate(native, in);
  RestoreState(cmd_list, data);
  if (!ok) {
    g_reset = true;
    g_recreate = true;
    const uint64_t failures = ++g_failures;
    if (failures == 1) Log(reshade::log::level::error, g_dlss.status());
    if (failures == kMaxFailures) {
      g_config.enabled = false;
      Log(reshade::log::level::error, "DLSS failed " + std::to_string(failures) + " times; off until the next start.");
    }
    return false;
  }
  if (g_config.dev_dumps && g_dev_frames_left.load() > 0) {
    const int32_t* const samples = g_taa_samples.load();
    char json[1152];
    std::snprintf(json, sizeof(json),
                  "{\"frame\": %llu, \"dispatch\": %llu, \"render\": [%u, %u], \"input\": [%u, %u], \"output\": [%u, %u], "
                  "\"jitter\": [%.6f, %.6f], \"pre_exposure\": %.6g, \"phases\": %d, \"reset\": %d, \"mode\": %d, "
                  "\"preset\": %d, \"taa_params\": [%.0f, %.0f, %.4f, %.4f], \"ssao_off\": %d, \"ssao_blue_noise\": %d, "
                  "\"ssao_blue\": %d, \"ssao_step\": %d, \"ssao_zeroed\": %d, \"stbn_frame\": %llu, "
                  "\"rt\": [%d, %d, %d, %d, %d], \"rt_rays\": %u, \"rt_builds\": %u, "
                  "\"aoc\": %d, \"aoc_replaced\": %d, \"aoskip\": %u, \"aoflags\": %u, \"aofix\": %d, "
                  "\"aofix_ran\": %d, \"aochars\": %.8f, \"gichars\": %.2f, \"ao_restored\": [%llu, %llu, %llu], "
                  "\"ao_materials\": %d, \"rr\": %d, \"denoisers\": [%d, %d, %d, %d, %d], \"gipct\": %.0f}",
                  static_cast<unsigned long long>(frame), static_cast<unsigned long long>(dispatch), render_width,
                  render_height, in_width, in_height, width, height, jitter_x, jitter_y, c.pre_exposure,
                  samples != nullptr ? samples[1] : -1, in.reset ? 1 : 0, g_config.mode, active_preset,
                  c.taa_params[0], c.taa_params[1], c.taa_params[2], c.taa_params[3], g_dev_no_ssao.load() ? 1 : 0,
                  g_config.ssao_blue_noise ? 1 : 0, g_noise_active.load() ? 1 : 0, g_ao_step.load(),
                  g_ao_zeroed.load() ? 1 : 0,
                  static_cast<unsigned long long>(g_noise_written.load()), g_rt_modes[0].load(), g_rt_modes[1].load(),
                  g_rt_modes[2].load(), g_rt_modes[3].load(), g_rt_modes[4].load(), g_rt_rays_last.load(),
                  g_rt_builds_last.load(), g_aoc_on.load() ? 1 : 0, g_aoc_replaced.load() ? 1 : 0, g_aoc_skip.load(),
                  g_aoc_flags.load(), g_aofix_on.load() ? 1 : 0, g_aofix_ran.load() ? 1 : 0,
                  g_config.rt_ao_characters.load(), g_gi_characters.load(),
                  static_cast<unsigned long long>(g_ao_restored_after.load()),
                  static_cast<unsigned long long>(g_ao_restored_at_taa.load()),
                  static_cast<unsigned long long>(g_ao_restore_missed.load()),
                  g_ao_materials.values.load() ? g_ao_materials.Value() : -1,
                  g_dlss.feature_ray_reconstruction() ? 1 : 0, g_denoisers[0].Value(), g_denoisers[1].Value(),
                  g_denoisers[2].Value(), g_denoisers[3].Value(), g_denoisers[4].Value(),
                  g_gi_percent.values.load() != nullptr ? g_gi_percent.Value() : -1.0f);
    std::string collected = json;
    if (g_dlss.feature_ray_reconstruction()) {  // the guides, RGBA16F
#ifdef P3R_DEVELOPER
      // Keep these local to diagnostics. The verifier recomputes motion and guides from their inputs.
      if (!collected.empty() && collected.back() == '}') collected.pop_back();
      const auto matrix = [&](const char* key, const float* values) {
        collected += std::string(", \"") + key + "\": [";
        for (int i = 0; i < 16; ++i) {
          char v[48];
          std::snprintf(v, sizeof(v), "%s%.9g", i ? "," : "", values[i]);
          collected += v;
        }
        collected += "]";
      };
      matrix("world_to_view", in.world_to_view);
      matrix("view_to_clip", in.view_to_clip);
      matrix("world_to_clip", c.world_to_clip);
      matrix("clip_to_prev_clip", c.clip_to_prev_clip);
      collected += ", \"frame_ms\": " + std::to_string(in.frame_time_ms) + "}";
      DevTextureCopy(cmd_list, g_motion, resource_usage::shader_resource, frame, "rrmotion");
      DevTextureCopy(cmd_list, velocity, resource_usage::shader_resource_non_pixel, frame, "rrvelocity");
      if (depth_format == format::r32_float_x8_uint)
        DevTextureCopy(cmd_list, depth, resource_usage::shader_resource_non_pixel, frame, "rrdepth");
      static const char* const kMaterialNames[3] = {"rra", "rrb", "rrc"};
      for (int i = 0; i < 3; ++i) {
        const resource original{g_gbuffer[i].handle.load()};
        const auto g = i == 0 ? original : p3rdlss::hdr::Material(dev, original);
        if (g != 0)
          DevTextureCopy(cmd_list, g, static_cast<resource_usage>(g_gbuffer[i].state.load()), frame, kMaterialNames[i]);
      }
#endif
      static const char* const kGuideNames[3] = {"rrdiffuse", "rrspecular", "rrnormals"};
      for (int i = 0; i < 3; ++i)
        DevTextureCopy(cmd_list, g_rr_guides[i], resource_usage::shader_resource, frame, kGuideNames[i]);
    }
    DevDumpFrame(cmd_list, color, render_width, render_height, output, width, height, collected);
  }
  g_last_dlss_frame = frame;
  g_rr_last_frame = g_dlss.feature_ray_reconstruction() ? frame : 0;
  g_render_width = render_width;
  g_render_height = render_height;
  g_last_jitter_x = jitter_x;
  g_last_jitter_y = jitter_y;
  if (std::fabs(jitter_x + 0.5f) < 1e-3f && std::fabs(jitter_y + 0.5f) < 1e-3f) ++g_corner_jitter_frames;
  const uint64_t frames = ++g_dlss_frames;
  if (frames == 1 || frames % 3000 == 0) {
    const int32_t* const samples = g_taa_samples.load();
    char text[640];
    std::snprintf(text, sizeof(text),
                  "DLSS frame %llu (TAA dispatch %llu): %ux%u to %ux%u, jitter %+.3f %+.3f px, %d jitter phases, "
                  "corner jitter frames %llu, TAA sample index %.0f of %.0f, pre-exposure %.3g, camera cut %d, "
                  "reset %d, failures %llu, ray dispatches %u and acceleration structure builds %u a frame",
                  static_cast<unsigned long long>(frames), static_cast<unsigned long long>(dispatch), render_width,
                  render_height, width, height, jitter_x, jitter_y, samples != nullptr ? samples[1] : -1,
                  static_cast<unsigned long long>(g_corner_jitter_frames.load()), c.taa_params[0], c.taa_params[1],
                  c.pre_exposure,
                  c.camera_cut ? 1 : 0, in.reset ? 1 : 0, static_cast<unsigned long long>(g_failures.load()),
                  g_rt_rays_last.load(), g_rt_builds_last.load());
    std::string line = text;
    if (g_ao_fixes.load() != 0) {  // the ray traced AO fix so far
      std::snprintf(text, sizeof(text),
                    "; ray traced AO fixed %llu times (characters %.2f), its original back after the character pass "
                    "%llu, at the TAA %llu, missed %llu",
                    static_cast<unsigned long long>(g_ao_fixes.load()), g_config.rt_ao_characters.load(),
                    static_cast<unsigned long long>(g_ao_restored_after.load()),
                    static_cast<unsigned long long>(g_ao_restored_at_taa.load()),
                    static_cast<unsigned long long>(g_ao_restore_missed.load()));
      line += text;
    }
    Log(reshade::log::level::info, line);
  }
  return true;
}

// --- Development: TAA-like passes in the log (RenderScale > 0) -------------------------------------------------

// The root constant buffers bound at b0 and b1 for the compute root signature `layout`, as ReadTaaConstants finds them.
bool RootConstantBuffers(const p3rdlss::Descriptors& descriptors, const CmdData& data, pipeline_layout layout,
                         buffer_range* b0, buffer_range* b1) {
  *b0 = {};
  *b1 = {};
  const std::vector<p3rdlss::Descriptors::ParamInfo> params = descriptors.Params(layout);
  for (uint32_t i = 0; i < params.size(); ++i) {
    const p3rdlss::Descriptors::ParamInfo& p = params[i];
    if ((p.type != pipeline_layout_param_type::push_descriptors &&
         p.type != pipeline_layout_param_type::push_descriptors_with_ranges &&
         p.type != pipeline_layout_param_type::push_descriptors_with_ranges_and_flags) ||
        p.ranges.size() != 1 || p.ranges[0].type != descriptor_type::constant_buffer ||
        p.ranges[0].dx_register_space != 0 || data.cbv_layout != layout || i >= data.cbvs.size())
      continue;
    if (p.ranges[0].dx_register_index == kGlobalsCbv) *b0 = data.cbvs[i];
    if (p.ranges[0].dx_register_index == kViewCbv) *b1 = data.cbvs[i];
  }
  return b0->buffer != 0 && b1->buffer != 0;
}

// `count` 32-bit values of a constant buffer from byte `first` on, four to a row: floats where they look like floats,
// otherwise the integer ("u" + value).
std::string ConstantRows(device* dev, const buffer_range& range, uint32_t first, uint32_t count) {
  std::vector<uint32_t> values(count);
  if (!ReadBuffer(dev, range, first, count * 4, values.data())) return " (not readable)";
  std::string out;
  char text[48];
  for (uint32_t i = 0; i < count; ++i) {
    if (i % 4 == 0) {
      std::snprintf(text, sizeof(text), "%s+%u:", i == 0 ? "" : " |", first + 4 * i);
      out += text;
    }
    float f;
    std::memcpy(&f, &values[i], 4);
    if (values[i] == 0 || (std::isfinite(f) && std::fabs(f) >= 1e-6f && std::fabs(f) < 1e8f))
      std::snprintf(text, sizeof(text), " %.7g", f);
    else
      std::snprintf(text, sizeof(text), " u%u", values[i]);
    out += text;
  }
  return out;
}

// A TAA-like pass (the velocity and depth-stencil inputs of TAAStandalone) in the log, once per shader and input size:
// its digest, dispatch size, inputs and output, and both constant buffers ($Globals whole, View around the values the
// add-on reads), for a permutation the add-on does not know yet, such as the one for a render scale below 100%.
void LogTaaPass(command_list* cmd_list, const CmdData& data, uint32_t gx, uint32_t gy, uint32_t gz) {
  device* const dev = cmd_list->get_device();
  auto* const state = cmd_list->get_private_data<state_tracking>();
  auto* const descriptors = dev->get_private_data<p3rdlss::Descriptors>();
  if (state == nullptr || descriptors == nullptr) return;
  const Tables* const tables = ComputeTables(*state);
  if (tables == nullptr || tables->first == 0) return;
  const auto bound = [&](RegisterKind kind, uint32_t reg) {
    return BoundResource(dev, *descriptors, *tables, kind, reg);
  };
  const resource velocity = bound(RegisterKind::kShaderResource, kVelocitySrv);
  const resource depth = bound(RegisterKind::kShaderResource, kDepthSrv);
  if (velocity == 0 || depth == 0) return;
  const resource_desc vd = dev->get_resource_desc(velocity), dd = dev->get_resource_desc(depth);
  if (vd.type != resource_type::texture_2d || vd.texture.width <= 1 ||
      format_to_typeless(vd.texture.format) != format::r16g16b16a16_typeless ||
      format_to_typeless(dd.texture.format) != format::r32_g8_typeless)
    return;

  Digest digest = {};
  {
    std::shared_lock lock(g_taa_mutex);
    const auto it = g_compute_digests.find(data.current.handle);
    if (it != g_compute_digests.end()) digest = it->second;
  }
  const resource color = bound(RegisterKind::kShaderResource, kSceneColorSrv);
  const resource output = bound(RegisterKind::kUnorderedAccess, kOutputUav);
  const std::string key = Hex(digest) + " " + Describe(dev, color) + " " + Describe(dev, output);
  {
    std::lock_guard lock(g_logged_passes_mutex);
    if (g_logged_passes.size() >= 64 || !g_logged_passes.insert(key).second) return;
  }
  const int permutation = FindTaaPermutation(digest);
  char text[200];
  std::snprintf(text, sizeof(text), "TAA-like pass: shader %s (%s), dispatch %ux%ux%u.", Hex(digest).c_str(),
                permutation != kNotTaa ? kTaaPermutations[permutation].name : "not a known permutation", gx, gy, gz);
  Log(reshade::log::level::info, text);
  std::string inputs;
  for (uint32_t t = 0; t <= 5; ++t)
    inputs += (t == 0 ? "  t" : ", t") + std::to_string(t) + " " + Describe(dev, bound(RegisterKind::kShaderResource, t));
  Log(reshade::log::level::info, inputs + ", u0 " + Describe(dev, output));
  buffer_range b0, b1;
  if (!RootConstantBuffers(*descriptors, data, tables->first, &b0, &b1)) {
    Log(reshade::log::level::info, "  (its root constant buffers b0 and b1 were not seen)");
    return;
  }
  const resource_desc b0d = dev->get_resource_desc(b0.buffer);
  const uint64_t b0_left = b0d.buffer.size > b0.offset ? b0d.buffer.size - b0.offset : 0;
  const auto b0_values = static_cast<uint32_t>((std::min)(b0_left, uint64_t{512}) / 4);
  Log(reshade::log::level::info, "  b0 $Globals" + ConstantRows(dev, b0, 0, b0_values));
  Log(reshade::log::level::info, "  b1 View" + ConstantRows(dev, b1, kClipToPrevClip, (2320 - kClipToPrevClip) / 4));
}

bool OnDispatch(command_list* cmd_list, uint32_t gx, uint32_t gy, uint32_t gz) {
  DevAoCopy(cmd_list);
  auto* const data = cmd_list->get_private_data<CmdData>();
  if (data == nullptr) return false;
  if (g_config.dev_dumps) DevTrace(cmd_list, "dispatch", gx, gy, gz);
  if (data->taa_like) LogTaaPass(cmd_list, *data, gx, gy, gz);
  if (data->taa == kNotTaa) return false;
  // The ray traced AO texture back, if the character pass did not come after the composite (outside g_dlss_mutex).
  if (g_ao_restore.load() != 0 && AoRestore(cmd_list)) ++g_ao_restored_at_taa;
  if (!ReplaceTaa(cmd_list, *data)) return false;
  if (g_last_permutation.exchange(data->taa) != data->taa)
    Log(reshade::log::level::info,
        std::string("DLSS replaces the TAA pass of ") + kTaaPermutations[data->taa].name + ".");
  return true;
}

// --- Device and frame ------------------------------------------------------------------------------------------

void StartNvidia(ID3D12Device* device) {
  int32_t* samples = p3rdlss::FindIntConsoleVariable(L"r.TemporalAASamples", &g_jitter_detail);
  // Both copies hold a sample count (the engine's default is 8; the game sets 2 per area later).
  if (samples != nullptr && !(samples[0] >= 1 && samples[0] <= 64 && samples[1] >= 1 && samples[1] <= 64)) {
    g_jitter_detail += ", but its values " + std::to_string(samples[0]) + " and " + std::to_string(samples[1]) +
                       " are no sample counts";
    samples = nullptr;
  }
  if (samples != nullptr) {
    g_taa_samples = samples;
    Log(reshade::log::level::info, "r.TemporalAASamples " + g_jitter_detail + "; the game's value is " +
                                       std::to_string(samples[0]) + ".");
  } else {
    Log(reshade::log::level::warning,
        "r.TemporalAASamples not found (" + g_jitter_detail + "); the camera jitter keeps the game's phases.");
  }
  int32_t* upsampling = p3rdlss::FindIntConsoleVariable(L"r.TemporalAA.Upsampling", &g_upsampling_detail);
  // A switch: both copies 0 or 1 (the engine's default and the game's are 0).
  const auto is_switch = [](int32_t v) { return v == 0 || v == 1; };
  if (upsampling != nullptr && !(is_switch(upsampling[0]) && is_switch(upsampling[1]))) {
    g_upsampling_detail += ", but its values " + std::to_string(upsampling[0]) + " and " +
                           std::to_string(upsampling[1]) + " are no switch";
    upsampling = nullptr;
  }
  if (upsampling != nullptr) {
    g_upsampling_game[0] = upsampling[0];
    g_upsampling_game[1] = upsampling[1];
    g_taa_upsampling = upsampling;
    Log(reshade::log::level::info, "r.TemporalAA.Upsampling " + g_upsampling_detail + "; the game's value is " +
                                       std::to_string(upsampling[0]) + ".");
  } else {
    Log(reshade::log::level::warning, "r.TemporalAA.Upsampling not found (" + g_upsampling_detail +
                                          "); DLSS runs on the game's TAA path and its jitter pattern.");
  }
  float* bias = p3rdlss::FindFloatConsoleVariable(L"r.ViewTextureMipBias.Offset", &g_mip_bias_detail);
  // A small number of mip levels (the engine's default is -0.3).
  const auto is_bias = [](float v) { return std::isfinite(v) && v >= -8.0f && v <= 8.0f; };
  if (bias != nullptr && !(is_bias(bias[0]) && is_bias(bias[1]))) {
    g_mip_bias_detail += ", but its values are no mip bias";
    bias = nullptr;
  }
  if (bias != nullptr) {
    g_mip_bias_game[0] = bias[0];
    g_mip_bias_game[1] = bias[1];
    g_mip_bias_offset = bias;
    char text[64];
    std::snprintf(text, sizeof(text), "; the game's value is %.2f.", bias[0]);
    Log(reshade::log::level::info, "r.ViewTextureMipBias.Offset " + g_mip_bias_detail + text);
  } else {
    Log(reshade::log::level::warning, "r.ViewTextureMipBias.Offset not found (" + g_mip_bias_detail +
                                          "); the upsampling path keeps the engine's texture mip bias.");
  }
  // The game's frame rate limit: t.MaxFPS (a frame rate, 0 for none) and rhi.SyncInterval (0 to 4).
  float* max_fps = p3rdlss::FindFloatConsoleVariable(L"t.MaxFPS", &g_max_fps.detail);
  const auto is_fps = [](float v) { return std::isfinite(v) && v >= 0.0f && v <= 10000.0f; };
  if (max_fps != nullptr && !(is_fps(max_fps[0]) && is_fps(max_fps[1]))) {
    g_max_fps.detail += ", but its values are no frame rates";
    max_fps = nullptr;
  }
  int32_t* sync = p3rdlss::FindIntConsoleVariable(L"rhi.SyncInterval", &g_sync_interval.detail);
  const auto is_interval = [](int32_t v) { return v >= 0 && v <= 4; };
  if (sync != nullptr && !(is_interval(sync[0]) && is_interval(sync[1]))) {
    g_sync_interval.detail += ", but its values are no sync intervals";
    sync = nullptr;
  }
  {
    char text[160];
    std::snprintf(text, sizeof(text), "The game's frame rate limit: t.MaxFPS %s, rhi.SyncInterval %s.",
                  max_fps != nullptr ? std::to_string(static_cast<int>(max_fps[0])).c_str() : "not found",
                  sync != nullptr ? std::to_string(sync[0]).c_str() : "not found");
    Log(reshade::log::level::info, text);
    if (max_fps == nullptr) Log(reshade::log::level::warning, "t.MaxFPS: " + g_max_fps.detail);
    if (sync == nullptr) Log(reshade::log::level::warning, "rhi.SyncInterval: " + g_sync_interval.detail);
  }
  if (max_fps != nullptr) g_max_fps.Found(max_fps);
  if (sync != nullptr) g_sync_interval.Found(sync);
  if (int32_t* const ao = p3rdlss::FindIntConsoleVariable(L"r.AmbientOcclusionLevels", &g_ao_levels.detail))
    g_ao_levels.Found(ao);
  {
    std::string found;
    for (int i = 0; i < kRtCount; ++i)
      found += std::string(i ? ", " : "") + kRtKeys[i] + " " + BindEngineInt(kRtVariables[i], g_rt_vars[i]);
    found += ", AO materials " + BindEngineInt(kAoMaterials, g_ao_materials, true);
    if (g_config.dev_dumps) {
      EngineVariable<int32_t> global, shadows;
      found += ", global materials " + BindEngineInt(L"r.RayTracing.EnableMaterials", global);
      found += ", shadow materials " + BindEngineInt(L"r.RayTracing.Shadows.EnableMaterials", shadows);
    }
    Log(reshade::log::level::info, "The game's ray tracing variables: " + found + ".");
    if (!g_ao_materials.values.load())
      Log(reshade::log::level::warning, "Leaving AO to the game. Cannot select material-aware AO: " +
                                            g_ao_materials.detail);
    found.clear();
    for (int i = 0; i < kDenoiserCount; ++i)
      found += std::string(i ? ", " : "") + kDenoiserKeys[i] + " " +
               BindEngineInt(kDenoiserVariables[i], g_denoisers[i]);
    if (float* const pct = p3rdlss::FindFloatConsoleVariable(L"r.RayTracing.GlobalIllumination.ScreenPercentage",
                                                             &g_gi_percent.detail);
        pct != nullptr && std::isfinite(pct[1]) && pct[1] > 0.0f && pct[1] <= 100.0f) {
      g_gi_percent.Found(pct);
      found += ", GI screen percentage " + std::to_string(pct[1]);
    } else {
      found += ", GI screen percentage not found";
    }
    Log(reshade::log::level::info, "Development: the game's denoisers: " + found + ".");
    found.clear();
    for (int i = 0; i < kGiQualityCount; ++i)
      found += std::string(i ? ", " : "") + kGiQualityKeys[i] + " " +
               BindEngineInt(kGiQualityVariables[i], g_gi_quality[i]);
    Log(reshade::log::level::info, "Development: the game's GI quality variables: " + found + ".");
  }
  {
    float* percent = p3rdlss::FindFloatConsoleVariable(L"r.ScreenPercentage", &g_screen_percentage.detail);
    const auto is_percent = [](float v) { return std::isfinite(v) && v >= 1.0f && v <= 400.0f; };
    if (percent != nullptr && !(is_percent(percent[0]) && is_percent(percent[1]))) {
      g_screen_percentage.detail += ", but its values are no percentages";
      percent = nullptr;
    }
    if (percent != nullptr) {
      g_screen_percentage.Found(percent);
      char text[160];
      std::snprintf(text, sizeof(text), "r.ScreenPercentage: the game's value is %.0f; %.1f while DLSS runs.",
                    percent[0], RenderScale() * 100.0f);
      Log(reshade::log::level::info, text);
    } else {
      Log(reshade::log::level::warning, "r.ScreenPercentage not found (" + g_screen_percentage.detail +
                                            "); DLSS runs as DLAA only.");
    }
  }
  if (g_reflex.Init(device)) {
    g_reflex_ready = true;
    Log(reshade::log::level::info, "Reflex is available.");
  } else {
    Log(reshade::log::level::warning, "Reflex unavailable: " + g_reflex.status());
  }
  const fs::path log_dir = g_data_dir / L"ngx";
  std::error_code ec;
  fs::create_directories(log_dir, ec);
  Log(reshade::log::level::info, "Starting NGX ...");
  if (g_dlss.Init(device, g_data_dir.wstring(), log_dir.wstring())) {
    g_rr_available = g_dlss.ray_reconstruction_available();
    g_dlss_available = true;
    Log(reshade::log::level::info, g_rr_available ? "DLSS is available, Ray Reconstruction too."
                                                  : "DLSS is available (Ray Reconstruction is not).");
  } else {
    Log(reshade::log::level::warning, "DLSS unavailable: " + g_dlss.status());
  }
  g_nvidia_ready = true;
}

void OnInitDevice(device* dev) {
  if (dev->get_api() != device_api::d3d12 || g_device != nullptr) return;
  g_device = dev;
#ifdef P3R_DEVELOPER
  const auto hdr = p3rdlss::hdr::Start(g_config.dev_dumps && ReadInt(L"TestUnknownHdr", 0) != 0);
#else
  const auto hdr = p3rdlss::hdr::Start();
#endif
  if (hdr == p3rdlss::hdr::Mode::Shared)
    Log(reshade::log::level::info, "RenoDX UE Extended material lookup active.");
  if (!p3rdlss::hdr::CanUse(hdr, true))
    Log(reshade::log::level::warning, hdr == p3rdlss::hdr::Mode::Unknown
        ? "RenoDX UE Extended material access not verified. At output size, using regular DLSS and the game's AO."
        : "RenoDX UE Extended material access not verified. Using regular DLSS and the game's AO at all sizes.");
  // Path tracing, stage 0 (development): every D3D12 state object the game creates, natively (rt_capture.cpp).
  if (g_config.dev_dumps) {
    const bool hooked = p3rdlss::rtcapture::Install(reinterpret_cast<void*>(dev->get_native()), [](const std::string& text) {
      std::lock_guard lock(g_dev_mutex);
      if (FILE* const f = DevOpen(g_dev_dir / L"state_objects.txt", L"ab")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
      }
    });
    Log(hooked ? reshade::log::level::info : reshade::log::level::warning,
        hooked ? "Development: recording the game's state objects (dev\\state_objects.txt)."
               : "Development: could not hook CreateStateObject.");
  }
}

void OnInitSwapchain(swapchain* sc, bool) {
  device* const dev = sc->get_device();
  if (dev == nullptr || dev->get_api() != device_api::d3d12 || g_nvidia_started.exchange(true)) return;
  if (g_device == nullptr) g_device = dev;
  g_nvidia_start_ms = GetTickCount64();
  g_nvidia_thread = std::thread(StartNvidia, reinterpret_cast<ID3D12Device*>(dev->get_native()));
}

std::string DlssStatus() {
  if (!g_nvidia_started) return "waiting for the game's swap chain";
  if (!g_nvidia_ready) return "starting NVIDIA's libraries";
  std::lock_guard lock(g_dlss_mutex);
  return g_dlss.status();
}

void OnDestroyDevice(device* dev) {
  if (dev != g_device) return;
  p3rdlss::rtcapture::Uninstall();
  // NGX starts within a second or two; ReShade may unload the add-on right after this.
  if (g_nvidia_thread.joinable()) g_nvidia_thread.join();
  if (int32_t* const samples = g_taa_samples.exchange(nullptr)) samples[1] = samples[0];
  if (int32_t* const upsampling = g_taa_upsampling.exchange(nullptr)) {
    upsampling[0] = g_upsampling_game[0];
    upsampling[1] = g_upsampling_game[1];
  }
  g_max_fps.Restore();
  g_sync_interval.Restore();
  g_screen_percentage.Restore();
  g_ao_levels.Restore();
  for (auto& v : g_rt_vars) v.Restore();
  g_ao_materials.Restore();
  for (auto& v : g_denoisers) v.Restore();
  g_gi_percent.Restore();
  for (auto& v : g_gi_quality) v.Restore();
  if (g_reflex_ready.exchange(false)) g_reflex.Configure(false, 0);
  if (float* const bias = g_mip_bias_offset.exchange(nullptr)) {
    bias[0] = g_mip_bias_game[0];
    bias[1] = g_mip_bias_game[1];
  }
  std::lock_guard lock(g_dlss_mutex);
  for (const Retired& r : g_retired) {
    if (r.view != 0) dev->destroy_resource_view(r.view);
    if (r.res != 0) dev->destroy_resource(r.res);
  }
  g_retired.clear();
  Retire(&g_motion, &g_motion_uav);
  Retire(&g_exposure, &g_exposure_uav);
  for (int i = 0; i < 3; ++i) Retire(&g_rr_guides[i], &g_rr_guide_uavs[i]);
  if (g_rr_pipeline != 0) dev->destroy_pipeline(g_rr_pipeline);
  if (g_rr_layout != 0) dev->destroy_pipeline_layout(g_rr_layout);
  g_rr_pipeline = {0};
  g_rr_layout = {0};
  Retire(&g_pt_texture, &g_pt_uav);
  if (g_pt_pipeline != 0) dev->destroy_pipeline(g_pt_pipeline);
  if (g_pt_layout != 0) dev->destroy_pipeline_layout(g_pt_layout);
  g_pt_pipeline = {0};
  g_pt_layout = {0};
  for (int i = 0; i < kPt1Outputs; ++i) Retire(&g_pt1_out[i], &g_pt1_uav[i]);
  for (resource* buffer : {&g_pt1_sbt, &g_pt1_cb})
    if (*buffer != 0) {
      dev->destroy_resource(*buffer);
      *buffer = {0};
    }
  for (void* old : g_pt1_old) p3rdlss::rtcapture::Release(old);
  g_pt1_old.clear();
  p3rdlss::rtcapture::Release(g_pt1_pipeline);
  g_pt1_pipeline = nullptr;
  g_pt1_from = 0;
  for (const Retired& r : g_retired) {
    if (r.view != 0) dev->destroy_resource_view(r.view);
    if (r.res != 0) dev->destroy_resource(r.res);
  }
  g_retired.clear();
  {
    std::lock_guard noise_lock(g_noise_mutex);
    if (g_noise_upload != 0) dev->destroy_resource(g_noise_upload);
    g_noise_upload = {0};
    g_noise = {0};
    g_noise_known = false;
    g_noise_texture = 0;
    g_noise_saved = false;
    g_noise_active = false;
  }
  if (g_mv_pipeline != 0) dev->destroy_pipeline(g_mv_pipeline);
  if (g_mv_layout != 0) dev->destroy_pipeline_layout(g_mv_layout);
  g_mv_pipeline = {0};
  g_mv_layout = {0};
  {
    std::lock_guard aofix_lock(g_aofix_mutex);
    if (g_aofix_pipeline != 0) dev->destroy_pipeline(g_aofix_pipeline);
    if (g_aofix_layout != 0) dev->destroy_pipeline_layout(g_aofix_layout);
    g_aofix_pipeline = {0};
    g_aofix_layout = {0};
  }
  {
    std::lock_guard backup_lock(g_ao_backup_mutex);
    for (AoBackupTexture& b : g_ao_backups) {
      if (b.res != 0) dev->destroy_resource(b.res);
      b = AoBackupTexture();
    }
    for (PendingRestore& r : g_ao_pending) r = PendingRestore();
    g_ao_restore = 0;
  }
  {
    std::lock_guard view_lock(g_view_mutex);
    for (const auto& [res, view] : g_views) dev->destroy_resource_view(view);
    g_views.clear();
    for (const auto& [res, view] : g_uavs) dev->destroy_resource_view(view);
    g_uavs.clear();
  }
  if (g_nvidia_ready) g_dlss.Shutdown();
  g_nvidia_ready = false;
  g_nvidia_started = false;
  g_dlss_available = false;
  g_rr_available = false;
  g_rr_last_frame = 0;
  g_requested_scale = 0.0f;
  p3rdlss::hdr::Stop();
  g_device = nullptr;
}

bool KeyPressed(int vk) {
  static bool was_down[256] = {};
  if (vk <= 0 || vk >= 256) return false;
  const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
  const bool pressed = down && !was_down[vk];
  was_down[vk] = down;
  return pressed;
}

// The engine's settings DLSS wants while it runs, the game's otherwise.
// Predict the main view before applying engine settings. A separate resource-size check
// in each pass also protects the few frames while UE is changing resolution.
bool MaterialsAvailable() {
  const bool scaling = g_config.enabled && g_dlss_available && g_config.upsampling_path &&
                       g_taa_upsampling.load() && g_screen_percentage.values.load() && RenderScale() < 0.999f;
  return p3rdlss::hdr::CanUse(p3rdlss::hdr::Current(), !scaling);
}

void ApplyEngineVariables() {
  const bool materials = MaterialsAvailable();
  g_ao_levels.Apply(g_dev_no_ssao.load(), 0);
  for (int i = 0; i < kRtCount; ++i) {
    int mode = g_rt_modes[i];  // development: the overlay's or dev\rt.txt's switch, -1 for none
    if (mode < 0 && i == kRtShadows && g_config.rt_shadows) mode = 1;
    if (i == kRtAo) {
      if (mode < 0 && g_config.rt_ao && materials) mode = 1;
      if (mode == 1 && (!g_ao_materials.values.load() || !g_rt_vars[i].values.load())) mode = -1;
      const int force = g_config.dev_dumps ? g_dev_ao_materials.load() : -1;
      const int target = force < 0 ? 1 : force;
      if (mode == 1 && (!g_ao_materials.overriding || g_ao_materials.Value() != target))
        Log(reshade::log::level::info, target ? "Using material-aware ray-traced AO."
                                            : "Development: forcing opaque AO hits.");
      if (mode == 1) g_ao_materials.Apply(true, target);
    }
    if (mode < 0 && i == kRtGi && g_config.rt_gi) mode = 2;  // final gather
    if (mode < 0 && i == kRtTranslucency && g_config.rt_translucency) mode = 1;
    static bool overridden[kRtCount] = {};
    if ((mode >= 0) != overridden[i] && g_rt_vars[i].values.load() != nullptr) {
      overridden[i] = mode >= 0;
      char text[120];
      std::snprintf(text, sizeof(text), overridden[i] ? "%ls held at %d." : "%ls back to the game's.",
                    kRtVariables[i], mode);
      Log(reshade::log::level::info, text);
    }
    if (g_rt_vars[i].Apply(mode >= 0, mode)) {
      char text[120];
      std::snprintf(text, sizeof(text), "The game set %ls to %d.", kRtVariables[i], g_rt_vars[i].Game());
      Log(reshade::log::level::info, text);
    }
    if (i == kRtAo && mode != 1) {
      const bool restored = g_ao_materials.overriding;
      g_ao_materials.Apply(false, 0);
      if (restored)
        Log(reshade::log::level::info, "Restored the game's AO material setting to " +
                                          std::to_string(g_ao_materials.Value()) + ".");
    }
  }
  // Unreal's denoisers: off while Ray Reconstruction runs, as it takes the ray traced signal as it is. It runs: DLSS and
  // the setting are on and it ran within the last kRrGrace frames, so the setting off or F9 give the game its
  // denoisers back at once, while menus and loading screens, which skip DLSS for a frame or a few at a time, do not
  // flip them back and forth (2026-11-07: six times in six seconds on the way to the title screen). Development:
  // dev\rt.txt or the overlay's switches.
  constexpr uint64_t kRrGrace = 30;
  const uint64_t rr_frame = g_rr_last_frame.load();
  const bool rr_running = materials && g_config.enabled && g_config.ray_reconstruction && rr_frame != 0 &&
                          rr_frame + kRrGrace >= g_frame.load();
  for (int i = 0; i < kDenoiserCount; ++i) {
    int mode = g_denoiser_modes[i];
    if (mode < 0 && rr_running && i < kRrDenoisers) mode = 0;
    static bool overridden[kDenoiserCount] = {};
    if ((mode >= 0) != overridden[i] && g_denoisers[i].values.load() != nullptr) {
      overridden[i] = mode >= 0;
      char text[120];
      std::snprintf(text, sizeof(text), overridden[i] ? "%ls held at %d." : "%ls back to the game's.",
                    kDenoiserVariables[i], mode);
      Log(reshade::log::level::info, text);
    }
    g_denoisers[i].Apply(mode >= 0, mode);
  }
  {
    const float pct = g_gi_percent_mode.load();
    static bool overridden = false;
    if ((pct > 0.0f) != overridden && g_gi_percent.values.load() != nullptr) {
      overridden = pct > 0.0f;
      char text[120];
      std::snprintf(text, sizeof(text),
                    overridden ? "r.RayTracing.GlobalIllumination.ScreenPercentage held at %.0f."
                               : "r.RayTracing.GlobalIllumination.ScreenPercentage back to the game's.",
                    pct);
      Log(reshade::log::level::info, text);
    }
    g_gi_percent.Apply(pct > 0.0f, pct);
  }
  for (int i = 0; i < kGiQualityCount; ++i) {  // development: dev\rt.txt
    const int mode = g_gi_quality_modes[i];
    static bool overridden[kGiQualityCount] = {};
    if ((mode >= 0) != overridden[i] && g_gi_quality[i].values.load() != nullptr) {
      overridden[i] = mode >= 0;
      char text[120];
      std::snprintf(text, sizeof(text), overridden[i] ? "%ls held at %d." : "%ls back to the game's.",
                    kGiQualityVariables[i], mode);
      Log(reshade::log::level::info, text);
    }
    g_gi_quality[i].Apply(mode >= 0, mode);
  }
  const bool dlss = g_config.enabled && g_dlss_available;
  // The jitter phases. The game's own changes of the variable land in [0] first, so [0] keeps its value; the jitter
  // reads [1]. Below 100% the upsampling path multiplies them by 1 / scale^2, and this game keeps the sample index in
  // a signed byte (movsx from the view state, docs/recon.md): above 128 phases it turns negative, Halton gives 0 and
  // the jitter sits at the pixel's corner (-0.5, -0.5) for 127 frames of every 256 (seen at Ultra Performance:
  // 16 x 9 = 143 phases after the engine's rounding; the image comes and goes). So the product stays at 127 or less
  // (Ultra Performance 14 x 9 = 125, above NVIDIA's 72).
  if (int32_t* const samples = g_taa_samples.load()) {
    int32_t want = dlss && g_config.jitter_phases > 0 ? g_config.jitter_phases : samples[0];
    // Ray Reconstruction wants at least 32 positions (its integration guide); the cap below still applies.
    if (dlss && materials && g_config.ray_reconstruction && g_rr_available && want < 32) want = 32;
    const float render_scale = RenderScale();
    if (dlss && g_config.upsampling_path && g_taa_upsampling.load() != nullptr && render_scale < 1.0f)
      want = (std::min)(want, (std::max)(1, static_cast<int32_t>(127.0f * render_scale * render_scale)));
    if (samples[1] != want) samples[1] = want;
  }
  // The temporal upsampling path and its uniform Halton jitter. Both copies are set, as which thread reads the
  // variable is not known; a switch changes the jitter sequence, so DLSS starts its history over.
  if (int32_t* const upsampling = g_taa_upsampling.load()) {
    const bool ours = dlss && g_config.upsampling_path;
    bool changed = false;
    for (int i = 0; i < 2; ++i) {
      const int32_t want = ours ? 1 : g_upsampling_game[i];
      if (upsampling[i] != want) {
        upsampling[i] = want;
        changed = true;
      }
    }
    if (changed) g_reset = true;
  }
  // The texture mip bias, which the engine applies on the upsampling path only.
  if (float* const bias = g_mip_bias_offset.load()) {
    const bool ours = dlss && g_config.upsampling_path && g_taa_upsampling.load() != nullptr;
    for (int i = 0; i < 2; ++i) {
      const float want = ours ? g_config.mip_bias : g_mip_bias_game[i];
      if (bias[i] != want) bias[i] = want;
    }
  }
  // Reflex and the frame rate cap, whether DLSS runs or not. With a cap the game presents on every refresh instead of
  // every other one, and Reflex's sleep holds the cap (the engine's t.MaxFPS stays off then, so that only one limiter
  // waits); without Reflex t.MaxFPS does.
  const float cap = g_config.frame_rate_cap;
  const bool capping = cap > 0.0f;
  const bool reflex_on = g_config.reflex && g_reflex_ready;
  const bool reflex_caps = capping && reflex_on;
  const bool sync_ours = capping && (g_sync_interval.game[0] > 1 || g_sync_interval.game[1] > 1);
  if (g_sync_interval.Apply(sync_ours, 1))
    Log(reshade::log::level::info, "The game set rhi.SyncInterval to " + std::to_string(g_sync_interval.game[0]) + ".");
  if (g_max_fps.Apply(capping, reflex_caps ? 0.0f : cap))
    Log(reshade::log::level::info,
        "The game set t.MaxFPS to " + std::to_string(static_cast<int>(g_max_fps.game[0])) + ".");
  if (g_reflex_ready) g_reflex.Configure(reflex_on, reflex_caps ? static_cast<uint32_t>(1e6f / cap) : 0u);
  // The quality mode's render scale (r.ScreenPercentage), on the upsampling path only: the other path cannot upscale.
  const float render_scale = RenderScale();
  const bool scaling = dlss && g_config.upsampling_path && g_taa_upsampling.load() != nullptr && render_scale < 1.0f;
  const float requested = dlss && g_screen_percentage.values.load() ? (scaling ? render_scale : 1.0f) : 0.0f;
  if (requested != g_requested_scale.load()) {
    g_scale_change_frame = g_frame.load();
    g_requested_scale = requested;
  }
  if (g_screen_percentage.Apply(scaling, render_scale * 100.0f))
    Log(reshade::log::level::info,
        "The game set r.ScreenPercentage to " + std::to_string(static_cast<int>(g_screen_percentage.game[0])) + ".");
}

void OnPresent(command_queue* queue, swapchain*, const rect*, const rect*, uint32_t, const rect*) {
  const uint64_t frame = ++g_frame;
  static bool nvidia_late = false;
  if (!nvidia_late && !g_nvidia_ready && g_nvidia_start_ms != 0 && GetTickCount64() > g_nvidia_start_ms + 20000) {
    nvidia_late = true;
    Log(reshade::log::level::warning, "NGX has not finished starting after 20 s; the game's TAA runs until it does.");
  }
  static LARGE_INTEGER frequency = {}, last = {};
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
  if (last.QuadPart != 0)
    g_frame_time_ms = static_cast<float>(1000.0 * (now.QuadPart - last.QuadPart) / frequency.QuadPart);
  last = now;

  // Not with Alt, Ctrl or Shift held: Alt+F9 is the NVIDIA App's record shortcut.
  const bool modifier =
      ((GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
#ifdef P3R_DEVELOPER
  // Test the ordinary overlay settings without enabling the instrumentation that changes descriptor heaps.
  // These are temporary in-memory overrides. Release builds have no diagnostic keys.
  if (!modifier) {
    int pressed = 0;
    for (int key = VK_F16; key <= VK_F23; ++key)
      if (KeyPressed(key)) pressed = key;
    if (pressed) {
      if (pressed == VK_F16) g_config.mode = 1;
      if (pressed == VK_F17) g_config.mode = 3;
      if (pressed == VK_F18) g_config.mode = 0;
      if (pressed == VK_F19) g_config.rt_ao = !g_config.rt_ao;
      if (pressed == VK_F20) g_config.rt_shadows = !g_config.rt_shadows;
      if (pressed == VK_F21) g_config.ray_reconstruction = !g_config.ray_reconstruction;
      // Forward and reverse order, with neither DevDumps nor a write to the user's INI.
      if (pressed == VK_F22 || pressed == VK_F23) {
        const int step = pressed == VK_F22 ? 1 : -1;
        if (g_config.ray_reconstruction) {
          const int index = dlss_models::RrIndex(g_config.rr_preset);
          constexpr int count = dlss_models::kRrCount;
          g_config.rr_preset = dlss_models::kRrChoices[(index + step + count) % count];
        } else {
          const int index = dlss_models::SrIndex(g_config.preset);
          constexpr int count = dlss_models::kSrCount;
          g_config.preset = dlss_models::kSrChoices[(index + step + count) % count];
        }
      }
      char text[180];
      std::snprintf(text, sizeof(text),
                    "Lighting check: mode %d, shadows %d, AO %d, RR %d. Prior frame: %u ray dispatches, "
                    "%llu corrected, %llu missed restores, %llu failed evaluations.",
                    g_config.mode, int(g_config.rt_shadows.load()), int(g_config.rt_ao.load()),
                    int(g_config.ray_reconstruction.load()), g_rt_rays_last.load(),
                    static_cast<unsigned long long>(g_ao_fixes.load()),
                    static_cast<unsigned long long>(g_ao_restore_missed.load()),
                    static_cast<unsigned long long>(g_failures.load()));
      Log(reshade::log::level::info, text);
    }
  }
#endif
  if (KeyPressed(g_config.toggle_key) && !modifier) {
    SetDlssEnabled(!g_config.enabled);
    SaveConfig();
    Log(reshade::log::level::info, g_config.enabled ? "DLSS on." : "DLSS off (game TAA).");
  }
  ApplyEngineVariables();
  g_rt_rays_last = g_rt_rays_now.exchange(0);
  g_rt_builds_last = g_rt_builds_now.exchange(0);
  g_rt_top_last = g_rt_top_now.exchange(0);

  if (g_recreate.load() && g_nvidia_ready) {
    queue->wait_idle();
    std::lock_guard lock(g_dlss_mutex);
    g_dlss.ReleaseFeature();
    g_recreate = false;
  }
  SsaoNoisePresent(queue, frame);
  if (g_config.dev_dumps) DevDumpPresent(queue, frame);
  if (g_device != nullptr) {
    std::lock_guard lock(g_dlss_mutex);
    for (auto it = g_retired.begin(); it != g_retired.end();) {
      if (frame > it->frame + 8) {
        if (it->view != 0) g_device->destroy_resource_view(it->view);
        if (it->res != 0) g_device->destroy_resource(it->res);
        it = g_retired.erase(it);
      } else {
        ++it;
      }
    }
  }
}

// --- Overlay (ReShade's Add-ons tab) ---------------------------------------------------------------------------

void OnOverlay(effect_runtime*) {
  bool enabled = g_config.enabled;
  if (ImGui::Checkbox("Use DLSS instead of the game's TAA", &enabled)) {
    SetDlssEnabled(enabled);
    SaveConfig();
  }
  const std::string toggle = "Toggle in game with " + KeyName(g_config.toggle_key) +
                             " (ToggleKey in Persona3ReloadDLSS.ini). Off renders at the game's own resolution.";
  ImGui::SetItemTooltip("%s", toggle.c_str());

  const char* mode_names[kModeCount];
  for (int i = 0; i < kModeCount; ++i) mode_names[i] = kModes[i].name;
  ImGui::BeginDisabled(!g_config.upsampling_path || g_config.render_scale > 0.0f);
  if (ImGui::Combo("Mode", &g_config.mode, mode_names, kModeCount)) SaveConfig();
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("The resolution the game renders at while DLSS runs; DLSS turns it into the output "
                        "resolution. DLAA renders at full resolution for the best image; the others trade image "
                        "quality for frame rate. Needs the Halton jitter path below; RenderScale in the ini "
                        "overrides it.");

  const bool materials = MaterialsAvailable();
  if (!materials && (g_config.ray_reconstruction || g_config.rt_ao)) {
    ImGui::TextWrapped("RenoDX UE Extended material access is unavailable. Using the game's AO and denoisers. "
                       "Ray Reconstruction is paused. Your choices are retained.");
    if (p3rdlss::hdr::Current() == p3rdlss::hdr::Mode::Unknown)
      ImGui::TextWrapped("Enable DLSS Quality or another upscaling mode to use these effects.");
  }
  const bool rr_chosen = materials && g_config.ray_reconstruction && g_rr_available;
  int sr_index = dlss_models::SrIndex(g_config.preset);
  ImGui::BeginDisabled(rr_chosen);
  if (ImGui::Combo("Super Resolution preset", &sr_index, dlss_models::kSrNames, dlss_models::kSrCount)) {
    g_config.preset = dlss_models::kSrChoices[sr_index];
    g_recreate = true;
    SaveConfig();
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("%s", dlss_models::kSrHelp);

  if (ImGui::SliderInt("Jitter phases", &g_config.jitter_phases, 0, 32)) g_reset = true;
  if (ImGui::IsItemDeactivatedAfterEdit()) SaveConfig();
  ImGui::SetItemTooltip("While DLSS runs, the camera jitter cycles through this many sub-pixel positions "
                        "(r.TemporalAASamples). The game uses 2, which leaves DLSS too little to work with; NVIDIA "
                        "asks for at least 8. 0 keeps the game's.\nBelow 100%% the engine multiplies them by "
                        "1 / scale^2, and this game's jitter breaks above 128 phases, so Ultra Performance gets at "
                        "most 14 (x 9).");
  if (ImGui::Checkbox("Halton jitter (the engine's upsampling path)", &g_config.upsampling_path)) SaveConfig();
  ImGui::SetItemTooltip("While DLSS runs, the engine renders through its temporal upsampling path at 100%% "
                        "(r.TemporalAA.Upsampling 1): the camera jitter covers the whole pixel in a Halton sequence, "
                        "the pattern NVIDIA trains DLSS on. The game's own TAA path bends it into a disc that never "
                        "samples the pixel's corners. This path also applies the texture mip bias below.");
  ImGui::BeginDisabled(!g_config.upsampling_path);
  ImGui::SliderFloat("Texture mip bias", &g_config.mip_bias, -2.0f, 0.0f, "%.1f");
  if (ImGui::IsItemDeactivatedAfterEdit()) SaveConfig();
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("Sharper (more negative) or softer texture sampling while DLSS runs on the upsampling path "
                        "(r.ViewTextureMipBias.Offset). NVIDIA recommends -1.0 for DLAA. If fine, high-contrast "
                        "textures shimmer or show moire in motion, move it toward 0. The game's own TAA path uses 0.");
  if (ImGui::Checkbox("Game exposure", &g_config.game_exposure)) SaveConfig();
  ImGui::SetItemTooltip("Give DLSS the game's eye adaptation exposure. Off lets DLSS estimate one. Super resolution "
                        "only: Ray Reconstruction takes no exposure.");
  bool blue_noise = g_config.ssao_blue_noise;
  if (ImGui::Checkbox("Blue-noise SSAO", &blue_noise)) {
    g_config.ssao_blue_noise = blue_noise;
    SaveConfig();
  }
  ImGui::SetItemTooltip("The game's ambient occlusion rotates its samples by a 4x4 tile of noise that steps with the "
                        "camera jitter, so DLSS keeps it as a fine lattice on skin and in corners. On: while DLSS "
                        "runs, that noise is spatiotemporal blue noise, new every frame and without a tile.");
  bool rt_shadows = g_config.rt_shadows;
  ImGui::BeginDisabled(g_rt_vars[kRtShadows].values.load() == nullptr);
  if (ImGui::Checkbox("Ray-traced shadows", &rt_shadows)) {
    g_config.rt_shadows = rt_shadows;
    SaveConfig();
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("Shadows from the game's own ray tracing instead of its shadow maps: sharper, more defined "
                        "shadows, the characters' most of all. The game keeps its ray tracing on but these shadows "
                        "off. Costs about 1.5 ms a frame in Paulownia Mall at Performance on an RTX 5070 Ti, more "
                        "at higher render scales. Needs a ray tracing (RTX) card; works with or without DLSS.");
  bool rt_ao = g_config.rt_ao;
  ImGui::BeginDisabled(!g_rt_vars[kRtAo].values.load() || !g_ao_materials.values.load());
  if (ImGui::Checkbox("Ray-traced AO", &rt_ao)) {
    g_config.rt_ao = rt_ao;
    SaveConfig();
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("The game's ray-traced ambient occlusion checks material visibility, so hidden layers "
                        "on toon models do not block the light. The share below keeps the shading within the "
                        "range expected by the character pass.");
  if (!g_ao_materials.values.load())
    ImGui::TextWrapped("Material-aware ray tracing is unavailable. The game controls AO.");
  float characters = g_config.rt_ao_characters;
  ImGui::BeginDisabled(!g_config.rt_ao || !g_rt_vars[kRtAo].values.load() || !g_ao_materials.values.load());
  if (ImGui::SliderFloat("Characters' share of it", &characters, 0.0f, 0.5f, "%.2f")) {
    g_config.rt_ao_characters = characters;
    SaveConfig();
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("How much of the ray traced occlusion the characters (and other movable objects) keep: 0 "
                        "none, 0.35 about SSAO's strength on them, 0.5 at most (the toon shading's limit).");
  // Only the two verified lighting controls are exposed in normal play.
  if (g_config.dev_dumps) {
    bool rt_gi = g_config.rt_gi;
    ImGui::BeginDisabled(g_rt_vars[kRtGi].values.load() == nullptr);
    if (ImGui::Checkbox("Ray-traced GI", &rt_gi)) {
      g_config.rt_gi = rt_gi;
      SaveConfig();
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Global illumination from the game's own ray tracing (final gather): light bouncing off "
                          "lit surfaces onto what faces away from the lights, such as a lit sign onto the pillar beside "
                          "it. Subtle in brightly lit places. Costs about 2.2 ms a frame in Paulownia Mall at "
                          "Performance on an RTX 5070 Ti. Needs a ray tracing (RTX) card.");
    bool rt_translucency = g_config.rt_translucency;
    ImGui::BeginDisabled(g_rt_vars[kRtTranslucency].values.load() == nullptr);
    if (ImGui::Checkbox("Ray-traced translucency", &rt_translucency)) {
      g_config.rt_translucency = rt_translucency;
      SaveConfig();
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Glass and other see-through surfaces from the game's own ray tracing, with ray traced "
                          "reflections and refraction, instead of its rasterized translucency. Costs about 0.6 ms a "
                          "frame in Paulownia Mall at Performance on an RTX 5070 Ti. Needs a ray tracing (RTX) card.");
  }
  bool rr = g_config.ray_reconstruction;
  ImGui::BeginDisabled(g_nvidia_ready && !g_rr_available);
  if (ImGui::Checkbox("DLSS Ray Reconstruction", &rr)) {
    g_config.ray_reconstruction = rr;
    g_rr_from_ini = rr;
    SaveConfig();
    Log(reshade::log::level::info, rr ? "Ray Reconstruction on." : "Ray Reconstruction off (super resolution).");
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("Replaces DLSS Super Resolution with Ray Reconstruction. It denoises shadows, AO and the "
                        "game's existing reflections. Can reduce shimmering on leaves and floor tiles. Flat textures "
                        "can look softer. Requires DLSS and nvngx_dlssd.dll in the Persona3ReloadDLSS folder.");
  ImGui::BeginDisabled(!rr);
  int rr_index = dlss_models::RrIndex(g_config.rr_preset);
  if (ImGui::Combo("Ray Reconstruction preset", &rr_index, dlss_models::kRrNames, dlss_models::kRrCount)) {
    g_config.rr_preset = dlss_models::kRrChoices[rr_index];
    if (rr_chosen) g_recreate = true;
    SaveConfig();
  }
  ImGui::SetItemTooltip("%s", dlss_models::kRrHelp);
  ImGui::EndDisabled();

  ImGui::Separator();
  if (ImGui::Checkbox("NVIDIA Reflex low latency", &g_config.reflex)) SaveConfig();
  ImGui::SetItemTooltip("When the GPU is the limit, the game's CPU side runs ahead and queues finished frames, each "
                        "adding a frame of input latency. Reflex holds the CPU back so every frame starts just in "
                        "time. Injected at the present, as the game has no Reflex of its own.");
  float cap = g_config.frame_rate_cap;
  if (ImGui::InputFloat("Frame rate cap", &cap, 1.0f, 10.0f, "%.0f")) {
    g_config.frame_rate_cap = cap <= 0.0f ? 0.0f : std::clamp(cap, 30.0f, 1000.0f);
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) SaveConfig();
  ImGui::SetItemTooltip("0 keeps the game's limit (its frame rate option). With a cap the game presents on every "
                        "refresh instead of every other one, and Reflex's sleep holds the cap (the engine's t.MaxFPS "
                        "without Reflex). With a variable refresh rate display, a few frames under its refresh rate, "
                        "for example 237 at 240 Hz.");

  ImGui::Separator();
  ImGui::TextWrapped("DLSS: %s", DlssStatus().c_str());
  {
    std::lock_guard lock(g_info_mutex);
    ImGui::TextWrapped("%s", g_taa_info.c_str());
  }
  if (g_nvidia_ready) {
    if (const int32_t* const samples = g_taa_samples.load()) {
      // Below 100% the upsampling path multiplies the phases by 1 / scale^2 (in float, truncated), as the engine does.
      const uint32_t render_width = g_render_width.load(), out_width = g_out_width.load();
      const int32_t* const upsampling = g_taa_upsampling.load();
      if (upsampling != nullptr && upsampling[1] != 0 && render_width != 0 && render_width < out_width) {
        const float fraction = static_cast<float>(render_width) / static_cast<float>(out_width);
        ImGui::Text("Camera jitter: %d phases, %d at this render scale (the game asks for %d)", samples[1],
                    static_cast<int>(static_cast<float>(samples[1]) / (fraction * fraction)), samples[0]);
      } else {
        ImGui::Text("Camera jitter: %d phases (the game asks for %d)", samples[1], samples[0]);
      }
    } else
      ImGui::TextWrapped("Camera jitter: the game's (r.TemporalAASamples not found: %s)", g_jitter_detail.c_str());
    if (const int32_t* const upsampling = g_taa_upsampling.load())
      ImGui::Text("Temporal upsampling path: %s", upsampling[1] != 0 ? "on" : "off");
    else
      ImGui::TextWrapped("Temporal upsampling path: not available (r.TemporalAA.Upsampling not found: %s)",
                         g_upsampling_detail.c_str());
    if (const float* const bias = g_mip_bias_offset.load())
      ImGui::Text("Texture mip bias on that path: %.2f (the engine's default %.2f)", bias[1], g_mip_bias_game[1]);
    else
      ImGui::TextWrapped("Texture mip bias: the engine's (r.ViewTextureMipBias.Offset not found: %s)",
                         g_mip_bias_detail.c_str());
    const int permutation = g_last_permutation.load();
    if (permutation != kNotTaa)
      ImGui::Text("DLSS last replaced the TAA pass of %s.", kTaaPermutations[permutation].name);
    ImGui::TextWrapped("Reflex: %s", g_reflex_ready ? g_reflex.SleepStatus().c_str() : g_reflex.status().c_str());
    if (const float* const percent = g_screen_percentage.values.load())
      ImGui::Text("Render scale: %.1f%% (the game's %.0f%%)", percent[0], g_screen_percentage.game[0]);
    else
      ImGui::TextWrapped("Render scale: the game's (r.ScreenPercentage not found: %s)",
                         g_screen_percentage.detail.c_str());
    const float* const max_fps = g_max_fps.values.load();
    const int32_t* const sync = g_sync_interval.values.load();
    if (max_fps != nullptr && sync != nullptr)
      ImGui::Text("Frame rate limit: t.MaxFPS %.0f, sync interval %d (the game's: %.0f and %d)", max_fps[0], sync[1],
                  g_max_fps.game[0], g_sync_interval.game[1]);
    else
      ImGui::TextWrapped("Frame rate limit: the game's (t.MaxFPS %s, rhi.SyncInterval %s)", g_max_fps.detail.c_str(),
                         g_sync_interval.detail.c_str());
  }
  const uint64_t last = g_last_dlss_frame.load();
  if (g_dlss_frames.load() != 0 && last + 2 >= g_frame.load())
    ImGui::Text("Running: %ux%u to %ux%u, jitter %+.2f %+.2f px", g_render_width.load(), g_render_height.load(),
                g_out_width.load(), g_out_height.load(), g_last_jitter_x.load(), g_last_jitter_y.load());
  else if (g_config.enabled)
    ImGui::TextUnformatted("Not running this frame (the game's TAA runs).");
  if (g_failures.load() != 0) ImGui::Text("Failed evaluations: %llu", static_cast<unsigned long long>(g_failures.load()));
  if (g_config.ssao_blue_noise) {
    if (g_noise_active && g_ao_seen_frame.load() + 2 >= g_frame.load()) {
      ImGui::Text("Blue-noise SSAO: frame %llu of %u%s", static_cast<unsigned long long>(g_noise_written.load() % kNoiseFrames),
                  kNoiseFrames, g_ao_zeroed ? "" : " (with the game's offset: not found)");
    } else {
      std::lock_guard lock(g_noise_mutex);
      ImGui::TextWrapped("%s", g_noise_status.c_str());
    }
  }
  if (g_config.rt_shadows) {
    if (g_rt_vars[kRtShadows].values.load() != nullptr)
      ImGui::Text("Ray-traced shadows: r.RayTracing.Shadows %d (the game's %d), last frame %u total ray dispatches",
                  g_rt_vars[kRtShadows].Value(), g_rt_vars[kRtShadows].Game(), g_rt_rays_last.load());
    else
      ImGui::TextWrapped("Ray-traced shadows: r.RayTracing.Shadows not found (%s)",
                         g_rt_vars[kRtShadows].detail.c_str());
  }
  if (g_config.rt_ao || g_aofix_ran) {
    if (g_rt_vars[kRtAo].values.load() != nullptr)
      ImGui::Text("Ray-traced AO: r.RayTracing.AmbientOcclusion %d (the game's %d), %s", g_rt_vars[kRtAo].Value(),
                  g_rt_vars[kRtAo].Game(), g_aofix_ran ? "corrected for the characters" : "not drawn this frame");
    else
      ImGui::TextWrapped("Ray-traced AO: r.RayTracing.AmbientOcclusion not found (%s)", g_rt_vars[kRtAo].detail.c_str());
    if (g_ao_materials.values.load())
      ImGui::Text("AO material checks %d (game %d)", g_ao_materials.Value(), g_ao_materials.Game());
    ImGui::Text("Its original back after the character pass %llu times, at the TAA %llu, missed %llu",
                static_cast<unsigned long long>(g_ao_restored_after.load()),
                static_cast<unsigned long long>(g_ao_restored_at_taa.load()),
                static_cast<unsigned long long>(g_ao_restore_missed.load()));
  }
  if (g_config.rt_gi && g_rt_vars[kRtGi].values.load() != nullptr)
    ImGui::Text("Ray-traced GI: r.RayTracing.GlobalIllumination %d (the game's %d; 2 is final gather)",
                g_rt_vars[kRtGi].Value(), g_rt_vars[kRtGi].Game());
  if (g_config.rt_translucency && g_rt_vars[kRtTranslucency].values.load() != nullptr)
    ImGui::Text("Ray-traced translucency: r.RayTracing.Translucency %d (the game's %d)",
                g_rt_vars[kRtTranslucency].Value(), g_rt_vars[kRtTranslucency].Game());
  if (g_config.ray_reconstruction) {
    const uint64_t rr_frame = g_rr_last_frame.load();
    if (g_nvidia_ready && !g_rr_available) {
      ImGui::TextWrapped("Ray Reconstruction: not available (it needs nvngx_dlssd.dll in the Persona3ReloadDLSS "
                         "folder, an RTX GPU and a recent driver); super resolution instead");
    } else if (!materials) {
      ImGui::TextUnformatted("Ray Reconstruction paused for HDR compatibility");
    } else if (rr_frame != 0 && rr_frame + 2 >= g_frame.load()) {
      static const char* const kNames[kRrDenoisers] = {"reflections", "AO", "shadows"};
      std::string denoisers;
      for (int i = 0; i < kRrDenoisers; ++i)
        denoisers += std::string(i ? ", " : "") + kNames[i] + " " +
                     (g_denoisers[i].values.load() == nullptr ? "not found"
                      : g_denoisers[i].Value() == 0           ? "off"
                                                              : "on");
      ImGui::TextWrapped("Ray Reconstruction: running; Unreal's denoisers: %s", denoisers.c_str());
    } else {
      ImGui::TextUnformatted("Ray Reconstruction: not running this frame");
    }
  }
  if (g_config.dev_dumps) {
    ImGui::Separator();
    bool no_ssao = g_dev_no_ssao.load();
    if (ImGui::Checkbox("Development: SSAO off (r.AmbientOcclusionLevels 0)", &no_ssao)) {
      g_dev_no_ssao = no_ssao;
      Log(reshade::log::level::info, no_ssao ? "Development: SSAO off." : "Development: SSAO back to the game's.");
    }
    if (g_ao_levels.values.load() != nullptr)
      ImGui::Text("r.AmbientOcclusionLevels: the game's %d, now %d", g_ao_levels.game[1], g_ao_levels.values.load()[1]);
    else
      ImGui::TextWrapped("r.AmbientOcclusionLevels not found: %s", g_ao_levels.detail.c_str());
    ImGui::Separator();
    ImGui::TextUnformatted("Development: the game's ray tracing (not saved)");
    static const char* const kRtModes[] = {"The game's", "Off", "On", "On, final gather"};
    for (int i = 0; i < kRtCount; ++i) {
      int rt_index = g_rt_modes[i].load() + 1;
      ImGui::SetNextItemWidth(120.0f);
      if (ImGui::Combo(kRtLabels[i], &rt_index, kRtModes, i == kRtGi ? 4 : 3)) {
        g_rt_modes[i] = rt_index - 1;
        Log(reshade::log::level::info, std::string("Development: ") + kRtLabels[i] + " " + kRtModes[rt_index] + ".");
      }
      ImGui::SameLine();
      if (g_rt_vars[i].values.load() != nullptr)
        ImGui::Text("the game's %d, now %d (the game wrote it %llu times)", g_rt_vars[i].Game(), g_rt_vars[i].Value(),
                    static_cast<unsigned long long>(g_rt_vars[i].game_writes));
      else
        ImGui::TextWrapped("not found: %s", g_rt_vars[i].detail.c_str());
    }
    ImGui::Text("Last frame: %u ray dispatches (the last %ux%u), %u acceleration structure builds (%u top level)",
                g_rt_rays_last.load(), g_rt_ray_width.load(), g_rt_ray_height.load(), g_rt_builds_last.load(),
                g_rt_top_last.load());
    ImGui::TextUnformatted("Development: Unreal's denoisers (\"The game's\": off under Ray Reconstruction for the "
                           "first three)");
    static const char* const kDenoiserModes[] = {"The game's", "Off", "Default", "Screen space"};
    static const char* const kDenoiserLabels[kDenoiserCount] = {"Reflections denoiser", "AO denoiser",
                                                                "Shadow denoiser", "Diffuse indirect denoiser",
                                                                "RT GI denoiser"};
    for (int i = 0; i < kDenoiserCount; ++i) {
      int dn_index = g_denoiser_modes[i].load() + 1;
      ImGui::SetNextItemWidth(120.0f);
      if (ImGui::Combo(kDenoiserLabels[i], &dn_index, kDenoiserModes, 4)) {
        g_denoiser_modes[i] = dn_index - 1;
        Log(reshade::log::level::info,
            std::string("Development: ") + kDenoiserLabels[i] + " " + kDenoiserModes[dn_index] + ".");
      }
      ImGui::SameLine();
      if (g_denoisers[i].values.load() != nullptr)
        ImGui::Text("the game's %d, now %d", g_denoisers[i].Game(), g_denoisers[i].Value());
      else
        ImGui::TextWrapped("not found: %s", g_denoisers[i].detail.c_str());
    }
    bool aoc_on = g_aoc_on;
    if (ImGui::Checkbox("The add-on's AO composite (skips pixels, clamps)", &aoc_on)) {
      g_aoc_on = aoc_on;
      Log(reshade::log::level::info, aoc_on ? "Development: the add-on's AO composite."
                                            : "Development: the game's AO composite.");
    }
    if (g_aoc_count.load() == 0)
      ImGui::TextUnformatted("AO composite: the game has not made its pipeline yet");
    else if (g_aoc_frame.load() + 2 >= g_frame.load())
      ImGui::Text("AO composite: %s", g_aoc_replaced ? "the add-on's" : "the game's");
    else
      ImGui::TextUnformatted("AO composite: not drawn this frame");
    bool movable = g_aoc_flags.load() == 0x4000u;
    if (ImGui::Checkbox("Skip pixels without G-buffer flag 0x40 (the characters, other movable objects)", &movable)) {
      g_aoc_flags = movable ? 0x4000u : 0u;
      Log(reshade::log::level::info, movable ? "Development: the AO composite skips pixels without flag 0x40."
                                             : "Development: the AO composite tests no flags.");
    }
    bool fix = g_aofix_on;
    if (ImGui::Checkbox("Ray traced AO fix (the characters keep their share; off: the game's broken look)", &fix)) {
      g_aofix_on = fix;
      Log(reshade::log::level::info, fix ? "Development: the ray traced AO fix on." : "Development: the ray traced AO fix off.");
    }
    ImGui::Text("Ray traced AO fix: %s", g_aofix_ran ? "ran at the last composite" : "not running");
    ImGui::TextUnformatted("Skip shading models (0 unlit is always skipped):");
    uint32_t skip = g_aoc_skip;
    for (int id = 1; id < 16; ++id) {
      if (id != 1 && id != 9) ImGui::SameLine();
      bool on = ((skip >> id) & 1u) != 0;
      char label[16];
      std::snprintf(label, sizeof(label), "%d##aoc", id);
      if (ImGui::Checkbox(label, &on)) {
        skip = on ? (skip | (1u << id)) : (skip & ~(1u << id));
        g_aoc_skip = skip;
        char text[80];
        std::snprintf(text, sizeof(text), "Development: RT AO skips shading models 0x%04x.", skip);
        Log(reshade::log::level::info, text);
      }
    }
  }
  if (g_corner_jitter_frames.load() != 0)
    ImGui::TextWrapped("Jitter stuck at the pixel's corner in %llu frames (the engine's sample index wrapped: more "
                       "than 128 phases).",
                       static_cast<unsigned long long>(g_corner_jitter_frames.load()));
}

void Initialize(HMODULE module) {
  wchar_t path[MAX_PATH] = {};
  g_module = module;
  GetModuleFileNameW(module, path, MAX_PATH);
  g_addon_dir = fs::path(path).parent_path();
  g_data_dir = g_addon_dir / L"Persona3ReloadDLSS";
  g_ini_path = g_addon_dir / L"Persona3ReloadDLSS.ini";
  LoadConfig();
  g_diagnostics = g_config.log_taa_passes;
  if (g_diagnostics) Log(reshade::log::level::info, "Development: TAA-like passes are logged (LogTaaPasses).");
  if (g_config.dev_dumps) {
    g_dev_dir = g_data_dir / L"dev";
    std::error_code error;
    fs::create_directories(g_dev_dir / L"shaders", error);
    fs::create_directories(g_dev_dir / L"frames", error);
    Log(reshade::log::level::info, "Development: shaders go to Persona3ReloadDLSS\\dev\\shaders, and a file "
                                   "dev\\dump.txt dumps the next DLSS frames (DevDumps).");
  }
  if (g_config.render_scale > 0.0f) {
    char scale[128];
    std::snprintf(scale, sizeof(scale), "Development: render scale %.2f in place of the mode's (RenderScale).",
                  g_config.render_scale);
    Log(reshade::log::level::info, scale);
  }
  char text[256];
  std::snprintf(text, sizeof(text),
                "Loaded version " PROJECT_VERSION_STRING
                ". DLSS %s, %s; toggle key %s; %d jitter phases; upsampling path %s, mip bias %.2f; preset %d.",
                g_config.enabled ? "on" : "off", kModes[g_config.mode].name, KeyName(g_config.toggle_key).c_str(),
                g_config.jitter_phases, g_config.upsampling_path ? "on" : "off", g_config.mip_bias, g_config.preset.load());
  Log(reshade::log::level::info, text);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      if (!reshade::register_addon(module)) return FALSE;
      Initialize(module);
      p3rdlss::Descriptors::RegisterEvents();
      state_tracking::register_events();
      reshade::register_event<reshade::addon_event::init_device>(OnInitDevice);
      reshade::register_event<reshade::addon_event::destroy_device>(OnDestroyDevice);
      reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      reshade::register_event<reshade::addon_event::init_command_list>(OnInitCommandList);
      reshade::register_event<reshade::addon_event::destroy_command_list>(OnDestroyCommandList);
      reshade::register_event<reshade::addon_event::reset_command_list>(OnResetCommandList);
      reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
      reshade::register_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
      reshade::register_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
      reshade::register_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
      reshade::register_event<reshade::addon_event::dispatch>(OnDispatch);
      reshade::register_event<reshade::addon_event::draw>(OnDevDraw);
      reshade::register_event<reshade::addon_event::draw_indexed>(OnDevDrawIndexed);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::register_event<reshade::addon_event::barrier>(OnBarrier);
      reshade::register_event<reshade::addon_event::dispatch_rays>(OnDispatchRays);
      reshade::register_event<reshade::addon_event::build_acceleration_structure>(OnBuildAccelerationStructure);
      reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
      // Native render passes, where the AO fix may not dispatch (Unreal 4.27 does not seem to use them; AoFix checks).
      reshade::register_event<reshade::addon_event::begin_render_pass>(
          [](command_list* cmd_list, uint32_t, const render_pass_render_target_desc*,
             const render_pass_depth_stencil_desc*, render_pass_flags) {
            if (auto* const data = cmd_list->get_private_data<CmdData>()) data->in_render_pass = true;
            return false;
          });
      reshade::register_event<reshade::addon_event::end_render_pass>([](command_list* cmd_list) {
        if (auto* const data = cmd_list->get_private_data<CmdData>()) data->in_render_pass = false;
        return false;
      });
      reshade::register_event<reshade::addon_event::present>(OnPresent);
      // Reflex: the present markers after every other present callback, right before the swap chain presents; the
      // sleep right after it; the frame's first submission.
      reshade::register_event<reshade::addon_event::present>(
          [](command_queue*, swapchain*, const rect*, const rect*, uint32_t, const rect*) {
            if (g_reflex_ready) g_reflex.BeforePresent();
          });
      reshade::register_event<reshade::addon_event::finish_present>([](command_queue*, swapchain*) {
        if (g_reflex_ready) g_reflex.AfterPresent();
      });
      reshade::register_event<reshade::addon_event::execute_command_list>([](command_queue*, command_list*) {
        if (g_reflex_ready) g_reflex.OnSubmit();
      });
      reshade::register_overlay(nullptr, OnOverlay);
      break;
    case DLL_PROCESS_DETACH:
      p3rdlss::rtcapture::Uninstall();  // never leave the device's vtable pointing into an unloaded add-on
      // A device the game never released leaves the finished NVIDIA thread unjoined.
      if (g_nvidia_thread.joinable()) g_nvidia_thread.detach();
      reshade::unregister_addon(module);
      break;
  }
  return TRUE;
}
