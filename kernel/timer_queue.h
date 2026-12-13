// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace idroid {

// One deadline per slot. The caller holds the owning lock. Equal deadlines use
// slot order. Removing a slot is distinct from arming it for immediate delivery at zero.
template <unsigned Capacity>
class TimerQueue {
  static_assert(Capacity <= UINT16_MAX);
 public:
  uint64_t first() const { return count_ ? heap_[0].when : UINT64_MAX; }
  bool empty() const { return count_ == 0; }
  int first_slot() const { return heap_[0].slot; }
  void reset() { count_ = 0; }

  void arm(int slot, uint64_t when) { update(slot, when, true); }
  void remove(int slot) { update(slot, 0, false); }

 private:
  void update(int slot, uint64_t when, bool armed) {
    unsigned i = position_[slot];
    bool found = i < count_ && heap_[i].slot == slot;
    if (!found && !armed) return;
    if (found && armed && heap_[i].when == when) return;
    if (!found) i = count_++;
    Entry entry{when, static_cast<uint16_t>(slot)};
    if (!armed) {
      if (i == --count_) return;
      entry = heap_[count_];
    }
    while (i && earlier(entry, heap_[(i - 1) / 2])) {
      unsigned parent = (i - 1) / 2;
      put(i, heap_[parent]);
      i = parent;
    }
    while (2 * i + 1 < count_) {
      unsigned child = 2 * i + 1;
      if (child + 1 < count_ && earlier(heap_[child + 1], heap_[child])) ++child;
      if (!earlier(heap_[child], entry)) break;
      put(i, heap_[child]);
      i = child;
    }
    put(i, entry);
  }

  struct Entry { uint64_t when; uint16_t slot; };
  static bool earlier(Entry a, Entry b) {
    return a.when < b.when || (a.when == b.when && a.slot < b.slot);
  }
  void put(unsigned i, Entry entry) {
    heap_[i] = entry;
    position_[entry.slot] = static_cast<uint16_t>(i);
  }
  unsigned count_ = 0;
  Entry heap_[Capacity]{};
  uint16_t position_[Capacity]{};
};
}  // namespace idroid
