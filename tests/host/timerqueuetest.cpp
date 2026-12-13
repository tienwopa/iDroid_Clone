// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../kernel/timer_queue.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <utility>

int main(int argc, char** argv) {
  constexpr int slots = 1024;
  idroid::TimerQueue<slots> queue;
  std::array<uint64_t, slots> deadlines{};
  std::set<std::pair<uint64_t, int>> reference;
  unsigned seed = argc > 1 ? static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10)) : 42;
  std::mt19937 rng(seed);
  auto set = [&](int slot, uint64_t when) {
    if (deadlines[slot]) reference.erase({deadlines[slot], slot});
    if (when) reference.emplace(when, slot);
    deadlines[slot] = when;
    if (when) queue.arm(slot, when);
    else queue.remove(slot);
    assert(queue.empty() == reference.empty());
    assert(queue.first() == (reference.empty() ? UINT64_MAX : reference.begin()->first));
    if (!reference.empty()) assert(queue.first_slot() == reference.begin()->second);
  };
  for (int i = slots - 1; i >= 0; --i) set(i, UINT64_MAX);
  for (int i = 0; i < 250000; ++i) {
    int slot = static_cast<int>(rng() % slots);
    unsigned op = rng() % 32;
    if (op < 8) set(slot, 0);
    else if (op < 16 && !reference.empty()) set(queue.first_slot(), 0);
    else set(slot, 1 + rng() % 256);
    if (i % 8191 == 0) {
      queue.reset();
      deadlines.fill(0);
      reference.clear();
      assert(queue.empty());
    }
  }
  while (!reference.empty()) set(queue.first_slot(), 0);
  std::printf("timer queue passed, seed %u\n", seed);
}
