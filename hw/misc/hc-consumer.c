#include "qemu/osdep.h"

#include "glib.h"

#include "qemu/error-report.h"
#include "hw/core/qdev.h"
#include "hw/pci/msix.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "qemu/host-utils.h"
#include "qemu/processor.h"
#include "qemu/qemu-print.h"
#include "qemu/thread.h"
#include "qemu/typedefs.h"
#include "qom/object.h"
#include "standard-headers/linux/pci_regs.h"
#include "system/kvm.h"
#include "system/memory.h"
#include "hw/core/cpu.h"

#include <linux/kvm.h>
#include <sched.h>
#include <stdint.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/*
 * Comment/Uncomment to toggle debugging. Causes delays and may ruin
 * measurements.
 */

/*
 * #define PC_LOG(fmt, ...) qemu_printf("[hc-consumer] " fmt "\n", \
 * ##__VA_ARGS__)
 */

#ifndef WAIT_MODE
#define WAIT_MODE WAIT_MODE_NOTIFY
#endif // WAIT_MODE

#include "contrib/producer-consumer/hc-common/abi.h"
#include "contrib/producer-consumer/core/consumer.h"

#define TYPE_HC_CONSUMER "hc-consumer"
#define HC_CONSUMER(obj) OBJECT_CHECK(HCConsumer, obj, TYPE_HC_CONSUMER)

typedef struct {
  uint64_t event_len;
  uint64_t queue_len;

  Costs costs;

  char *output_path;
  char *run_id;
} HCConsumerConfig;

typedef struct {
  PCIDevice parent;

  HCConsumerConfig config;

  EventBuffer events;

  atomic_uint32_t cons_status;
  atomic_uint32_t prod_status;
  atomic_uint32_t prod_abi_version;
  atomic_uint32_t prod_wait_mode;

  MemoryRegion regs_mr;
  EventNotifier doorbell;
  EventNotifier interrupt;

  MemoryRegion msix_mr;

  uint64_t shared_size;
  MemoryRegion shared_mr;
  SPSCQueue *queue;

  int timer_fd;
  double cycles_per_ns;

  QemuThread worker_thread;
} HCConsumer;

static void hc_consumer_fix_hart(RuntimeMut self) {
  HCConsumer *cons = self.data;
  int cpu = sched_getcpu();

  if (cpu < 0) {
    error_report("sched_getcpu() failed: %s", strerror(errno));
    abort();
  }

  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);

  int ret = qemu_thread_set_affinity(
      &cons->worker_thread, (unsigned long *)&set, sizeof(set) * CHAR_BIT);

  if (ret < 0) {
    error_report("failed to pin worker thread to CPU %d: %s", cpu,
                 strerror(-ret));
    abort();
  }
}

static bool hc_consumer_is_interrupted(RuntimeConst self) {
  const HCConsumer *cons = self.data;
  return au32_load_acquire(&cons->cons_status) == HC_SIDE_STATUS_CLOSED;
}

static const RuntimeOps hc_consumer_runtime_ops = {
    .fix_hart = hc_consumer_fix_hart,
    .is_interrupted = hc_consumer_is_interrupted,
};

declare_impl(HCConsumer, Runtime, hc_consumer_runtime_ops);

static SPSCQueue *hc_consumer_get_queue(TransportConst self) {
  return ((HCConsumer *)self.data)->queue;
}

static int hc_consumer_ready_barrier_wait(TransportMut self) {
  HCConsumer *cons = self.data;
  au32_store_release(&cons->cons_status, HC_SIDE_STATUS_READY);
  for (;;) {
    if (au32_load_acquire(&cons->prod_status) != HC_SIDE_STATUS_PENDING) {
      return 0;
    }
    if (au32_load_acquire(&cons->cons_status) == HC_SIDE_STATUS_CLOSED) {
      return CRINTERRUPTED;
    }
    cpu_relax();
  }
}

static int hc_consumer_wait_until(TransportMut self) {
  HCConsumer *cons = self.data;

  struct pollfd pfds[2] = {
      {
          .fd = event_notifier_get_fd(&cons->doorbell),
          .events = POLLIN,
      },
      {
          .fd = event_notifier_get_fd(&cons->interrupt),
          .events = POLLIN,
      },
  };

  for (;;) {
    int ret = poll(pfds, ARRAY_SIZE(pfds), -1);

    if (ret < 0 && errno == EINTR) {
      continue;
    }

    if (ret < 0) {
      return -errno;
    }

    if (pfds[0].revents & POLLIN) {
      event_notifier_test_and_clear(&cons->doorbell);
      return 0;
    }

    if (pfds[1].revents & POLLIN) {
      event_notifier_test_and_clear(&cons->interrupt);
      return CRINTERRUPTED;
    }

    if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
      return -EIO;
    }

    if (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
      return -EIO;
    }
  }
}

