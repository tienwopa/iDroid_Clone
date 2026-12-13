// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach message passing (kernel/ipc.cpp): a round trip of a complex message
// carrying one out-of-line memory descriptor. The received descriptor's deallocate bit
// says whether the receiver owns the memory, as XNU's ipc_kmsg_deflate_memory_descriptor
// sets it: deallocate is true for a virtual copy and false for a physical one
// (mach_msg_destroy frees the memory only when it is true).
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/kevent.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}

// Most fixtures feed IPC and kqueue synchronously. Only the timer fixture uses a worker.
std::atomic<bool> start_workers{false};
std::atomic<uint32_t> worker_starts{0};
int create_host_thread(pthread_t* t, const pthread_attr_t* a, void* (*main)(void*), void* arg) {
  if (!start_workers.load()) return -1;
  ++worker_starts;
  return pthread_create(t, a, main, arg);
}
ThreadHost* current_thread() { return nullptr; }
namespace threads {
void kevent_request(bool) { std::abort(); }
void workloop_request(uint64_t, int32_t) { std::abort(); }
}
namespace commpage {
uint64_t absolute_time() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * kFrequency + ts.tv_nsec * kTimebaseDenom / kTimebaseNumer;
}
}
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  void* p = calloc(1, size ? size : 1);
  if (!p) return 12;  // ENOMEM
  *addr = reinterpret_cast<uint64_t>(p);
  return 0;
}
int deallocate(uint64_t addr, uint64_t size) {
  (void)size;
  free(reinterpret_cast<void*>(addr));
  return 0;
}
}  // namespace vm
namespace proc {
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t asid() { return 100000; }
std::atomic<uint32_t>* events_word() { static std::atomic<uint32_t> word{}; return &word; }
bool poll_children() { return false; }
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*) { std::abort(); }
int32_t self_pid() { return getpid(); }
}  // namespace proc
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
}  // namespace trap
namespace gpu {
void event_port_gone(uint64_t) {}
}
namespace memobj {
void port_gone(uint64_t) {}
void task_gone(int) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace mig {
// MIG replies for testing the IPC send/receive path without the rest of ikernel.
constexpr uint32_t kEchoRequest = 0x5a01;
constexpr uint32_t kPortRequest = 0x5a02;
bool parse(Request& rq) { return (rq.id == kEchoRequest || rq.id == kPortRequest) && rq.size == 28; }
uint64_t serve(trap::Ctx&, Kobj, const Request& rq, uint8_t* out, uint32_t cap, uint32_t* out_size,
               uint64_t* reply_notifier) {
  *reply_notifier = 0;
  if (rq.id == kPortRequest) {
    // One null send right.
    const uint32_t message[] = {0x80000000u | (18 << 8), 40, 0, rq.local, 0, rq.id + 100, 1, 0, 0, 17 << 16};
    memcpy(out, message, sizeof message);
    *out_size = sizeof message;
    return 0;
  }
  uint32_t size;
  memcpy(&size, rq.body, sizeof size);
  if (size < 24 || size > cap) std::abort();
  uint32_t header[] = {18 << 8, size, 0, rq.local, 0, rq.id + 100};
  memcpy(out, header, sizeof header);
  for (uint32_t i = sizeof header; i < size; ++i) out[i] = static_cast<uint8_t>(i);
  *out_size = size;
  return 0;
}
}  // namespace mig
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

struct Received {
  uint32_t size, copy, type, deallocate;
  uint64_t address;
};

// Sends one complex message with an OOL memory descriptor (copy option `copy`, the
// sender keeps the memory) to `port`, receives it, and reports the descriptor as the
// receiver sees it.
static Received roundtrip(uint32_t port, uint32_t copy, uint32_t payload_size) {
  static uint8_t payload[256];
  for (uint32_t i = 0; i < payload_size; ++i) payload[i] = static_cast<uint8_t>(i * 7 + 1);

  uint8_t msg[24 + 4 + 16 + 8] = {};
  uint32_t bits = 0x80000000u | 20;  // MACH_MSGH_BITS_COMPLEX, remote MAKE_SEND
  uint32_t size = sizeof msg, remote = port, local = 0, id = 0x4242, ndesc = 1;
  uint64_t address = reinterpret_cast<uint64_t>(payload);
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &size, 4);
  memcpy(msg + 8, &remote, 4);
  memcpy(msg + 12, &local, 4);
  memcpy(msg + 20, &id, 4);
  memcpy(msg + 24, &ndesc, 4);
  memcpy(msg + 28, &address, 8);
  msg[28 + 8] = 0;  // deallocate: the sender keeps its memory
  msg[28 + 9] = static_cast<uint8_t>(copy);
  msg[28 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
  memcpy(msg + 28 + 12, &payload_size, 4);

  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = bits;
  a.send_size = size;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  uint64_t r = ipc::mach_msg(ctx, a);
  check(r == ipc::MACH_MSG_SUCCESS, "send");

  uint8_t rcv[512 + 68] = {};
  ipc::MsgArgs b{};
  b.options = 2;  // MACH_RCV_MSG
  b.buf = reinterpret_cast<uint64_t>(rcv);
  b.rcv_size = sizeof rcv;
  b.rcv_name = port;
  r = ipc::mach_msg(ctx, b);
  check(r == ipc::MACH_MSG_SUCCESS, "receive");

  Received got{};
  uint32_t rbits, rsize, rndesc;
  memcpy(&rbits, rcv, 4);
  memcpy(&rsize, rcv + 4, 4);
  memcpy(&rndesc, rcv + 24, 4);
  check((rbits & 0x80000000u) != 0, "received complex");
  check(rsize == size, "received size");
  check(rndesc == 1, "received descriptor count");
  memcpy(&got.address, rcv + 28, 8);
  got.deallocate = rcv[28 + 8];
  got.copy = rcv[28 + 9];
  got.type = rcv[28 + 11];
  memcpy(&got.size, rcv + 28 + 12, 4);
  check(got.type == 1 && got.copy == copy && got.size == payload_size, "received descriptor");
  if (got.address) {
    check(memcmp(reinterpret_cast<void*>(got.address), payload, payload_size) == 0, "received memory");
    vm::deallocate(got.address, got.size);
  }
  uint32_t trailer_size;
  memcpy(&trailer_size, rcv + rsize + 4, 4);
  check(trailer_size == 8, "received trailer");
  return got;
}

struct QosEvent {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags, xflags;
  int64_t data;
  uint64_t ext[4];
};
static_assert(sizeof(QosEvent) == 72);

static void send_header(uint32_t port, uint32_t id) {
  uint32_t header[6] = {20, sizeof header, port, 0, 0, id};
  if (ipc::kernel_send(port, 20, reinterpret_cast<uint8_t*>(header), sizeof header)) std::abort();
}

static void check_kernel_replies() {
  trap::Ctx ctx{};
  uint32_t server = ipc::kobject_port(mig::Kobj::kIoConnect, 1);
  uint32_t direct = ipc::port_allocate(1), queued = ipc::port_allocate(1);
  ipc::port_set_context(direct, 0xabcd123400000001ull);
  ipc::port_set_context(queued, 0xabcd123400000001ull);
  uint32_t first[1050]{}, second[1050]{};
  ipc::MsgArgs a{};
  a.bits = 19 | (21 << 8);  // COPY_SEND, MAKE_SEND_ONCE
  a.send_size = 28;
  a.remote = server;
  a.id = mig::kEchoRequest;
  auto call = [&](uint32_t* buf, uint32_t port, uint32_t options, uint32_t size, uint32_t cap, uint32_t set = 0) {
    a.buf = reinterpret_cast<uint64_t>(buf);
    a.local = port;
    a.rcv_name = set ? set : port;
    a.options = options;
    a.rcv_size = cap;
    if (options & 1) buf[6] = size;
    return ipc::mach_msg(ctx, a);
  };
  for (unsigned t = 0; t < 8; ++t) {
    for (uint32_t size : {24u, 52u, 4096u}) {
      memset(first, 0x5c, sizeof first);
      memset(second, 0x5c, sizeof second);
      if (call(first, direct, 3 | (t << 24), size, sizeof first) ||
          call(second, queued, 1, size, 0) || call(second, queued, 2 | (t << 24), 0, sizeof second))
        std::abort();
      if (first[3] != direct || second[3] != queued) std::abort();
      second[3] = direct;
      check(!memcmp(first, second, sizeof first), "synchronous and queued MIG reply bytes match");
    }
  }
  send_header(direct, 77);
  check(!call(first, direct, 3, 52, sizeof first) && first[5] == 77 &&
        !call(first, direct, 2, 0, sizeof first) && first[5] == a.id + 100, "queued message precedes MIG reply");
  check(call(first, direct, 3 | 4, 52, 32) == ipc::MACH_RCV_TOO_LARGE &&
        !call(first, direct, 2, 0, sizeof first) && first[1] == 52, "short LARGE receive keeps MIG reply");
  uint32_t set = ipc::port_allocate(3);
  if (ipc::port_insert_member(direct, set)) std::abort();
  check(!call(first, direct, 3, 52, sizeof first, set) && first[3] == direct &&
        !ipc::peek(set, nullptr, nullptr), "MIG reply received through a port set");
  ipc::port_mod_refs(set, 3, -1);
  a.id = mig::kPortRequest;
  check(!call(first, direct, 3, 0, sizeof first) && first[0] == (0x80000000u | (18 << 8)) &&
        first[1] == 40 && first[6] == 1 && first[7] == 0 && first[9] == (17 << 16),
        "MIG reply carrying a port descriptor goes through copyout");
  const proc::Cred saved = proc::cred();
  proc::cred() = {11, 12, 13, 21, 22, 23};
  a.id = mig::kEchoRequest;
  const int32_t kernel_token[] = {-1, 0, 0, 0, 0, 0, 100000, 1};
  check(!call(first, direct, 3 | (3 << 24), 52, sizeof first) &&
        !memcmp(first + (52 + 20) / 4, kernel_token, sizeof kernel_token), "MIG reply has the kernel audit token");
  a.buf = reinterpret_cast<uint64_t>(first);
  a.bits = 20;  // MAKE_SEND
  a.remote = a.rcv_name = direct;
  a.local = 0;
  a.options = 1;
  a.send_size = 24;
  if (ipc::mach_msg(ctx, a)) std::abort();
  proc::cred() = saved;
  a.options = 2 | (3 << 24);
  const int32_t guest_token[] = {-1, 12, 22, 11, 21, getpid(), 100000, 1};
  check(!ipc::mach_msg(ctx, a) && !memcmp(first + (24 + 20) / 4, guest_token, sizeof guest_token),
        "queued guest message has the audit identity at send time");
  ipc::port_mod_refs(direct, 1, -1);
  ipc::port_mod_refs(queued, 1, -1);
  ipc::port_deallocate(server);
}

static void check_kevent_area(uint64_t q, bool stack, unsigned trailer, unsigned bytes) {
  uint32_t ports[2] = {ipc::port_allocate(1), ipc::port_allocate(1)};
  QosEvent add[2]{}, out[2]{};
  for (int i = 0; i < 2; ++i) {
    send_header(ports[i], 100 + i);
    add[i].ident = ports[i];
    add[i].filter = -8;  // EVFILT_MACHPORT
    add[i].flags = 0x11; // EV_ADD | EV_ONESHOT
    add[i].fflags = 2 | (trailer << 24);  // MACH_RCV_MSG and requested trailer
  }
  uint8_t area[256];
  memset(area, 0xcc, sizeof area);
  uint64_t base = reinterpret_cast<uint64_t>(area + 8);
  const uint64_t span = 24 + bytes;
  uint64_t left = span * 2;
  uint64_t args[] = {q, reinterpret_cast<uint64_t>(add), 2, reinterpret_cast<uint64_t>(out), 2,
                     base, reinterpret_cast<uint64_t>(&left), stack ? 9u : 1u};
  trap::Ctx ctx{};
  auto r = kevent::kevent(ctx, 374, args);
  bool ok = !r.err && r.v0 == 2 && left == 0;
  for (int i = 0; ok && i < 2; ++i) {
    const uint64_t address = base + (stack ? 1 - i : i) * span;
    uint32_t words[8];
    memcpy(words, reinterpret_cast<void*>(address), sizeof words);
    ok = out[i].fflags == 0 && out[i].ext[0] == address && out[i].ext[1] == span &&
         words[1] == 24 && words[3] == out[i].ident && words[5] == (out[i].ident == ports[0] ? 100u : 101u) &&
         words[6] == 0 && words[7] == bytes;
  }
  check(ok && area[7] == 0xcc && area[8 + span * 2] == 0xcc,
        stack ? "two stacked messages and their trailers" : "two forward messages and their trailers");
}

static void check_set_receive() {
  uint32_t set = ipc::port_allocate(3);
  uint32_t a = ipc::port_allocate(1), b = ipc::port_allocate(1);
  if (ipc::port_insert_member(a, set) || ipc::port_insert_member(b, set)) std::abort();
  send_header(a, 5);
  send_header(a, 6);
  send_header(b, 7);
  uint32_t buf[8]{};
  auto addr = reinterpret_cast<uint64_t>(buf);
  ipc::KeventMessage m;
  check(ipc::receive_into(set, 2, addr, sizeof buf - 1, true, m) == ipc::MACH_RCV_TOO_LARGE &&
        m.member == a && m.size == sizeof buf && m.more && !buf[1], "short area keeps message and identifies member");
  for (uint32_t id : {7u, 5u, 6u})
    check(ipc::receive_into(set, 2, addr, sizeof buf, false, m) == 0 &&
          buf[5] == id && m.more == (id != 6), "size query gives the next ready member a turn");
  check(ipc::receive_into(set, 2, addr, sizeof buf, false, m) == ipc::MACH_RCV_TIMED_OUT &&
        !m.size && !m.more, "empty set");
}

static void check_concurrent_receive() {
  constexpr unsigned count = 512;
  const uint32_t set = ipc::port_allocate(3);
  const uint32_t ports[] = {ipc::port_allocate(1), ipc::port_allocate(1)};
  for (auto port : ports) if (ipc::port_insert_member(port, set)) std::abort();
  std::atomic<unsigned> seen[count]{}, delivered{0};
  std::thread workers[4];
  for (auto& worker : workers) {
    worker = std::thread([&] {
      while (delivered.load() < count) {
        uint32_t buf[8]{};
        ipc::KeventMessage m;
        auto r = ipc::receive_into(set, 2, reinterpret_cast<uint64_t>(buf), sizeof buf, false, m);
        if (r == ipc::MACH_RCV_TIMED_OUT) { std::this_thread::yield(); continue; }
        if (r || buf[5] >= count || buf[3] != ports[buf[5] % 2] || seen[buf[5]].fetch_add(1)) std::abort();
        ++delivered;
      }
    });
  }
  for (unsigned i = 0; i < count; ++i) send_header(ports[i % 2], i);
  for (auto& worker : workers) worker.join();
  check(delivered.load() == count, "concurrent port-set delivery");
}

static void check_set_membership_changes() {
  uint32_t set = ipc::port_allocate(3), other = ipc::port_allocate(3);
  uint32_t ports[4101];  // grow the membership array with queued messages
  for (unsigned i = 0; i < std::size(ports); ++i) {
    ports[i] = ipc::port_allocate(1);
    if (ipc::port_insert_member(ports[i], set)) std::abort();
    if (i == 63 || i == 4095) send_header(ports[i], i);
  }
  auto first = [](uint32_t s) {
    uint32_t id = 0;
    return ipc::peek(s, nullptr, &id) ? id : 0;
  };
  auto take = [](uint32_t s, uint32_t port, bool more) {
    uint32_t buf[8]{};
    ipc::KeventMessage m;
    return !ipc::receive_into(s, 2, reinterpret_cast<uint64_t>(buf), sizeof buf, false, m)
        && buf[3] == port && m.more == more;
  };
  check(take(set, ports[63], true) && take(set, ports[4095], false), "ready members survive set growth");
  for (unsigned i : {4100u, 4096u, 64u}) send_header(ports[i], i);
  if (ipc::port_insert_member(ports[4100], other)) std::abort();
  check(first(set) == ports[4100] && first(other) == ports[4100], "register a queued port in a second set");
  // Removing an empty member swaps the last (ready) member into its slot.
  if (ipc::port_extract_member(ports[0], set)) std::abort();
  check(first(set) == ports[4100] && take(other, ports[4100], false) && first(set) == ports[4096],
        "compacted slot stays ordered and draining one set updates the other");
  if (ipc::port_move_member(ports[64], other)) std::abort();
  check(first(set) == ports[4096] && first(other) == ports[64], "move a queued receive right");
  // A short receive without MACH_RCV_LARGE consumes the message.
  uint32_t header[6]{};
  ipc::MsgArgs args{};
  args.options = 2 | 0x100;
  args.rcv_name = ports[64];
  args.buf = reinterpret_cast<uint64_t>(header);
  args.rcv_size = sizeof header;
  trap::Ctx ctx{};
  check(ipc::mach_msg(ctx, args) == ipc::MACH_RCV_TOO_LARGE && !first(other), "short destructive receive clears readiness");
  if (ipc::port_insert_member(ports[4096], other) || ipc::port_mod_refs(ports[4096], 1, -1)) std::abort();
  check(!first(set) && !first(other), "destroying a queued port clears every membership");
  send_header(ports[4100], 1);
  if (ipc::port_mod_refs(set, 3, -1)) std::abort();
  check(take(other, ports[4100], false), "destroying a set keeps the other set's binding");
}

static void check_cross_process_set() {
  uint32_t set = ipc::port_allocate(3), port = ipc::port_allocate(1);
  int owner = ipc::current_task();
  if (ipc::port_insert_member(port, set) || ipc::special_port_set(owner, 4, port)) std::abort();
  pid_t child = fork();
  if (child < 0) std::abort();
  trap::Ctx ctx{};
  ipc::MsgArgs msg{};
  constexpr unsigned body_words[] = {0, 1, 5, 6, 7, 8, 32};
  uint32_t buf[6 + 32 + 2]{};
  msg.buf = reinterpret_cast<uint64_t>(buf);
  if (!child) {
    int sender = ipc::task_create_for_spawn(getpid(), owner);
    if (sender < 0) _exit(1);
    ipc::become_task(sender);
    if (ipc::special_port_get(sender, 4, &msg.remote) || !msg.remote) _exit(2);
    msg.options = 1;
    msg.bits = 19;  // COPY_SEND
    for (unsigned i = 0; i < 128; ++i) {
      msg.id = i;
      unsigned words = body_words[i % std::size(body_words)];
      msg.send_size = 24 + 4 * words;
      for (unsigned j = 0; j < words; ++j) buf[6 + j] = (i << 16) | j;
      if (ipc::mach_msg(ctx, msg)) _exit(3);
    }
    ipc::task_destroy(sender, getpid());
    _exit(0);
  }
  msg.options = 2 | 0x100;
  msg.rcv_name = set;
  msg.rcv_size = sizeof buf;
  msg.timeout_ms = 2000;
  bool delivered = true;
  for (unsigned i = 0; i < 128 && delivered; ++i) {
    unsigned words = body_words[i % std::size(body_words)];
    delivered = !ipc::mach_msg(ctx, msg) && buf[5] == i && buf[3] == port && buf[1] == 24 + 4 * words;
    for (unsigned j = 0; j < words; ++j) delivered &= buf[6 + j] == ((i << 16) | j);
  }
  int status;
  if (waitpid(child, &status, 0) != child) std::abort();
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0 && delivered && !ipc::peek(set, nullptr, nullptr),
        "cross-process Mach send wakes port-set receive in order");
}

