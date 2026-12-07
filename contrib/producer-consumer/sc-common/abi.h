#ifndef PC_SC_COMMON_ABI_H
#define PC_SC_COMMON_ABI_H

#include <linux/ioctl.h>

#include "../core/common.h"

enum sc_abi_version { SC_ABI_VERSION_1_0 = 0 };

#define ABI_VERSION SC_ABI_VERSION_1_0

#define CONTROL_OFF 0
#define CONTROL_SIZE 4096
#define QUEUE_OFF CONTROL_SIZE

#define SC_PATH_MAX 256

struct sc_queue_control {
  atomic_bool_t is_closed;
  uint8_t _p0[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];

  atomic_bool_t producer_ready;
  uint8_t _p1[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];

  atomic_bool_t consumer_ready;
  uint8_t _p2[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];
};

_Static_assert(offsetof(struct sc_queue_control, is_closed) == 0,
               "bad is_closed offset");
_Static_assert(offsetof(struct sc_queue_control, producer_ready) == 64,
               "bad producer_ready offset");
_Static_assert(offsetof(struct sc_queue_control, consumer_ready) == 128,
               "bad consumer_ready offset");

struct sc_ioctl_config {
  char event_path[SC_PATH_MAX];
  uint32_t abi_version;
  uint32_t wait_mode;
  uint64_t queue_size;
  uint64_t queue_len;
};

#define IOCTL_SC_ID 0x67

#define IOCTL_SC_HANDSHAKE _IOWR(IOCTL_SC_ID, 0x00, HandshakeInfo)
#define IOCTL_SC_CONFIG _IOWR(IOCTL_SC_ID, 0x01, struct sc_ioctl_config)
#define IOCTL_SC_WAIT_BARRIER _IO(IOCTL_SC_ID, 0x02)
#define IOCTL_SC_NOTIFY _IO(IOCTL_SC_ID, 0x03)

#endif // !PC_SC_COMMON_ABI_H
