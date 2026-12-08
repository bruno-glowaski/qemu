#ifndef PC_CORE_PRODUCER_H
#define PC_CORE_PRODUCER_H

#include "common.h"
#include "portable.h"

#ifndef ABI_VERSION
#error "ABI_VERSION must be defined to a value"
#endif // ABI_VERSION

#ifndef WAIT_MODE
#error                                                                         \
    "WAIT_MODE must be defined to WAIT_MODE_POLL, WAIT_MODE_SLEEP or WAIT_MODE_NOTIFY"
#endif // WAIT_MODE

typedef struct {
  Costs costs;

  RuntimeMut runtime;
  TransportMut transport;
} ProducerInfo;

static inline int run_producer(const ProducerInfo *info) {
  int res = 0;
  SPSCQueue *queue;
  Packet *packet;
  Costs costs;
  tsc_t yield_start = 0, yield_end = 0, resume_start = 0, resume_end = 0,
        work_start = 0, work_end = 0, notify_start = 0, notify_end = 0;
  RuntimeMut runtime = info->runtime;
  TransportMut transport = info->transport;
  HandshakeInfo handshake = {.abi_version = ABI_VERSION};

  costs = info->costs;
  queue = transport.ops->get_queue(AsTransportConst(transport));

  runtime.ops->fix_hart(runtime);

  res = transport.ops->exchange_handshake(transport, &handshake);
  if (res < 0) {
    goto end;
  }
  if (handshake.abi_version != ABI_VERSION) {
    res = -EINVAL;
    goto end;
  }
  if (handshake.wait_mode != WAIT_MODE) {
    res = -EINVAL;
    goto end;
  }

#ifdef PC_LOG
  PC_LOG("BARRIER START");
#endif // PC_LOG
  res = transport.ops->ready_barrier_wait(transport);
  if (res != 0) {
    goto end;
  }
#ifdef PC_LOG
  PC_LOG("BARRIER END");
#endif // PC_LOG

  for (;;) {
    if (runtime.ops->is_interrupted(AsRuntimeConst(runtime))) {
      res = CRINTERRUPTED;
      goto end;
    }
    if (transport.ops->is_closed(AsTransportConst(transport))) {
      res = CRCLOSED;
      goto end;
    }

    packet = spsc_queue_peek_push(queue);
    if (packet == NULL) {
      do {
        yield_start = read_tsc();
        while ((yield_end = read_tsc()) - yield_start < costs.yield) {
          mbarrier();
        }

#if WAIT_MODE == WAIT_MODE_NOTIFY
        spsc_queue_request_signal_for_producer(queue);

        // A packet might have been published between the prior peek and
        // request_signal.
        packet = spsc_queue_peek_push(queue);
        if (packet != NULL) {
          break;
        }
#endif // WAIT_MODE == WAIT_MODE_NOTIFY

#ifdef PC_LOG
        PC_LOG("WAIT_UNTIL START");
#endif // PC_LOG
#if WAIT_MODE == WAIT_MODE_NOTIFY
        res = transport.ops->wait_until(transport);
#else /* WAIT_MODE_POLL or WAIT_MODE_SLEEP: tick until data or completion */
        for (;;) {
#if WAIT_MODE == WAIT_MODE_SLEEP
          res = transport.ops->sleep(transport, costs.sleep);
          if (res != 0) {
            goto end;
          }
#else /* WAIT_MODE_POLL */
          portable_cpu_relax();
#endif
          packet = spsc_queue_peek_push(queue);
          if (packet != NULL) {
            break;
          }
          if (transport.ops->is_closed(AsTransportConst(transport))) {
            res = CRCLOSED;
            goto end;
          }
        }
#endif // WAIT_MODE == WAIT_MODE_NOTIFY
#ifdef PC_LOG
        PC_LOG("WAIT_UNTIL END");
#endif // PC_LOG
        if (res != 0) {
          goto end;
        }

        resume_start = read_tsc();
        while ((resume_end = read_tsc()) - resume_start < costs.resume) {
          mbarrier();
        }

        packet = spsc_queue_peek_push(queue);
      } while (packet == NULL);
#if WAIT_MODE == WAIT_MODE_NOTIFY
      spsc_queue_clear_signal_for_producer(queue);
#endif // WAIT_MODE == WAIT_MODE_NOTIFY
    } else {
      resume_start = 0;
      resume_end = 0;
      yield_start = 0;
      yield_end = 0;
    }

    work_start = read_tsc();
    while ((work_end = read_tsc()) - work_start < costs.work) {
      mbarrier();
    }

    packet->producer_events.work_start = work_start;
    packet->producer_events.work_end = work_end;
    packet->producer_events.yield_start = yield_start;
    packet->producer_events.yield_end = yield_end;
    packet->producer_events.resume_start = resume_start;
    packet->producer_events.resume_end = resume_end;
    packet->producer_events.notify_start = notify_start;
    packet->producer_events.notify_end = notify_end;

#if 0
    PC_LOG("PUSH %lu-%lu; %lu-%lu; %lu-%lu; %lu-%lu;",
           packet->producer_events.work_start, packet->producer_events.work_end,
           packet->producer_events.yield_start,
           packet->producer_events.yield_end,
           packet->producer_events.resume_start,
           packet->producer_events.resume_end,
           packet->producer_events.notify_start,
           packet->producer_events.notify_end);
#endif // DEBUG

    spsc_queue_commit_push(queue);

#if WAIT_MODE == WAIT_MODE_NOTIFY
    if (spsc_queue_consumer_needs_signal(queue)) {
      notify_start = read_tsc();
      res = transport.ops->notify(transport);
      if (res != 0) {
        goto end;
      }
      while ((notify_end = read_tsc()) - notify_start < costs.notify) {
        mbarrier();
      }
    } else {
      notify_start = 0;
      notify_end = 0;
    }
#else
    notify_start = 0;
    notify_end = 0;
#endif // WAIT_MODE == WAIT_MODE_NOTIFY
  }

end:
  transport.ops->close(transport);
  return res;
}

#endif // !PC_CORE_PRODUCER_H
