// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../kernel/surface_ranges.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

int main(int argc, char** argv) {
  // The independent model marks individual pages. Compare the exact first
  // fit, including fragmented holes and resize requests smaller than the pool.
  constexpr unsigned pages = 512;
  idroid::iosurface::SurfaceRanges<pages> index{};
  std::array<bool, pages> used{};
  std::vector<std::pair<unsigned, unsigned>> live;
  unsigned seed = argc > 1 ? static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10)) : 42;
  std::mt19937 rng(seed);
  for (unsigned iteration = 0; iteration < 60000; ++iteration) {
    if (!live.empty() && rng() % 5 < 2) {
      size_t i = rng() % live.size();
      auto [at, len] = live[i];
      index.remove(at);
      std::fill_n(used.begin() + at, len, false);
      live[i] = live.back();
      live.pop_back();
    } else {
      unsigned len = 1 + rng() % 52;
      unsigned size = rng() % 5 ? pages : rng() % pages;
      unsigned run = 0, end = 0;
      while (end < size && run != len) {
        run = used[end++] ? 0 : run + 1;
      }
      uint64_t at;
      bool ok = index.room(len, size, at);
      assert(ok == (run == len));
      if (ok) {
        assert(at == end - len);
        index.add(at, len);
        std::fill_n(used.begin() + at, len, true);
        live.emplace_back(static_cast<unsigned>(at), len);
      }
    }
    assert(index.count == live.size());
    if (iteration % 503 == 0) {
      index.count = 0;
      for (auto [at, len] : live) index.add(at, len);
    }
  }
  index.count = 0;
  for (unsigned i = pages; i > 0; --i) index.add(i - 1, 1);
  uint64_t at;
  assert(!index.room(1, pages, at));
  for (unsigned i = 0; i < pages; ++i) index.remove(i);
  assert(index.room(UINT64_MAX, UINT64_MAX, at) && at == 0);
  std::printf("surface ranges passed, seed %u\n", seed);
}
