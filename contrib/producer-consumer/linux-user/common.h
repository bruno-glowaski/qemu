#ifndef PC_USERSPACE_COMMON_H
#define PC_USERSPACE_COMMON_H

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "../core/common.h"

volatile sig_atomic_t signal_received = 0;

typedef void LinuxUserRuntime;

static bool linux_user_runtime_is_interrupted(RuntimeConst self) {
  return signal_received != 0;
}

static void linux_user_runtime_fix_hart(RuntimeMut self) {
  cpu_set_t cpuset;
  int ret;

  CPU_ZERO(&cpuset);
  CPU_SET(0, &cpuset);

  ret = pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);

  if (ret != 0) {
    fprintf(stderr, "[linux-user/common] failed to fix hart");
    abort();
  }
}

static const RuntimeOps linux_user_runtime_ops = {
    .fix_hart = linux_user_runtime_fix_hart,
    .is_interrupted = linux_user_runtime_is_interrupted,
};

static void linux_user_runtime_signal_handler(int sig) { signal_received = 1; }

static void linux_user_runtime_setup(void) {
  struct sigaction sa = {0};

  sa.sa_handler = linux_user_runtime_signal_handler;
  sigemptyset(&sa.sa_mask);

  sigaction(SIGINT, &sa, NULL);
}

declare_impl(LinuxUserRuntime, Runtime, linux_user_runtime_ops);

#endif // !PC_USERSPACE_COMMON_H
