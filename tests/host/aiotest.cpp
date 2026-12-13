// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of POSIX AIO (kernel/bsd_aio.cpp): Darwin arm64 struct aiocb/sigevent layouts,
// aio_write/aio_read/aio_fsync/aio_error/aio_return/aio_suspend/aio_cancel/lio_listio,
// O_APPEND handling, SIGEV_SIGNAL delivery, error paths and fork/exec reset.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/bsd_aio.h"
#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;
using namespace idroid::bsd_aio;
using namespace idroid::gen;
namespace d = idroid::darwin;

static int failures;
static int g_last_signal;
static int g_signal_count;
static uint64_t g_deny_addr;
static uint64_t g_prep_addr;
static int g_prep_calls;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static bool test_copy_in(void* dst, uint64_t src, size_t n) {
  if (!src || src == g_deny_addr) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}

static bool test_range_in_guest(uint64_t addr, size_t n) {
  return addr != 0 && addr != g_deny_addr && n <= (1u << 28);
}

static bool test_prepare_write(uint64_t addr, size_t n) {
  ++g_prep_calls;
  if (addr != g_prep_addr || n == 0) return false;
  long pg = sysconf(_SC_PAGESIZE);
  return mprotect(reinterpret_cast<void*>(addr), static_cast<size_t>(pg), PROT_READ | PROT_WRITE) ==
         0;
}

static void test_deliver_signal(int dsig) {
  g_last_signal = dsig;
  ++g_signal_count;
}

static const Ops kOps{
    test_copy_in,
    test_range_in_guest,
    test_prepare_write,
    test_deliver_signal,
    1000,
};

static trap::Sys run(int num, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0) {
  uint64_t a[4] = {a0, a1, a2, a3};
  trap::Sys r{};
  bool handled = call(num, a, &r, kOps);
  if (!handled) {
    fprintf(stderr, "FAIL unhandled syscall %d\n", num);
    ++failures;
  }
  return r;
}

static DarwinAiocb make_cb(int fd, int64_t off, void* buf, size_t n, int op = 0) {
  DarwinAiocb cb;
  // Fill padding with non-zero bytes to prove padding is ignored.
  memset(&cb, 0xa5, sizeof cb);
  cb.fildes = fd;
  cb.offset = off;
  cb.buf = reinterpret_cast<uint64_t>(buf);
  cb.nbytes = n;
  cb.reqprio = 0;
  memset(&cb.sigevent, 0, sizeof cb.sigevent);
  cb.lio_opcode = op;
  return cb;
}

static uint64_t ptr(const void* p) { return reinterpret_cast<uint64_t>(p); }

