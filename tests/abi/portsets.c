// SPDX-License-Identifier: GPL-3.0-or-later

// A port's membership of port sets: what the calls answer, and what the port's receive
// status says of it (mps_pset).
#include <mach/mach.h>

#include "abi.h"

static void pset(const char* key, mach_port_t port) {
  mach_port_status_t st = {0};
  mach_msg_type_number_t n = MACH_PORT_RECEIVE_STATUS_COUNT;
  kern_return_t kr = mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&st, &n);
  REC(key, "kr=%d count=%u mps_pset=%u", kr, n, st.mps_pset);
}

// Queue both ports before receiving. Reverse their insertion order relative to
// their first messages so a fixed member priority is visible in the result.
static void delivery_order(mach_port_t set, mach_port_t first, mach_port_t second, int size_query) {
  mach_port_t destinations[] = {second, second, first, first};
  for (int i = 0; i < 4; ++i) {
    mach_msg_header_t h = {0};
    h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    h.msgh_remote_port = destinations[i];
    h.msgh_id = 10 + i;
    mach_msg_return_t kr = mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, 0, 100, 0);
    if (kr) { REC("send ready member", "kr=%d", kr); return; }
  }
  struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg = {0};
  if (size_query) {
    mach_msg_return_t kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT,
                                    0, sizeof msg.h, set, 100, 0);
    REC("query ready member size", "too large=%d", kr == MACH_RCV_TOO_LARGE);
  }
  int ids[4];
  for (int i = 0; i < 4; ++i) {
    mach_msg_return_t kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, set, 100, 0);
    ids[i] = kr ? -1 : msg.h.msgh_id;
  }
  REC(size_query ? "order after size query" : "ready member order",
      "%d %d %d %d", ids[0], ids[1], ids[2], ids[3]);
}

int main(void) {
  mach_port_t self = mach_task_self(), port, other, a, b, c;
  mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port);
  mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &other);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &a);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &b);
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &c);

  pset("status in no set", port);
  REC("insert into a", "kr=%d", mach_port_insert_member(self, port, a));
  pset("status in one set", port);
  REC("insert into b", "kr=%d", mach_port_insert_member(self, port, b));
  pset("status in two sets", port);
  REC("insert into b again", "kr=%d", mach_port_insert_member(self, port, b));
  REC("insert into a port", "kr=%d", mach_port_insert_member(self, port, other));
  REC("insert a set into a set", "kr=%d", mach_port_insert_member(self, a, b));

  REC("extract from b", "kr=%d", mach_port_extract_member(self, port, b));
  REC("extract from b again", "kr=%d", mach_port_extract_member(self, port, b));
  pset("status after extract", port);

  mach_port_insert_member(self, port, b);
  REC("move to c", "kr=%d", mach_port_move_member(self, port, c));
  pset("status after move", port);
  REC("move to none", "kr=%d", mach_port_move_member(self, port, MACH_PORT_NULL));
  pset("status after move to none", port);
  REC("move to none again", "kr=%d", mach_port_move_member(self, port, MACH_PORT_NULL));

  // A set that goes away takes no member with it.
  mach_port_insert_member(self, port, b);
  REC("destroy b", "kr=%d", mach_port_mod_refs(self, b, MACH_PORT_RIGHT_PORT_SET, -1));
  pset("status after its set went", port);
  mach_port_insert_member(self, port, c);
  mach_port_insert_member(self, other, c);
  delivery_order(c, port, other, 0);
  delivery_order(c, port, other, 1);
  ABI_END();
  return 0;
}