static int hc_consumer_notify(TransportMut self) {
  HCConsumer *cons = self.data;
  PCIDevice *pdev = PCI_DEVICE(cons);
  msix_notify(pdev, 0);
  return 0;
}

static bool hc_consumer_is_closed(TransportConst self) {
  const HCConsumer *qt = self.data;
  return au32_load_acquire(&qt->prod_status) == HC_SIDE_STATUS_CLOSED;
}

static void hc_consumer_close(TransportMut self) {
  HCConsumer *cons = self.data;
  au32_store_release(&cons->cons_status, HC_SIDE_STATUS_CLOSED);
  event_notifier_set(&cons->interrupt);
}

static int hc_consumer_exchange_handshake(TransportMut self,
                                          HandshakeInfo *recv) {
  HCConsumer *cons = self.data;

  struct pollfd pfds[2] = {
      {
          .fd = event_notifier_get_fd(&cons->doorbell),
          .events = POLLIN,
      },
      {
          .fd = event_notifier_get_fd(&cons->interrupt),
          .events = POLLIN,
      },
  };

  for (;;) {
    int ret = poll(pfds, ARRAY_SIZE(pfds), -1);

    if (ret < 0 && errno == EINTR) {
      continue;
    }

    if (ret < 0) {
      return -errno;
    }

    if (pfds[0].revents & POLLIN) {
      event_notifier_test_and_clear(&cons->doorbell);
      recv->abi_version = au32_load_acquire(&cons->prod_abi_version);
      recv->wait_mode = au32_load_acquire(&cons->prod_wait_mode);
      return 0;
    }

    if (pfds[1].revents & POLLIN) {
      event_notifier_test_and_clear(&cons->interrupt);
      return CRINTERRUPTED;
    }

    if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
      return -EIO;
    }
  }
}

static int hc_consumer_sleep(TransportMut self, uint64_t duration_in_cycles) {
  HCConsumer *cons = self.data;
  struct itimerspec its;
  struct pollfd pfds[2];
  uint64_t ns;

  if (cons->cycles_per_ns <= 0.0) {
    return -ENOTSUP;
  }

  ns = (uint64_t)((double)duration_in_cycles / cons->cycles_per_ns + 0.5);
  its.it_value.tv_sec = ns / 1000000000ULL;
  its.it_value.tv_nsec = (long)(ns % 1000000000ULL);
  its.it_interval.tv_sec = 0;
  its.it_interval.tv_nsec = 0;

  if (timerfd_settime(cons->timer_fd, 0, &its, NULL) < 0) {
    return -errno;
  }

  /*
   * Wake on the one-shot timer (normal expiry) or the teardown interrupt
   * (early exit). The packet doorbell is deliberately NOT polled, so
   * packets can never interrupt the nap.
   */
  pfds[0].fd = cons->timer_fd;
  pfds[0].events = POLLIN;
  pfds[1].fd = event_notifier_get_fd(&cons->interrupt);
  pfds[1].events = POLLIN;

  for (;;) {
    int ret = poll(pfds, 2, -1);

    if (ret < 0 && errno == EINTR) {
      continue;
    }
    if (ret < 0) {
      return -errno;
    }
    if (pfds[1].revents & POLLIN) {
      event_notifier_test_and_clear(&cons->interrupt);
      return CRINTERRUPTED;
    }
    if (pfds[0].revents & POLLIN) {
      uint64_t expirations;
      ssize_t r = read(cons->timer_fd, &expirations, sizeof(expirations));
      if (r < 0) {
        return -errno;
      }
      return 0;
    }
    if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
      return -EIO;
    }
  }
}

static const TransportOps hc_consumer_transport_ops = {
    .exchange_handshake = hc_consumer_exchange_handshake,
    .get_queue = hc_consumer_get_queue,
    .ready_barrier_wait = hc_consumer_ready_barrier_wait,
    .notify = hc_consumer_notify,
    .wait_until = hc_consumer_wait_until,
    .sleep = hc_consumer_sleep,
    .is_closed = hc_consumer_is_closed,
    .close = hc_consumer_close,
};

declare_impl(HCConsumer, Transport, hc_consumer_transport_ops);

