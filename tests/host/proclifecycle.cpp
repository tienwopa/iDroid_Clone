// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the real process/IPC tables with Linux children, without an iOS firmware.
// Including the implementations lets this test hold publication at deterministic points;
// discarded guest-entry paths are removed by --gc-sections (scripts/test-host.sh).
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kernel/proc.cpp"
#include "../../kernel/ipc.cpp"
#include "../../kernel/mig.cpp"

// No guest signal-entry wrapper is needed by these native host threads.
namespace idroid {
bool test_autoreap;
std::atomic<int> thread_error{0};
std::atomic<int> thread_attempts{0};
bool test_signal_pending;
bool guest_sigchld_autoreap() { return test_autoreap; }
bool guest_signal_has_pending(ThreadHost*) { return test_signal_pending; }
namespace torch {
void on_process_exit() {}
void release_process(int32_t) {}
}
namespace memobj { void task_gone(int) {} }
int create_host_thread(pthread_t* th, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  ++thread_attempts;
  if (int err = thread_error.exchange(0)) return err;
  return pthread_create(th, attr, fn, arg);
}
}

// These resource kinds are not used here. Fail if a teardown unexpectedly reaches one.
namespace idroid::iosurface { void port_gone(uint32_t) { fatal("unexpected IOSurface"); } }
namespace idroid::memobj { void port_gone(uint64_t) { fatal("unexpected memory entry"); } }
namespace idroid::gpu { void event_port_gone(uint64_t) { fatal("unexpected GPU event"); } }

namespace {
namespace p = idroid::proc;
namespace ipc = idroid::ipc;
namespace shm = idroid::shm;
namespace d = idroid::darwin;
using idroid::trap::Sys;

void check(bool ok, const char* why) {
  if (!ok) idroid::fatal("FAILED: %s", why);
}
void byte(int fd, bool write_it) {
  char b = 1;
  ssize_t n;
  do { n = write_it ? ::write(fd, &b, 1) : ::read(fd, &b, 1); } while (n < 0 && errno == EINTR);
  check(n == 1, "pipe handshake");
}
Sys wait_guest(int32_t pid, int options, int* status) {
  idroid::trap::Ctx ctx{};
  uint64_t args[4] = {static_cast<uint64_t>(pid), reinterpret_cast<uint64_t>(status),
                      static_cast<uint64_t>(options), 0};
  return p::wait4(ctx, args);
}

uint32_t retained_port;
int32_t baseline_refs;
struct Child { int slot, task; int32_t pid; pid_t host; int ready, go; };

Child reserve_child(bool pending, int parent_slot = 0) {
  Child c{};
  {
    shm::Hold h(p::g->lock);
    c.slot = -1;
    for (int i = 1; i < p::kMaxProcs; ++i)
      if (!p::g->procs[i].used) { c.slot = i; break; }
    check(c.slot >= 0, "free process slot");
    c.pid = p::g->next_pid++;
    c.task = ipc::task_create_for_spawn(c.pid, p::g->procs[parent_slot].task);
    check(c.task >= 0, "new IPC task");
    auto& proc = p::g->procs[c.slot];
    memset(static_cast<void*>(&proc), 0, sizeof proc);
    proc.used = true;
    proc.pid = c.pid;
    proc.ppid = p::g->procs[parent_slot].pid;
    proc.parent_slot = parent_slot;
    proc.pgid = p::g->procs[parent_slot].pgid;
    proc.task = c.task;
    proc.spawn_pending = pending;
  }
  return c;
}
Child child(bool pending, bool report_before_gate, int report = 17 << 8, int code = 17) {
  Child c = reserve_child(pending);
  int ready[2], go[2];
  check(pipe(ready) == 0 && pipe(go) == 0, "pipes");
  c.host = ::fork();
  check(c.host >= 0, "fork host child");
  if (c.host == 0) {
    close(ready[0]); close(go[1]);
    p::g_self = c.slot;
    ipc::become_task(c.task);
    if (report_before_gate) p::on_exit(report);
    byte(ready[1], true);
    byte(go[0], false);
    if (!report_before_gate) p::on_exit(report);
    _exit(code);
  }
  close(ready[1]); close(go[0]);
  c.ready = ready[0]; c.go = go[1];
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = c.host;
  }
  byte(c.ready, false);
  close(c.ready);
  return c;
}
void publish(const Child& c) {
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].spawn_pending = false;
  }
  shm::wake_all(&p::self().child_events);
}
void host_ended(const Child& c) {
  siginfo_t si{};
  int r;
  do { r = waitid(P_PID, c.host, &si, WEXITED | WNOWAIT); } while (r < 0 && errno == EINTR);
  check(r == 0 && si.si_pid == c.host, "host exit without consuming status");
}
void refs(int32_t expected) {
  ipc::IpcHold h;
  check(ipc::g->ports[retained_port].srights == expected, "another task's send rights preserved");
}

