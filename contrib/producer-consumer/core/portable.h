#ifndef PC_CORE_PORTABLE_H
#define PC_CORE_PORTABLE_H

#include "core.h"

/*
 * Hints the CPU that the current thread is in a busy wait loop.
 *
 * Like mbarrier, this is a macro rather than a function so that a translation
 * unit compiled for a wait mode that does not use it can never trip
 * -Wunused-function.
 */
#if defined(__x86_64__) || defined(__i386__)
#define portable_cpu_relax() __asm__ __volatile__("pause" ::: "memory")
#else
#define portable_cpu_relax() mbarrier()
#endif

#endif // !PC_CORE_PORTABLE_H
