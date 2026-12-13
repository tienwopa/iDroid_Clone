// SPDX-License-Identifier: GPL-3.0-or-later
// Exercises ikernel's native kevent entry point with Linux socketpairs, futexes and timers.
#include "../../kernel/kevent.h"
#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/lock.h"
#include "../../kernel/log.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/threads.h"

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
ThreadHost* current_thread() { return nullptr; }
namespace proc {
std::atomic<uint32_t>* events_word() { static std::atomic<uint32_t> word{}; return &word; }
bool poll_children() { return false; }
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*) { std::abort(); }
int32_t self_pid() { return getpid(); }
}
namespace shm {
bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t, bool* interrupted) {
  const int result = futex_call(word, FUTEX_WAIT_PRIVATE, static_cast<int>(expect));
  if (interrupted) *interrupted = result < 0 && errno == EINTR;
  return true;
}
}
namespace commpage {
uint64_t absolute_time() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec * kFrequency + now.tv_nsec * kTimebaseDenom / kTimebaseNumer;
}
}
namespace threads {
void kevent_request(bool) { std::abort(); }
void workloop_request(uint64_t, int32_t) { std::abort(); }
}
namespace ipc {
void clear_ready_hook(uint32_t) { std::abort(); }
void set_ready_hook(uint32_t, ReadyHook, uint64_t) { std::abort(); }
bool peek(uint32_t, uint32_t*, uint32_t*) { std::abort(); }
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, bool, KeventMessage&) { std::abort(); }
}
}

namespace kev = idroid::kevent;
struct Event {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  uint32_t fflags;
  int64_t data;
  uint64_t udata;
};
static_assert(sizeof(Event) == 32);
constexpr int16_t read_filter = -1, timer_filter = -7;
constexpr uint16_t add = 1, remove_note = 2, once = 0x10, receipt = 0x40, error = 0x4000;

static int changes(int q, Event* change, Event* result, bool wait = false) {
  timespec timeout{wait ? 2 : 0, 0};
  uint64_t args[] = {static_cast<uint64_t>(q), reinterpret_cast<uintptr_t>(change), change != nullptr,
                     reinterpret_cast<uintptr_t>(result), result != nullptr, reinterpret_cast<uintptr_t>(&timeout)};
  idroid::trap::Ctx ctx{};
  auto r = kev::kevent(ctx, 363, args);
  assert(!r.err);
  return static_cast<int>(r.v0);
}

static void change(int q, Event e, int expected_error = 0) {
  Event result{};
  e.flags |= receipt;
  assert(changes(q, &e, &result) == 1 && result.flags == error && result.data == expected_error);
}

static void receive(int q, int16_t kind, uint64_t cookie) {
  Event result{};
  assert(changes(q, nullptr, &result, true) == 1);
  assert(result.filter == kind && result.udata == cookie && result.data > 0);
}

int main() {
  auto first = kev::kqueue_create(), other = kev::kqueue_create();
  assert(!first.err && !other.err);
  int q = first.v0, q2 = other.v0;
  int a[2], b[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
  int fd = a[0];
  int high = fcntl(b[0], F_DUPFD_CLOEXEC, fd + 1024);
  if (high < 0) high = dup(b[0]);
  assert(high >= 0);
  change(q, {uint64_t(high), read_filter, add | once, 0, 0, 99});
  change(q, {uint64_t(fd), read_filter, add | once, 0, 0, 10});
  change(q2, {uint64_t(fd), read_filter, add | once, 0, 0, 20});
  assert(write(a[1], "a", 1) == 1);
  receive(q, read_filter, 10);
  receive(q2, read_filter, 20);
  char byte;
  assert(read(fd, &byte, 1) == 1);
  change(q, {uint64_t(fd), read_filter, add, 0, 0, 30});
  kev::fd_closed(fd);
  close(fd);
  assert(dup2(b[0], fd) == fd);
  change(q, {uint64_t(fd), read_filter, remove_note, 0, 0, 0}, 2);
  assert(write(b[1], "b", 1) == 1);
  receive(q, read_filter, 99);
  change(q, {uint64_t(fd), read_filter, add | once, 0, 0, 40});
  receive(q, read_filter, 40);
  assert(read(fd, &byte, 1) == 1);
  change(q, {uint64_t(fd), read_filter, add, 0, 0, 50});

  change(q, {7, timer_filter, add | once, 0, 60000, 60});
  change(q, {7, timer_filter, add | once, 0, 2, 60});
  receive(q, timer_filter, 60);
  change(q, {8, timer_filter, add, 0, 1, 70});
  receive(q, timer_filter, 70);
  change(q, {8, timer_filter, remove_note, 0, 0, 0});
  Event result{};
  assert(changes(q, nullptr, &result) == 0);
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    kev::reset_after_fork();
    auto own = kev::kqueue_create();
    assert(!own.err);
    change(own.v0, {uint64_t(fd), read_filter, add | once, 0, 0, 80});
    assert(write(b[1], "c", 1) == 1);
    receive(own.v0, read_filter, 80);
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  receive(q, read_filter, 50);
  puts("kevent descriptor lifecycle, timer rearm and fork passed");
}