void pending_waits() {
  Child c = child(true, false);
  int status = 0x123456;
  for (int32_t pid : {-1, c.pid}) {
    Sys r = wait_guest(pid, WNOHANG, &status);
    check(r.err == 0 && r.v0 == 0 && status == 0x123456, "pending child is not ECHILD or reaped");
  }
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = 0;
  }
  check(wait_guest(-1, WNOHANG, &status).err == 0, "child before host PID publication exists");
  check(p::poll_children(), "pending publication keeps process watcher polling");
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = c.host;
  }
  // Even a host zombie's status belongs to the spawning thread until publication.
  byte(c.go, true); close(c.go);
  host_ended(c);
  Sys pending = wait_guest(-1, WNOHANG, &status);
  check(pending.err == 0 && pending.v0 == 0, "pending zombie not consumed");
  check(p::poll_children(), "pending zombie remains owned by spawn");
  check(ipc::pid_of_task(c.task) == c.pid, "pending task not destroyed by observer");
  publish(c);
  Sys r = wait_guest(-1, 0, &status);
  check(r.err == 0 && r.v0 == static_cast<uint64_t>(c.pid) && status == (17 << 8), "published child reaped");
  refs(baseline_refs);
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "no children means ECHILD");
  puts("ok pending publication, wildcard/specific WNOHANG and host-PID publication");
}

void pending_autoreap() {
  Child held = child(true, false);
  Child other = child(false, false);
  {
    shm::Hold h(p::g->lock);
    p::g->procs[other.slot].pgid = other.pid;
  }
  int status = 123;
  idroid::test_signal_pending = true;
  check(wait_guest(0, 0, &status).err == d::EINTR_, "blocking wait interrupted by guest signal");
  idroid::test_signal_pending = false;
  byte(held.go, true); close(held.go);
  byte(other.go, true); close(other.go);
  host_ended(held);
  host_ended(other);
  check(wait_guest(0, WNOHANG, &status).v0 == 0 && status == 123, "wait for own group skips other group");
  check(wait_guest(-999999, WNOHANG, &status).err == d::ECHILD_, "absent group has no children");
  idroid::test_autoreap = true;
  Sys r = wait_guest(-1, WNOHANG, &status);
  check(!r.err && !r.v0 && status == 123, "autoreap leaves pending child visible");
  check(ipc::pid_of_task(other.task) == -1, "autoreap retires other task");
  check(ipc::pid_of_task(held.task) == held.pid, "autoreap preserves spawn ownership");
  host_ended(held);
  publish(held);
  check(wait_guest(-1, WNOHANG, &status).err == d::ECHILD_, "autoreap collects published child");
  idroid::test_autoreap = false;
  refs(baseline_refs);
  puts("ok SIGCHLD autoreap, process groups and pending guest signals");
}

struct Waiter { int32_t pid; Sys result; int status; std::atomic<bool> entered{false}; };
void* wait_thread(void* arg) {
  auto& w = *static_cast<Waiter*>(arg);
  w.entered.store(true, std::memory_order_release);
  w.result = wait_guest(w.pid, 0, &w.status);
  return nullptr;
}
void blocking_wait(int32_t selector) {
  Child c = child(true, false);
  Waiter w{};
  w.pid = selector > 0 ? c.pid : -1;
  pthread_t th;
  check(pthread_create(&th, nullptr, wait_thread, &w) == 0, "waiting thread");
  while (!w.entered.load(std::memory_order_acquire)) sched_yield();
  // The deterministic WNOHANG tests above check the pending boundary; here also
  // exercise a blocked waiter waking after ownership is committed.
  usleep(100000);
  publish(c);
  byte(c.go, true); close(c.go);
  check(pthread_join(th, nullptr) == 0, "join waiting thread");
  check(w.result.err == 0 && w.result.v0 == static_cast<uint64_t>(c.pid) && w.status == (17 << 8),
        "blocking wait returns the published child");
  refs(baseline_refs);
}

