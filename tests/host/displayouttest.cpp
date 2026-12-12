// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of DisplayOut (gpu/host/display_out.hpp) timeout recovery, GPU_COLOR_OUTPUT usage,
// refresh-rate plumbing, and the shared LRU buffer cache (kernel/display_link.h).
//   scripts/test-host.sh
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Minimal stubs for Android NDK + reims-vgpu symbols so DisplayOut can be tested on any Linux host.
#define IDROID_DISPLAY_OUT_TEST

enum {
  AMEDIA_OK = 0,
  AIMAGE_FORMAT_RGBA_8888 = 1,
};
typedef int32_t media_status_t;

enum : uint64_t {
  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 1ull << 8,
  AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT = 1ull << 9,
  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY = 1ull << 11,
};

struct AHardwareBuffer {
  uint64_t id;
};
struct AHardwareBuffer_Desc {
  uint32_t width;
  uint32_t height;
};
struct ANativeWindow {
  int id;
};
struct AImage {
  AHardwareBuffer buf;
};
struct AImageReader {
  int id;
  ANativeWindow window;
  uint64_t usage;
};
struct AImageReader_ImageListener {
  void* context;
  void (*onImageAvailable)(void* context, AImageReader* reader);
};

namespace {

struct MockState {
  int next_reader_id = 1;
  uint64_t last_usage = 0;
  int deleted_readers = 0;
  int deleted_images = 0;
  int replace_window_calls = 0;
  int set_refresh_calls = 0;
  double last_refresh_hz = 0.0;
  std::vector<std::string> log;
};

MockState* g_mock;

void mock_say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g_mock->log.push_back(line);
}

bool has_log(const char* sub) {
  for (const std::string& l : g_mock->log)
    if (l.find(sub) != std::string::npos) return true;
  return false;
}

}  // namespace

static media_status_t AImageReader_newWithUsage(int32_t, int32_t, int32_t, uint64_t usage, int32_t,
                                                AImageReader** out) {
  g_mock->last_usage = usage;
  auto* r = new AImageReader{};
  r->id = g_mock->next_reader_id++;
  r->window.id = r->id;
  r->usage = usage;
  *out = r;
  return AMEDIA_OK;
}

static media_status_t AImageReader_getWindow(AImageReader* reader, ANativeWindow** out) {
  *out = &reader->window;
  return AMEDIA_OK;
}

static media_status_t AImageReader_setImageListener(AImageReader*, AImageReader_ImageListener*) {
  return AMEDIA_OK;
}

static void AImageReader_delete(AImageReader* reader) {
  ++g_mock->deleted_readers;
  delete reader;
}

static media_status_t AImageReader_acquireNextImageAsync(AImageReader*, AImage** image, int* fence) {
  *image = new AImage{};
  *fence = -1;
  return AMEDIA_OK;
}

static void AImage_deleteAsync(AImage* image, int fence) {
  ++g_mock->deleted_images;
  if (fence >= 0) close(fence);
  delete image;
}

static media_status_t AImage_getHardwareBuffer(const AImage* image, AHardwareBuffer** out) {
  *out = const_cast<AHardwareBuffer*>(&image->buf);
  return AMEDIA_OK;
}

static void AHardwareBuffer_getId(const AHardwareBuffer* buf, uint64_t* id) { *id = buf->id; }
static void AHardwareBuffer_describe(const AHardwareBuffer*, AHardwareBuffer_Desc* d) {
  d->width = 1080;
  d->height = 2340;
}
static int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer*, int) { return 0; }

static bool rvg_android_replace_native_window(void*) {
  ++g_mock->replace_window_calls;
  return true;
}

static void rvg_android_set_refresh_hz(double hz) {
  ++g_mock->set_refresh_calls;
  g_mock->last_refresh_hz = hz;
}

#include "../../gpu/host/display_out.hpp"

