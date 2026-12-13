// SPDX-License-Identifier: GPL-3.0-or-later
// Compare IOSurface write retirement with a scan, including ID reuse and a CPU download in flight.
#define main idroid_gpu_host_main
#include "../host/gpu-host.cpp"
#undef main

#include <cassert>
#include <future>
#include <random>
#include <set>

extern "C" uint32_t rvg_graphics_device_mmio_read(RvgGraphicsDevice*, uint64_t) { std::abort(); }
extern "C" void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice*, uint64_t, uint32_t) { std::abort(); }

namespace {
struct SurfaceWriteTest {
  using Write = std::pair<uint64_t, uint64_t>;
  Host host;
  Client client;
  std::map<uint32_t, std::vector<Write>> reference;

  void block(uint32_t surface, uint64_t serial) {
    auto& b = host.surfaces_[surface];
    b.surface = surface;
    b.serial = serial;
    b.offset = uint64_t{surface} << 12;
    b.making = false;
  }

  void request(const gpulink::Request& rq, uint64_t* input = nullptr) {
    gpulink::Reply rp{};
    std::vector<uint8_t> out;
    auto* bytes = reinterpret_cast<uint8_t*>(input);
    assert(host.call(client, -1, rq, bytes, rp, out) == kIOReturnSuccess);
  }

  void write(uint32_t id, uint64_t queue, uint64_t seq) {
    uint64_t input[] = {queue, seq, 1, uint64_t{id} << 12, id};
    gpulink::Request rq{};
    rq.op = gpulink::kMethod;
    rq.selector = kRgfxAccelMethodSurfaceWrites;
    rq.struct_in_size = sizeof input;
    request(rq, input);
  }

  void retire(uint64_t queue, uint64_t seq) {
    gpulink::Request rq{};
    rq.op = gpulink::kMethod;
    rq.selector = kRgfxAccelMethodSurfaceRetire;
    rq.scalars_in = 2;
    rq.in[0] = queue;
    rq.in[1] = seq;
    request(rq);
  }

  // Two admitted retire calls stall on a surface. The first disconnect must
  // close admission immediately and keep the client until both callers drain.
  void disconnect() {
    Client* c = host.new_client(-1);
    const auto id = c->id, key = c->key;
    assert(host.attach(id, key) == c && host.attach(id, key) == c);
    auto call = [&] {
      gpulink::Request rq{};
      rq.op = gpulink::kMethod;
      rq.selector = kRgfxAccelMethodSurfaceRetire;
      rq.scalars_in = 2;
      gpulink::Reply rp{};
      std::vector<uint8_t> out;
      return host.call(*c, -1, rq, nullptr, rp, out);
    };
    std::unique_lock<std::mutex> stalled(host.surface_lock_);
    auto a = std::async(std::launch::async, call);
    auto b = std::async(std::launch::async, call);
    while (c->calls() != 2) std::this_thread::yield();
    auto closer = std::async(std::launch::async, [&] { host.detach(c); });
    while (!c->closed()) std::this_thread::yield();
    assert(!host.attach(id, key) && call() == kIOReturnNotOpen);
    assert(closer.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    stalled.unlock();
    assert(a.get() == kIOReturnSuccess && b.get() == kIOReturnSuccess);
    closer.get();
    assert(c->calls() == 0);
    host.detach(c);
    host.detach(c);
    assert(!host.attach(id, key));
  }

  void check() {
    std::set<std::pair<uint64_t, uint32_t>> active;
    for (const auto& [id, b] : host.surfaces_) {
      const auto& ref = reference[id];
      assert(ref == b.writes);
      for (const auto& w : ref) active.emplace(w.first, id);
    }
    for (size_t i = 0; i < host.writing_queues_.size(); ++i) {
      const auto& group = host.writing_queues_[i];
      assert(group.blocks.empty() == (i >= host.active_writers_));
      for (const auto* b : group.blocks) assert(active.erase({group.queue, b->surface}) == 1);
    }
    assert(active.empty());
  }

  void random(uint32_t seed) {
    std::mt19937 rng(seed);
    for (uint32_t id = 1; id <= 32; ++id) block(id, 1);
    for (unsigned i = 0; i < 16000; ++i) {
      const uint32_t id = 1 + rng() % 32;
      const uint64_t queue = rng() % 8, seq = rng() % 32;
      switch (rng() % 5) {
        case 0:
          retire(queue, seq);
          for (auto& [which, writes] : reference)
            writes.erase(std::remove_if(writes.begin(), writes.end(),
                          [&](Write w) { return w.first == queue && w.second <= seq; }), writes.end());
          break;
        case 1:
          host.erase_surface(id);
          reference[id].clear();
          block(id, i + 2);
          break;
        default:
          write(id, queue, seq);
          reference[id].emplace_back(queue, seq);
      }
      if ((i & 63) == 0) check();
    }
    check();
  }

  void download() {
    block(91, 33);
    write(91, 4, 7);
    write(91, 4, 7);
    write(91, 9, 3);
    std::vector<uint64_t> region(32768);
    host.region_ = reinterpret_cast<volatile uint8_t*>(region.data());
    auto cpu = std::async(std::launch::async, [&] { return host.surface_lock(-1, 91, true); });
    auto* ring = host.ring0_submit();
    while (!load64(ring + kProducer)) std::this_thread::yield();
    RgfxSurfaceDownload dl{};
    memcpy(&dl, const_cast<uint8_t*>(ring) + RGFX_RING_HEADER_SIZE, sizeof dl);
    assert(dl.header.type == RGFX_CMD_SURFACE_DOWNLOAD && dl.block_offset == (91u << 12));
    retire(9, 3);
    write(91, 9, 4);
    write(91, 4, 8);
    {
      std::lock_guard<std::mutex> hold(host.lock_);
      RgfxComplete response{};
      response.header.type = RGFX_EVT_COMPLETE;
      response.header.size = sizeof response;
      response.header.seqno = dl.header.seqno;
      response.status = RGFX_STATUS_OK;
      const auto wire = bytes_of(response);
      auto& waiter = host.waiters_.at(dl.header.seqno);
      waiter.reply.assign(wire.begin(), wire.end());
      waiter.done = true;
      waiter.changed.notify_one();
    }
    assert(cpu.get() == kIOReturnSuccess);
    reference[91] = {{9, 4}, {4, 8}};
    assert(host.surfaces_.at(91).written);
    check();
    retire(4, UINT64_MAX);
    retire(9, UINT64_MAX);
    assert(host.surfaces_.at(91).writes.empty());
  }
};
}  // namespace

int main(int argc, char** argv) {
  alarm(30);
  SurfaceWriteTest randomized;
  randomized.random(argc == 2 ? static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)) : 1);
  SurfaceWriteTest concurrent;
  concurrent.download();
  concurrent.disconnect();
  std::puts("surface-writes: passed");
}
