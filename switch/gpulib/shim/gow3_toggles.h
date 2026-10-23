// gow3 (Switch): no run-time toggles; every optimization stays enabled
#pragma once
#include <cstdint>

namespace Gow3Toggle {
enum : std::uint64_t { FetchShaderCache = 2 };
inline bool Disabled(std::uint64_t) { return false; }
} // namespace Gow3Toggle
