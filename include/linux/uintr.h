/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_UINTR_H
#define _LINUX_UINTR_H

#include <linux/sched.h>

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
 * Returns true if @task is currently a UINTR receiver (has registered
 * a handler and at least one vector).  Used by subsystems that want to
 * validate a bind request early instead of failing at notification time.
 */
bool uintr_task_is_receiver(struct task_struct *task);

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

#else /* !CONFIG_X86_USER_INTERRUPTS */

static inline int uintr_kern_notify(struct task_struct *task)
{
	return -EINVAL;
}

static inline bool uintr_task_is_receiver(struct task_struct *task)
{
	return false;
}

static inline bool uintr_task_has_vector(struct task_struct *task, u8 uvec)
{
	return false;
}

static inline int uintr_kern_notify_vec(struct task_struct *task, u8 uvec)
{
	return -EINVAL;
}

#endif /* CONFIG_X86_USER_INTERRUPTS */

#endif /* _LINUX_UINTR_H */
