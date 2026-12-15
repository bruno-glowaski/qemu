#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#ifndef WAIT_MODE
#define WAIT_MODE WAIT_MODE_NOTIFY
#endif // WAIT_MODE

#include "../core/common.h"
#include "../sc-common/abi.h"
#include "../core/producer.h"
#include "../linux-user/common.h"

typedef struct {
  int fd;
  void *mmap_control;
  void *mmap_queue;
  double cycles_per_ns;
} SyscallTransport;

static int syscall_transport_exchange_handshake(TransportMut self,
                                                HandshakeInfo *recv) {
  HandshakeInfo send = {
      .abi_version = SC_ABI_VERSION_1_0,
      .wait_mode = WAIT_MODE,
  };
  const SyscallTransport *st = self.data;
  if (ioctl(st->fd, IOCTL_SC_HANDSHAKE, &send) < 0) {
    perror("ioctl(HANDSHAKE)\n");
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
  const SyscallTransport *st = self.data;
  struct timespec ts;
  uint64_t ns;

  if (st->cycles_per_ns <= 0.0) {
    return -ENOTSUP;
  }

  ns = (uint64_t)((double)duration_in_cycles / st->cycles_per_ns + 0.5);
  ts.tv_sec = ns / 1000000000ULL;
  ts.tv_nsec = (long)(ns % 1000000000ULL);

  if (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL) != 0) {
    if (errno == EINTR) {
      return CRINTERRUPTED;
    }
    return -errno;
  }
  return 0;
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

  /* The SLEEP nap is a real sleep, not a busy-wait. Short nanosleeps get the
   * thread's timer_slack_ns (50 us by default) added on top, so clear it so
   * we sleep for the interval `Costs.sleep` actually requests. */
  (void)prctl(PR_SET_TIMERSLACK, 0);

  /* Measure TSC frequency so the sleep op can turn `Costs.sleep` cycles into
   * a nanosleep interval. One-time ~10 ms, before the handshake. */
  {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000}; // 10 ms
    uint64_t t0 = read_tsc();

    clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    transport.cycles_per_ns = (double)(read_tsc() - t0) / 10e6;
  }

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
