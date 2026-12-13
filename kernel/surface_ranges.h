// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace idroid::iosurface {
// Compact, address-ordered index in the shared arena. Every range belongs to
// a surface slot, including surfaces still awaiting the GPU's last release.
template <unsigned Capacity>
struct SurfaceRanges {
  struct Range { uint64_t at, end; };
  Range ranges[Capacity];
  unsigned count;

  bool room(uint64_t len, uint64_t size, uint64_t& at) const {
    at = 0;
    if (len > size) return false;
    for (unsigned i = 0; i < count; ++i) {
      if (at > size - len) return false;
      if (ranges[i].at - at >= len) return true;
      at = ranges[i].end;
    }
    return at <= size - len;
  }

  Range* locate(uint64_t at) {
    return std::lower_bound(ranges, ranges + count, at,
                            [](Range r, uint64_t offset) { return r.at < offset; });
  }
  void add(uint64_t at, uint64_t len) {
    Range* r = locate(at);
    std::memmove(r + 1, r, static_cast<size_t>(ranges + count - r) * sizeof(*r));
    *r = {at, at + len};
    ++count;
  }
  void remove(uint64_t at) {
    Range* r = locate(at);
    --count;
    std::memmove(r, r + 1, static_cast<size_t>(ranges + count - r) * sizeof(*r));
  }
};
}  // namespace idroid::iosurface
