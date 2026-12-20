// SPDX-License-Identifier: MIT
// RenoDX platform.hpp expects the narrow Windows aliases in this one translation unit.
#undef _UNICODE
#undef UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "hdr_materials.hpp"
// The upstream helper still uses the old names for two resource_view_desc fields.
#define level_count levels
#define layer_count layers
#pragma warning(push)
#pragma warning(disable : 4244)  // platform.hpp, conversion to char in the upstream Windows helpers
#include <src/utils/resource.hpp>
#pragma warning(pop)
#undef layer_count
#undef level_count

static_assert(sizeof(reshade::api::resource_desc) == 48);
static_assert(sizeof(reshade::api::resource_view_desc) == 24);

namespace p3rdlss::hdr {
namespace {
namespace rr = renodx::utils::resource;
using namespace reshade::api;
std::atomic<Mode> mode{Mode::Game};

// This interface shares typed containers across add-ons. Version strings alone cannot
// distinguish builds with different versions of the container and ReShade headers.
// marat569/renodx 6451b51f, UE Extended 0.2026.1212.1000, published release asset.
bool TestedBuild(HMODULE module) {
#if defined(_DEBUG) || _ITERATOR_DEBUG_LEVEL != 0
  return false;
#else
  const std::array<unsigned char, 32> expected = {
      0x6f, 0xd4, 0xa8, 0xfc, 0x62, 0x14, 0x36, 0x1e, 0xf2, 0x6a, 0xcf, 0x30, 0x2a, 0xa5, 0x53, 0x43,
      0x15, 0x6d, 0xa5, 0x63, 0xca, 0x6f, 0xd0, 0xe9, 0xb3, 0xe0, 0x22, 0x5d, 0x63, 0x1e, 0xbd, 0x94};
  wchar_t path[32768];
  const DWORD n = GetModuleFileNameW(module, path, ARRAYSIZE(path));
  if (n == 0 || n >= ARRAYSIZE(path)) return false;
  HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  HANDLE mapping = nullptr;
  if (GetFileSizeEx(file, &size) && size.QuadPart == 65186816)
    mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
  CloseHandle(file);
  if (!mapping) return false;
  auto* bytes = static_cast<const BYTE*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
  CloseHandle(mapping);
  if (!bytes) return false;
  std::array<unsigned char, 32> actual{};
  DWORD len = static_cast<DWORD>(actual.size());
  const bool ok = CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr, bytes,
                                        static_cast<DWORD>(size.QuadPart), actual.data(), &len) != FALSE;
  UnmapViewOfFile(bytes);
  return ok && len == expected.size() && actual == expected;
#endif
}
}  // namespace

Mode Start(bool simulate_unknown) {
  HMODULE module = GetModuleHandleW(L"renodx-ue-extended.addon64");
  if (!module) return mode = Mode::Game;
  int upgrade = 1;  // UE Extended's default for Persona 3 Reload
  reshade::get_config_value(nullptr, "renodx", "Upgrade_B8G8R8A8_TYPELESS", upgrade);
  if (upgrade == 0) return mode = Mode::Game;
  const Mode fallback = upgrade == 1 ? Mode::Unknown : Mode::UnknownAll;
  if (simulate_unknown || !TestedBuild(module)) return mode = fallback;
  // Called on device initialization, after the HDR add-on registered its handlers.
  // Register no new events and never take ownership of RenoDX's resource tracking.
  if (!rr::shared.RegisterModule()) return mode = fallback;
  if (rr::shared.IsEventHandler() || !rr::shared.data) {
    rr::shared.UnregisterModule();
    return mode = fallback;
  }
  return mode = Mode::Shared;
}

Mode Current() { return mode.load(); }

void Stop() {
  if (mode.exchange(Mode::Game) == Mode::Shared) rr::shared.UnregisterModule();
}

resource Material(device* dev, resource original) {
  if (original == 0 || mode != Mode::Shared) return original;
  resource selected = original;
  rr::GetLiveResourceInfo(original, [&](const rr::ResourceInfo& info) {
    if (!info.clone_enabled) return;
    if (info.device != dev || info.resource != original || info.is_clone || info.clone == 0 ||
        info.desc.type != resource_type::texture_2d || info.clone_desc.type != resource_type::texture_2d ||
        info.desc.texture.width != info.clone_desc.texture.width ||
        info.desc.texture.height != info.clone_desc.texture.height ||
        format_to_typeless(info.clone_desc.texture.format) != format::r16g16b16a16_typeless) {
      selected = {0};
      return;
    }
    selected = info.clone;
  });
  return selected;
}
}  // namespace p3rdlss::hdr