static void check_mach_timers() {
  uint32_t timer = ipc::mk_timer_create();
  check(ipc::mk_timer_arm(timer, 0) == 6, "timer worker start failure is retryable");
  start_workers.store(true);
  uint64_t late = commpage::absolute_time() + 30 * commpage::kFrequency;
  std::thread armers[8];
  for (auto& th : armers) th = std::thread([&] {
    if (ipc::mk_timer_arm(timer, late)) std::abort();
  });
  for (auto& th : armers) th.join();
  check(worker_starts == 1, "concurrent timer arms start one worker");
  uint32_t buf[16]{};
  ipc::MsgArgs r{};
  r.options = 2 | 0x100;
  r.buf = reinterpret_cast<uint64_t>(buf);
  r.rcv_name = timer;
  r.rcv_size = sizeof buf;
  r.timeout_ms = 2000;
  trap::Ctx ctx{};
  uint64_t when = commpage::absolute_time() + commpage::kFrequency / 100;
  check(!ipc::mk_timer_arm(timer, when) && !ipc::mach_msg(ctx, r) &&
        commpage::absolute_time() >= when && buf[1] == 48 && buf[3] == timer, "earlier timer deadline fires");
  memset(buf, 0xff, sizeof buf);
  const uint32_t zero_body[6]{};
  check(!ipc::mk_timer_arm(timer, 0) && !ipc::mach_msg(ctx, r) && buf[1] == 48 &&
        !memcmp(buf + 6, zero_body, sizeof zero_body), "zero deadline delivers a zero-filled expiry");
  uint64_t reported = 0;
  check(!ipc::mk_timer_arm(timer, UINT64_MAX) && !ipc::mk_timer_cancel(timer, &reported) && reported == UINT64_MAX,
        "maximum deadline survives cancellation");
  r.timeout_ms = 0;
  check(ipc::mach_msg(ctx, r) == ipc::MACH_RCV_TIMED_OUT && !ipc::mk_timer_cancel(timer, &reported) && !reported,
        "cancelled timer has no pending message");
  check(!ipc::mk_timer_destroy(timer), "destroy timer");
}

