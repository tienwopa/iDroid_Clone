// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of path::resolve (built for Android, run on the device): "." and ".." are
// looked up inside a directory, as XNU's namei does, so a path prefix that is a file is
// ENOTDIR and one that is not there ENOENT; symbolic links are resolved before them.
//   scripts/test-host.sh
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"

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
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

// Resolves path; it has to fail with want (0: succeed), into host_want when given.
static void expect(const char* path, int want, const char* host_want = nullptr, bool follow = true) {
  char host[path::kMax];
  int e = path::resolve(path, follow, host);
  if (e != want) {
    fprintf(stderr, "FAIL %s: errno %d, want %d\n", path, e, want);
    ++failures;
  } else if (want == 0 && host_want && strcmp(host, host_want) != 0) {
    fprintf(stderr, "FAIL %s: host %s, want %s\n", path, host, host_want);
    ++failures;
  } else {
    printf("ok %s\n", path);
  }
}

// Linux CI normally permits link(2). Exercise the same fallback as a denied Android link.
static bool cache_links() {
  std::string cache = std::string(path::root()) + "/NetworkCache";
  std::string blobs = cache + "/Blobs", records = cache + "/Records";
  std::string hash = blobs + "/hash", record = records + "/key-blob", other = records + "/other-blob";
  if (mkdir(cache.c_str(), 0700) || mkdir(blobs.c_str(), 0700) || mkdir(records.c_str(), 0700)) return false;
  FILE* f = fopen(hash.c_str(), "w");
  if (!f) return false;
  fputs("body", f);
  fclose(f);

  char body[path::kMax];
  auto check = [&](const char* guest, unsigned links) {
    struct stat st;
    if (path::resolve(guest, true, body) || stat(body, &st)) return false;
    darwin::apply_guest_mode(st, body, -1);
    return st.st_nlink == links && st.st_size == 4;
  };
  const char* source = "/NetworkCache/Blobs/hash";
  bool ok = path::link_fallback(hash.c_str(), record.c_str(), EACCES) == 0 && check(source, 2);
  if (ok) ok = path::link_fallback(body, other.c_str(), EPERM) == 0 && check(source, 3);
  if (ok) ok = check("/NetworkCache/Records/key-blob", 3);
  if (path::unlink_file(record.c_str()) || !check(source, 2)) ok = false;
  if (path::unlink_file(other.c_str()) || !check(source, 1)) ok = false;
  if (path::unlink_file(hash.c_str()) || access(body, F_OK) == 0 || errno != ENOENT) ok = false;
  rmdir((blobs + "/.idroid").c_str());
  rmdir(blobs.c_str());
  rmdir(records.c_str());
  rmdir(cache.c_str());
  return ok;
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax], p[path::kMax], want[path::kMax];
  snprintf(root, sizeof root, "%s/pathtest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  auto at = [&](const char* rel, char* out) { snprintf(out, path::kMax, "%s%s", root, rel); };
  at("/dir", p); mkdir(p, 0755);
  at("/dir/sub", p); mkdir(p, 0755);
  at("/dir/file", p); if (FILE* f = fopen(p, "w")) fclose(f);
  at("/other", p); mkdir(p, 0755);
  at("/link", p); symlink("dir", p);
  path::set_root(root);
  if (!cache_links()) {
    fprintf(stderr, "FAIL NetworkCache blob links\n");
    ++failures;
  }

  // A path through directories: "." and ".." take back what they follow.
  at("/dir/file", want);
  expect("/dir/sub/../file", 0, want);
  expect("/.nofollow/dir/file", 0, want, false);
  expect("/.nofollow//dir/file", 0, want);
  expect("/.nofollow/link/file", darwin::ELOOP_, nullptr, false);
  expect("/.nofollow/link", darwin::ELOOP_);
  at("/link", want);
  expect("/.nofollow/link", 0, want, false);
  at("/.nofollow-other", want);
  expect("/.nofollow-other", 0, want);
  at("/dir", want);
  expect("/dir/../dir", 0, want);
  expect("/dir/sub/../../dir", 0, want);
  // The guest's "/" is the root and a slash: resolve keeps it as root + "/".
  snprintf(want, sizeof want, "%s/", root);
  expect("/..", 0, want);
  expect("/.", 0, want);

  // What ".." follows must be a directory, as XNU's namei checks: a file is ENOTDIR,
  // and a component that is not there is ENOENT, never skipped over.
  expect("/dir/file/..", darwin::ENOTDIR_);
  expect("/dir/file/.", darwin::ENOTDIR_);
  expect("/dir/file/.", darwin::ENOTDIR_, nullptr, false);
  expect("/missing/../dir", darwin::ENOENT_);

  // A symbolic link is resolved first: ".." is the target's.
  at("/dir/file", want);
  expect("/link/../dir/file", 0, want);

  // Relative paths start from the working directory, which is a directory too.
  if (path::chdir("/dir")) {
    fprintf(stderr, "FAIL chdir /dir\n");
    ++failures;
  } else {
    at("/dir/file", want);
    expect("sub/../file", 0, want);
    snprintf(want, sizeof want, "%s/", root);
    expect("..", 0, want);
  }

  // System path cache: writable iOS roots (g_macos_ssv == false) must never cache
  // symlinks across mutations, while sealed macOS roots cache eligible entries, reuse
  // final lstat metadata in resolve_stat, and stay race-free on slot collisions.
  {
    auto mk = [&](const char* rel) {
      at(rel, p);
      mkdir(p, 0755);
    };
    auto touch = [&](const char* rel, const char* body) {
      at(rel, p);
      if (FILE* f = fopen(p, "w")) {
        fputs(body, f);
        fclose(f);
      }
    };
    mk("/usr");
    mk("/usr/lib");
    mk("/usr/local");
    mk("/System");
    mk("/System/Library");
    mk("/System/Library/Caches");
    mk("/System/Volumes");
    mk("/System/Volumes/Data");
    touch("/usr/lib/a", "a");
    touch("/usr/lib/b", "bb");
    touch("/usr/local/a", "a");
    touch("/usr/local/b", "bb");
    at("/usr/lib/link", p);
    symlink("a", p);
    at("/usr/local/link", p);
    symlink("a", p);

    // 1. iOS (unsealed): replacing symlink must be visible immediately.
    darwin::g_macos_ssv = false;
    at("/usr/lib/a", want);
    expect("/usr/lib/link", 0, want);
    at("/usr/lib/link", p);
    unlink(p);
    symlink("b", p);
    at("/usr/lib/b", want);
    expect("/usr/lib/link", 0, want);

    // 2. macOS sealed root: verify resolve_stat returns final metadata and exclusions stay uncached.
    darwin::g_macos_ssv = true;
    struct stat rst{};
    bool have_st = false;
    char host_buf[path::kMax];
    if (path::resolve_stat("/usr/lib/b", true, host_buf, &rst, &have_st) != 0 || !have_st ||
        rst.st_size != 2) {
      fprintf(stderr, "FAIL resolve_stat metadata reuse\n");
      ++failures;
    } else {
      printf("ok resolve_stat metadata reuse\n");
    }
    // Excluded writable subtree (/usr/local) must reflect symlink replacement even when ssv=true.
    at("/usr/local/a", want);
    expect("/usr/local/link", 0, want);
    at("/usr/local/link", p);
    unlink(p);
    symlink("b", p);
    at("/usr/local/b", want);
    expect("/usr/local/link", 0, want);

    // 3. Concurrent lookups and replacements across colliding hash slots (TSan-safe).
    auto fnv1a_test = [](const char* s, size_t n) {
      uint64_t h = 14695981039346656037ull;
      for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 1099511628211ull;
      }
      return h;
    };
    struct Entry {
      std::string guest;
      std::string host;
    };
    std::vector<Entry> entries;
    // Build 8 distinct /usr/lib/<name> entries hashing to the same slot so threads churn it.
    const uint64_t target_slot = fnv1a_test("/usr/lib/c0", 11) & 1023;
    for (int i = 0; entries.size() < 8 && i < 100000; ++i) {
      std::string g = "/usr/lib/c" + std::to_string(i);
      if ((fnv1a_test(g.c_str(), g.size()) & 1023) == target_slot) {
        std::string tg = "/usr/lib/t" + std::to_string(entries.size());
        at(tg.c_str(), p);
        if (FILE* f = fopen(p, "w")) fclose(f);
        at(g.c_str(), p);
        symlink(tg.c_str() + 9, p);
        at(tg.c_str(), want);
        entries.push_back({g, want});
      }
    }
    std::atomic<int> bad{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, t]() {
        char h[path::kMax];
        for (int iter = 0; iter < 4000; ++iter) {
          const Entry& e = entries[(iter + t) % entries.size()];
          struct stat st_local{};
          bool got_st = false;
          if (path::resolve_stat(e.guest.c_str(), true, h, &st_local, &got_st) != 0 || !got_st ||
              e.host != h) {
            bad.fetch_add(1, std::memory_order_relaxed);
            break;
          }
        }
      });
    }
    for (auto& w : workers) w.join();
    if (bad.load() != 0) {
      fprintf(stderr, "FAIL concurrent path cache collision stress (%d)\n", bad.load());
      ++failures;
    } else {
      printf("ok concurrent path cache collision stress\n");
    }

    // Cleanup temporary trees.
    darwin::g_macos_ssv = false;
    for (size_t i = 0; i < entries.size(); ++i) {
      unlink((std::string(root) + entries[i].guest).c_str());
      unlink((std::string(root) + "/usr/lib/t" + std::to_string(i)).c_str());
    }
    for (const char* f : {"/usr/lib/a", "/usr/lib/b", "/usr/lib/link",
                          "/usr/local/a", "/usr/local/b", "/usr/local/link"}) {
      at(f, p);
      unlink(p);
    }
    for (const char* d : {"/usr/lib", "/usr/local", "/usr",
                          "/System/Library/Caches", "/System/Library",
                          "/System/Volumes/Data", "/System/Volumes", "/System"}) {
      at(d, p);
      rmdir(p);
    }
  }

  // Clean up.
  at("/dir/file", p); unlink(p);
  at("/dir/sub", p); rmdir(p);
  at("/dir", p); rmdir(p);
  at("/link", p); unlink(p);
  at("/other", p); rmdir(p);
  rmdir(root);

  if (failures) {
    fprintf(stderr, "pathtest: %d failed\n", failures);
    return 1;
  }
  printf("pathtest: all ok\n");
  return 0;
}