static uint64_t hc_consumer_regs_read(void *opaque, hwaddr addr,
                                      unsigned size) {
  HCConsumer *cons = opaque;
  switch (addr) {
  case HC_REG_ABI_VERSION:
    return HC_ABI_VERSION_1_1;
  case HC_REG_MODE:
    return WAIT_MODE;
  case HC_REG_CONS_STATUS:
    return au32_load_acquire(&cons->cons_status);
  case HC_REG_SHARED_SIZE:
    return cons->shared_size;
  default:
    /*
     * The rest is write-only.
     */
    return 0;
  }
}
static void hc_consumer_regs_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size) {
  HCConsumer *cons = opaque;
  switch (addr) {
  case HC_REG_PROD_STATUS:
    au32_store_release(&cons->prod_status, (uint32_t)value);
    break;
  case HC_REG_PROD_ABI:
    au32_store_release(&cons->prod_abi_version, (uint32_t)value);
    break;
  case HC_REG_PROD_MODE:
    au32_store_release(&cons->prod_wait_mode, (uint32_t)value);
    break;
  case HC_REG_DOORBELL:
    /*
     * Handled by ioeventfd.
     */
    break;
  default:
    /*
     * The rest is read-only.
     */
    break;
  }
}

static const MemoryRegionOps regs_mr_ops = {
    .read = hc_consumer_regs_read,
    .write = hc_consumer_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 8},
};

static int get_tsc_info_for(CPUState *cpu, uint64_t *offset) {
  struct kvm_device_attr attr_offset = {
      .group = KVM_VCPU_TSC_CTRL,
      .attr = KVM_VCPU_TSC_OFFSET,
      .addr = (uint64_t)(uintptr_t)offset,
  };

  return kvm_vcpu_ioctl(cpu, KVM_GET_DEVICE_ATTR, &attr_offset);
}

static void *consume(void *opaque) {
  int res;
  Error *local_err = NULL;
  HCConsumer *cons = opaque;

  const ConsumerInfo info = {
      .costs = cons->config.costs,
      .runtime = HCConsumerAsRuntimeMut(cons),
      .transport = HCConsumerAsTransportMut(cons),
      .events = &cons->events,
  };

  res = run_consumer(&info);

  /* Append this run's events; qemu_create() adds O_CREAT itself. */
  int fd = qemu_create(cons->config.output_path, O_WRONLY | O_APPEND, 0644,
                       &local_err);
  if (fd < 0) {
    error_report_err(local_err);
    goto skip_output;
  }
  uint64_t tsc_offset = 0;
  res = get_tsc_info_for(first_cpu, &tsc_offset);
  if (res < 0) {
    if (res == -EINVAL || res == -ENOTTY) {
      /*
       * KVM without the TSC-ctrl attribute. Nothing in the machine applies a
       * TSC offset, so guest and host share one TSC and 0 is the right value.
       */
      warn_report("hc-consumer: cannot read the tsc offset (%s), assuming 0",
                  strerror(-res));
    } else {
      error_report("failed to read tsc info: %s", strerror(-res));
      goto skip_output;
    }
  }

  info_report("hc-consumer: tsc info (offset: %lu)", tsc_offset);

  /*
   * Append this run's header + event rows. The #config line keeps multiple
   * runs sharing one file separable; cycles_per_ns is fixed-point x1e6.
   */
  info_report("hc-consumer: run '%s' config: wait_mode=%u queue_len=%lu "
              "event_len=%lu yield=%lu resume=%lu work=%lu notify=%lu "
              "sleep=%lu cycles_per_ns=%lu",
              cons->config.run_id, (unsigned)WAIT_MODE,
              (unsigned long)cons->config.queue_len,
              (unsigned long)cons->config.event_len,
              (unsigned long)cons->config.costs.yield,
              (unsigned long)cons->config.costs.resume,
              (unsigned long)cons->config.costs.work,
              (unsigned long)cons->config.costs.notify,
              (unsigned long)cons->config.costs.sleep,
              (unsigned long)(cons->cycles_per_ns * 1e6));
  dprintf(fd, "#config %s,%u,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu\n",
          cons->config.run_id, (unsigned)WAIT_MODE,
          (unsigned long)cons->config.queue_len,
          (unsigned long)cons->config.event_len,
          (unsigned long)cons->config.costs.yield,
          (unsigned long)cons->config.costs.resume,
          (unsigned long)cons->config.costs.work,
          (unsigned long)cons->config.costs.notify,
          (unsigned long)cons->config.costs.sleep,
          (unsigned long)(cons->cycles_per_ns * 1e6));
  for (uint64_t i = 0; i < cons->events.len; i++) {
    PerPacketEvents event = cons->events.data[i];

    event.producer.yield_start -= tsc_offset;
    event.producer.yield_end -= tsc_offset;
    event.producer.resume_start -= tsc_offset;
    event.producer.resume_end -= tsc_offset;
    event.producer.work_start -= tsc_offset;
    event.producer.work_end -= tsc_offset;
    event.producer.notify_start -= tsc_offset;
    event.producer.notify_end -= tsc_offset;

    dprintf(fd,
            "%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,"
            "%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu\n",
            event.producer.yield_start, event.producer.yield_end,
            event.producer.resume_start, event.producer.resume_end,
            event.producer.work_start, event.producer.work_end,
            event.producer.notify_start, event.producer.notify_end,
            event.consumer.yield_start, event.consumer.yield_end,
            event.consumer.resume_start, event.consumer.resume_end,
            event.consumer.work_start, event.consumer.work_end,
            event.consumer.notify_start, event.consumer.notify_end);
  }
  close(fd);

skip_output:
  switch (res) {
  case CREND:
    info_report("hc-consumer: event buffer was successfuly filled");
    goto success;
  case CRCLOSED:
    info_report("hc-consumer: transport was closed from the other side");
    goto success;
  case CRINTERRUPTED:
    info_report("hc-consumer: received interrupt signal");
    goto success;
  default:
    error_report("hc-consumer: unexpected error: %s", strerror(-res));
    goto failure;
  }

success:
  return NULL;
failure:
  return NULL;
}

