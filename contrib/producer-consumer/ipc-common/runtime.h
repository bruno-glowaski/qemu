#ifndef PC_IPC_RUNTIME_H
#define PC_IPC_RUNTIME_H

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/common.h"

static volatile sig_atomic_t ipc_signal_received = 0;
static int ipc_runtime_cpu = 0;

typedef void IpcUserRuntime;

static bool ipc_user_runtime_is_interrupted(RuntimeConst self) {
  (void)self;
  return ipc_signal_received != 0;
}

static void ipc_user_runtime_fix_hart(RuntimeMut self) {
  cpu_set_t cpuset;
  int ret;

  (void)self;
  CPU_ZERO(&cpuset);
  CPU_SET(ipc_runtime_cpu, &cpuset);

  ret = pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);

  if (ret != 0) {
    fprintf(stderr, "[ipc-runtime] failed to fix hart on CPU %d\n",
            ipc_runtime_cpu);
    abort();
  }
}

static const RuntimeOps ipc_user_runtime_ops = {
    .fix_hart = ipc_user_runtime_fix_hart,
    .is_interrupted = ipc_user_runtime_is_interrupted,
};

static void ipc_runtime_signal_handler(int sig) {
  (void)sig;
  ipc_signal_received = 1;
}

static void ipc_runtime_setup(int cpu) {
  struct sigaction sa = {0};

  ipc_runtime_cpu = cpu;

  sa.sa_handler = ipc_runtime_signal_handler;
  sigemptyset(&sa.sa_mask);

  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
}

declare_impl(IpcUserRuntime, Runtime, ipc_user_runtime_ops);

/*
 * Control-plane CLI: extract per-field cost overrides from argv as
 * `--<field> <value>` pairs (value in TSC cycles), for field in
 * yield/resume/work/notify/sleep. Unknown `--` options and non-numeric
 * values are errors. The remaining (non-`--`) arguments are compacted in
 * place to argv[0..n-1], preserving order. Returns the new argc, or -1 on
 * error.
 */
static int ipc_parse_costs(int argc, char **argv, Costs *costs) {
  int n = 0;

  costs->yield = 500;
  costs->resume = 500;
  costs->work = 3000;
  costs->notify = 500;
  costs->sleep = 1000;

  for (int i = 0; i < argc; i++) {
    if (argv[i][0] != '-' || argv[i][1] != '-' || argv[i][2] == '\0') {
      argv[n++] = argv[i];
      continue;
    }

    const char *name = argv[i] + 2;
    char *end;
    unsigned long long value;

    if (i + 1 >= argc) {
      fprintf(stderr, "ipc: missing value for --%s\n", name);
      return -1;
    }
    value = strtoull(argv[i + 1], &end, 10);
    if (end == argv[i + 1] || *end != '\0') {
      fprintf(stderr, "ipc: invalid value for --%s: %s\n", name,
              argv[i + 1]);
      return -1;
    }
    i++;

    if (strcmp(name, "yield") == 0) {
      costs->yield = value;
    } else if (strcmp(name, "resume") == 0) {
      costs->resume = value;
    } else if (strcmp(name, "work") == 0) {
      costs->work = value;
    } else if (strcmp(name, "notify") == 0) {
      costs->notify = value;
    } else if (strcmp(name, "sleep") == 0) {
      costs->sleep = value;
    } else {
      fprintf(stderr, "ipc: unknown option --%s\n", name);
      return -1;
    }
  }

  return n;
}

#endif // !PC_IPC_RUNTIME_H
