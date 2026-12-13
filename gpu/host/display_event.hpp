// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

// One imported GPU event. Its IRQ may arrive while the import reply is in flight.
// The registry publishes this object to submitters only after that reply succeeds.
class DisplayEvent {
 public:
  explicit DisplayEvent(uint64_t obj) : id(obj) {}
  const uint64_t id;
  enum class Wait { reached, timeout, aborted };

  uint64_t value() const {
    std::lock_guard<std::mutex> lock(state_);
    return value_;
  }

  void advance(uint64_t value) {
    std::lock_guard<std::mutex> lock(state_);
    if (!retired_ && value > value_) {
      value_ = value;
      changed_.notify_all();
    }
  }

  template <typename PeerGone>
  Wait wait(uint64_t target, uint64_t timeout_ms, uint64_t& observed, PeerGone gone) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono;
    std::unique_lock<std::mutex> lock(state_);
    if (retired_) return Wait::aborted;
    observed = value_;
    if (observed >= target) return Wait::reached;
    if (!timeout_ms) return Wait::timeout;
    auto now = Clock::now();
    const auto limit_ms = duration_cast<milliseconds>(Clock::time_point::max() - now).count();
    const auto deadline = now + milliseconds(std::min<uint64_t>(timeout_ms, limit_ms));
    constexpr auto check = milliseconds(200);
    auto next_check = now + check;
    for (;;) {
      changed_.wait_until(lock, std::min(deadline, next_check));
      if (retired_) return Wait::aborted;
      observed = value_;
      if (observed >= target) return Wait::reached;
      now = Clock::now();
      if (now >= deadline) return Wait::timeout;
      if (now >= next_check) {
        lock.unlock();
        const bool disconnected = gone();
        lock.lock();
        if (disconnected || retired_) return Wait::aborted;
        observed = value_;
        if (observed >= target) return Wait::reached;
        next_check = Clock::now() + check;
      }
    }
  }

  // A control-ring write may block. Its IRQ can advance this event while it posts.
  // Retirement waits out the post before the caller destroys the device object.
  template <typename Post>
  bool signal(uint64_t value, Post post) {
    std::lock_guard<std::mutex> sending(posting_);
    {
      std::lock_guard<std::mutex> lock(state_);
      if (retired_) return false;
    }
    post();
    advance(value);
    return true;
  }

  void retire() {
    {
      std::lock_guard<std::mutex> lock(state_);
      retired_ = true;
      changed_.notify_all();
    }
    // Let waiters leave even when a previously admitted write is waiting for ring space.
    std::lock_guard<std::mutex> drain(posting_);
  }

 private:
  mutable std::mutex state_;
  std::mutex posting_;
  std::condition_variable changed_;
  uint64_t value_ = 0;
  bool retired_ = false;
};
