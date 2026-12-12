// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/cpu_topology.h and gpu/host/gpu_perf.hpp: synthetic sysfs trees for
// Exynos 2400 (1+5+4 / 4-cluster), cpu_capacity fallback, symmetric CPUs, and GpuPerf
// affinity intersection + diagnostics.
//   scripts/test-host.sh
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../gpu/host/gpu_perf.hpp"
#include "../../kernel/cpu_topology.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

void mkdir_p(const std::string& path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
  }
  mkdir(cur.c_str(), 0755);
}

void write_file(const std::string& path, const char* content) {
  size_t slash = path.rfind('/');
  if (slash != std::string::npos) mkdir_p(path.substr(0, slash));
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    ssize_t n = write(fd, content, strlen(content));
    (void)n;
    close(fd);
  }
}

std::string make_temp_dir() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char tmpl[512];
  int n = snprintf(tmpl, sizeof tmpl, "%s/idroid-topo-XXXXXX", tmp);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof tmpl) return std::string();
  char* d = mkdtemp(tmpl);
  if (!d) {
    perror("mkdtemp");
    return std::string();
  }
  return std::string(d);
}

void test_exynos_2400_cpufreq() {
  std::string root = make_temp_dir();
  check(!root.empty(), "created temp dir for Exynos 2400 cpufreq tree");
  if (root.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "1958400\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0 1 2 3\n");
  write_file(root + "/cpufreq/policy4/cpuinfo_max_freq", "2592000\n");
  write_file(root + "/cpufreq/policy4/related_cpus", "4-6\n");
  write_file(root + "/cpufreq/policy7/cpuinfo_max_freq", "2900000\n");
  write_file(root + "/cpufreq/policy7/related_cpus", "7 8\n");
  write_file(root + "/cpufreq/policy9/cpuinfo_max_freq", "3206400\n");
  write_file(root + "/cpufreq/policy9/related_cpus", "9\n");
  for (int c = 1; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/online", c == 9 ? "0\n" : "1\n");
  }

  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 9, &topo);
  check(topo.source == kCpuTopoCpufreq, "Exynos 2400 discovered via cpufreq");
  check(topo.configured_cpus == 10 && topo.online_cpus == 9, "configured=10 online=9");
  check(topo.clusters == 4, "Exynos 2400 reports 4 clusters");
  check(topo.nperflevels == 2, "Exynos 2400 reports 2 perflevels");
  check(topo.p_cpus == 6 && topo.e_cpus == 4, "Exynos 2400 separates 6 P-cores and 4 E-cores");
  bool p_ok = true;
  for (int c = 0; c < 10; ++c) {
    bool expect_p = c >= 4;
    if (static_cast<bool>(CPU_ISSET(c, &topo.p_mask)) != expect_p) p_ok = false;
    if (static_cast<bool>(CPU_ISSET(c, &topo.e_mask)) == expect_p) p_ok = false;
  }
  check(p_ok, "Exynos 2400 P-mask is CPUs 4-9 and E-mask is CPUs 0-3");
  char mask_str[64];
  cpu_topology_format_mask(&topo.p_mask, mask_str, sizeof mask_str);
  check(strcmp(mask_str, "4-9") == 0, "formatted P-core mask is 4-9");
  int p_online = cpu_topology_count_online_at(root.c_str(), &topo.p_mask, topo.p_cpus);
  int e_online = cpu_topology_count_online_at(root.c_str(), &topo.e_mask, topo.e_cpus);
  check(p_online == 5 && e_online == 4, "offlining cpu9 drops online P-cores to 5 while E-cores stay 4");
}

void test_cpu_capacity_fallback() {
  std::string root = make_temp_dir();
  check(!root.empty(), "created temp dir for cpu_capacity fallback tree");
  if (root.empty()) return;
  // No cpufreq directory: simulates SELinux blocking cpufreq policy nodes.
  const char* caps[10] = {"260\n", "260\n", "260\n", "260\n", "630\n",
                          "630\n", "630\n", "750\n", "750\n", "1024\n"};
  for (int c = 0; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/cpu_capacity", caps[c]);
  }
  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 10, &topo);
  check(topo.source == kCpuTopoCapacity, "blocked cpufreq falls back to cpu_capacity");
  check(topo.clusters == 4, "cpu_capacity fallback detects 4 clusters");
  check(topo.nperflevels == 2, "cpu_capacity fallback reports 2 perflevels");
  check(topo.p_cpus == 6 && topo.e_cpus == 4, "cpu_capacity fallback separates 6 P-cores and 4 E-cores");
  bool p_ok = true;
  for (int c = 0; c < 10; ++c) {
    if (static_cast<bool>(CPU_ISSET(c, &topo.p_mask)) != (c >= 4)) p_ok = false;
  }
  check(p_ok, "cpu_capacity fallback selects CPUs 4-9 as P-cores");
}

