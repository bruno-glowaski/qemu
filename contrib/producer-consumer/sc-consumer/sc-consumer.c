/*
 * sc-consumer: kernel-side consumer for the syscall (SC) transport.
 *
 * Out-of-tree module that runs the consumer side of the producer/consumer
 * latency harness inside the host kernel, on top of the lock-free SPSC
 * ring shared with the userspace producer (sc-producer) through
 * /dev/sc-queue (miscdevice).
 *
 * One run at a time. Flow: the producer opens the device, issues
 * IOCTL_SC_CONFIG (event CSV path), mmaps the shared control page + queue,
 * issues IOCTL_SC_WAIT_BARRIER, then pushes packets. This module runs
 * run_consumer() in a kthread and, at the end of the run, writes the event
 * CSV to the path from the CONFIG ioctl.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#ifndef WAIT_MODE
#define WAIT_MODE WAIT_MODE_NOTIFY
#endif // WAIT_MODE

#include "../sc-common/abi.h"
#include "../core/consumer.h"
#include "../linux-kernel/common.h"

struct sc_ctx {
  struct wait_queue_head_t waitq;
  struct wait_queue_head_t pollq;
  struct page *pages;
  struct page **pages_arr;
  void *vaddr;
  struct sc_queue_control *control;
  SPSCQueue *queue;
  HandshakeInfo producer_handshake;
  bool handshake_done;
  char event_path[SC_PATH_MAX];
  struct task_struct *thread;
  bool prod_closed;
  unsigned int order;
  Costs costs;
  EventBuffer events;
  PerPacketEvents *events_data;
  double cycles_per_ns;
};

typedef struct sc_ctx ScKernelTransport;

static u32 yield = 500;
module_param(yield, uint, 0444);
MODULE_PARM_DESC(yield, "yield burn cost in TSC cycles");

static u32 resume = 500;
module_param(resume, uint, 0444);
MODULE_PARM_DESC(resume, "resume burn cost in TSC cycles");

static u32 work = 3000;
module_param(work, uint, 0444);
MODULE_PARM_DESC(work, "work burn cost in TSC cycles");

static u32 notify = 500;
module_param(notify, uint, 0444);
MODULE_PARM_DESC(notify, "notify burn cost in TSC cycles");

static u32 sleep = 1000;
module_param(sleep, uint, 0444);
MODULE_PARM_DESC(sleep, "sleep duration in TSC cycles");

static u32 queue_len = 128;
module_param(queue_len, uint, 0444);
MODULE_PARM_DESC(queue_len, "SPSC queue capacity in packets");

static u32 event_len = 1000;
module_param(event_len, uint, 0444);
MODULE_PARM_DESC(event_len, "event buffer capacity in packets");

static char *run_id = "";
module_param(run_id, charp, 0444);
MODULE_PARM_DESC(run_id, "run identifier recorded in the event CSV header");

static int sc_kernel_transport_exchange_handshake(TransportMut self,
                                                  HandshakeInfo *recv) {
  ScKernelTransport *ctx = self.data;
  int ret;

  ret = wait_event_interruptible(ctx->waitq,
                                 ctx->handshake_done || ctx->prod_closed);
  if (ret)
    return ret;
  if (ctx->prod_closed)
    return -ESHUTDOWN;
  *recv = ctx->producer_handshake;
  return 0;
}

static SPSCQueue *sc_kernel_transport_get_queue(TransportConst self) {
  ScKernelTransport *ctx = self.data;
  return ctx->queue;
}

static int sc_kernel_transport_ready_barrier_wait(TransportMut self) {
  ScKernelTransport *ctx = self.data;
  int ret;

  ret = wait_event_interruptible(ctx->waitq,
                                 ab_load_acquire(&ctx->control->producer_ready) ||
                                 ctx->prod_closed);
  if (ret)
    return -ERESTARTSYS;
  if (ctx->prod_closed)
    return CRINTERRUPTED;
  ab_store_release(&ctx->control->consumer_ready, 1);
  wake_up_interruptible(&ctx->waitq);
  return 0;
}

static int sc_kernel_transport_wait_until(TransportMut self) {
  ScKernelTransport *ctx = self.data;
  int ret;

  ret = wait_event_interruptible(ctx->waitq,
                                 spsc_queue_peek_pop(ctx->queue) != NULL ||
                                 ctx->prod_closed);
  if (ret)
    return -ERESTARTSYS;
  return 0;
}

static int sc_kernel_transport_notify(TransportMut self) {
  ScKernelTransport *ctx = self.data;
  wake_up_interruptible(&ctx->pollq);
  return 0;
}

static int sc_kernel_transport_sleep(TransportMut self,
                                    uint64_t duration_in_cycles) {
  ScKernelTransport *ctx = self.data;
  ktime_t expires;
  u64 ns;
  long ret;

  if (ctx->cycles_per_ns <= 0.0) {
    return -ENOTSUP;
  }

  ns = (u64)((double)duration_in_cycles / ctx->cycles_per_ns + 0.5);
  expires = ktime_add_ns(ns_to_ktime(ktime_get_ns()), (long)ns);

  /*
   * A real sleep: yield the CPU on an hrtimer (no busy-wait). Interruptible
   * by signal; the producer's wake_up_interruptible(&ctx->waitq) cannot reach
   * this hrtimer sleep, so packets never interrupt the nap. kthread_stop()
   * at sc_release tears it down.
   */
  ret = schedule_hrtimeout_range_k(&expires, 0, TASK_INTERRUPTIBLE);
  if (ret < 0) {
    return -ERESTARTSYS;
  }
  return 0;
}