static void hc_consumer_realize(PCIDevice *pdev, Error **errp) {
  ERRP_GUARD();

  int res = 0;
  uint64_t queue_len = 0;
  PerPacketEvents *event_data = NULL;
  HCConsumer *cons = HC_CONSUMER(pdev);

  queue_len = cons->config.queue_len;

  /*
   * Init struct
   */

  au32_store_release(&cons->cons_status, HC_SIDE_STATUS_PENDING);
  au32_store_release(&cons->prod_status, HC_SIDE_STATUS_PENDING);
  au32_store_release(&cons->prod_abi_version, 0);
  au32_store_release(&cons->prod_wait_mode, 0);

  /*
   * One-shot timerfd + TSC frequency (feeds the SLEEP nap: cycles -> ns).
   * A one-time ~10 ms measurement.
   */
  cons->timer_fd = timerfd_create(CLOCK_MONOTONIC, 0);
  if (cons->timer_fd < 0) {
    error_setg(errp, "failed to create timerfd: %s", strerror(errno));
    goto err_free_events;
  }
  {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000}; // 10 ms
    uint64_t t0 = read_tsc();
    clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    uint64_t t1 = read_tsc();
    cons->cycles_per_ns = (double)(t1 - t0) / 10e6;
  }

  event_data = g_new0(PerPacketEvents, cons->config.event_len);
  if (event_data == NULL) {
    error_setg(errp, "failed to allocate the event buffer");
    return;
  }
  event_buffer_init(event_data, cons->config.queue_len, &cons->events);

  /*
   * Init event notifiers
   */

  res = event_notifier_init(&cons->doorbell, 0);
  if (res < 0) {
    error_setg(errp, "failed to create event notifiers: %s", strerror(res));
    goto err_free_events;
  }

  res = event_notifier_init(&cons->interrupt, 0);
  if (res < 0) {
    error_setg(errp, "failed to create event notifiers: %s", strerror(res));
    event_notifier_cleanup(&cons->doorbell);
    goto err_free_events;
  }

  /*
   * Initialize memory regions
   */

  cons->shared_size = pow2ceil(calculate_spsc_queue_size(queue_len));
  memory_region_init_io(&cons->regs_mr, OBJECT(cons), &regs_mr_ops, cons,
                        "hc-consumer-mem-regs", HC_BAR_SIZE_REGS);
  memory_region_init(&cons->msix_mr, OBJECT(cons), "hc-consumer-mem-msix",
                     HC_BAR_SIZE_MSIX);
  memory_region_init_ram(&cons->shared_mr, OBJECT(cons),
                         "qemu-transport-mem-shared", cons->shared_size, errp);
  if (*errp) {
    goto err_free_events;
  }

  memory_region_add_eventfd(&cons->regs_mr, HC_REG_DOORBELL, 4, false, 0,
                            &cons->doorbell);

  /*
   * Initialize SPSC queue
   */

  cons->queue = memory_region_get_ram_ptr(&cons->shared_mr);
  spsc_queue_init(cons->queue, queue_len);

  /*
   * Register BARs
   */
  pci_register_bar(pdev, HC_BAR_REGS, PCI_BASE_ADDRESS_SPACE_MEMORY,
                   &cons->regs_mr);
  res = msix_init(pdev, 1, &cons->msix_mr, HC_BAR_MSIX, HC_MSIX_TABLE_OFFSET,
                  &cons->msix_mr, HC_BAR_MSIX, HC_MSIX_PBA_OFFSET, 0, errp);
  if (res < 0) {
    goto err_del_eventfds;
  }
  msix_vector_use(pdev, 0);
  pci_register_bar(pdev, HC_BAR_MSIX, PCI_BASE_ADDRESS_SPACE_MEMORY,
                   &cons->msix_mr);
  pci_register_bar(pdev, HC_BAR_SHARED,
                   PCI_BASE_ADDRESS_SPACE_MEMORY |
                       PCI_BASE_ADDRESS_MEM_PREFETCH,
                   &cons->shared_mr);

  /*
   * Start worker
   */
  qemu_thread_create(&cons->worker_thread, "qemu-runtime-worker", consume, cons,
                     QEMU_THREAD_JOINABLE);

  return;