int main() {
  alarm(30);
  shm::init();
  ipc::init(static_cast<int32_t>(getpid()));
  uint32_t port = ipc::port_allocate(1);  // MACH_PORT_RIGHT_RECEIVE

  Received virt = roundtrip(port, 1, 64);  // MACH_MSG_VIRTUAL_COPY
  check(virt.deallocate == 1, "virtual copy: receiver deallocates");

  Received phys = roundtrip(port, 0, 64);  // MACH_MSG_PHYSICAL_COPY
  check(phys.deallocate == 0, "physical copy: receiver keeps it");

  // A watcher wins the race with failed-spawn cleanup. The parent then
  // attempts to tear down the same slot after another child has taken it.
  int first = ipc::task_create_for_spawn(101, ipc::current_task());
  check(first >= 0, "allocate first task");
  if (first >= 0) {
    ipc::task_destroy(first, 101);
    int next = ipc::task_create_for_spawn(102, ipc::current_task());
    check(next == first, "reuse task slot");
    ipc::task_destroy(first, 101);
    check(ipc::pid_of_task(next) == 102 && ipc::task_port_name(next, 102) != 0,
          "late cleanup preserves the new task and its port");
    if (next >= 0) ipc::task_destroy(next, 102);
    check(ipc::pid_of_task(next) == -1, "current owner can retire task");
  }

  const unsigned trailers[] = {8, 12, 20, 52, 60, 68, 68, 68};
  auto q = kevent::kqueue_create();
  if (q.err) std::abort();
  for (unsigned t = 0; t < 8; ++t) {
    check_kevent_area(q.v0, false, t, trailers[t]);
    check_kevent_area(q.v0, true, t, trailers[t]);
  }
  kevent::fd_closed(q.v0);
  close(static_cast<int>(q.v0));
  check_set_receive();
  check_set_membership_changes();
  check_cross_process_set();
  check_kernel_replies();
  check_concurrent_receive();
  check_mach_timers();
  if (failures) {
    fprintf(stderr, "msgtest: %d failed\n", failures);
    return 1;
  }
  printf("msgtest: all ok\n");
  return 0;
}
