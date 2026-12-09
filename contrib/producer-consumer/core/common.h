#ifndef PC_CORE_COMMON_H
#define PC_CORE_COMMON_H

#include "core.h"
#include <stdint.h>

//
// Preprocessor constants (not a C enum) so the run loops can
// compile-time-dispatch on WAIT_MODE via #if. Values are the wire ABI.
//
#define WAIT_MODE_POLL 0
#define WAIT_MODE_SLEEP 1
#define WAIT_MODE_NOTIFY 2

typedef struct {
  uint32_t abi_version;
  uint32_t wait_mode;
} HandshakeInfo;

typedef struct {
  tsc_t yield;
  tsc_t resume;
  tsc_t work;
  tsc_t notify;
  tsc_t sleep;
} Costs;

typedef struct {
  tsc_t yield_start;
  tsc_t yield_end;
  tsc_t resume_start;
  tsc_t resume_end;
  tsc_t work_start;
  tsc_t work_end;

  /*
   * notify_start intentionally describe the notification
   * associated with the previous packet. The notification happens
   * after this event is recorded.
   */
  tsc_t notify_start;

  /*
   * notify_end intentionally describe the notification
   * associated with the previous packet. The notification happens
   * after this event is recorded.
   */
  tsc_t notify_end;
} PerSideEvents;

typedef struct {
  PerSideEvents producer;
  PerSideEvents consumer;
} PerPacketEvents;

/// A work packet
typedef struct {
  PerSideEvents producer_events;
  unsigned char _padding[CACHE_LINE_SIZE - sizeof(PerSideEvents)];
} Packet;
_Static_assert(sizeof(Packet) == CACHE_LINE_SIZE,
               "Packet must occupy exactly one cache line");

/// A low-latency, lock-free shared queue oriented for single producer and
/// single consumer cases.
typedef struct {
  // Producer-owned state.
  atomic_uint64_t head;
  uint8_t _p0[CACHE_LINE_SIZE - sizeof(atomic_uint64_t)];

  // Consumer-owned state.
  atomic_uint64_t tail;
  uint8_t _p1[CACHE_LINE_SIZE - sizeof(atomic_uint64_t)];

  atomic_bool_t consumer_needs_signal;
  uint8_t _p2[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];

  atomic_bool_t producer_needs_signal;
  uint8_t _p3[CACHE_LINE_SIZE - sizeof(atomic_bool_t)];

  /*
   * Immutable queue configuration.
   */

  // Total size of the queue.
  uint64_t len;
  uint8_t _p4[CACHE_LINE_SIZE - sizeof(uint64_t)];

  Packet buffer[];
} SPSCQueue;

_Static_assert(offsetof(SPSCQueue, head) == 0, "bad head offset");
_Static_assert(offsetof(SPSCQueue, tail) == 64, "bad tail offset");
_Static_assert(offsetof(SPSCQueue, consumer_needs_signal) == 128,
               "bad consumer signal offset");
_Static_assert(offsetof(SPSCQueue, producer_needs_signal) == 192,
               "bad producer signal offset");
_Static_assert(offsetof(SPSCQueue, len) == 256, "bad len offset");
_Static_assert(offsetof(SPSCQueue, buffer[0]) == 320, "bad buffer offset");

static inline uint64_t calculate_spsc_queue_size(uint64_t len) {
  return offsetof(SPSCQueue, buffer[0]) + sizeof(Packet) * len;
}

static inline void spsc_queue_init(SPSCQueue *queue, uint64_t capacity) {
  queue->len = capacity;
  au64_store_release(&queue->head, 0);
  au64_store_release(&queue->tail, 0);
}

/// Returns the next packet slot to pop. If queue is empty, returns `NULL`.
static inline Packet *spsc_queue_peek_pop(SPSCQueue *queue) {
  uint64_t tail = au64_load_relaxed(&queue->tail);
  uint64_t head = au64_load_acquire(&queue->head);

  if (tail == head)
    return NULL;

  return &queue->buffer[tail % queue->len];
}

/// Frees the packet slot to be used by the consumer.
static inline void spsc_queue_commit_pop(SPSCQueue *queue) {
  uint64_t tail = au64_load_relaxed(&queue->tail);
  au64_store_release(&queue->tail, tail + 1);
}

