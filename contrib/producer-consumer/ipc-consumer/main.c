#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/eventfd.h>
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

#define IPC_SIDE_PRODUCER 0

#include "../ipc-common/abi.h"
#include "../core/consumer.h"
#include "../ipc-common/runtime.h"
#include "../ipc-common/transport.h"

#define IPC_QUEUE_LEN 128
#define IPC_EVENT_LEN 1000

static PerPacketEvents events_data[IPC_EVENT_LEN];
static EventBuffer events;

/*
 * Control plane: append the run's events to the event path. The run starts
 * with a #config header line (run config + fixed-point x1e6 cycles_per_ns)
 * so that runs sharing one file stay separable, followed by 16 u64 columns
 * per row, component-major (producer's 8 then consumer's 8), the exact
 * layout tools/plot_timeline.py consumes.
 */
static void ipc_write_csv(const char *path, const char *run_id,
                          const Costs *costs, double cycles_per_ns) {
  FILE *f;
  uint64_t i;

  f = fopen(path, "a");
  if (f == NULL) {
    fprintf(stderr, "ipc-consumer: %s: %s\n", path, strerror(errno));
    return;
  }

  fprintf(
      f, "#config %s,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
      run_id, (unsigned)WAIT_MODE, (unsigned long long)IPC_QUEUE_LEN,
      (unsigned long long)IPC_EVENT_LEN, (unsigned long long)costs->yield,
      (unsigned long long)costs->resume, (unsigned long long)costs->work,
      (unsigned long long)costs->notify, (unsigned long long)costs->sleep,
      (unsigned long long)(cycles_per_ns * 1e6));
  fprintf(stderr,
          "ipc-consumer: run '%s' config: wait_mode=%u queue_len=%llu "
          "event_len=%llu yield=%llu resume=%llu work=%llu notify=%llu "
          "sleep=%llu cycles_per_ns=%llu\n",
          run_id, (unsigned)WAIT_MODE, (unsigned long long)IPC_QUEUE_LEN,
          (unsigned long long)IPC_EVENT_LEN, (unsigned long long)costs->yield,
      (unsigned long long)costs->resume, (unsigned long long)costs->work,
      (unsigned long long)costs->notify, (unsigned long long)costs->sleep,
      (unsigned long long)(cycles_per_ns * 1e6));

  for (i = 0; i < events.len; i++) {
    const PerPacketEvents *e = &events.data[i];

    fprintf(
        f,
        "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
        "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
        (unsigned long long)e->producer.yield_start,
        (unsigned long long)e->producer.yield_end,
        (unsigned long long)e->producer.resume_start,
        (unsigned long long)e->producer.resume_end,
        (unsigned long long)e->producer.work_start,
        (unsigned long long)e->producer.work_end,
        (unsigned long long)e->producer.notify_start,
        (unsigned long long)e->producer.notify_end,
        (unsigned long long)e->consumer.yield_start,
        (unsigned long long)e->consumer.yield_end,
        (unsigned long long)e->consumer.resume_start,
        (unsigned long long)e->consumer.resume_end,
        (unsigned long long)e->consumer.work_start,
        (unsigned long long)e->consumer.work_end,
        (unsigned long long)e->consumer.notify_start,
        (unsigned long long)e->consumer.notify_end);
  }
  fclose(f);
}

