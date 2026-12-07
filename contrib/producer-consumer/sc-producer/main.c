#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef WAIT_MODE
#define WAIT_MODE WAIT_MODE_NOTIFY
#endif // WAIT_MODE

#include "../core/common.h"
#include "../core/producer.h"
#include "../linux-user/common.h"
#include "../sc-common/abi.h"

typedef struct {
  int fd;
  void *mmap_control;
  void *mmap_queue;
} SyscallTransport;

static int syscall_transport_exchange_handshake(TransportMut self,
                                                HandshakeInfo *recv) {
  HandshakeInfo send = {
      .abi_version = SC_ABI_VERSION_1_0,
      .wait_mode = WAIT_MODE,
  };
  const SyscallTransport *st = self.data;
  if (ioctl(st->fd, IOCTL_SC_HANDSHAKE, &send) < 0) {
    return -errno;
  }
  *recv = send;
  return 0;
}

static SPSCQueue *syscall_transport_get_queue(TransportConst self) {
  const SyscallTransport *st = self.data;
  return st->mmap_queue;
}

static bool syscall_transport_is_closed(TransportConst self) {
  const SyscallTransport *st = self.data;
  const struct sc_queue_control *control = st->mmap_control;
  return ab_load_acquire(&control->is_closed);
}

static int syscall_transport_ready_barrier_wait(TransportMut self) {
  const SyscallTransport *st = self.data;
  if (ioctl(st->fd, IOCTL_SC_WAIT_BARRIER) < 0) {
    return -errno;
  }
  return 0;
}

static int syscall_transport_wait_until(TransportMut self) {
  const SyscallTransport *st = self.data;
  struct pollfd pfd = {.fd = st->fd, .events = POLLIN, .revents = 0};
  int res;

  res = poll(&pfd, 1, -1);
  if (res < 0) {
    return -errno;
  }

  if (spsc_queue_peek_push(st->mmap_queue) != NULL) {
    return 0;
  }
  if (syscall_transport_is_closed(AsTransportConst(self))) {
    return CRCLOSED;
  }
  return 0;
}

static int syscall_transport_notify(TransportMut self) {
  const SyscallTransport *st = self.data;
  if (ioctl(st->fd, IOCTL_SC_NOTIFY) < 0) {
    return -errno;
  }
  return 0;
}

static int syscall_transport_sleep(TransportMut self, uint64_t duration_in_cycles) {
  (void)self;
  (void)duration_in_cycles;
  return -ENOTSUP;
}

static void syscall_transport_close(TransportMut self) {
  SyscallTransport *st = self.data;
  if (st->fd != -1) {
    close(st->fd);
    st->fd = -1;
  }
}

static const TransportOps syscall_transport_ops = {
    .exchange_handshake = syscall_transport_exchange_handshake,
    .get_queue = syscall_transport_get_queue,
    .ready_barrier_wait = syscall_transport_ready_barrier_wait,
    .wait_until = syscall_transport_wait_until,
    .notify = syscall_transport_notify,
    .sleep = syscall_transport_sleep,
    .is_closed = syscall_transport_is_closed,
    .close = syscall_transport_close,
};

declare_impl(SyscallTransport, Transport, syscall_transport_ops);

int main(int argc, char **argv) {
  int res = 0;
  int n;
  SyscallTransport transport = {.fd = -1, .mmap_control = NULL,
                                .mmap_queue = NULL};

  if (argc != 2) {
    fprintf(stderr, "usage: %s <event-path>\n", argv[0]);
    return 1;
  }

  struct sc_ioctl_config config = {0};
  if (argv[1][0] == '/') {
    n = snprintf(config.event_path, SC_PATH_MAX, "%s", argv[1]);
  } else {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
      perror("getcwd");
      return 1;
    }
    n = snprintf(config.event_path, SC_PATH_MAX, "%s/%s", cwd, argv[1]);
  }
  if (n < 0 || (size_t)n >= SC_PATH_MAX) {
    fprintf(stderr, "event path too long\n");
    return 1;
  }

  linux_user_runtime_setup();

  transport.fd = open("/dev/sc-queue", O_RDWR);
  if (transport.fd == -1) {
    perror("open\n");
    res = 1;
    goto error;
  }

  if (ioctl(transport.fd, IOCTL_SC_CONFIG, &config) < 0) {
    perror("ioctl(CONFIG)\n");
    res = 1;
    goto close_fd;
  }

  if (config.abi_version != ABI_VERSION) {
    fprintf(stderr, "abi_version mismatch: expected %u; got %u\n", ABI_VERSION,
            config.abi_version);
    res = 1;
    goto close_fd;
  }

  if (config.wait_mode != WAIT_MODE) {
    fprintf(stderr, "wait_mode mismatch: expected %u; got %u\n", WAIT_MODE,
            config.wait_mode);
    res = 1;
    goto close_fd;
  }

  transport.mmap_control = mmap(NULL, CONTROL_SIZE, PROT_READ, MAP_SHARED,
                                transport.fd, CONTROL_OFF);
  if (transport.mmap_control == MAP_FAILED) {
    perror("mmap(control)");
    res = 1;
    goto close_fd;
  }
  transport.mmap_queue = mmap(NULL, config.queue_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED, transport.fd, QUEUE_OFF);
  if (transport.mmap_queue == MAP_FAILED) {
    perror("mmap(queue)");
    res = 1;
    goto munmap_control;
  }

  ProducerInfo info = {
      .costs = {.yield = 500, .resume = 500, .work = 3000, .notify = 500,
                .sleep = 1000},
      .runtime = LinuxUserRuntimeAsRuntimeMut(NULL),
      .transport = SyscallTransportAsTransportMut(&transport),
  };
  res = run_producer(&info);

  if (res == CRINTERRUPTED) {
    res = 130;
  } else if (res < 0) {
    res = 1;
  } else {
    res = 0;
  }

  if (transport.mmap_queue != NULL) {
    munmap(transport.mmap_queue, config.queue_size);
  }
munmap_control:
  if (transport.mmap_control != NULL) {
    munmap(transport.mmap_control, CONTROL_SIZE);
  }
close_fd:
  if (transport.fd != -1) {
    close(transport.fd);
    transport.fd = -1;
  }
error:
  exit(res);
}
