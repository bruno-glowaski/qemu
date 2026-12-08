#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef WAIT_MODE
#define WAIT_MODE WAIT_MODE_NOTIFY
#endif // WAIT_MODE

#define IPC_SIDE_PRODUCER 1

#include "../ipc-common/abi.h"
#include "../core/producer.h"
#include "../ipc-common/runtime.h"
#include "../ipc-common/transport.h"

#define IPC_CONNECT_TRIES 200
#define IPC_CONNECT_RETRY_NS 100000000 // 100 ms

/*
 * Control plane: receive the attach message -- 1 dummy byte plus 3 fds
 * (memfd, evfd_p2c, evfd_c2p) via SCM_RIGHTS, sent by the consumer before
 * run_consumer.
 */
static int ipc_recv_attach(int fd, int *memfd, int *evfd_p2c, int *evfd_c2p) {
  char dummy;
  char cbuf[CMSG_SPACE(sizeof(int) * 3)];
  struct iovec iov = {.iov_base = &dummy, .iov_len = 1};
  struct msghdr msg = {
      .msg_iov = &iov,
      .msg_iovlen = 1,
      .msg_control = cbuf,
      .msg_controllen = sizeof(cbuf),
  };
  struct cmsghdr *cmsg;
  int fds[3] = {-1, -1, -1};
  int n = 0;
  int ret;

  for (;;) {
    ret = recvmsg(fd, &msg, 0);
    if (ret < 0) {
      if (errno == EINTR)
        continue;
      return -errno;
    }
    break;
  }

  for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
       cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
      continue;
    for (int i = 0;
         i < (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int)) &&
         n < 3;
         i++) {
      fds[n++] = ((int *)CMSG_DATA(cmsg))[i];
    }
  }

  if (n != 3)
    return -EPROTO;

  *memfd = fds[0];
  *evfd_p2c = fds[1];
  *evfd_c2p = fds[2];
  return 0;
}

int main(int argc, char **argv) {
  int res = 0;
  int sock = -1;
  int memfd = -1, evfd_p2c = -1, evfd_c2p = -1;
  IpcTransport transport = {.sock = -1, .wake_fd = -1, .wait_fd = -1,
                            .mmap_control = NULL, .mmap_queue = NULL,
                            .peer_gone = 0, .my_closed = NULL,
                            .peer_closed = NULL};
  struct ipc_control *control = NULL;
  struct sockaddr_un addr;
  struct stat st;
  uint64_t map_size = 0, queue_size = 0;
  char sock_path[IPC_PATH_MAX] = IPC_DEFAULT_SOCK_PATH;
  int cpu = 0;
  int tries;
  struct timespec retry = {.tv_sec = 0, .tv_nsec = IPC_CONNECT_RETRY_NS};

  Costs costs;
  int parsed = ipc_parse_costs(argc, argv, &costs);
  if (parsed < 0) {
    return 1;
  }
  argc = parsed;
  if (argc > 3) {
    fprintf(stderr,
            "usage: %s [socket-path] [cpu] "
            "[--yield N --resume N --work N --notify N --sleep N]\n",
            argv[0]);
    return 1;
  }
  if (argc > 1) {
    snprintf(sock_path, sizeof(sock_path), "%s", argv[1]);
  }
  if (argc > 2) {
    cpu = atoi(argv[2]);
  }
  if (cpu < 0 || cpu >= 256) {
    fprintf(stderr,
            "usage: %s [socket-path] [cpu] "
            "[--yield N --resume N --work N --notify N --sleep N]\n",
            argv[0]);
    return 1;
  }

  ipc_runtime_setup(cpu);

  sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (sock < 0) {
    perror("socket");
    res = 1;
    goto cleanup;
  }

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

  for (tries = 0; tries < IPC_CONNECT_TRIES; tries++) {
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0)
      break;
    if (errno != ECONNREFUSED && errno != ENOENT) {
      perror("connect");
      res = 1;
      goto cleanup;
    }
    if (ipc_signal_received) {
      res = 130;
      goto cleanup;
    }
    nanosleep(&retry, NULL);
  }
  if (tries >= IPC_CONNECT_TRIES) {
    fprintf(stderr, "connect: no consumer at %s\n", sock_path);
    res = 1;
    goto cleanup;
  }
  transport.sock = sock;

  res = ipc_recv_attach(sock, &memfd, &evfd_p2c, &evfd_c2p);
  if (res < 0) {
    fprintf(stderr, "attach: %s\n", strerror(-res));
    res = 1;
    goto cleanup;
  }

  if (fstat(memfd, &st) < 0 || (uint64_t)st.st_size <= QUEUE_OFF) {
    fprintf(stderr, "attach: bad shared memory size\n");
    res = 1;
    goto cleanup;
  }
  map_size = (uint64_t)st.st_size;
  queue_size = map_size - QUEUE_OFF;

  transport.mmap_control = mmap(NULL, CONTROL_SIZE, PROT_READ | PROT_WRITE,
                                MAP_SHARED, memfd, CONTROL_OFF);
  if (transport.mmap_control == MAP_FAILED) {
    perror("mmap(control)");
    res = 1;
    goto cleanup;
  }
  transport.mmap_queue =
      mmap((char *)transport.mmap_control + CONTROL_SIZE, queue_size,
           PROT_READ | PROT_WRITE, MAP_SHARED, memfd, QUEUE_OFF);
  if (transport.mmap_queue == MAP_FAILED) {
    perror("mmap(queue)");
    res = 1;
    goto cleanup;
  }
  close(memfd);
  memfd = -1;

  control = transport.mmap_control;
  transport.wake_fd = evfd_p2c; // producer writes to wake the consumer
  transport.wait_fd = evfd_c2p; // consumer writes; producer polls
  transport.my_closed = &control->producer_closed;
  transport.peer_closed = &control->consumer_closed;
  transport.cycles_per_ns = ipc_measure_tsc_freq();
  if (transport.cycles_per_ns <= 0) {
    fprintf(stderr, "tsc: not ticking\n");
    res = 1;
    goto cleanup;
  }

  {
    ProducerInfo info = {
        .costs = costs,
        .runtime = IpcUserRuntimeAsRuntimeMut(NULL),
        .transport = IpcTransportAsTransportMut(&transport),
    };

    res = run_producer(&info);
  }

  if (res == CRINTERRUPTED) {
    res = 130;
  } else if (res < 0) {
    fprintf(stderr, "ipc-producer: %s\n", strerror(-res));
    res = 1;
  } else {
    res = 0;
  }

cleanup:
  if (transport.mmap_queue != NULL) {
    munmap(transport.mmap_queue, queue_size);
  }
  if (transport.mmap_control != NULL) {
    munmap(transport.mmap_control, CONTROL_SIZE);
  }
  if (evfd_c2p >= 0) {
    close(evfd_c2p);
  }
  if (evfd_p2c >= 0) {
    close(evfd_p2c);
  }
  if (memfd >= 0) {
    close(memfd);
  }
  if (sock >= 0) {
    close(sock);
  }
  exit(res);
}