void test_symmetric_and_missing() {
  std::string root = make_temp_dir();
  check(!root.empty(), "created temp dir for symmetric CPU tree");
  if (root.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "2400000\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0-7\n");
  for (int c = 0; c < 8; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/cpu_capacity", "1024\n");
  }
  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 8, 8, &topo);
  check(topo.source == kCpuTopoFallback, "symmetric CPU reports fallback source");
  check(topo.nperflevels == 1 && topo.clusters == 1, "symmetric CPU reports 1 perflevel and 1 cluster");
  check(topo.p_cpus == 0 && topo.e_cpus == 0, "symmetric CPU leaves P/E masks empty");

  CpuTopology missing;
  cpu_topology_discover_at("/nonexistent/idroid/sysfs", 4, 4, &missing);
  check(missing.source == kCpuTopoFallback && missing.nperflevels == 1 && missing.clusters == 1,
        "missing sysfs falls back safely to 1 perflevel and 1 cluster");
}

struct FakePerf {
  cpu_set_t cur_mask{};
  cpu_set_t applied_mask{};
  int get_calls = 0;
  int set_calls = 0;
  int set_fail_errno = 0;
  std::vector<std::string> log;
};

FakePerf* g_perf;

int fake_getaffinity(pid_t, size_t, cpu_set_t* mask) {
  ++g_perf->get_calls;
  *mask = g_perf->cur_mask;
  return 0;
}

int fake_setaffinity(pid_t, size_t, const cpu_set_t* mask) {
  ++g_perf->set_calls;
  if (g_perf->set_fail_errno) {
    errno = g_perf->set_fail_errno;
    return -1;
  }
  g_perf->applied_mask = *mask;
  return 0;
}

int fake_setprio(int, id_t, int) { return 0; }

void fake_say(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g_perf->log.push_back(line);
}

bool has_log(const FakePerf& f, const char* sub) {
  for (const std::string& l : f.log)
    if (l.find(sub) != std::string::npos) return true;
  return false;
}

void test_all_p_cores_offline() {
  std::string root = make_temp_dir();
  check(!root.empty(), "created temp dir for all-P-cores-offline tree");
  if (root.empty()) return;
  write_file(root + "/cpufreq/policy0/cpuinfo_max_freq", "1958400\n");
  write_file(root + "/cpufreq/policy0/related_cpus", "0-3\n");
  write_file(root + "/cpufreq/policy4/cpuinfo_max_freq", "2900000\n");
  write_file(root + "/cpufreq/policy4/related_cpus", "4-9\n");
  // cpu0 is non-hotpluggable (no online file), cpu1-3 (E-cores) online, cpu4-9 (P-cores) offline.
  for (int c = 1; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/online", c >= 4 ? "0\n" : "1\n");
  }

  CpuTopology topo;
  cpu_topology_discover_at(root.c_str(), 10, 4, &topo);
  check(topo.nperflevels == 2 && topo.p_cpus == 6 && topo.e_cpus == 4,
        "all-P-cores-offline tree still discovers 6 P-cores and 4 E-cores");
  int p_online = cpu_topology_perflevel0_online_at(root.c_str(), &topo, 4);
  int e_online = cpu_topology_count_online_at(root.c_str(), &topo.e_mask, topo.e_cpus);
  check(p_online == 0 && e_online == 4,
        "all P-cores offline reports 0 online perflevel0 CPUs while E-cores stay 4");

  // Unreadable sysfs online nodes still use the non-zero fallback estimate.
  int p_fallback = cpu_topology_perflevel0_online_at("/nonexistent/idroid/sysfs", &topo, 4);
  check(p_fallback == 4, "unreadable sysfs online nodes fall back to min(p_cpus, online_cpus)");
}

