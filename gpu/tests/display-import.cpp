// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the Android host's import, completion IRQ and unname while a device delays a reply.
#define main idroid_gpu_host_main
#include "../host/gpu-host.cpp"
#undef main

#include <cassert>
#include <cstring>
#include <future>

extern "C" void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice*, uint64_t, uint32_t) {
  std::abort();  // The test consumer never marks the control ring idle.
}

namespace {
struct DisplayImportTest {
  Host host;
  std::vector<uint64_t> region = std::vector<uint64_t>(32768);
  uint64_t consumed = 0;

  DisplayImportTest() {
    host.region_ = reinterpret_cast<volatile uint8_t*>(region.data());
    host.display_context_ = 1;
    host.display_queue_ = 2;
    host.display_complete_.store(131072);
    for (uint64_t name = 1; name <= 4; ++name) host.events_[name].exported = true;
  }

  template <typename T>
  T take(uint32_t type) {
    auto* ring = host.ring0_submit();
    while (load64(ring + kProducer) == consumed) std::this_thread::yield();
    T msg{};
    std::memcpy(&msg, const_cast<uint8_t*>(ring) + RGFX_RING_HEADER_SIZE + consumed, sizeof msg);
    assert(msg.header.type == type && msg.header.size == sizeof msg);
    consumed += sizeof msg;
    store64(ring + kConsumer, consumed);
    return msg;
  }

  void reply(const RgfxSharedEventImport& request, uint32_t status) {
    RgfxSharedEventValue answer{};
    answer.header.type = RGFX_EVT_SHARED_EVENT_VALUE;
    answer.header.seqno = request.header.seqno;
    answer.header.size = sizeof answer;
    answer.status = status;
    answer.value = 3;
    std::lock_guard<std::mutex> lock(host.lock_);
    auto& pending = host.waiters_.at(answer.header.seqno);
    assert(pending.type == answer.header.type);
    auto bytes = bytes_of(answer);
    pending.reply.assign(bytes.begin(), bytes.end());
    pending.done = true;
    pending.changed.notify_one();
  }

  void irq(uint64_t obj, uint64_t value) {
    auto* ring = host.region_ + host.display_complete_.load();
    auto at = load64(ring + kProducer);
    RgfxEventSignalled message{};
    message.header.type = RGFX_EVT_EVENT_SIGNALLED;
    message.header.size = sizeof message;
    message.obj_id = obj;
    message.value = value;
    std::memcpy(const_cast<uint8_t*>(ring) + RGFX_RING_HEADER_SIZE + at, &message, sizeof message);
    store64(ring + kProducer, at + sizeof message);
    host.take_display_ring();
  }

  auto import(uint64_t name) {
    return std::async(std::launch::async, [&host = host, name] { return host.display_event(name); });
  }

  void run() {
    auto first = import(1);
    auto a = take<RgfxSharedEventImport>(RGFX_CMD_SHARED_EVENT_IMPORT);
    auto same = import(1);
    auto second = import(2);
    auto b = take<RgfxSharedEventImport>(RGFX_CMD_SHARED_EVENT_IMPORT);
    assert(a.name == 1 && b.name == 2 && a.obj_id != b.obj_id);
    reply(b, RGFX_STATUS_OK);
    auto ready = second.get();
    assert(ready && ready == host.display_event(2));
    irq(a.obj_id, 9);
    reply(a, RGFX_STATUS_OK);
    auto earlier = first.get();
    assert(earlier && same.get() == earlier && earlier->value() == 9);

    auto refused = import(3);
    auto r = take<RgfxSharedEventImport>(RGFX_CMD_SHARED_EVENT_IMPORT);
    reply(r, RGFX_STATUS_NOT_FOUND);
    assert(!refused.get());
    auto retry = import(3);
    auto fresh = take<RgfxSharedEventImport>(RGFX_CMD_SHARED_EVENT_IMPORT);
    irq(r.obj_id, 99);
    reply(fresh, RGFX_STATUS_OK);
    assert(retry.get()->value() == 3);

    auto last = import(4);
    auto pending = take<RgfxSharedEventImport>(RGFX_CMD_SHARED_EVENT_IMPORT);
    auto unname = std::async(std::launch::async, [&] { host.event_unname(4); });
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(host.lock_);
        if (!host.events_.count(4)) break;
      }
      std::this_thread::yield();
    }
    assert(!host.display_event(4));
    assert(host.display_event(2) == ready);
    reply(pending, RGFX_STATUS_OK);
    auto retired = last.get();
    unname.get();
    assert(retired && !retired->signal(100, [] { std::abort(); }));
    assert(take<RgfxObjectDestroy>(RGFX_CMD_OBJECT_DESTROY).obj_id == pending.obj_id);
    assert(take<RgfxSharedEventUnname>(RGFX_CMD_SHARED_EVENT_UNNAME).name == 4);
    assert(consumed == load64(host.ring0_submit() + kProducer));
  }
};
}  // namespace

int main() {
  alarm(30);
  DisplayImportTest test;
  test.run();
  std::puts("display-import: passed");
}