struct DisplayOutTestPeer {
  static AImageReader* init_reader(DisplayOut& out, uint32_t w, uint32_t h) {
    out.width_ = w;
    out.height_ = h;
    out.reader_ = out.make_reader(&out.window_);
    return out.reader_;
  }
  static void fill_held(DisplayOut& out, int sv0) {
    std::lock_guard<std::mutex> hold(out.lock_);
    out.link_ = sv0;
    out.showing_ = true;
    for (uint32_t seq = 1; seq <= static_cast<uint32_t>(DisplayOut::kImages); ++seq) {
      out.held_[seq] = new AImage{};
    }
  }
  static void trigger_image_available(DisplayOut& out, AImageReader* source) { out.image_available(source); }
  static bool is_retired(DisplayOut& out) {
    std::lock_guard<std::mutex> hold(out.lock_);
    return out.retired_;
  }
  static size_t held_count(DisplayOut& out) {
    std::lock_guard<std::mutex> hold(out.lock_);
    return out.held_.size();
  }
  static bool handle_packet(DisplayOut& out, int fd) { return out.handle_link_packet(fd); }
  static bool replace(DisplayOut& out) { return out.replace_reader(); }
  static AImageReader* reader(DisplayOut& out) {
    std::lock_guard<std::mutex> hold(out.lock_);
    return out.reader_;
  }
  static void cleanup(DisplayOut& out) {
    std::lock_guard<std::mutex> hold(out.lock_);
    for (auto& kv : out.held_) delete kv.second;
    out.held_.clear();
    if (out.reader_) {
      AImageReader_delete(out.reader_);
      out.reader_ = nullptr;
    }
  }
};

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

void test_display_out_usage_and_timeout_recovery() {
  MockState mock;
  g_mock = &mock;
  DisplayOut out(mock_say, std::chrono::milliseconds(50));
  AImageReader* first = DisplayOutTestPeer::init_reader(out, 1080, 2340);
  check(first != nullptr, "make_reader creates an AImageReader");
  check((mock.last_usage & AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT) != 0 &&
            (mock.last_usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE) != 0 &&
            (mock.last_usage & AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY) != 0,
        "make_reader sets GPU_COLOR_OUTPUT | GPU_SAMPLED_IMAGE | COMPOSER_OVERLAY");

  int sv[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0, "created socketpair");
  DisplayOutTestPeer::fill_held(out, sv[0]);

  auto t0 = std::chrono::steady_clock::now();
  DisplayOutTestPeer::trigger_image_available(out, first);
  auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  check(elapsed_ms >= 40 && elapsed_ms < 1000, "image_available unblocks after bounded release timeout");
  check(DisplayOutTestPeer::is_retired(out), "timed-out reader is marked retired");
  check(has_log("timed out waiting for image release"), "timeout logs warning via say_");

  // shutdown(sv[0], SHUT_RDWR) must wake the peer with EOF.
  char b = 0;
  ssize_t n = recv(sv[1], &b, 1, MSG_DONTWAIT);
  check(n == 0, "timeout shuts down link socket so link_loop wakes immediately");
  close(sv[0]);
  close(sv[1]);

  // Simulate link_loop replacing the retired reader.
  check(DisplayOutTestPeer::replace(out), "replace_reader replaces stalled reader cleanly");
  check(!DisplayOutTestPeer::is_retired(out) && DisplayOutTestPeer::held_count(out) == 0,
        "replace_reader clears retired flag and held map");
  check(DisplayOutTestPeer::reader(out) != first && mock.replace_window_calls == 1 && mock.deleted_readers == 1,
        "replace_reader swaps native window and deletes old reader");
  DisplayOutTestPeer::cleanup(out);
}

