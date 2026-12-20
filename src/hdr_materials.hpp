// SPDX-License-Identifier: MIT
#pragma once

#include <reshade.hpp>

namespace p3rdlss::hdr {
// RenoDX UE Extended promotes output-sized BGRA textures. Its cross-add-on interface
// is source level, so version-check it before reading the live material resources.
enum class Mode { Game, Shared, Unknown, UnknownAll };
// 1 = only output-sized resources. Other nonzero modes can promote smaller inputs too.
constexpr bool CanUse(Mode how, bool output_size) {
  return how == Mode::Game || how == Mode::Shared || (how == Mode::Unknown && !output_size);
}
static_assert(CanUse(Mode::Game, true) && CanUse(Mode::Shared, true));
static_assert(!CanUse(Mode::Unknown, true) && CanUse(Mode::Unknown, false));
static_assert(!CanUse(Mode::UnknownAll, true) && !CanUse(Mode::UnknownAll, false));

Mode Start(bool simulate_unknown = false);
void Stop();
Mode Current();
reshade::api::resource Material(reshade::api::device* device, reshade::api::resource original);
}  // namespace p3rdlss::hdr
