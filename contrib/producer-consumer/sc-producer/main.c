#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define WAIT_MODE WAIT_MODE_NOTIFY

#include "../core/common.h"
#include "../core/producer.h"
#include "../linux-user/common.h"
#include "../sc-common/abi.h"

typedef struct {
  int fd;
  void *mmap_control;
  void *mmap_queue;
} SyscallTransport;

static SPSCQueue *syscall_transport_get_queue(TransportConst self) {
  const SyscallTransport *st = self.data;
  return st->mmap_queue;
}

static bool syscall_transport_is_closed(TransportConst self) {
  const SyscallTransport *st = self.data;
  const struct sc_queue_control *control = st->mmap_control;
  return ab_load_acquire(&control->is_closed);
}

static int syscall_transport_exchange_handshake(TransportMut self,
                                                HandshakeInfo *recv) {
  int res;
  HandshakeInfo send = {
      .abi_version = SC_ABI_VERSION_1_0,
      .wait_mode = WAIT_MODE,
  };
  const SyscallTransport *st = self.data;
  res = ioctl(st->fd, IOCTL_SC_HANDSHAKE, &send);
  if (res > 0) {
    *recv = send;
  }
  return res;
}

static const TransportOps syscall_transport_ops = {
    .exchange_handshake = syscall_transport_exchange_handshake,
    .get_queue = syscall_transport_get_queue,
    .is_closed = syscall_transport_is_closed,
    .ready_barrier_wait = syscall_transport_ready_barrier_wait,
    .wait_until = syscall_transport_wait_until,
    .notify = syscall_transport_notify,
    .close = syscall_transport_close,
};

declare_impl(SyscallTransport, Transport, syscall_transport_ops);

int main(int argc, char **argv) {
  int res = 0;
  SyscallTransport transport;

  linux_user_runtime_setup();

  transport.fd = open("/dev/sc-queue", O_RDWR);

  if (transport.fd == -1) {
    perror("open\n");
    res = 1;
    goto error;
  }

  struct sc_ioctl_config config = {0};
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

  transport.mmap_control = mmap(NULL, config.queue_size, PROT_READ, MAP_SHARED,
                                transport.fd, CONTROL_OFF);
  if (transport.mmap_control == NULL) {
    perror("mmap(control)");
    res = 1;
    goto close_fd;
  }
  transport.mmap_queue = mmap(NULL, config.queue_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED, transport.fd, QUEUE_OFF);
  if (transport.mmap_queue == NULL) {
    perror("mmap(queue)");
    res = 1;
    goto munmap_control;
  }

  if (ioctl(transport.fd, IOCTL_SC_WAIT_BARRIER) < 0) {
    perror("ioctl(WAIT_BARRIER)");
    res = 1;
    goto munmap_queue;
  }

  ProducerInfo info = {
      .costs = {.yield = 500, .resume = 500, .work = 3000, .notify = 500},
      .runtime = LinuxUserRuntimeAsRuntimeMut(NULL),
      .transport = SyscallTransportAsTransportMut(&transport),
  };
  run_producer(&info);

munmap_queue:
  munmap(transport.mmap_queue, config.queue_size);
munmap_control:
  munmap(transport.mmap_control, CONTROL_SIZE);
close_fd:
  close(transport.fd);
error:
  exit(res);
}