int main() {
  char path[] = "/data/local/tmp/aiotest-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    strcpy(path, "/tmp/aiotest-XXXXXX");
    fd = mkstemp(path);
  }
  if (fd < 0) {
    perror("mkstemp");
    return 1;
  }
  unlink(path);

  // 1. aio_write at offset 8, verify file cursor untouched, aio_error == 0, aio_return == 11,
  // and second aio_return returns EINVAL.
  char wbuf[] = "hello-idroid";
  DarwinAiocb wcb = make_cb(fd, 8, wbuf, 12);
  auto r = run(B_aio_write, ptr(&wcb));
  check(r.err == 0 && r.v0 == 0, "aio_write succeeds");
  check(lseek(fd, 0, SEEK_CUR) == 0, "aio_write leaves file offset at 0");

  // Duplicate active/unreturned aiocbp is refused with EAGAIN.
  r = run(B_aio_write, ptr(&wcb));
  check(r.err == d::EAGAIN_, "duplicate unreturned aiocbp returns EAGAIN");

  r = run(B_aio_error, ptr(&wcb));
  check(r.err == 0 && r.v0 == 0, "aio_error reports 0 after write");

  // aio_suspend with {0, 0} sees completed request immediately.
  uint64_t list1[1] = {ptr(&wcb)};
  d::timespec_ zero{0, 0};
  r = run(B_aio_suspend, ptr(list1), 1, ptr(&zero));
  check(r.err == 0 && r.v0 == 0, "aio_suspend returns 0 for completed request");
  r = run(B_aio_suspend_nocancel, ptr(list1), 1, 0);
  check(r.err == 0 && r.v0 == 0, "aio_suspend_nocancel returns 0 for completed request");

  // aio_cancel on completed request returns AIO_ALLDONE (0x1).
  r = run(B_aio_cancel, static_cast<uint64_t>(fd), ptr(&wcb));
  check(r.err == 0 && r.v0 == kAioAllDone, "aio_cancel returns AIO_ALLDONE");
  r = run(B_aio_cancel, static_cast<uint64_t>(fd), 0);
  check(r.err == 0 && r.v0 == kAioAllDone, "aio_cancel(fd, NULL) returns AIO_ALLDONE");

  r = run(B_aio_return, ptr(&wcb));
  check(r.err == 0 && r.v0 == 12, "aio_return returns 12 bytes written");
  r = run(B_aio_return, ptr(&wcb));
  check(r.err == d::EINVAL_, "second aio_return returns EINVAL");
  r = run(B_aio_error, ptr(&wcb));
  check(r.err == d::EINVAL_, "aio_error after aio_return returns EINVAL");

  // 2. Reusing the same aiocb after aio_return works; aio_read verifies bytes + EOF.
  char rbuf[32] = {};
  DarwinAiocb rcb = make_cb(fd, 8, rbuf, 12);
  r = run(B_aio_read, ptr(&rcb));
  check(r.err == 0, "aio_read succeeds");
  r = run(B_aio_error, ptr(&rcb));
  check(r.err == 0 && r.v0 == 0, "aio_read error is 0");
  r = run(B_aio_return, ptr(&rcb));
  check(r.err == 0 && r.v0 == 12 && memcmp(rbuf, "hello-idroid", 12) == 0,
        "aio_read returns written payload");

  DarwinAiocb eofcb = make_cb(fd, 1024, rbuf, 16);
  r = run(B_aio_read, ptr(&eofcb));
  check(r.err == 0, "aio_read at EOF succeeds");
  r = run(B_aio_return, ptr(&eofcb));
  check(r.err == 0 && r.v0 == 0, "aio_read at EOF returns 0 bytes");

  // 3. O_APPEND ignores aio_offset and appends to EOF.
  char apath[] = "/data/local/tmp/aioapp-XXXXXX";
  int afd = mkstemp(apath);
  if (afd < 0) {
    strcpy(apath, "/tmp/aioapp-XXXXXX");
    afd = mkstemp(apath);
  }
  check(afd >= 0, "create append test file");
  if (afd >= 0) {
    check(write(afd, "AB", 2) == 2, "seed append file");
    int afl = fcntl(afd, F_GETFL);
    check(fcntl(afd, F_SETFL, afl | O_APPEND) == 0, "set O_APPEND");
    char abuf[] = "CD";
    DarwinAiocb acb = make_cb(afd, 0, abuf, 2);
    r = run(B_aio_write, ptr(&acb));
    check(r.err == 0, "O_APPEND aio_write succeeds");
    r = run(B_aio_return, ptr(&acb));
    check(r.err == 0 && r.v0 == 2, "O_APPEND aio_write returns 2");
    char checkbuf[8] = {};
    check(pread(afd, checkbuf, 4, 0) == 4 && memcmp(checkbuf, "ABCD", 4) == 0,
          "O_APPEND aio_write appended at EOF");
    close(afd);
    unlink(apath);
  }

  // 4. aio_fsync accepts O_SYNC, O_DSYNC, legacy 0; rejects unknown op.
  DarwinAiocb fcb = make_cb(fd, 0, nullptr, 0);
  r = run(B_aio_fsync, kDarwinOSync, ptr(&fcb));
  check(r.err == 0 && run(B_aio_return, ptr(&fcb)).v0 == 0, "aio_fsync(O_SYNC)");
  r = run(B_aio_fsync, kDarwinODSync, ptr(&fcb));
  check(r.err == 0 && run(B_aio_return, ptr(&fcb)).v0 == 0, "aio_fsync(O_DSYNC)");
  r = run(B_aio_fsync, 0, ptr(&fcb));
  check(r.err == 0 && run(B_aio_return, ptr(&fcb)).v0 == 0, "aio_fsync(0)");
  r = run(B_aio_fsync, 0x1234, ptr(&fcb));
  check(r.err == d::EINVAL_, "aio_fsync rejects bad op");

  // 5. SIGEV_SIGNAL notification + invalid sigevent validation.
  g_last_signal = 0;
  g_signal_count = 0;
  DarwinAiocb scb = make_cb(fd, 0, wbuf, 4);
  scb.sigevent.notify = kSigevSignal;
  scb.sigevent.signo = 30;  // Darwin SIGUSR1
  r = run(B_aio_write, ptr(&scb));
  check(r.err == 0 && g_signal_count == 1 && g_last_signal == 30, "SIGEV_SIGNAL delivers signal");
  check(run(B_aio_return, ptr(&scb)).v0 == 4, "reap signaled aiocb");

  scb.sigevent.notify = kSigevThread;
  check(run(B_aio_write, ptr(&scb)).err == d::EINVAL_, "SIGEV_THREAD rejected with EINVAL");
  scb.sigevent.notify = kSigevSignal;
  scb.sigevent.signo = 9;   // SIGKILL
  check(run(B_aio_write, ptr(&scb)).err == d::EINVAL_, "SIGEV_SIGNAL(SIGKILL) rejected");
  scb.sigevent.signo = 17;  // Darwin SIGSTOP
  check(run(B_aio_write, ptr(&scb)).err == d::EINVAL_, "SIGEV_SIGNAL(SIGSTOP) rejected");

  // 6. lio_listio (LIO_WAIT, LIO_NOWAIT with signal, LIO_NOP, NULL element, partial error).
  char lbuf1[] = "0123", lbuf2[4] = {};
  DarwinAiocb l1 = make_cb(fd, 32, lbuf1, 4, kLioWrite);
  DarwinAiocb l2 = make_cb(fd, 32, lbuf2, 4, kLioNop);
  uint64_t llist[3] = {ptr(&l1), 0, ptr(&l2)};
  r = run(B_lio_listio, kLioWait, ptr(llist), 3, 0);
  check(r.err == 0, "lio_listio LIO_WAIT with write + NULL + NOP");
  check(run(B_aio_return, ptr(&l1)).v0 == 4, "lio_listio write reaped");
  check(run(B_aio_error, ptr(&l2)).err == d::EINVAL_, "LIO_NOP not queued");

  l2.lio_opcode = kLioRead;
  DarwinSigevent lsig{};
  lsig.notify = kSigevSignal;
  lsig.signo = 31;  // Darwin SIGUSR2
  g_last_signal = 0;
  g_signal_count = 0;
  uint64_t llist2[1] = {ptr(&l2)};
  r = run(B_lio_listio, kLioNoWait, ptr(llist2), 1, ptr(&lsig));
  check(r.err == 0 && g_signal_count == 1 && g_last_signal == 31,
        "lio_listio LIO_NOWAIT delivers list signal");
  check(run(B_aio_return, ptr(&l2)).v0 == 4 && memcmp(lbuf2, "0123", 4) == 0,
        "lio_listio read payload matches");

  // LIO_WAIT ignores sig even when non-null/invalid per POSIX.
  g_deny_addr = 0xdeadbeefULL;
  l1 = make_cb(fd, 32, lbuf1, 4, kLioWrite);
  uint64_t lwait_ig[1] = {ptr(&l1)};
  check(run(B_lio_listio, kLioWait, ptr(lwait_ig), 1, g_deny_addr).err == 0 &&
            run(B_aio_return, ptr(&l1)).v0 == 4,
        "lio_listio LIO_WAIT ignores sig pointer");
  g_deny_addr = 0;

  check(run(B_lio_listio, 99, ptr(llist2), 1, 0).err == d::EINVAL_, "lio_listio bad mode");
  check(run(B_lio_listio, kLioWait, ptr(llist2), kAioListioMax + 1, 0).err == d::EINVAL_,
        "lio_listio nent > AIO_LISTIO_MAX");

  // Partial failure in lio_listio: valid op still completes and can be reaped, call returns EIO.
  DarwinAiocb lok = make_cb(fd, 32, lbuf2, 4, kLioRead);
  DarwinAiocb lbad = make_cb(999999, 0, lbuf2, 4, kLioRead);
  uint64_t lpartial[2] = {ptr(&lok), ptr(&lbad)};
  check(run(B_lio_listio, kLioWait, ptr(lpartial), 2, 0).err == d::EIO_,
        "lio_listio partial failure returns EIO");
  check(run(B_aio_return, ptr(&lok)).v0 == 4, "lio_listio valid op still reaped after partial EIO");
  check(run(B_aio_error, ptr(&lbad)).err == d::EINVAL_, "lio_listio invalid op not queued");

  // 7. Error cases: pipe -> ESPIPE, bad fd / log fd / wrong mode -> EBADF, bad fields -> EINVAL/EFAULT.
  int rofd = open("/dev/null", O_RDONLY);
  int wofd = open("/dev/null", O_WRONLY);
  check(rofd >= 0 && wofd >= 0, "open /dev/null RO and WO");
  if (rofd >= 0 && wofd >= 0) {
    DarwinAiocb mro = make_cb(rofd, 0, wbuf, 4);
    check(run(B_aio_write, ptr(&mro)).err == d::EBADF_, "aio_write on O_RDONLY returns EBADF");
    check(run(B_aio_fsync, kDarwinOSync, ptr(&mro)).err == d::EBADF_,
          "aio_fsync on O_RDONLY returns EBADF");
    DarwinAiocb mwo = make_cb(wofd, 0, rbuf, 4);
    check(run(B_aio_read, ptr(&mwo)).err == d::EBADF_, "aio_read on O_WRONLY returns EBADF");
    close(rofd);
    close(wofd);
  }

  // Failed I/O completion: aio_read on a directory submits, completes with EISDIR and ret == -1.
  int dirfd = open("/", O_RDONLY);
  check(dirfd >= 0, "open root dir");
  if (dirfd >= 0) {
    DarwinAiocb dcb = make_cb(dirfd, 0, rbuf, 4);
    check(run(B_aio_read, ptr(&dcb)).err == 0, "aio_read on dir submits");
    r = run(B_aio_error, ptr(&dcb));
    check(r.err == 0 && r.v0 == d::EISDIR_, "aio_error on dir read reports EISDIR");
    r = run(B_aio_return, ptr(&dcb));
    check(r.err == 0 && static_cast<int64_t>(r.v0) == -1,
          "aio_return on failed I/O returns -1 with err=0");
    close(dirfd);
  }

  // aio_read retries once after prepare_write clears a read-only/unwritable page.
  long pg = sysconf(_SC_PAGESIZE);
  void* ro_page = mmap(nullptr, static_cast<size_t>(pg), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1,
                       0);
  check(ro_page != MAP_FAILED, "mmap PROT_READ page");
  if (ro_page != MAP_FAILED) {
    g_prep_addr = ptr(ro_page);
    g_prep_calls = 0;
    DarwinAiocb prcb = make_cb(fd, 8, ro_page, 12);
    check(run(B_aio_read, ptr(&prcb)).err == 0 && g_prep_calls == 1,
          "aio_read invokes prepare_write on EFAULT");
    r = run(B_aio_return, ptr(&prcb));
    check(r.err == 0 && r.v0 == 12 && memcmp(ro_page, "hello-idroid", 12) == 0,
          "aio_read succeeds after prepare_write");
    g_prep_addr = 0;
    munmap(ro_page, static_cast<size_t>(pg));
  }
  int pfd[2];
  check(pipe(pfd) == 0, "create pipe");
  DarwinAiocb pcb = make_cb(pfd[0], 0, rbuf, 4);
  check(run(B_aio_read, ptr(&pcb)).err == d::ESPIPE_, "aio_read on pipe returns ESPIPE");
  DarwinAiocb pwcb = make_cb(pfd[1], 0, wbuf, 4);
  check(run(B_aio_write, ptr(&pwcb)).err == d::ESPIPE_, "aio_write on pipe returns ESPIPE");
  close(pfd[0]);
  close(pfd[1]);

  DarwinAiocb bad = make_cb(1000, 0, wbuf, 4);
  check(run(B_aio_write, ptr(&bad)).err == d::EBADF_, "kLogFd rejected with EBADF");
  bad = make_cb(fd, -1, wbuf, 4);
  check(run(B_aio_write, ptr(&bad)).err == d::EINVAL_, "negative offset returns EINVAL");
  bad = make_cb(fd, 0, nullptr, 4);
  check(run(B_aio_write, ptr(&bad)).err == d::EINVAL_, "null buf returns EINVAL");

  // XNU ignores aio_reqprio (uninitialized stack aiocb with negative reqprio is accepted).
  DarwinAiocb priocb = make_cb(fd, 0, wbuf, 4);
  priocb.reqprio = -42;
  check(run(B_aio_write, ptr(&priocb)).err == 0 && run(B_aio_return, ptr(&priocb)).v0 == 4,
        "negative aio_reqprio ignored like XNU");

  // Out-of-guest aio_buf (e.g. __PAGEZERO < 4 GiB) never touches host memory and completes
  // with aio_error == EFAULT and aio_return == -1, matching unmapped guest pages.
  g_deny_addr = ptr(wbuf);
  bad = make_cb(fd, 0, wbuf, 4);
  check(run(B_aio_write, ptr(&bad)).err == 0, "out-of-guest buf submits without touching host mem");
  r = run(B_aio_error, ptr(&bad));
  check(r.err == 0 && r.v0 == d::EFAULT_, "aio_error on out-of-guest buf reports EFAULT");
  r = run(B_aio_return, ptr(&bad));
  check(r.err == 0 && static_cast<int64_t>(r.v0) == -1,
        "aio_return on out-of-guest buf returns -1");
  g_deny_addr = 0;

  // aio_cancel fd mismatch -> EBADF.
  int dupfd = dup(fd);
  check(dupfd >= 0, "dup fd");
  DarwinAiocb mcb = make_cb(fd, 0, wbuf, 4);
  check(run(B_aio_cancel, static_cast<uint64_t>(dupfd), ptr(&mcb)).err == d::EBADF_,
        "aio_cancel fd mismatch returns EBADF");
  close(dupfd);

  // 8. aio_suspend when empty -> EINVAL; timeout with unrelated work -> EAGAIN; reset clears table.
  check(run(B_aio_suspend, ptr(list1), 1, ptr(&zero)).err == d::EINVAL_,
        "aio_suspend with empty table returns EINVAL");
  DarwinAiocb kcb = make_cb(fd, 0, wbuf, 4);
  check(run(B_aio_write, ptr(&kcb)).err == 0, "queue request for suspend/reset check");
  uint64_t other[1] = {ptr(&bad)};
  check(run(B_aio_suspend, ptr(other), 1, ptr(&zero)).err == d::EAGAIN_,
        "aio_suspend timeout on unmatched aiocbp returns EAGAIN");
  reset();
  check(run(B_aio_error, ptr(&kcb)).err == d::EINVAL_, "reset() clears pending/done requests");

  close(fd);
  if (failures) return 1;
  puts("done");
  return 0;
}