void test_display_out_refresh_rate_plumbing() {
  MockState mock;
  g_mock = &mock;
  DisplayOut out(mock_say, std::chrono::milliseconds(50));
  int sv[2];
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0, "created socketpair for refresh test");

  // Compatible kDisplayShowing with 120 Hz active refresh rate (120000 mHz).
  DisplayPacket p1 = {kDisplayShowing, 1, 1, kDisplayVersion, 120000u};
  check(send(sv[1], &p1, sizeof p1, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p1), "sent 120 Hz showing packet");
  check(DisplayOutTestPeer::handle_packet(out, sv[0]), "handled 120 Hz showing packet");
  check(mock.set_refresh_calls == 1 && std::fabs(mock.last_refresh_hz - 120.0) < 1e-6,
        "rvg_android_set_refresh_hz invoked with 120.0 Hz");

  // Subsequent display mode change to 60 Hz (60000 mHz).
  DisplayPacket p2 = {kDisplayShowing, 1, 1, kDisplayVersion, 60000u};
  check(send(sv[1], &p2, sizeof p2, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p2), "sent 60 Hz showing packet");
  check(DisplayOutTestPeer::handle_packet(out, sv[0]), "handled 60 Hz showing packet");
  check(mock.set_refresh_calls == 2 && std::fabs(mock.last_refresh_hz - 60.0) < 1e-6,
        "rvg_android_set_refresh_hz updated to 60.0 Hz on display mode change");

  // Unspecified rate (0) and incompatible protocol version must not invoke callback.
  DisplayPacket p3 = {kDisplayShowing, 1, 1, kDisplayVersion, 0u};
  check(send(sv[1], &p3, sizeof p3, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p3), "sent 0 Hz showing packet");
  check(DisplayOutTestPeer::handle_packet(out, sv[0]), "handled 0 Hz showing packet");
  check(mock.set_refresh_calls == 2, "unspecified refresh rate (0) does not invoke callback");

  DisplayPacket p4 = {kDisplayShowing, 1, 1, 0u, 90000u};
  check(send(sv[1], &p4, sizeof p4, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof p4), "sent incompatible packet");
  check(DisplayOutTestPeer::handle_packet(out, sv[0]), "handled incompatible showing packet");
  check(mock.set_refresh_calls == 2, "incompatible protocol version does not invoke callback");

  close(sv[0]);
  close(sv[1]);
}

void test_lru_cache_eviction() {
  constexpr int kCap = 16;
  DisplayCacheEntry entries[kCap] = {};
  uint64_t clock = 0;

  // Fill all 16 slots with IDs 100..115.
  for (int i = 0; i < kCap; ++i) {
    int slot = display_cache_select_slot(entries, kCap, static_cast<uint64_t>(100 + i), 0, 0);
    check(slot == i, "empty slot selected in order");
    entries[slot] = {static_cast<uint64_t>(100 + i), ++clock, 1};
  }

  // Re-inserting an existing ID reuses its exact slot without evicting anything.
  int existing = display_cache_select_slot(entries, kCap, 105, 1, 100);
  check(existing == 5, "existing buffer ID reuses its slot");

  // Buffer 100 is the oldest (last_used == 1), AND it is the active on-screen buffer.
  // Inserting a new ID 200 (note 200 % 16 == 8, and 100 is oldest) must NOT evict active ID 100;
  // it must evict the oldest non-active entry (slot 1, ID 101, last_used == 2).
  int evicted = display_cache_select_slot(entries, kCap, 200, 1, 100);
  check(evicted == 1, "LRU eviction protects active on-screen buffer even when oldest");
  entries[evicted] = {200, ++clock, 1};

  // Touch slot 2 (ID 102) so slot 3 (ID 103) becomes the oldest non-active slot.
  entries[2].last_used = ++clock;
  // Even if new ID's modulo collides with active ID 100 (e.g. 116 % 16 == 4, 100 + 16 = 116),
  // LRU picks slot 3 (ID 103), not id % 16.
  int evicted2 = display_cache_select_slot(entries, kCap, 116, 1, 100);
  check(evicted2 == 3, "LRU eviction chooses least-recently-used non-active slot instead of id % kBuffers");
}

}  // namespace

int main() {
  test_display_out_usage_and_timeout_recovery();
  test_display_out_refresh_rate_plumbing();
  test_lru_cache_eviction();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