err_del_eventfds:
  memory_region_del_eventfd(&cons->regs_mr, HC_REG_DOORBELL, 4, false, 0,
                            &cons->doorbell);
  event_notifier_cleanup(&cons->doorbell);
  event_notifier_cleanup(&cons->interrupt);
err_free_events:
  if (cons->timer_fd >= 0) {
    close(cons->timer_fd);
    cons->timer_fd = -1;
  }
  g_free(cons->events.data);
}

static void hc_consumer_unrealize(PCIDevice *pdev) {
  HCConsumer *cons = HC_CONSUMER(pdev);

  hc_consumer_close(HCConsumerAsTransportMut(cons));
  qemu_thread_join(&cons->worker_thread);

  if (cons->timer_fd >= 0) {
    close(cons->timer_fd);
    cons->timer_fd = -1;
  }

  memory_region_del_eventfd(&cons->regs_mr, HC_REG_DOORBELL, 4, false, 0,
                            &cons->doorbell);
  event_notifier_cleanup(&cons->doorbell);
  event_notifier_cleanup(&cons->interrupt);

  msix_vector_unuse(pdev, 0);
  msix_uninit(pdev, &cons->msix_mr, &cons->msix_mr);
  g_free(cons->events.data);
}

static void hc_consumer_init(Object *obj) {
  HCConsumer *cons = HC_CONSUMER(obj);
  cons->config.output_path = g_strdup("./output.csv");
  cons->config.run_id = g_strdup("");
  cons->timer_fd = -1;
}

static const Property hc_consumer_properties[] = {
    DEFINE_PROP_UINT64("event-len", HCConsumer, config.event_len, 1024),
    DEFINE_PROP_UINT64("queue-len", HCConsumer, config.queue_len, 1024),
    DEFINE_PROP_UINT64("work-cost", HCConsumer, config.costs.work, 3000),

    DEFINE_PROP_UINT64("yield-cost", HCConsumer, config.costs.yield, 3000),
    DEFINE_PROP_UINT64("resume-cost", HCConsumer, config.costs.resume, 3000),
    DEFINE_PROP_UINT64("notify-cost", HCConsumer, config.costs.notify, 3000),

    DEFINE_PROP_STRING("output-path", HCConsumer, config.output_path),
    DEFINE_PROP_STRING("run-id", HCConsumer, config.run_id),
};

static void hc_consumer_class_init(ObjectClass *klass, const void *data) {
  DeviceClass *dc = DEVICE_CLASS(klass);
  PCIDeviceClass *pdc = PCI_DEVICE_CLASS(klass);

  dc->desc = "Consumer-side implementation of a hypercall-based SPSC loop for"
             "QEMU.";
  device_class_set_props(dc, hc_consumer_properties);

  pdc->device_id = HCC_DEVICE_ID;
  pdc->vendor_id = HCC_VENDOR_ID;
  pdc->revision = 0x01;
  pdc->class_id = PCI_CLASS_OTHERS;

  pdc->realize = hc_consumer_realize;
  pdc->exit = hc_consumer_unrealize;
}

static const TypeInfo hc_consumer_info = {
    .name = TYPE_HC_CONSUMER,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(HCConsumer),
    .class_init = hc_consumer_class_init,
    .instance_init = hc_consumer_init,
    .interfaces =
        (const InterfaceInfo[]){{INTERFACE_CONVENTIONAL_PCI_DEVICE}, {}},
};

static void hc_consumer_type_init(void) {
  type_register_static(&hc_consumer_info);
}

type_init(hc_consumer_type_init)
