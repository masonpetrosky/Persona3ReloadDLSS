// Path tracing, stage 0 (docs/pathtracing.md): records the sub-objects of every D3D12 state object the game creates,
// natively (ReShade's add-on API leaves out local root signatures and the game's combined ray tracing pipelines), and
// tests whether the game's shader identifiers hold in a pipeline of our own built from the same collections.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace p3rdlss::rtcapture {

// A shader-visible CBV/SRV/UAV heap of the game's (an ID3D12DescriptorHeap, the native one under ReShade's), created
// with `reserved` more descriptors than the game asked for: descriptors game_count to game_count + reserved - 1 are the
// add-on's (the material hit shaders index the game's heap, so our rays run with it bound).
struct GrownHeap {
  void* heap;
  uint32_t game_count;
  uint32_t reserved;
};
// The game's grown heaps so far (Install also hooks CreateDescriptorHeap).
std::vector<GrownHeap> GrownHeaps();
// The descriptor heaps (ID3D12DescriptorHeap*, in the order given, null when fewer) that `native_command_list` (an
// ID3D12GraphicsCommandList, the original under ReShade's) bound last with SetDescriptorHeaps; false when it bound none
// since Install (which also hooks SetDescriptorHeaps). Unreal binds a ray tracing shader table's own pair before each
// DispatchRays; its sampler heap shows in no descriptor table.
bool BoundHeaps(void* native_command_list, void* heaps[2]);

// Hooks CreateStateObject in the vtable of `native_device` (an ID3D12Device, the original under ReShade's), so every
// state object created from then on is recorded. `write` receives a text description of each (may be empty).
// Returns false when the device has no ID3D12Device5 or the vtable could not be patched.
bool Install(void* native_device, std::function<void(const std::string&)> write);
// Puts the vtable entry back. Call before the add-on unloads.
void Uninstall();
// Whether `state_object` (an ID3D12StateObject*) was recorded, and a one-line summary of it.
bool Known(void* state_object, std::string* summary);
// The identifier test for the ray tracing pipeline `game_pipeline`: rebuilds it from its recorded sub-objects
// (an exact copy), then again with `library` (a DXIL library of ours with one ray generation shader, `raygen`)
// added, and compares the shader identifiers of every export the game's pipeline has (hit groups, ray generation and
// miss shaders) between the game's pipeline and both copies. Returns a report.
std::string CompareIdentifiers(void* native_device, void* game_pipeline, const void* library, size_t library_size,
                               const wchar_t* raygen);
// A ray tracing pipeline of our own: everything `game_pipeline` was created and grown with (its collections carry the
// game's hit groups with their local root signatures, so the game's hit group tables hold in it), plus `library` (our
// ray generation and miss shaders). Returns the new ID3D12StateObject* (release it with Release) and the game's global
// root signature, or null with the reason in `why` (on success: a short summary).
void* BuildPipeline(void* native_device, void* game_pipeline, const void* library, size_t library_size,
                    void** global_root_signature, std::string* why);
// Copies the 32-byte shader identifier of export `name` of `state_object`; false when it has none.
bool ShaderIdentifier(void* state_object, const wchar_t* name, void* out);
void Release(void* state_object);

}  // namespace p3rdlss::rtcapture