void silent_termination() {
  Child c = child(false, false);
  Waiter w{};
  w.pid = -1;
  pthread_t th;
  check(!pthread_create(&th, nullptr, wait_thread, &w), "wildcard waiter");
  while (!w.entered.load(std::memory_order_acquire)) sched_yield();
  usleep(100000);
  // No guest exit report or observer wake. Allow ample scheduling slack
  // over the active waiter's 50 ms fallback but less than an idle scan.
  auto start = std::chrono::steady_clock::now();
  check(!::kill(c.host, SIGTERM), "silent host signal");
  check(!pthread_join(th, nullptr), "join wildcard waiter");
  auto elapsed = std::chrono::steady_clock::now() - start;
  close(c.go);
  check(!w.result.err && w.result.v0 == static_cast<uint64_t>(c.pid) && w.status == SIGTERM,
        "wildcard wait returns unreported host signal");
  check(elapsed < std::chrono::milliseconds(750), "wildcard wait need not wait for idle scan");
  refs(baseline_refs);
  puts("ok blocked wildcard wait catches silent SIGTERM");
}

void killed_after_exit_report() {
  Child c = child(false, true);
  refs(baseline_refs + 2);  // inherited special and registered rights, still owned by the child
  check(ipc::pid_of_task(c.task) == c.pid, "exit reporter does not destroy its own task");
  check(p::poll_children(), "exit reporter's host is still running");
  check(!p::g->procs[c.slot].exited, "NOTE_EXIT waits for actual host death");
  check(::kill(c.host, SIGKILL) == 0, "kill between exit report and host exit");
  close(c.go);
  host_ended(c);
  p::poll_children();
  check(p::g->procs[c.slot].task_gone, "observer cleans reported-but-killed child");
  check(p::g->procs[c.slot].status == SIGKILL, "host signal supersedes pre-exit status");
  refs(baseline_refs);
  p::poll_children();
  ipc::task_destroy(c.task, c.pid);
  refs(baseline_refs);
  int status = 0;
  Sys r = wait_guest(c.pid, 0, &status);
  check(r.err == 0 && r.v0 == static_cast<uint64_t>(c.pid) && status == SIGKILL, "wait reaps killed reporter");
  refs(baseline_refs);

  int replacement = ipc::task_create_for_spawn(c.pid + 10000, 0);
  check(replacement == c.task, "reuse the same IPC slot");
  ipc::task_destroy(replacement, c.pid);
  check(ipc::pid_of_task(replacement) == c.pid + 10000, "old PID cannot destroy reused task");
  refs(baseline_refs + 2);
  ipc::task_destroy(replacement, c.pid + 10000);
  refs(baseline_refs);
  puts("ok exit-report/SIGKILL, observer/reaper cleanup and task-slot reuse");
}

void guest_abort() {
  Child c = child(false, false, 6, 134);
  byte(c.go, true); close(c.go);
  host_ended(c);
  p::poll_children();
  uint32_t execs, forks;
  bool exited;
  int status;
  check(p::event_state(c.pid, &execs, &forks, &exited, &status) && exited && status == 6,
        "NOTE_EXITSTATUS preserves reported SIGABRT across host _exit(134)");
  int event_status = status;
  status = 0;
  check(wait_guest(c.pid, 0, &status).err == 0 && status == event_status,
        "wait4 and NOTE_EXITSTATUS agree on reported SIGABRT");
  // A waiter may win before the observer. Darwin SIGBUS (10) must not be
  // translated a second time as Linux SIGUSR1.
  Child bus = child(false, false, 10, 128 + SIGBUS);
  byte(bus.go, true); close(bus.go);
  check(wait_guest(-1, 0, &status).v0 == static_cast<uint64_t>(bus.pid) && status == 10,
        "wildcard wait preserves reported Darwin SIGBUS before observation");
  Child normal = child(false, false, 134 << 8, 134);
  byte(normal.go, true); close(normal.go);
  check(wait_guest(normal.pid, 0, &status).err == 0 && status == (134 << 8),
        "a real exit code of 134 stays a normal exit");
  refs(baseline_refs);
  puts("ok wait4 and NOTE_EXITSTATUS preserve guest signals across normal host exit");
}

