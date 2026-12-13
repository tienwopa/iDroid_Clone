// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"

#include <atomic>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "commpage.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "proc.h"
#include "vm.h"

namespace idroid::trap {
namespace {

// The guest's return addresses: lr, then the frame-pointer chain (frames are in guest
// memory, which is this process's memory).
void log_frames(int tid, const ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx lr %#llx", tid, (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)uc->uc_mcontext.regs[30]);
  uint64_t fp = uc->uc_mcontext.regs[29];
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    memcpy(f, reinterpret_cast<void*>(fp), 16);
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)(f[1] & 0xffffffffffull));
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

// The calls that name a file or a directory, and which of their arguments are the names:
// {call, first, second}, -1 for none. A call whose path is not here (an openat's dirfd, a
// getdirentries' descriptor) is still printed, with the number it was given.
struct FsCall {
  int call;
  int first;
  int second;
};

constexpr FsCall kFsCalls[] = {
    {gen::B_open, 0, -1},          {gen::B_open_nocancel, 0, -1},
    {gen::B_openat, 1, -1},        {gen::B_openat_nocancel, 1, -1},
    {gen::B_open_dprotected_np, 0, -1}, {gen::B_openat_dprotected_np, 1, -1},
    {gen::B_guarded_open_np, 0, -1},    {gen::B_stat64, 0, -1},
    {gen::B_lstat64, 0, -1},       {gen::B_fstatat64, 1, -1},
    {gen::B_access, 0, -1},        {gen::B_faccessat, 1, -1},
    {gen::B_chdir, 0, -1},         {gen::B_chmod, 0, -1},
    {gen::B_chown, 0, -1},         {gen::B_mkdir, 0, -1},
    {gen::B_mkdirat, 1, -1},       {gen::B_rmdir, 0, -1},
    {gen::B_unlink, 0, -1},        {gen::B_unlinkat, 1, -1},
    {gen::B_rename, 0, 1},         {gen::B_renameat, 1, 3},
    {gen::B_renameatx_np, 1, 3},   {gen::B_link, 0, 1},
    {gen::B_linkat, 1, 3},         {gen::B_symlink, 0, 1},
    {gen::B_symlinkat, 0, 2},      {gen::B_readlink, 0, -1},
    {gen::B_readlinkat, 1, -1},    {gen::B_getattrlistat, 1, -1},
    {gen::B_setattrlistat, 1, -1},
    {gen::B_getxattr, 0, -1},      {gen::B_setxattr, 0, -1},
    {gen::B_removexattr, 0, -1},   {gen::B_getattrlist, 0, -1},
    {gen::B_setattrlist, 0, -1},   {gen::B_getattrlistbulk, -1, -1},
    {gen::B_getdirentries64, -1, -1}, {gen::B_statfs64, 0, -1},
    {gen::B_utimes, 0, -1},        {gen::B_truncate, 0, -1},
    {gen::B_exchangedata, 0, 1},   {gen::B_clonefileat, 1, 3},
    {gen::B_copyfile, 0, 1},       {gen::B_searchfs, 0, -1},
};

const FsCall* fs_call(int n) {
  for (const FsCall& c : kFsCalls)
    if (c.call == n) return &c;
  return nullptr;
}

// A name the guest passed, for a line of the log only. Never a decision: the call itself
// takes the pointer as it always did, and a bad one fails there with EFAULT, whatever this
// makes of it.
//
// The bytes come through copy_in, a page at a time, as XNU's copyin reaches them: the range
// check alone is not enough, because the guest's whole reservation is mapped PROT_NONE and an
// address in it would fault inside ikernel and take the process down where the call it was
// logging would merely have returned EFAULT. What cannot be read ends the name.
//
// The name is text: a UTF-8 sequence stays whole - a file called 未命名文件夹 is as readable in
// the log as an English one, and a filter word typed in Chinese has to match it - while a byte
// that is not part of one, and a control character, become "?" so that a line stays a line.
void path_arg(uint64_t addr, char* out, size_t cap) {
  constexpr size_t kMax = 250;  // a name longer than this is cut: it is a line of a log
  char raw[kMax];
  size_t got = 0;
  if (addr) {
    while (got < sizeof raw) {
      // Up to the next host page: the pages after it may not be the guest's, and a read that
      // crosses into one of those fails as a whole. What bounds a mapping is the host's page,
      // not the guest's: vm::kPage is 16 KiB while the mapping is made in 4 KiB pages, so a
      // name ending near the end of one mapped page was cut off by the unmapped page after it.
      constexpr size_t kHostPage = 0x1000;
      size_t to_page = kHostPage - static_cast<size_t>((addr + got) & (kHostPage - 1));
      size_t want = sizeof raw - got < to_page ? sizeof raw - got : to_page;
      if (!copy_in(raw + got, addr + got, want)) break;
      bool ended = memchr(raw + got, 0, want) != nullptr;
      got += want;
      if (ended) break;
    }
  }
  size_t len = strnlen(raw, got);
  size_t n = 0;
  for (size_t i = 0; i < len && cap > 1;) {
    unsigned char ch = static_cast<unsigned char>(raw[i]);
    size_t seq = ch < 0x80 ? 0 : (ch & 0xe0) == 0xc0 ? 1 : (ch & 0xf0) == 0xe0 ? 2
                          : (ch & 0xf8) == 0xf0 ? 3 : kMax;  // kMax: not a UTF-8 lead byte
    bool text = seq != kMax && i + seq < len;
    for (size_t k = 1; text && k <= seq; ++k)
      text = (static_cast<unsigned char>(raw[i + k]) & 0xc0) == 0x80;
    if (!text) {
      out[n++] = '?';
      ++i;
    } else if (seq == 0 && (ch < 0x20 || ch == 0x7f)) {
      out[n++] = '?';
      ++i;
    } else {
      if (n + seq + 1 >= cap) break;
      memcpy(out + n, raw + i, seq + 1);
      n += seq + 1;
      i += seq + 1;
    }
  }
  if (n == 0) {
    snprintf(out, cap, "%s", "-");
    return;
  }
  out[n] = 0;
}

}  // namespace

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