int main(int argc, char **argv) {
  int res = 0;
  int listener = -1;
  int sock = -1;
  int memfd = -1, evfd_p2c = -1, evfd_c2p = -1;
  IpcTransport transport = {.sock = -1, .wake_fd = -1, .wait_fd = -1,
                            .mmap_control = NULL, .mmap_queue = NULL,
                            .peer_gone = 0, .my_closed = NULL,
                            .peer_closed = NULL};
  struct ipc_control *control = NULL;
  struct sockaddr_un addr;
  uint64_t map_size =
      CONTROL_SIZE + calculate_spsc_queue_size(IPC_QUEUE_LEN);
  char event_path[IPC_PATH_MAX];
  char sock_path[IPC_PATH_MAX] = IPC_DEFAULT_SOCK_PATH;
  int cpu = 1;
  int n;
  char *run_id = "";

  /* Extract --run-id before cost parsing (it takes a value, not a number). */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--run-id") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "ipc: missing value for --run-id\n");
        return 1;
      }
      run_id = argv[i + 1];
      memmove(&argv[i], &argv[i + 2], (argc - i - 1) * sizeof(*argv));
      argc -= 2;
      break;
    }
  }

  Costs costs;
  int parsed = ipc_parse_costs(argc, argv, &costs);
  if (parsed < 0) {
    return 1;
  }
  argc = parsed;
  if (argc < 2 || argc > 4) {
    fprintf(stderr,
            "usage: %s <event-path> [socket-path] [cpu] [--run-id ID] "
            "[--yield N --resume N --work N --notify N --sleep N]\n",
            argv[0]);
    return 1;
  }
  if (argv[1][0] == '/') {
    n = snprintf(event_path, sizeof(event_path), "%s", argv[1]);
  } else {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
      perror("getcwd");
      return 1;
    }
    n = snprintf(event_path, sizeof(event_path), "%s/%s", cwd, argv[1]);
  }
  if (n < 0 || (size_t)n >= sizeof(event_path)) {
    fprintf(stderr, "event path too long\n");
    return 1;
  }
  if (argc > 2) {
    snprintf(sock_path, sizeof(sock_path), "%s", argv[2]);
  }
  if (argc > 3) {
    cpu = atoi(argv[3]);
  }
  if (cpu < 0 || cpu >= 256) {
    fprintf(stderr,
            "usage: %s <event-path> [socket-path] [cpu] [--run-id ID] "
            "[--yield N --resume N --work N --notify N --sleep N]\n",
            argv[0]);
    return 1;
  }

  ipc_runtime_setup(cpu);

  memfd = memfd_create("ipc-queue", 0);
  if (memfd < 0) {
    perror("memfd_create");
    res = 1;
    goto cleanup;
  }
  if (ftruncate(memfd, (off_t)map_size) < 0) {
    perror("ftruncate");
    res = 1;
    goto cleanup;
  }

  transport.mmap_control = mmap(NULL, CONTROL_SIZE, PROT_READ | PROT_WRITE,
                                MAP_SHARED, memfd, CONTROL_OFF);
  if (transport.mmap_control == MAP_FAILED) {
    perror("mmap(control)");
    res = 1;
    goto cleanup;
  }
  transport.mmap_queue =
      mmap((char *)transport.mmap_control + CONTROL_SIZE,
           map_size - QUEUE_OFF, PROT_READ | PROT_WRITE, MAP_SHARED, memfd,
           QUEUE_OFF);
  if (transport.mmap_queue == MAP_FAILED) {
    perror("mmap(queue)");
    res = 1;
    goto cleanup;
  }
  spsc_queue_init((SPSCQueue *)transport.mmap_queue, IPC_QUEUE_LEN);

  evfd_p2c = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (evfd_p2c < 0) {
    perror("eventfd");
    res = 1;
    goto cleanup;
  }
  evfd_c2p = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (evfd_c2p < 0) {
    perror("eventfd");
    res = 1;
    goto cleanup;
  }

  unlink(sock_path);
  listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listener < 0) {
    perror("socket");
    res = 1;
    goto cleanup;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("bind");
    res = 1;
    goto cleanup;
  }
  if (listen(listener, 1) < 0) {
    perror("listen");
    res = 1;
    goto cleanup;
  }

  for (;;) {
    sock = accept(listener, NULL, NULL);
    if (sock < 0) {
      if (errno == EINTR) {
        if (ipc_signal_received) {
          res = 130;
          goto cleanup;
        }
        continue;
      }
      perror("accept");
      res = 1;
      goto cleanup;
    }
    break;
  }
  close(listener);
  listener = -1;

  {
    // Attach: 1 dummy byte + 3 fds (memfd, evfd_p2c, evfd_c2p) via
    // SCM_RIGHTS. The producer's ipc_recv_attach consumes the dummy byte.
    char dummy = 0;
    char cbuf[CMSG_SPACE(sizeof(int) * 3)] = {0};
    int fds[3] = {memfd, evfd_p2c, evfd_c2p};
    struct iovec iov = {.iov_base = &dummy, .iov_len = 1};
    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = cbuf,
        .msg_controllen = sizeof(cbuf),
    };
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);

    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 3);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));

    if (sendmsg(sock, &msg, 0) < 0) {
      perror("sendmsg(attach)");
      res = 1;
      goto cleanup;
    }
  }

  transport.sock = sock;
  control = transport.mmap_control;
  transport.wake_fd = evfd_c2p; // consumer writes to wake the producer
  transport.wait_fd = evfd_p2c; // producer writes; consumer polls
  transport.my_closed = &control->consumer_closed;
  transport.peer_closed = &control->producer_closed;
  transport.cycles_per_ns = ipc_measure_tsc_freq();
  if (transport.cycles_per_ns <= 0) {
    fprintf(stderr, "tsc: not ticking\n");
    res = 1;
    goto cleanup;
  }

  event_buffer_init(events_data, IPC_EVENT_LEN, &events);

  {
    ConsumerInfo info = {
        .costs = costs,
        .runtime = IpcUserRuntimeAsRuntimeMut(NULL),
        .transport = IpcTransportAsTransportMut(&transport),
        .events = &events,
    };

    res = run_consumer(&info);
  }

  if (events.len > 0) {
    ipc_write_csv(event_path, run_id, &costs, transport.cycles_per_ns);
  }

  if (res == CRINTERRUPTED) {
    res = 130;
  } else if (res < 0) {
    fprintf(stderr, "ipc-consumer: %s\n", strerror(-res));
    res = 1;
  } else {
    res = 0;
  }

cleanup:
  if (transport.mmap_queue != NULL) {
    munmap(transport.mmap_queue, map_size - QUEUE_OFF);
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
  if (listener >= 0) {
    close(listener);
  }
  unlink(sock_path);
  exit(res);
}
