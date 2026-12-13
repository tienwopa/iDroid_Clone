// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../kernel/gpu_link.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace idroid::gpulink;

static size_t open_files() {
  DIR* dir = opendir("/proc/self/fd");
  assert(dir);
  size_t n = 0;
  while (readdir(dir)) ++n;
  closedir(dir);
  return n;
}

static void check(Op op, unsigned wanted, unsigned sent, unsigned declared, unsigned files,
                  bool keep_fd, bool valid) {
  const auto before = open_files();
  int pair[2];
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
  Reply reply{};
  reply.out[0] = 123;
  reply.struct_out_size = declared;
  std::vector<uint8_t> body(sent);
  for (size_t i = 0; i < body.size(); ++i) body[i] = static_cast<uint8_t>(i);
  iovec parts[] = {{&reply, sizeof reply}, {body.data(), body.size()}};
  msghdr packet{};
  packet.msg_iov = parts;
  packet.msg_iovlen = 2;
  alignas(cmsghdr) char control[CMSG_SPACE(3 * sizeof(int))]{};
  if (files) {
    packet.msg_control = control;
    packet.msg_controllen = CMSG_SPACE(files * sizeof(int));
    auto* c = CMSG_FIRSTHDR(&packet);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(files * sizeof(int));
    for (size_t i = 0; i < files; ++i) memcpy(CMSG_DATA(c) + i * sizeof(int), pair, sizeof(int));
  }
  assert(sendmsg(pair[1], &packet, 0) == static_cast<ssize_t>(sizeof reply + sent));

  const uint8_t input[] = {1, 2, 3, 0, 5};
  Request rq{};
  rq.op = op;
  rq.struct_out_max = wanted;
  rq.struct_in_size = sizeof input;
  Reply parsed{};
  int fd = -1;
  std::vector<uint8_t> output = {99};
  assert(exchange(pair[0], rq, input, parsed, output, keep_fd ? &fd : nullptr) == valid);
  uint8_t request[sizeof rq + sizeof input];
  assert(recv(pair[1], request, sizeof request, 0) == sizeof request);
  assert(!memcmp(request, &rq, sizeof rq) && !memcmp(request + sizeof rq, input, sizeof input));
  if (valid) {
    const size_t expected = op == kHello || wanted <= 256 ? sent : std::min(wanted, sent);
    assert(parsed.out[0] == 123 && output.size() == expected);
    assert(std::equal(output.begin(), output.end(), body.begin()));
  } else assert(output.empty());
  if (files && valid && keep_fd) {
    assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    close(fd);
  } else assert(fd == -1);
  close(pair[0]);
  close(pair[1]);
  assert(open_files() == before);
}

int main() {
  check(kMethod, 0, 0, 0, 0, false, true);
  check(kOpen, 0, 0, 0, 1, true, true);
  check(kMethod, 4, 4, 4, 1, false, true);
  check(kMethod, 256, 256, 256, 0, false, true);
  check(kMethod, 256, 257, 257, 1, true, false);
  check(kMethod, 257, 257, 257, 0, false, true);
  check(kMethod, 4096, 8192, 8192, 0, false, true);
  check(kMethod, 4096, 1024, 1025, 1, true, false);
  check(kMethod, kStructMax, kStructMax + 1, kStructMax + 1, 0, false, false);
  check(kHello, 0, kStructMax, kStructMax, 0, false, true);
  check(kOpen, 0, 0, 0, 2, true, false);
  check(kOpen, 0, 0, 0, 3, true, false);
  puts("GPU transport passed");
}