void dispatch(ucontext_t* uc) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  Ctx c{uc, current_thread()};
  uint64_t* x = c.x();
  uint64_t num = x[16];
  // The ARM time traps use a 32-bit call number in w16. The guest never sleeps.
  // XNU osfmk/mach/arm/traps.h: MACH_ARM_TRAP_ABSTIME and MACH_ARM_TRAP_CONTTIME.
  constexpr int32_t kArmAbsTime = -3, kArmContTime = -4;
  if (static_cast<int32_t>(num) == kArmAbsTime || static_cast<int32_t>(num) == kArmContTime) {
    x[0] = commpage::absolute_time();
    return;
  }
  if (num == 0x80000000ull) {  // platform call
    switch (static_cast<uint32_t>(x[3])) {
      case 2:  // set cthread: the guest's TPIDRRO_EL0, which its code reads from x18
        if (c.th) c.th->tsd = x[0];
        x[18] = x[0];
        break;
      case 3:
        x[0] = c.th ? c.th->tsd : x[18];
        break;
      default:
        ILOG(kMissing, "platform call %llu", (unsigned long long)x[3]);
        break;
    }
    return;
  }
  if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    uint64_t a[9];
    for (int i = 0; i < 9; ++i) a[i] = x[i];
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, mach_name(n),
         (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
         (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
    uint64_t kr = mach(c, n, a);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", c.th ? c.th->host_tid : 0,
         mach_name(n), (unsigned long long)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)kr);
    x[0] = kr;
    return;
  }
  int n = static_cast<int>(num);
  const uint64_t orig_x0 = x[0];
  const uint64_t orig_x16 = x[16];
  const uint64_t orig_pstate = uc->uc_mcontext.pstate;
  uint64_t a[9];
  if (n == 0) {
    n = static_cast<int>(x[0]);
    for (int i = 0; i < 8; ++i) a[i] = x[i + 1];
    a[8] = 0;
  } else {
    for (int i = 0; i < 9; ++i) a[i] = x[i];
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, bsd_name(n),
       (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
  if (__builtin_expect(n == gen::B_sigreturn, 0)) {
    int err = 0;
    if (guest_sigreturn(c.th, uc, a[0], static_cast<int>(a[1]), &err)) {
      ILOG(kTrap, "[%d] sigreturn(%#llx, %#llx) -> pc %#llx", c.th ? c.th->host_tid : 0,
           (unsigned long long)a[0], (unsigned long long)a[1],
           (unsigned long long)uc->uc_mcontext.pc);
      return;
    }
    constexpr uint64_t kCarry = 1ull << 29;
    if (err) {
      x[0] = static_cast<uint64_t>(err);
      uc->uc_mcontext.pstate |= kCarry;
    } else {
      x[0] = 0;
      x[1] = 0;
      uc->uc_mcontext.pstate &= ~kCarry;
    }
    return;
  }
  Sys r = bsd(c, n, a);
  // The mask first: fs_call is a scan of the table, and it is asked for every BSD call of the
  // system, most of which are not file calls at all. With the mask off - which is every boot
  // that did not ask for it - the table is not looked at.
  const FsCall* named = __builtin_expect(log_on(Log::kFs), 0) ? fs_call(n) : nullptr;
  if (named != nullptr) {
    // --log fs: the file calls, each with the names it was given and its result. The two
    // masks are separate: with both on, a line of this kind and a line of the other are both
    // written, which is what a mask means everywhere else in ikernel.
    char first[256], second[256];
    if (named->first >= 0) {
      path_arg(a[named->first], first, sizeof first);
    } else {
      snprintf(first, sizeof first, "#%d", static_cast<int>(a[0]));  // a descriptor, not a name
    }
    if (named->second >= 0) path_arg(a[named->second], second, sizeof second);
    if (named->second >= 0) {
      ILOG(kFs, "[%d] %s(\"%s\" -> \"%s\") = %s%#llx", c.th ? c.th->host_tid : 0, bsd_name(n), first,
           second, r.err ? "errno " : "",
           (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
    } else {
      ILOG(kFs, "[%d] %s(\"%s\") = %s%#llx", c.th ? c.th->host_tid : 0, bsd_name(n), first,
           r.err ? "errno " : "", (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
    }
  }
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", c.th ? c.th->host_tid : 0,
       bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
       (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  constexpr uint64_t kCarry = 1ull << 29;
  if (__builtin_expect(r.err != 0, 0)) {
    if (__builtin_expect(r.err == darwin::EINTR_ && c.th != nullptr, 0)) {
      switch (n) {
        case gen::B_read: case gen::B_read_nocancel:
        case gen::B_write: case gen::B_write_nocancel:
        case gen::B_pread: case gen::B_pread_nocancel:
        case gen::B_pwrite: case gen::B_pwrite_nocancel:
        case gen::B_readv: case gen::B_readv_nocancel:
        case gen::B_writev: case gen::B_writev_nocancel:
        case gen::B_wait4: case gen::B_wait4_nocancel:
        case gen::B_accept: case gen::B_accept_nocancel:
        case gen::B_recvfrom: case gen::B_recvfrom_nocancel:
        case gen::B_recvmsg: case gen::B_recvmsg_nocancel:
        case gen::B_sendto: case gen::B_sendto_nocancel:
        case gen::B_sendmsg: case gen::B_sendmsg_nocancel:
        case gen::B_flock:
          c.th->restart_pc = uc->uc_mcontext.pc - 4;
          c.th->restart_x0 = orig_x0;
          c.th->restart_x16 = orig_x16;
          c.th->restart_pstate = orig_pstate;
          c.th->can_restart = 1;
          break;
        default:
          break;
      }
    }
    x[0] = static_cast<uint64_t>(r.err);
    uc->uc_mcontext.pstate |= kCarry;
  } else {
    x[0] = r.v0;
    x[1] = r.v1;
    uc->uc_mcontext.pstate &= ~kCarry;
  }
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