// Run in a separate arena so the initial process really can exit first.
void initial_exit() {
  pid_t initial = ::fork();
  check(initial >= 0, "standalone fork");
  if (!initial) {
    shm::init(); p::init_first(100); ipc::init(100);
    Child c = reserve_child(false);
    int ready[2];
    check(pipe(ready) == 0, "standalone gate");
    pid_t watcher = ::fork();
    check(watcher >= 0, "watcher fork");
    if (!watcher) {
      close(ready[0]);
      p::g_self = c.slot; ipc::become_task(c.task);
      uint32_t name = ipc::task_port_name(0, 100), type = 0;
      check(name && !ipc::port_type(name, &type) && (type & ipc::TYPE_SEND), "watch initial port");
      byte(ready[1], true);
      while (getppid() == p::g->procs[0].host_pid) usleep(1000);
      check(p::g->procs[0].exited && !ipc::port_type(name, &type) && (type & ipc::TYPE_DEAD_NAME),
            "dead initial task port in surviving child");
      _exit(0);
    }
    close(ready[1]);
    byte(ready[0], false);
    p::on_exit(0);
    _exit(0);
  }
  int st;
  check(waitpid(initial, &st, 0) == initial && st == 0, "initial host exited normally");
  // The outer test process is a subreaper and inherits the watcher.
  check(waitpid(-1, &st, 0) > 0 && st == 0, "survivor observed dead port");
  puts("ok standalone initial process exits before task port watcher");
}

void* start_observer(void*) {
  check(!p::start_reaper(), "observer retry succeeds");
  return nullptr;
}

void background_and_orphan_cleanup() {
  Child c = child(false, false);
  idroid::thread_error = EAGAIN;
  check(p::start_reaper() == d::EAGAIN_, "observer failure is a Darwin resource error");
  pthread_t callers[8];
  for (auto& th : callers) check(!pthread_create(&th, nullptr, start_observer, nullptr), "observer caller");
  for (auto th : callers) check(!pthread_join(th, nullptr), "join observer caller");
  check(idroid::thread_attempts == 2, "one failed attempt and exactly one observer");
  puts("ok fallible observer initialization and concurrent retry");
  byte(c.go, true); close(c.go);
  host_ended(c);
  for (int i = 0; i < 500 && ipc::pid_of_task(c.task) != -1; ++i) usleep(10000);
  check(ipc::pid_of_task(c.task) == -1, "task ends without guest wait or kqueue");
  refs(baseline_refs);
  int status = 0;
  check(wait_guest(c.pid, 0, &status).err == 0 && status == (17 << 8), "observer leaves wait status");

  Child parent = reserve_child(false);
  Child grand = reserve_child(false, parent.slot);
  int ready[2], go[2];
  check(pipe(ready) == 0 && pipe(go) == 0, "orphan gates");
  parent.host = ::fork();
  check(parent.host >= 0, "orphan parent fork");
  if (parent.host == 0) {
    p::g_self = parent.slot; ipc::become_task(parent.task);
    pid_t host = ::fork();
    check(host >= 0, "orphan grandchild fork");
    if (host == 0) {
      p::g_self = grand.slot; ipc::become_task(grand.task);
      close(ready[0]); close(go[1]);
      {
        shm::Hold h(p::g->lock);
        p::g->procs[grand.slot].host_pid = getpid();
      }
      byte(ready[1], true);
      byte(go[0], false);
      p::on_exit(17 << 8); _exit(17);
    }
    p::on_exit(17 << 8); _exit(17);
  }
  close(ready[1]); close(go[0]);
  {
    shm::Hold h(p::g->lock);
    p::g->procs[parent.slot].host_pid = parent.host;
  }
  shm::wake_all(&p::self().child_events);
  byte(ready[0], false); close(ready[0]);
  host_ended(parent);
  bool adopted = false;
  for (int i = 0; i < 500; ++i) {
    {
      shm::Hold h(p::g->lock);
      adopted = p::g->procs[grand.slot].ppid == 1;
    }
    if (adopted) break;
    usleep(10000);
  }
  check(adopted, "guest orphan adopted by first process");
  byte(go[1], true); close(go[1]);
  bool saw_parent = false, saw_grand = false;
  for (int i = 0; i < 2; ++i) {
    Sys r = wait_guest(-1, 0, &status);
    check(r.err == 0 && status == (17 << 8), "adopted host wait status");
    saw_parent |= r.v0 == static_cast<uint64_t>(parent.pid);
    saw_grand |= r.v0 == static_cast<uint64_t>(grand.pid);
  }
  check(saw_parent && saw_grand, "both orphan family members reaped");
  refs(baseline_refs);
  puts("ok asynchronous cleanup without wait/kqueue and orphan adoption");
}

