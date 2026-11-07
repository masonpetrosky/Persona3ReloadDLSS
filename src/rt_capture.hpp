// Path tracing, stage 0 (docs/pathtracing.md): records the sub-objects of every D3D12 state object the game creates,
// natively (ReShade's add-on API leaves out local root signatures and the game's combined ray tracing pipelines), and
// tests whether the game's shader identifiers hold in a pipeline of our own built from the same collections.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace p3rdlss::rtcapture {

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

}  // namespace p3rdlss::rtcapture