/// Returns the next packet slot to push. If queue is empty, returns `NULL`.
static inline Packet *spsc_queue_peek_push(SPSCQueue *queue) {
  uint64_t head = au64_load_relaxed(&queue->head);
  uint64_t tail = au64_load_acquire(&queue->tail);

  if (head - tail == queue->len)
    return NULL;

  return &queue->buffer[head % queue->len];
}

/// Confirms the packet slot as pushed.
static inline void spsc_queue_commit_push(SPSCQueue *queue) {
  uint64_t head = au64_load_relaxed(&queue->head);
  au64_store_release(&queue->head, head + 1);
}

/// Checks if the producer needs a signal.
static inline bool spsc_queue_producer_needs_signal(SPSCQueue *queue) {
  return ab_load_acquire(&queue->producer_needs_signal);
}

/// Checks if the consumer needs a signal.
static inline bool spsc_queue_consumer_needs_signal(SPSCQueue *queue) {
  return ab_load_acquire(&queue->consumer_needs_signal);
}

/// Requests a signal for producer.
static inline void spsc_queue_request_signal_for_producer(SPSCQueue *queue) {
  ab_store_release(&queue->producer_needs_signal, true);
}

/// Requests a signal for consumer.
static inline void spsc_queue_request_signal_for_consumer(SPSCQueue *queue) {
  ab_store_release(&queue->consumer_needs_signal, true);
}

/// Clears signal requests for producer.
static inline void spsc_queue_clear_signal_for_producer(SPSCQueue *queue) {
  ab_store_release(&queue->producer_needs_signal, false);
}

/// Clears signal requests for consumer.
static inline void spsc_queue_clear_signal_for_consumer(SPSCQueue *queue) {
  ab_store_release(&queue->consumer_needs_signal, false);
}

typedef struct RuntimeConst RuntimeConst;
typedef struct RuntimeMut RuntimeMut;

/*
 * Represents the running context of the program.
 */
typedef struct {
  /*
   * Checks if the program received an interrupt request and must stop.
   */
  bool (*is_interrupted)(RuntimeConst self);

  /*
   * Fixes the calling software thread to its current hardware thread.
   * If it fails, it should abort the program.
   */
  void (*fix_hart)(RuntimeMut self);
} RuntimeOps;

declare_trait(Runtime, RuntimeOps);

typedef struct TransportConst TransportConst;
typedef struct TransportMut TransportMut;

/*
 * Represents an endpoint for obtaining a shared queue, sending and receiving
 * notifications.
 */
typedef struct TransportOps {
  /*
   * Exchanges handshakes with the other side to confirm ABI parity, sending ABI
   * info this endpoint expects, and receiving the other endpoint ABI info it
   * expects.
   */
  int (*exchange_handshake)(TransportMut self, HandshakeInfo *recv);

  /*
   * Returns the memory address of the shared queue.
   */
  SPSCQueue *(*get_queue)(TransportConst self);

  /*
   * Blocks until the other side is ready to work. Returns 0 on success,
   * negative on error, positive on completion.
   */
  int (*ready_barrier_wait)(TransportMut self);

  /*
   * WAIT_MODE == WAIT_MODE_NOTIFY only.
   *
   * Sends a notification to the other side of the link.
   */
  int (*notify)(TransportMut self);

  /*
   * WAIT_MODE == WAIT_MODE_NOTIFY only.
   *
   * Blocks until a packet is available or the transport is completed. Returns
   * 0 on success, negative on error, positive on completion.
   */
  int (*wait_until)(TransportMut self);

  /*
   * WAIT_MODE == WAIT_MODE_SLEEP only.
   *
   * Sleeps for approximately duration_in_cycles TSC cycles. Implementations
   * clamp the duration to the system's minimum sleep granularity.
   */
  int (*sleep)(TransportMut self, uint64_t duration_in_cycles);

  /*
   * Checks if the transport has been broken.
   */
  bool (*is_closed)(TransportConst self);

  /*
   * Closes the communication from this side.
   */
  void (*close)(TransportMut self);
} TransportOps;

declare_trait(Transport, TransportOps);

typedef enum {
  CREND = 0,
  CRCLOSED = 1,
  CRINTERRUPTED = 2,
} CompResult;

#endif // !PC_CORE_COMMON_H
