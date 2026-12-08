#ifndef PC_IPC_TRANSPORT_H
#define PC_IPC_TRANSPORT_H

/*
 * The data-plane transport shared by both sides of the IPC pair. The
 * producer main includes this header after `#define IPC_SIDE_PRODUCER 1`,
 * the consumer main after `#define IPC_SIDE_PRODUCER 0`; the bit selects
 * the side-specific peek in `wait_until`. Every op is the same compiled
 * code on both sides.
 *
 * Data-plane syscall budget:
 *   POLL:   none (portable_cpu_relax() in the core tick loop)
 *   SLEEP:  one clock_nanosleep per yield
 *   NOTIFY: poll + 8-byte drain read per yield, one 8-byte write per
 *            notification
 *
 * The control socket is only *observed* (POLLHUP/EOF), never read or
 * written, and only in NOTIFY mode as an extra pollfd inside the same
 * yield syscall. POLL/SLEEP modes never touch it, so there a peer that
 * dies without running its close op (e.g. SIGKILL) is not observed: the
 * run then only ends via a signal to this side or the shared closed flag.
 */

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../core/common.h"

#ifndef IPC_SIDE_PRODUCER
#error "define IPC_SIDE_PRODUCER as 1 (producer) or 0 (consumer)"
#endif // IPC_SIDE_PRODUCER

typedef struct {
  int sock; // control-plane socket; observed for EOF by wait_until
  int wake_fd; // eventfd this side writes to wake the peer
  int wait_fd; // eventfd the peer writes; this side polls it
  void *mmap_control;
  void *mmap_queue;
  double cycles_per_ns; // measured at startup; feeds the sleep op
  volatile int peer_gone;
  atomic_bool_t *my_closed;
  atomic_bool_t *peer_closed;
} IpcTransport;

static int ipc_send_all(int fd, const void *buf, size_t len) {
  size_t off = 0;

  while (off < len) {
    ssize_t n = send(fd, (const char *)buf + off, len - off, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -errno;
    }
    off += (size_t)n;
  }
  return 0;
}

static int ipc_recv_all(int fd, void *buf, size_t len) {
  size_t off = 0;

  while (off < len) {
    ssize_t n = recv(fd, (char *)buf + off, len - off, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -errno;
    }
    if (n == 0)
      return -ECONNRESET;
    off += (size_t)n;
  }
  return 0;
}

static SPSCQueue *ipc_transport_get_queue(TransportConst self) {
  const IpcTransport *t = self.data;

  return (SPSCQueue *)t->mmap_queue;
}

static int ipc_transport_exchange_handshake(TransportMut self,
                                            HandshakeInfo *recv) {
  IpcTransport *t = self.data;
  HandshakeInfo send = {.abi_version = ABI_VERSION, .wait_mode = WAIT_MODE};
  int res;

  res = ipc_send_all(t->sock, &send, sizeof(send));
  if (res < 0)
    return res;

  return ipc_recv_all(t->sock, recv, sizeof(*recv));
}

static int ipc_transport_ready_barrier_wait(TransportMut self) {
  IpcTransport *t = self.data;
  struct ipc_barrier_msg send = {.abi_version = ABI_VERSION,
                                 .wait_mode = WAIT_MODE};
  struct ipc_barrier_msg reply = {0};
  int res;

  res = ipc_send_all(t->sock, &send, sizeof(send));
  if (res < 0)
    return res;

  res = ipc_recv_all(t->sock, &reply, sizeof(reply));
  if (res < 0)
    return res;

  if (reply.abi_version != ABI_VERSION || reply.wait_mode != WAIT_MODE)
    return -EPROTO;

  return 0;
}

#if IPC_SIDE_PRODUCER
#define ipc_transport_peek(queue) spsc_queue_peek_push(queue)
#else
#define ipc_transport_peek(queue) spsc_queue_peek_pop(queue)
#endif

static int ipc_transport_notify(TransportMut self) {
  IpcTransport *t = self.data;
  uint64_t one = 1;
  ssize_t n;

  do {
    n = write(t->wake_fd, &one, sizeof(one));
  } while (n < 0 && errno == EINTR);
  if (n < 0)
    return -errno;

  return 0;
}

static int ipc_transport_wait_until(TransportMut self) {
  IpcTransport *t = self.data;
  struct pollfd pfds[2] = {
      {.fd = t->wait_fd, .events = POLLIN},
      {.fd = t->sock, .events = POLLIN},
  };
  uint64_t drain;
  int res;

  // EINTR means a real SIGINT/SIGTERM arrived: report it as completion,
  // the core loop's is_interrupted check (and the run exit) handle the
  // rest. Returning 0 would re-enter the wait before that check.
  res = poll(pfds, 2, -1);
  if (res < 0) {
    if (errno == EINTR)
      return CRINTERRUPTED;
    return -errno;
  }

  if (pfds[0].revents & POLLIN) {
    // Drain the doorbell; one read takes the whole counter.
    ssize_t n = read(t->wait_fd, &drain, sizeof(drain));
    (void)n;
  }
  if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
    t->peer_gone = 1;
  }

  // Woken: return at once if work is already available, report completion
  // if the peer is closed, otherwise fall through -- the core loop
  // re-peeks and re-enters the wait if nothing is there yet.
  if (ipc_transport_peek((SPSCQueue *)t->mmap_queue) != NULL)
    return 0;
  if (ab_load_acquire(t->peer_closed) || t->peer_gone)
    return CRCLOSED;

  return 0;
}

static int ipc_transport_sleep(TransportMut self, uint64_t duration_in_cycles)
{
  IpcTransport *t = self.data;
  struct timespec ts;
  uint64_t ns;

  ns = (uint64_t)((double)duration_in_cycles / t->cycles_per_ns + 0.5);
  ts.tv_sec = ns / 1000000000ULL;
  ts.tv_nsec = (long)(ns % 1000000000ULL);

  if (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL) != 0) {
    if (errno == EINTR)
      return CRINTERRUPTED;
    return -errno;
  }

  return 0;
}

static bool ipc_transport_is_closed(TransportConst self) {
  const IpcTransport *t = self.data;

  return ab_load_acquire(t->peer_closed) || t->peer_gone;
}

static void ipc_transport_close(TransportMut self) {
  IpcTransport *t = self.data;
  uint64_t one = 1;
  ssize_t n;

  ab_store_release(t->my_closed, true);

  // Best-effort wake of a waiting peer; all errors are ignorable.
  do {
    n = write(t->wake_fd, &one, sizeof(one));
  } while (n < 0 && errno == EINTR);
  (void)n;
}

static const TransportOps ipc_transport_ops = {
    .exchange_handshake = ipc_transport_exchange_handshake,
    .get_queue = ipc_transport_get_queue,
    .ready_barrier_wait = ipc_transport_ready_barrier_wait,
    .notify = ipc_transport_notify,
    .wait_until = ipc_transport_wait_until,
    .sleep = ipc_transport_sleep,
    .is_closed = ipc_transport_is_closed,
    .close = ipc_transport_close,
};

declare_impl(IpcTransport, Transport, ipc_transport_ops);

/*
 * Control-plane helper: measure the TSC frequency (cycles per ns) once at
 * startup so the sleep op can convert `Costs.sleep` cycles to a
 * clock_nanosleep duration.
 */
static double ipc_measure_tsc_freq(void) {
  uint64_t t0, t1;
  struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000}; // 10 ms

  t0 = read_tsc();
  (void)clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
  t1 = read_tsc();

  return (double)(t1 - t0) / 10e6;
}

#endif // !PC_IPC_TRANSPORT_H
