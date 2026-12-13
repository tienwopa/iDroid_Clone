// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the GPU method dispatcher against a control ring with a simulated consumer.
#define main idroid_gpu_host_main
#include "../host/gpu-host.cpp"
#undef main

#include <cassert>
#include <future>

extern "C" uint32_t rvg_graphics_device_mmio_read(RvgGraphicsDevice*, uint64_t) { std::abort(); }
extern "C" void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice*, uint64_t, uint32_t) { std::abort(); }

namespace {
struct SubmitBatchTest {
  Host host;
  Client client;
  std::vector<uint64_t> memory = std::vector<uint64_t>(
      (RGFX_CONTROL_SUBMIT_OFFSET + RGFX_RING_HEADER_SIZE + RGFX_CONTROL_RING_DATA_SIZE) / 8);
  volatile uint8_t* ring;
  gpulink::Request rq{};
  std::vector<RgfxBufferEscaped> batch;
  uint64_t context = 0;

  SubmitBatchTest() {
    host.region_ = reinterpret_cast<uint8_t*>(memory.data());
    ring = host.ring0_submit();
    gpulink::Request open{};
    open.op = gpulink::kMethod;
    open.selector = kRgfxAccelMethodOpenContext;
    open.scalars_out = 6;
    gpulink::Reply rp{};
    std::vector<uint8_t> output;
    assert(host.call(client, -1, open, nullptr, rp, output) == kIOReturnSuccess);
    context = rp.out[0];
    assert(context != 0);
    rq.op = gpulink::kMethod;
    rq.selector = kRgfxAccelMethodSubmitBatch;
    rq.scalars_out = 1;
  }

  void prepare(unsigned n) {
    batch.resize(n);
    rq.struct_in_size = n * sizeof batch[0];
    for (unsigned i = 0; i < n; ++i) {
      batch[i].header = {RGFX_CMD_BUFFER_ESCAPED, sizeof batch[0], 0};
      batch[i].obj_id = (context << RGFX_CONTEXT_OBJ_ID_SHIFT) + i + 1;
      batch[i].kind = i % 3;
    }
  }

  void submit() {
    gpulink::Reply rp{};
    std::vector<uint8_t> output;
    auto* bytes = reinterpret_cast<uint8_t*>(batch.data());
    assert(host.call(client, -1, rq, bytes, rp, output) == kIOReturnSuccess);
    assert(rp.out[0] == batch.size());
  }

  void start_at(uint64_t producer, uint64_t occupied = 0) {
    host.produced_ = producer;
    store64(ring + kProducer, producer);
    store64(ring + kConsumer, producer - occupied);
  }

  void check(uint64_t start) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    auto* records = const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE);
    const uint64_t seq = host.seqno_ - batch.size();
    for (size_t i = 0; i < batch.size(); ++i) {
      const uint64_t left = data - start % data;
      if (left < sizeof batch[0]) {
        uint32_t pad[2]{};
        memcpy(pad, records + start % data, sizeof pad);
        assert(pad[0] == RGFX_MSG_PAD && pad[1] == left);
        start += left;
      }
      auto expected = batch[i];
      expected.header.seqno = seq + i + 1;
      assert(!memcmp(records + start % data, &expected, sizeof expected));
      start += sizeof expected;
    }
    assert(load64(ring + kProducer) == start);
  }

  void split_at_queue_destroy() {
    prepare(2);
    const uint64_t queue = (context << RGFX_CONTEXT_OBJ_ID_SHIFT) + 42;
    struct {
      RgfxBufferEscaped first;
      RgfxObjectDestroy destroy;
      RgfxBufferEscaped last;
    } run{batch.front(), {{RGFX_CMD_OBJECT_DESTROY, sizeof(RgfxObjectDestroy), 0}, queue}, batch.back()};
    static_assert(sizeof run == 2 * sizeof run.first + sizeof run.destroy);
    client.queues.emplace_back().create.obj_id = queue;
    gpulink::Reply rp{};
    std::vector<uint8_t> output;
    rq.struct_in_size = sizeof run;
    start_at(0);
    auto send = [&] { return host.call(client, -1, rq, reinterpret_cast<uint8_t*>(&run), rp, output); };
    run.last.obj_id = 0;
    assert(send() == kIOReturnBadArgument && load64(ring + kProducer) == 0 && client.queues.size() == 1);
    run.last = batch.back();
    auto expected = run;
    expected.first.header.seqno = host.seqno_ + 1;
    expected.destroy.header.seqno = host.seqno_ + 2;
    expected.last.header.seqno = host.seqno_ + 3;
    assert(send() == kIOReturnSuccess && rp.out[0] == 3 && client.queues.empty());
    assert(load64(ring + kProducer) == sizeof run);
    assert(!memcmp(const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE), &expected, sizeof expected));
  }

  void verify() {
    prepare(64);
    for (uint64_t start : {uint64_t{0}, uint64_t{RGFX_CONTROL_RING_DATA_SIZE} - 8,
                           uint64_t{RGFX_CONTROL_RING_DATA_SIZE} - 3 * sizeof batch[0], UINT64_MAX - 7}) {
      start_at(start);
      submit();
      check(start);
    }
    // Only the first two records fit. The producer must expose that prefix so a
    // consumer can make room, then finish the same run without overwriting it.
    const uint64_t start = 2 * RGFX_CONTROL_RING_DATA_SIZE;
    const uint64_t prefix = 2 * sizeof batch[0];
    auto* records = const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE);
    memset(records, 0x5c, RGFX_CONTROL_RING_DATA_SIZE);
    start_at(start, RGFX_CONTROL_RING_DATA_SIZE - prefix);
    auto writer = std::async(std::launch::async, [&] { submit(); });
    while (load64(ring + kProducer) == start) std::this_thread::yield();
    assert(load64(ring + kProducer) == start + prefix);
    for (size_t i = prefix; i < RGFX_CONTROL_RING_DATA_SIZE; ++i) assert(records[i] == 0x5c);
    store64(ring + kConsumer, start + prefix);
    writer.get();
    check(start);
  }

  void benchmark() {
    for (unsigned n : {1u, 4u, 16u, 64u, 128u}) {
      prepare(n);
      start_at(0);
      constexpr unsigned iterations = 16000;
      for (unsigned pass = 0; pass < 3; ++pass) {
        const auto begin = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < iterations; ++i) {
          submit();
          store64(ring + kConsumer, load64(ring + kProducer));
        }
        const std::chrono::duration<double, std::micro> elapsed = std::chrono::steady_clock::now() - begin;
        if (pass == 2) std::printf("%3u records: %.3f us/batch\n", n, elapsed.count() / iterations);
      }
    }
  }
};
}  // namespace

int main(int argc, char** argv) {
  alarm(30);
  SubmitBatchTest test;
  test.verify();
  test.split_at_queue_destroy();
  std::puts("submit-batch: passed");
  if (argc == 2 && !strcmp(argv[1], "--bench")) {
    alarm(0);
    test.benchmark();
  }
}