static bool sc_kernel_transport_is_closed(TransportConst self) {
  ScKernelTransport *ctx = self.data;
  return ctx->prod_closed;
}

static void sc_kernel_transport_close(TransportMut self) {
  ScKernelTransport *ctx = self.data;
  ab_store_release(&ctx->control->is_closed, 1);
  wake_up_interruptible(&ctx->pollq);
}

static const TransportOps sc_kernel_transport_ops = {
    .exchange_handshake = sc_kernel_transport_exchange_handshake,
    .get_queue = sc_kernel_transport_get_queue,
    .ready_barrier_wait = sc_kernel_transport_ready_barrier_wait,
    .wait_until = sc_kernel_transport_wait_until,
    .notify = sc_kernel_transport_notify,
    .sleep = sc_kernel_transport_sleep,
    .is_closed = sc_kernel_transport_is_closed,
    .close = sc_kernel_transport_close,
};

declare_impl(ScKernelTransport, Transport, sc_kernel_transport_ops);

static void sc_write_csv(ScKernelTransport *ctx)
{
  struct file *f;
  loff_t pos = 0;
  char line[512];
  int off;
  uint64_t i;

  f = filp_open(ctx->event_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (IS_ERR(f)) {
    pr_err("sc-consumer: can't open %s\n", ctx->event_path);
    return;
  }

  /*
   * Append this run's header + event rows. The #config line keeps
   * multiple runs sharing one file separable; cycles_per_ns is
   * fixed-point x1e6.
   */
  off = snprintf(line, sizeof(line),
                 "#config %s,%u,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu\n",
                 run_id, WAIT_MODE, (unsigned long)queue_len,
                 (unsigned long)event_len, (unsigned long)ctx->costs.yield,
                 (unsigned long)ctx->costs.resume, (unsigned long)ctx->costs.work,
                 (unsigned long)ctx->costs.notify, (unsigned long)ctx->costs.sleep,
                 (unsigned long)(ctx->cycles_per_ns * 1e6));
  if (off > 0 && off < (int)sizeof(line)) {
    kernel_write(f, line, off, &pos);
  } else {
    pr_err("sc-consumer: run header truncated (run_id too long?)\n");
  }

  pr_info("sc-consumer: run '%s' config: wait_mode=%u queue_len=%lu "
          "event_len=%lu yield=%lu resume=%lu work=%lu notify=%lu "
          "sleep=%lu cycles_per_ns=%lu\n",
          run_id, WAIT_MODE, (unsigned long)queue_len,
          (unsigned long)event_len, (unsigned long)ctx->costs.yield,
          (unsigned long)ctx->costs.resume, (unsigned long)ctx->costs.work,
          (unsigned long)ctx->costs.notify, (unsigned long)ctx->costs.sleep,
          (unsigned long)(ctx->cycles_per_ns * 1e6));

  for (i = 0; i < ctx->events.len; i++) {
    const PerPacketEvents *e = &ctx->events.data[i];

    off = snprintf(line, sizeof(line),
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
    if (off > 0 && off < (int)sizeof(line))
      kernel_write(f, line, off, &pos);
  }
  filp_close(f);
}

static int sc_consumer_thread(void *data)
{
  ScKernelTransport *ctx = data;
  ConsumerInfo info = {
      .costs = ctx->costs,
      .runtime = LinuxRuntimeAsRuntimeMut(NULL),
      .transport = ScKernelTransportAsTransportMut(ctx),
      .events = &ctx->events,
  };

  run_consumer(&info);
  if (ctx->events.len > 0)
    sc_write_csv(ctx);
  return 0;
}

static DEFINE_MUTEX(sc_lock);
static ScKernelTransport *g_ctx;

static int sc_open(struct inode *inode, struct file *file)
{
  ScKernelTransport *ctx;
  uint64_t size;
  unsigned int order;
  unsigned int npages;
  unsigned int i;
  int err;

  mutex_lock(&sc_lock);
  if (g_ctx) {
    err = -EBUSY;
    goto unlock;
  }

  ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
  if (!ctx) {
    err = -ENOMEM;
    goto unlock;
  }
  init_waitqueue_head(&ctx->waitq);
  init_waitqueue_head(&ctx->pollq);

  size = CONTROL_SIZE + calculate_spsc_queue_size(queue_len);
  order = ilog2(DIV_ROUND_UP(size, PAGE_SIZE));
  ctx->pages = alloc_pages(GFP_KERNEL | __GFP_ZERO, order);
  if (!ctx->pages) {
    err = -ENOMEM;
    goto free_ctx;
  }
  ctx->order = order;
  npages = 1u << order;
  ctx->pages_arr =
      kmalloc_array(1u << order, sizeof(*ctx->pages_arr), GFP_KERNEL);
  if (!ctx->pages_arr) {
    err = -ENOMEM;
    goto free_pages;
  }
  for (i = 0; i < npages; i++)
    ctx->pages_arr[i] = ctx->pages + i;
  ctx->vaddr = vmap(ctx->pages_arr, npages, 0, PAGE_KERNEL);
  if (!ctx->vaddr) {
    err = -ENOMEM;
    goto free_pages_arr;
  }
  ctx->control = ctx->vaddr;
  ctx->queue = ctx->vaddr + QUEUE_OFF;
  spsc_queue_init(ctx->queue, queue_len);

  ctx->costs.yield = yield;
  ctx->costs.resume = resume;
  ctx->costs.work = work;
  ctx->costs.notify = notify;
  ctx->costs.sleep = sleep;

  ctx->events_data =
      kmalloc_array(event_len, sizeof(PerPacketEvents), GFP_KERNEL);
  if (!ctx->events_data) {
    err = -ENOMEM;
    goto vunmap;
  }
  event_buffer_init(ctx->events_data, event_len, &ctx->events);

  /* Measure TSC frequency so the sleep op can turn `Costs.sleep` cycles into
   * an hrtimer interval. One-time ~10 ms, in the producer's open context. */
  {
    u64 t0 = read_tsc(), t1;
    u64 n0 = ktime_get_ns(), n1;

    usleep_range(10000, 10000); // ~10 ms
    t1 = read_tsc();
    n1 = ktime_get_ns();
    ctx->cycles_per_ns =
        (n1 > n0) ? (double)(t1 - t0) / (double)(n1 - n0) : 0.0;
  }

  ctx->thread = kthread_run(sc_consumer_thread, ctx, "sc-consumer");
  if (IS_ERR(ctx->thread)) {
    err = PTR_ERR(ctx->thread);
    goto free_events;
  }

  g_ctx = ctx;
  mutex_unlock(&sc_lock);
  return 0;

free_events:
  kfree(ctx->events_data);
vunmap:
  vunmap(ctx->vaddr);
free_pages_arr:
  kfree(ctx->pages_arr);
free_pages:
  __free_pages(ctx->pages, order);
free_ctx:
  kfree(ctx);
unlock:
  mutex_unlock(&sc_lock);
  return err;
}

static int sc_release(struct inode *inode, struct file *file)
{
  ScKernelTransport *ctx = g_ctx;
  struct page *head;

  if (!ctx)
    return 0;

  ctx->prod_closed = true;
  wake_up_interruptible(&ctx->waitq);
  wake_up_interruptible(&ctx->pollq);
  kthread_stop(ctx->thread);
  head = virt_to_head_page(ctx->vaddr);
  vunmap(ctx->vaddr);
  kfree(ctx->pages_arr);
  __free_pages(head, ctx->order);
  kfree(ctx->events_data);
  mutex_lock(&sc_lock);
  g_ctx = NULL;
  mutex_unlock(&sc_lock);
  kfree(ctx);
  return 0;
}

static long sc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
  ScKernelTransport *ctx = g_ctx;
  int ret;

  if (!ctx)
    return -ENODEV;

  switch (cmd) {
  case IOCTL_SC_HANDSHAKE: {
    HandshakeInfo recv;
    HandshakeInfo send;

    if (copy_from_user(&recv, (void __user *)arg, sizeof(recv)))
      return -EFAULT;
    if (recv.abi_version != SC_ABI_VERSION_1_0 ||
        recv.wait_mode != WAIT_MODE) {
      pr_err("sc-consumer: handshake mismatch: abi %u (want %u), "
             "wait_mode %u (want %u)\n",
             recv.abi_version, SC_ABI_VERSION_1_0, recv.wait_mode, WAIT_MODE);
      return -EINVAL;
    }
    ctx->producer_handshake = recv;
    send.abi_version = SC_ABI_VERSION_1_0;
    send.wait_mode = WAIT_MODE;
    if (copy_to_user((void __user *)arg, &send, sizeof(send)))
      return -EFAULT;
    ctx->handshake_done = true;
    wake_up_interruptible(&ctx->waitq);
    return 0;
  }
  case IOCTL_SC_CONFIG: {
    struct sc_ioctl_config cfg;

    if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
      return -EFAULT;
    strscpy(ctx->event_path, cfg.event_path, sizeof(ctx->event_path));
    cfg.abi_version = SC_ABI_VERSION_1_0;
    cfg.wait_mode = WAIT_MODE;
    cfg.queue_len = queue_len;
    cfg.queue_size = calculate_spsc_queue_size(queue_len);
    if (copy_to_user((void __user *)arg, &cfg, sizeof(cfg)))
      return -EFAULT;
    return 0;
  }
  case IOCTL_SC_WAIT_BARRIER:
    ab_store_release(&ctx->control->producer_ready, 1);
    wake_up_interruptible(&ctx->waitq);
    ret = wait_event_interruptible(
        ctx->waitq, ab_load_acquire(&ctx->control->consumer_ready) ||
                        ctx->prod_closed);
    if (ret)
      return -ERESTARTSYS;
    return 0;
  case IOCTL_SC_NOTIFY:
    wake_up_interruptible(&ctx->waitq);
    return 0;
  }
  return -ENOTTY;
}

static int sc_mmap(struct file *file, struct vm_area_struct *vma)
{
  ScKernelTransport *ctx = g_ctx;
  unsigned long pfn;
  unsigned long size;

  if (!ctx)
    return -ENODEV;

  if (vma->vm_pgoff == 0) {
    size = CONTROL_SIZE;
  } else if (vma->vm_pgoff == (QUEUE_OFF >> PAGE_SHIFT)) {
    size = calculate_spsc_queue_size(queue_len);
  } else {
    return -EINVAL;
  }
  if (vma->vm_end - vma->vm_start != size)
    return -EINVAL;

  pfn = page_to_pfn(ctx->pages);
  return remap_pfn_range(vma, vma->vm_start, pfn + vma->vm_pgoff, size,
                         vma->vm_page_prot);
}

static unsigned int sc_poll(struct file *file, poll_table *wait)
{
  ScKernelTransport *ctx = g_ctx;
  unsigned int flags = 0;

  if (!ctx)
    return 0;

  poll_wait(file, &ctx->pollq, wait);
  if (spsc_queue_peek_push(ctx->queue) != NULL)
    flags |= POLLIN | POLLRDNORM;
  if (ctx->prod_closed)
    flags |= POLLHUP;
  return flags;
}

static const struct file_operations sc_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = sc_ioctl,
    .mmap = sc_mmap,
    .poll = sc_poll,
    .open = sc_open,
    .release = sc_release,
    .llseek = no_llseek,
};

static struct misc_device sc_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "sc-queue",
    .fops = &sc_fops,
};

static int __init sc_init(void)
{
  int err = misc_register(&sc_misc);

  if (err)
    pr_err("sc-consumer: misc_register failed (%d)\n", err);
  else
    pr_info("sc-consumer: registered /dev/sc-queue\n");
  return err;
}

static void __exit sc_exit(void)
{
  misc_deregister(&sc_misc);
}

module_init(sc_init);
module_exit(sc_exit);

MODULE_LICENSE("GPL");
