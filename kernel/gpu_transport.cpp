// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu_link.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace idroid::gpulink {

// One request and its reply. The reply's bytes past its header land in `bytes`, a file it
// carries in *passed.
bool exchange(int fd, const Request& rq, const void* struct_in, Reply& rp,
              std::vector<uint8_t>& bytes, int* passed) {
  iovec out[2] = {{const_cast<Request*>(&rq), sizeof rq},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(sizeof rq + rq.struct_in_size)) return false;
  const bool small_reply = rq.op != kHello && rq.struct_out_max <= 256;
  uint8_t small_buf[256];
  iovec in[2] = {{&rp, sizeof rp}, {small_buf, sizeof small_buf}};
  if (!small_reply) {
    bytes.resize(rq.op == kHello ? kStructMax :
                 std::min<uint64_t>(rq.struct_out_max, kStructMax));
    in[1] = {bytes.data(), bytes.size()};
  }
  // A reply owns at most one descriptor. Leave room to identify and close
  // unexpected duplicates even when a peer sends several in one control entry.
  alignas(cmsghdr) char control[CMSG_SPACE(4 * sizeof(int))];
  msghdr reply{};
  reply.msg_iov = in;
  reply.msg_iovlen = 2;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  // Linux SOCK_SEQPACKET reports the full packet length with MSG_TRUNC.
  // A legacy host can send more than requested: validate its wire length
  // before using the prefix the caller has room for.
  do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC | MSG_TRUNC);
  while (n < 0 && errno == EINTR);
  int got = -1;
  bool extra_fd = false;
  if (n >= 0) {
    for (cmsghdr* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm)) {
      if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
      const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (size_t i = 0; i < count; ++i) {
        int received;
        memcpy(&received, CMSG_DATA(cm) + i * sizeof(int), sizeof received);
        if (got < 0) got = received;
        else { ::close(received); extra_fd = true; }
      }
    }
  }
  const bool ok = !extra_fd && n >= static_cast<ssize_t>(sizeof rp) && !(reply.msg_flags & MSG_CTRUNC) &&
                  rp.struct_out_size <= (small_reply ? sizeof small_buf : kStructMax) &&
                  sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= kScalars;
  if (ok) {
    if (small_reply) bytes.assign(small_buf, small_buf + rp.struct_out_size);
    else bytes.resize(std::min<size_t>(bytes.size(), rp.struct_out_size));
  } else bytes.clear();
  if (ok && passed) *passed = got;
  else if (got >= 0) ::close(got);
  return ok;
}

}  // namespace idroid::gpulink
