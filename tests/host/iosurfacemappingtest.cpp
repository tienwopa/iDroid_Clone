// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the public framebuffer holds against surfaces created in another process.
#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace idroid;
using namespace std::chrono_literals;

namespace {
int ram;
constexpr uint64_t kRamSize = 1u << 20;
std::promise<void> allocating, resume_allocation;
std::promise<void> unmapping, resume_unmap;
thread_local bool pause_map, fail_map, pause_unmap;
std::atomic<unsigned> maps{}, unmaps{};

uint32_t create() {
  iosurface::Props props{};
  props.width = props.height = 8;
  std::vector<uint64_t> scalars;
  std::vector<uint8_t> bytes;
  assert(iosurface::method(0, {}, {}, &props, scalars, bytes) == 0);
  uint32_t id;
  memcpy(&id, bytes.data() + 0x18, sizeof id);
  return id;
}

void* pin(uint32_t id) {
  iosurface::Props props;
  void* base = nullptr;
  assert(iosurface::hold(id, &props, &base));
  assert(props.width == 8 && props.height == 8 && base);
  return base;
}

pid_t snapshot() {
  iosurface::before_fork();
  pid_t child = fork();
  iosurface::after_fork(child == 0);
  assert(child >= 0);
  return child;
}

void reap(pid_t child) {
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
}

namespace idroid {
char g_exe_path[1024];
namespace gpu {
uint32_t surface_row_alignment() { return 64; }
bool surface_ram(int* fd, uint64_t* bytes) { *fd = ram; *bytes = kRamSize; return true; }
void surface_lock(uint32_t, bool) { std::abort(); }
bool surface_gone(uint32_t) { std::abort(); }
}
namespace ipc {
mig::Kobj kobject_of(uint32_t, uint64_t*) { std::abort(); }
uint32_t kobject_port(mig::Kobj, uint64_t) { std::abort(); }
}
namespace path { const char* shm_dir() { std::abort(); } }
namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  if (fail_map) return 0;
  if (pause_map) {
    allocating.set_value();
    resume_allocation.get_future().wait();
  }
  void* addr = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(addr != MAP_FAILED);
  ++maps;
  return reinterpret_cast<uint64_t>(addr);
}
void release(uint64_t addr, uint64_t len) {
  if (pause_unmap) {
    unmapping.set_value();
    resume_unmap.get_future().wait();
  }
  assert(munmap(reinterpret_cast<void*>(addr), len) == 0);
  ++unmaps;
}
}
}

int main() {
  alarm(20);
  ram = static_cast<int>(syscall(SYS_memfd_create, "iosurface-test", 1));
  assert(ram >= 0 && ftruncate(ram, kRamSize) == 0);
  shm::init();
  iosurface::init();
  int channel[2];
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) == 0);
  uint32_t ids[3];
  pid_t owner = snapshot();
  if (!owner) {
    close(channel[0]);
    for (auto& id : ids) id = create();
    assert(write(channel[1], ids, sizeof ids) == sizeof ids);
    char done;
    assert(read(channel[1], &done, 1) == 1);
    for (uint32_t id : ids) {
      uint64_t args[] = {id};
      assert(iosurface::trap(5, args) == 0);
    }
    _exit(0);
  }
  close(channel[1]);
  assert(read(channel[0], ids, sizeof ids) == sizeof ids);
  void* hot = pin(ids[0]);
  iosurface::Props props;
  void* base;
  fail_map = true;
  assert(!iosurface::hold(ids[1], &props, &base));
  fail_map = false;

  auto first = std::async(std::launch::async, [&] { pause_map = true; return pin(ids[1]); });
  allocating.get_future().wait();
  auto same = std::async(std::launch::async, [&] { return pin(ids[1]); });
  auto independent = std::async(std::launch::async, [&] {
    assert(pin(ids[0]) == hot);
    pin(ids[2]);
    iosurface::unhold(ids[2]);
    iosurface::unhold(ids[0]);
  });
  assert(independent.wait_for(3s) == std::future_status::ready);
  independent.get();

  std::promise<void> forking;
  auto snapshotter = std::async(std::launch::async, [&] {
    forking.set_value();
    pid_t child = snapshot();
    if (!child) {
      alarm(3);
      uint64_t args[] = {ids[1]};
      _exit(iosurface::trap(4, args) == 0 ? 0 : 1);
    }
    reap(child);
  });
  forking.get_future().wait();
  assert(snapshotter.wait_for(20ms) == std::future_status::timeout);
  resume_allocation.set_value();
  void* pinned = first.get();
  assert(pinned == same.get());
  snapshotter.get();
  assert(maps == 3 && unmaps == 1);
  iosurface::unhold(ids[1]);
  uint64_t args[] = {ids[1]};
  assert(iosurface::trap(4, args) == 0);
  *static_cast<uint32_t*>(pinned) = 0xc001;
  auto last = std::async(std::launch::async, [&] { pause_unmap = true; iosurface::unhold(ids[1]); });
  unmapping.get_future().wait();
  auto reattach = std::async(std::launch::async, [&] { return pin(ids[1]); });
  assert(pin(ids[0]) == hot);
  iosurface::unhold(ids[0]);
  assert(reattach.wait_for(20ms) == std::future_status::timeout);
  resume_unmap.set_value();
  last.get();
  assert(*static_cast<uint32_t*>(reattach.get()) == 0xc001);
  iosurface::unhold(ids[1]);
  iosurface::unhold(ids[0]);
  assert(iosurface::trap(4, args) != 0 && maps == unmaps);
  assert(write(channel[0], "x", 1) == 1);
  reap(owner);
  close(channel[0]);
  close(ram);
  puts("concurrent IOSurface mapping, retry, final release and fork passed");
}
