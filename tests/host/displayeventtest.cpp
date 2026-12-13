// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../gpu/host/display_event.hpp"

#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>

using namespace std::chrono_literals;
using Wait = DisplayEvent::Wait;

static void check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "displayeventtest: %s\n", what);
    std::abort();
  }
}

static Wait wait(DisplayEvent& event, uint64_t value, uint64_t timeout, uint64_t& observed) {
  return event.wait(value, timeout, observed, [] { return false; });
}

static void test_timeline() {
  DisplayEvent event(10);
  uint64_t observed = 0;
  event.advance(8);  // listen IRQ before the import reply
  event.advance(4);
  check(wait(event, 9, 0, observed) == Wait::timeout && observed == 8, "poll");
  check(event.wait(8, 0, observed, [] { std::abort(); return false; }) == Wait::reached, "ready");
  check(wait(event, 9, 5, observed) == Wait::timeout, "finite timeout");
  auto worker = [&](uint64_t target) {
    uint64_t seen;
    check(wait(event, target, UINT64_MAX, seen) == Wait::reached && seen >= target, "timeline wait");
  };
  std::thread low(worker, 12), high(worker, UINT64_MAX);
  event.advance(12);
  low.join();
  event.advance(9);
  check(event.value() == 12, "counter decreased");
  event.advance(UINT64_MAX);
  high.join();
}

static void test_blocked_post() {
  DisplayEvent event(11), other(12);
  std::promise<void> started, release;
  auto permit = release.get_future();
  std::thread sender([&] {
    check(event.signal(5, [&] { started.set_value(); permit.wait(); }), "admitted send");
  });
  started.get_future().wait();
  other.signal(42, [] {});
  uint64_t observed;
  check(wait(other, 42, 0, observed) == Wait::reached, "unrelated event stalled");
  event.advance(6);
  check(wait(event, 6, 0, observed) == Wait::reached, "IRQ blocked by sender");

  auto waiter = std::async(std::launch::async, [&] {
    uint64_t seen;
    return wait(event, 7, UINT64_MAX, seen);
  });
  auto retire = std::async(std::launch::async, [&] { event.retire(); });
  check(waiter.get() == Wait::aborted, "retired waiter");
  check(retire.wait_for(0ms) == std::future_status::timeout, "destroy before pending send");
  release.set_value();
  sender.join();
  retire.get();
  check(!event.signal(8, [] { std::abort(); }), "send after destroy");
  event.advance(10);
  check(event.value() == 6, "late IRQ changed retired event");
}

static void test_peer_probe() {
  DisplayEvent event(13);
  uint64_t observed;
  check(event.wait(1, UINT64_MAX, observed, [] { return true; }) == Wait::aborted, "disconnect");
  // Completing an event during the unlocked peer check must survive its return.
  check(event.wait(2, 3000, observed, [&] { event.advance(2); return false; }) == Wait::reached &&
            observed == 2, "lost signal during peer check");
}

int main() {
  test_timeline();
  for (int i = 0; i < 64; ++i) test_blocked_post();
  test_peer_probe();
  std::puts("displayeventtest: passed");
}
