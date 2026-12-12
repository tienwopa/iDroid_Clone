// SPDX-License-Identifier: GPL-3.0-or-later

#include "identity.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>

#include "path.h"

namespace idroid::identity {
namespace {

Identity g_id;
bool g_loaded = false;
unsigned g_scale = 3;

void set(char* dst, size_t cap, const char* v) { snprintf(dst, cap, "%s", v); }

void apply(const char* k, const char* v) {
  if (!*v) return;
  if (!strcmp(k, "machine")) set(g_id.machine, sizeof g_id.machine, v);
  else if (!strcmp(k, "board")) set(g_id.board, sizeof g_id.board, v);
  else if (!strcmp(k, "target_type")) set(g_id.target_type, sizeof g_id.target_type, v);
  else if (!strcmp(k, "hostname")) set(g_id.hostname, sizeof g_id.hostname, v);
  else if (!strcmp(k, "os_build")) set(g_id.os_build, sizeof g_id.os_build, v);
  else if (!strcmp(k, "os_version")) set(g_id.os_version, sizeof g_id.os_version, v);
  else if (!strcmp(k, "kern_version")) set(g_id.kern_version, sizeof g_id.kern_version, v);
  else if (!strcmp(k, "panel_width")) g_id.panel_width = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "panel_height")) g_id.panel_height = static_cast<uint32_t>(atoi(v));
  else if (!strcmp(k, "panel_ppi")) g_id.panel_ppi = static_cast<uint32_t>(atoi(v));
}

}  // namespace

const Identity& get() {
  if (g_loaded) return g_id;
  g_loaded = true;
  char hp[path::kMax];
  if (path::resolve("/System/Library/Caches/idroid/identity", true, hp) != 0) return g_id;
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return g_id;
  char buf[2048];
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return g_id;
  buf[n] = 0;
  for (char* line = buf; line && *line;) {
    char* nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (char* eq = strchr(line, '=')) {
      *eq = 0;
      apply(line, eq + 1);
    }
    line = nl ? nl + 1 : nullptr;
  }
  if (!g_id.panel_width || !g_id.panel_height || !g_id.panel_ppi) {
    Identity phone;
    g_id.panel_width = phone.panel_width, g_id.panel_height = phone.panel_height, g_id.panel_ppi = phone.panel_ppi;
  }
  return g_id;
}

unsigned display_scale() { return g_scale; }

bool configure_display(const char* spec) {
  if (!phone()) return false;
  // Accept only the phone layouts offered by the app (PhoneDisplay.java): an offered width in
  // points at 2x or 3x, and a height in points, even, from the iPhone's own shape (390 x 844)
  // to 12:5, so that the app can follow a taller Android screen's shape edge to edge. No
  // changes to the stored identity.
  // Only as the app writes it (PhoneDisplay.parse): no signs, spaces or leading zeros, which
  // sscanf alone would let through.
  unsigned w = 0, h = 0, scale = 0;
  if (sscanf(spec, "%5ux%5u@%1u", &w, &h, &scale) != 3) return false;
  char canonical[32];
  snprintf(canonical, sizeof canonical, "%ux%u@%u", w, h, scale);
  if (strcmp(spec, canonical)) return false;
  if ((scale != 2 && scale != 3) || w % scale || h % scale) return false;
  const unsigned points = w / scale, height = h / scale;
  bool offered = false;
  for (unsigned p : {320u, 346u, 390u, 460u, 520u}) offered |= p == points;
  if (!offered || height % 2) return false;
  const unsigned stock = 2 * ((points * 422 + 195) / 390), tallest = points * 6 / 5 * 2;
  if (height < stock || height > tallest) return false;
  g_id.panel_width = w;
  g_id.panel_height = h;
  g_id.panel_ppi = (460 * w + 585) / 1170;
  g_scale = scale;
  return true;
}

bool phone() { return strncmp(get().machine, "iPhone", 6) == 0; }
bool watch() { return strncmp(get().machine, "Watch", 5) == 0; }
bool mac() { return strncmp(get().machine, "Mac", 3) == 0; }

bool ios() { return phone() || strncmp(get().machine, "iPad", 4) == 0; }

}  // namespace idroid::identity
