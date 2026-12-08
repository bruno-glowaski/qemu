#ifndef PC_IPC_COMMON_ABI_H
#define PC_IPC_COMMON_ABI_H

#include "../core/common.h"

enum ipc_abi_version {
  IPC_ABI_VERSION_1_0 = 0,
};

#define ABI_VERSION IPC_ABI_VERSION_1_0

/*
 * Shared-memory layout (memfd, both sides):
 *   [CONTROL_OFF .. CONTROL_OFF + CONTROL_SIZE)  struct ipc_control
 *   [QUEUE_OFF ..)                               SPSCQueue
 *
 * Same layout discipline as struct sc_queue_control in sc-common/abi.h.
 */

#define CONTROL_OFF 0
#define CONTROL_SIZE 4096
#define QUEUE_OFF CONTROL_SIZE

#define IPC_PATH_MAX 256

#define IPC_DEFAULT_SOCK_PATH "/tmp/ipc-queue.sock"

/*
 * Closed flags shared through the control region. Each side stores its own
 * flag in its `close` op; the other side loads it in its `is_closed` op.
 * Cache-line aligned so the two sides never share a line.
 */
struct ipc_control {
  atomic_bool_t producer_closed;
  uint8_t _p0[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];

  atomic_bool_t consumer_closed;
  uint8_t _p1[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];
};

_Static_assert(offsetof(struct ipc_control, producer_closed) == 0,
               "bad producer_closed offset");
_Static_assert(offsetof(struct ipc_control, consumer_closed) == 64,
               "bad consumer_closed offset");

/*
 * Control-socket message stream (one stream socket, fixed-size messages):
 *
 *   consumer -> producer:  1 dummy byte + 3 fds (memfd, evfd, evfd)
 *                          via SCM_RIGHTS (attach, control plane)
 *   producer -> consumer:  HandshakeInfo              (exchange op)
 *   consumer -> producer:  HandshakeInfo              (exchange op)
 *   producer -> consumer:  struct ipc_barrier_msg     (barrier op)
 *   consumer -> producer:  struct ipc_barrier_msg     (barrier op)
 *
 * Both sides send then receive per phase, so the phases interleave without
 * deadlock and the same op code works on both sides.
 */
struct ipc_barrier_msg {
  uint32_t abi_version;
  uint32_t wait_mode;
};

#endif // !PC_IPC_COMMON_ABI_H