void test_gpu_perf() {
  std::string root = make_temp_dir();
  check(!root.empty(), "created temp dir for GpuPerf tree");
  if (root.empty()) return;
  const char* caps[10] = {"260\n", "260\n", "260\n", "260\n", "630\n",
                          "630\n", "630\n", "750\n", "750\n", "1024\n"};
  for (int c = 0; c < 10; ++c) {
    write_file(root + "/cpu" + std::to_string(c) + "/cpu_capacity", caps[c]);
  }

  FakePerf fake;
  g_perf = &fake;
  GpuPerf::Seams seams;
  seams.getaffinity = fake_getaffinity;
  seams.setaffinity = fake_setaffinity;
  seams.setprio = fake_setprio;
  seams.sysfs_cpu_root = root.c_str();

  GpuPerf perf(fake_say, seams);
  perf.init();
  check(perf.has_p_cores && perf.p_cpus == 6, "GpuPerf::init discovers 6 P-cores via cpu_capacity");
  check(has_log(fake, "cpu_capacity") && has_log(fake, "4-9"), "GpuPerf::init logs source and P-core mask");

  // Inherited affinity restricted to CPUs 0-6 -> intersection must be 4-6.
  CPU_ZERO(&fake.cur_mask);
  for (int c = 0; c <= 6; ++c) CPU_SET(c, &fake.cur_mask);
  check(perf.boost_tid(42, -8, true), "boost_tid succeeds when intersection is non-empty");
  check(fake.set_calls == 1 && CPU_COUNT(&fake.applied_mask) == 3 && CPU_ISSET(4, &fake.applied_mask) &&
            CPU_ISSET(5, &fake.applied_mask) && CPU_ISSET(6, &fake.applied_mask) &&
            !CPU_ISSET(7, &fake.applied_mask),
        "boost_tid intersects p_mask with sched_getaffinity");

  // No overlap (inherited affinity only on E-cores 0-3) -> must not call setaffinity.
  CPU_ZERO(&fake.cur_mask);
  for (int c = 0; c <= 3; ++c) CPU_SET(c, &fake.cur_mask);
  check(!perf.boost_tid(43, -8, true) && fake.set_calls == 1,
        "boost_tid skips sched_setaffinity when intersection is empty");
  check(has_log(fake, "no overlap"), "boost_tid logs empty affinity overlap");

  // sched_setaffinity failure -> returns false and logs error.
  CPU_ZERO(&fake.cur_mask);
  for (int c = 0; c < 10; ++c) CPU_SET(c, &fake.cur_mask);
  fake.set_fail_errno = EPERM;
  check(!perf.boost_tid(44, -8, true) && fake.set_calls == 2, "boost_tid returns false on sched_setaffinity error");
  check(has_log(fake, "sched_setaffinity(44) failed"), "boost_tid logs sched_setaffinity failure");

  // No P-cores discovered -> logs inactive.
  FakePerf fallback_fake;
  g_perf = &fallback_fake;
  seams.sysfs_cpu_root = "/nonexistent/idroid/sysfs";
  GpuPerf fallback_perf(fake_say, seams);
  fallback_perf.init();
  check(!fallback_perf.has_p_cores && has_log(fallback_fake, "inactive") && has_log(fallback_fake, "fallback"),
        "GpuPerf::init logs fallback when no P-cores are discovered");

  // Compile threads stay excluded from frame-thread placement.
  check(GpuPerf::is_frame_thread_comm("reims-vgpu.wind") && GpuPerf::is_frame_thread_comm("reims-vgpu.rt-h") &&
            GpuPerf::is_frame_thread_comm("m2v-submit") && GpuPerf::is_frame_thread_comm("m2v-complete") &&
            !GpuPerf::is_frame_thread_comm("reims-vgpu.grap") &&
            !GpuPerf::is_frame_thread_comm("reims-vgpu.graphics-compile-0"),
        "frame thread matcher includes render/handoff/submit/complete and excludes shader compile threads");
}

}  // namespace

int main() {
  test_exynos_2400_cpufreq();
  test_cpu_capacity_fallback();
  test_symmetric_and_missing();
  test_all_p_cores_offline();
  test_gpu_perf();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