void dyld_record() {
  auto& self = p::g->procs[0];
  self.dyld_info_addr = 0x104001000;
  self.dyld_info_size = 128;
  self.dyld_info_finalized = false;
  for (uint32_t cap = 0; cap <= 6; ++cap) {
    int32_t out[8];
    for (auto& v : out) v = 0x12345678;
    uint32_t n = idroid::mig::task_info(1, 17, out, cap);
    check(n == (cap < 4 ? 0 : cap == 4 ? 4 : 5), "dyld legacy/full count");
    check(out[cap] == 0x12345678, "dyld reply stays within capacity");
    if (n >= 4) {
      uint64_t addr, size;
      memcpy(&addr, out, 8); memcpy(&size, out + 2, 8);
      check(addr == self.dyld_info_addr && size == 128, "dyld address and size serialized");
      if (n == 5) check(out[4] == 1, "64-bit dyld format");
    }
  }
  check(p::update_dyld_info(0x180001000, 256), "standalone to in-cache dyld transition");
  check(!p::update_dyld_info(0x180002000, 512), "finalized dyld record cannot be overwritten");
  uint64_t addr, size;
  check(p::dyld_info_of_pid(1, &addr, &size) && addr == 0x180001000 && size == 256, "record preserved");
  check(!p::dyld_info_of_pid(999999, &addr, &size), "unknown dyld task rejected");
  idroid::loader::Image next{};
  next.all_image_info_addr = 0x104002000;
  next.all_image_info_size = 192;
  uint32_t execs = self.execs;
  p::publish_dyld(next, true);
  check(self.execs == execs + 1 && p::dyld_info_of_pid(1, &addr, &size) &&
        addr == next.all_image_info_addr && size == next.all_image_info_size, "exec replaces prior record");
  check(p::update_dyld_info(0x180003000, 256) && !p::update_dyld_info(0x180004000, 256),
        "exec reopens dyld registration once");
  puts("ok dyld reply capacity, legacy/full ABI, update finalization and exec replacement");
}
}  // namespace

int main(int argc, char** argv) {
  alarm(30);
  idroid::log_init();
  shm::init(); p::init_first(1); ipc::init(1);
  uint32_t name = ipc::port_allocate(1);
  check(name && ipc::port_insert_right(name, name, 20) == 0, "root send/receive right");
  check(ipc::special_port_set(0, 4, name) == 0 && ipc::registered_set(0, 0, name) == 0,
        "root special and registered rights");
  retained_port = ipc::entry(name)->port;
  baseline_refs = ipc::g->ports[retained_port].srights;
  const char* group = argc > 1 ? argv[1] : "all";
  if (!strcmp(group, "all") || !strcmp(group, "pending")) {
    pending_waits();
    pending_autoreap();
    blocking_wait(-1); blocking_wait(1);
    puts("ok blocking wildcard and specific waits across publication");
  }
  if (!strcmp(group, "all") || !strcmp(group, "exit")) {
    initial_exit();
    guest_abort();
    silent_termination();
    for (int i = 0; i < 8; ++i) killed_after_exit_report();
  }
  if (!strcmp(group, "all") || !strcmp(group, "dyld")) dyld_record();
  if (!strcmp(group, "all") || !strcmp(group, "reap")) background_and_orphan_cleanup();
  puts("done");
}
