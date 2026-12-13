// SPDX-License-Identifier: GPL-3.0-or-later
// A full submit ring must still let the IRQ deliver completed work and a previous window copy.
#define main idroid_gpu_host_main
#include "../host/gpu-host.cpp"
#undef main

#include <cassert>
#include <future>

static std::atomic<bool> rang{false};
extern "C" void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice*, uint64_t reg, uint32_t) {
  assert(reg == RGFX_REG_DOORBELL);
  rang.store(true);
}

namespace {
struct PresentCompletionTest {
  Host host;
  std::vector<uint64_t> region = std::vector<uint64_t>(32768);

  void answer(uint64_t seq, uint32_t type, uint32_t status = RGFX_STATUS_OK) {
    RgfxComplete answer{};
    answer.header.type = type;
    answer.header.size = sizeof answer;
    answer.header.seqno = seq;
    answer.status = status;
    auto* ring = host.ring0_complete();
    const auto pos = load64(ring + kProducer);
    memcpy(const_cast<uint8_t*>(ring) + RGFX_RING_HEADER_SIZE + pos, &answer, sizeof answer);
    store64(ring + kProducer, pos + sizeof answer);
    Host::raise(&host, RGFX_CONTROL_VECTOR);
  }

  std::future<void> ordinary() {
    return std::async(std::launch::async, [this] {
      RgfxMsgHeader request{};
      request.type = RGFX_CMD_OBJECT_DESTROY;
      std::vector<uint8_t> reply;
      assert(host.post(bytes_of(request), RGFX_EVT_COMPLETE, &reply) == kIOReturnSuccess);
      assert(reply.size() == sizeof(RgfxComplete) && Host::status_of(reply) == RGFX_STATUS_OK);
    });
  }

  uint64_t submitted(uint64_t pos, uint32_t type) {
    auto* ring = host.ring0_submit();
    while (load64(ring + kProducer) == pos) std::this_thread::yield();
    RgfxMsgHeader header{};
    memcpy(&header, const_cast<uint8_t*>(ring) + RGFX_RING_HEADER_SIZE + pos % RGFX_CONTROL_RING_DATA_SIZE,
           sizeof header);
    assert(header.type == type);
    return header.seqno;
  }

  void run() {
    host.region_ = reinterpret_cast<volatile uint8_t*>(region.data());
    std::thread([this] { host.service_loop(); }).detach();
    Host::PendingCopy first;
    {
      std::lock_guard<std::mutex> submit(host.present_submit_lock_);
      host.post_present(7, &first);
    }
    auto* ring = host.ring0_submit();
    auto pos = load64(ring + kProducer);
    auto command = ordinary();
    const uint64_t seq = submitted(pos, RGFX_CMD_OBJECT_DESTROY);
    std::string pad(RGFX_CONTROL_RING_DATA_SIZE - load64(ring + kProducer), '\0');
    RgfxMsgHeader header{};
    header.type = RGFX_MSG_PAD;
    memcpy(pad.data(), &header, sizeof header);
    host.post(pad);
    assert(load64(ring + kProducer) == RGFX_CONTROL_RING_DATA_SIZE);
    store32(ring + kConsumerIdle, 1);
    auto blank = std::async(std::launch::async, [&] { return host.present_none(nullptr); });
    // The real posting loop rings this doorbell when there is insufficient space.
    while (!rang.load()) std::this_thread::yield();
    answer(first.seqno, Host::kPresentCopied);
    answer(first.seqno, RGFX_EVT_COMPLETE);
    answer(seq + 1000, RGFX_EVT_COMPLETE);
    answer(seq, RGFX_EVT_COMPLETE);
    assert(command.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    command.get();
    {
      std::lock_guard<std::mutex> hold(host.present_lock_);
      assert(first.result == Host::DrawResult::copied && host.shown_surface_ == 7);
      host.copies_.clear();
    }
    assert(blank.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    store32(ring + kConsumerIdle, 0);
    store64(ring + kConsumer, RGFX_CONTROL_RING_DATA_SIZE);
    assert(blank.get());
    const auto blank_seq = submitted(RGFX_CONTROL_RING_DATA_SIZE, RGFX_CMD_PRESENT_SURFACE);

    Host::PendingCopy next;
    {
      std::lock_guard<std::mutex> hold(host.surface_lock_);
      host.surfaces_[8].offset = 0x123000;
      host.surfaces_[8].making = false;
    }
    {
      std::lock_guard<std::mutex> submit(host.present_submit_lock_);
      host.post_present(8, &next);
    }
    assert(!host.present_none(nullptr, 0x456000));
    pos = load64(ring + kProducer);
    auto fence = ordinary();
    const auto fence_seq = submitted(pos, RGFX_CMD_OBJECT_DESTROY);
    answer(blank_seq, RGFX_EVT_COMPLETE, 1);
    answer(fence_seq, RGFX_EVT_COMPLETE);
    fence.get();
    {
      std::lock_guard<std::mutex> hold(host.present_lock_);
      assert(host.shown_block_ == 0x123000 && next.result == Host::DrawResult::waiting);
    }
    pos = load64(ring + kProducer);
    fence = ordinary();
    const auto last = submitted(pos, RGFX_CMD_OBJECT_DESTROY);
    answer(next.seqno, RGFX_EVT_COMPLETE, 1);
    answer(last, RGFX_EVT_COMPLETE);
    fence.get();
    {
      std::lock_guard<std::mutex> hold(host.present_lock_);
      assert(next.result == Host::DrawResult::refused && host.refused_surface_ == 8 && !host.shown_block_);
      host.copies_.clear();
    }
    std::lock_guard<std::mutex> hold(host.lock_);
    assert(host.presents_.empty() && host.waiters_.empty());
  }
};
}  // namespace

int main() {
  alarm(15);
  // The production IRQ thread lives for the process lifetime.
  auto* test = new PresentCompletionTest;
  test->run();
  std::puts("present-completion: passed");
  std::fflush(stdout);
  _exit(0);
}
