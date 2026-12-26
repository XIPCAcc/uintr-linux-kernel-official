/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UINTR_H
#define _LINUX_UINTR_H

#include <linux/sched.h>
#include <linux/sched/signal.h>

struct uintr_upid_ctx;

/*
 * Gate for the TCP socket data-ready UINTR notifications used by the
 * SIOCUINTR binding.  It shares kernel.uintr_mode, which defaults to 0,
 * so an untouched boot behaves exactly like an unmodified kernel.
 */
static inline bool uintr_sock_notify_enabled(void)
{
	return READ_ONCE(uintr_mode) != 0;
}

#ifdef CONFIG_X86_USER_INTERRUPTS

/*
 * Kernel-side UINTR notification helper.
 *
 * Sends a user interrupt to the given task by posting to the lowest
 * registered vector in the receiver's UPID. Used by the tty signal
 * path (e.g. Ctrl-C) to additionally notify UINTR-aware tasks.
 *
 * Returns 0 on success, -EINVAL if the task is not a UINTR receiver.
 * Safe to call from atomic context (no sleeping, spinlock-free).
 */
int uintr_kern_notify(struct task_struct *task);

/*
 * Returns true if @task is an active UINTR receiver and @uvec is set in
 * its UPID vector mask.  Validate a bind-time vector choice with this.
 */
bool uintr_task_has_vector(struct task_struct *task, u8 uvec);

/*
 * Vector-explicit variant of uintr_kern_notify(): different kernel
 * notification sources use different vectors so the receiver's handler
 * can tell them apart by its @vector argument.  @uvec must be set in
 * the receiver's UPID mask.
 *
 * Returns 0 on success, -EINVAL otherwise.  Atomic-context safe.
 */
int uintr_kern_notify_vec(struct task_struct *task, u8 uvec);

/*
 * Pin the UPID of a receiver so it can be notified later without holding
 * a task reference or re-reading task->thread.upid_ctx.  Returns a
 * referenced context, or NULL if @task is not an active receiver or
 * @uvec is not registered.  Release with uintr_upid_put().
 */
struct uintr_upid_ctx *uintr_upid_get(struct task_struct *task, u8 uvec);

/* Release a reference taken by uintr_upid_get(); @upid_ctx may be NULL. */
void uintr_upid_put(struct uintr_upid_ctx *upid_ctx);

/*
 * Notify a pinned UPID on @uvec.  Returns -EINVAL if the receiver has
 * exited since the reference was taken or @uvec is no longer
 * registered.  Atomic-context safe.
 */
int uintr_kern_notify_upid(struct uintr_upid_ctx *upid_ctx, u8 uvec);

/* Socket-ready shared-page operations used by SIOCUINTR. */
int uintr_sock_ready_bind(struct uintr_upid_ctx *upid_ctx, u64 cookie,
			  unsigned int *slot, u64 *generation);
void uintr_sock_ready_unbind(struct uintr_upid_ctx *upid_ctx,
			     unsigned int slot, u64 generation);
/*
 * Mark @slot ready.  Returns 0 when the ready bit was newly set and the
 * caller should post the user interrupt, -EALREADY when the bit was still
 * set (not yet consumed by the receiver) and the interrupt is coalesced,
 * or -EINVAL when the binding is stale.
 */
int uintr_sock_ready_set(struct uintr_upid_ctx *upid_ctx,
			 unsigned int slot, u64 generation);

#else /* !CONFIG_X86_USER_INTERRUPTS */

static inline int uintr_kern_notify(struct task_struct *task)
{
	return -EINVAL;
}

static inline bool uintr_task_has_vector(struct task_struct *task, u8 uvec)
{
	return false;
}

static inline int uintr_kern_notify_vec(struct task_struct *task, u8 uvec)
{
	return -EINVAL;
}

static inline struct uintr_upid_ctx *uintr_upid_get(struct task_struct *task,
						    u8 uvec)
{
	return NULL;
}

static inline void uintr_upid_put(struct uintr_upid_ctx *upid_ctx)
{
}

static inline int uintr_kern_notify_upid(struct uintr_upid_ctx *upid_ctx,
					 u8 uvec)
{
	return -EINVAL;
}

#endif /* CONFIG_X86_USER_INTERRUPTS */

#endif /* _LINUX_UINTR_H */
