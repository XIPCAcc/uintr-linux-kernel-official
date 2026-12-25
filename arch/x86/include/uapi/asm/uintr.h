/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_UINTR_H
#define _UAPI_LINUX_UINTR_H

#include <linux/types.h>

/* uvec_fd IOCTLs */
#define UINTR_BASE		'U'
#define UINTR_IS_ACTIVE		_IO(UINTR_BASE, 0)
#define UINTR_DISABLE		_IO(UINTR_BASE, 1)
#define UINTR_NOTIFY		_IO(UINTR_BASE, 2)

/*
 * Socket-ready shared page.  Map exactly one page with mmap() on a uvecfd
 * using PROT_READ | PROT_WRITE and MAP_SHARED.
 *
 * Each bound socket owns a slot.  The kernel sets its ready bit before
 * posting the user interrupt; cookies[slot] identifies the socket to the
 * application.  Repeated notifications for one slot are coalesced.
 *
 * The consumer must atomically fetch-and-clear each nonzero ready word,
 * then process every bit returned by that atomic operation.  Cookie 0 means
 * that the slot was unbound and must be ignored.  A slot reuse can produce a
 * spurious readiness hint, so socket reads must remain nonblocking.
 */
#define UINTR_SOCK_READY_WORDS		8
#define UINTR_SOCK_READY_SLOTS		480

struct uintr_sock_ready_area {
	__u64 ready[UINTR_SOCK_READY_WORDS];
	__u64 cookies[UINTR_SOCK_READY_SLOTS];
	__u64 reserved[24];
};

/* uipi_fd IOCTLs */
#define UINTR_UIPI_FD_BASE		'u'
#define UIPI_SET_TARGET_TABLE		_IO(UINTR_UIPI_FD_BASE, 0)
/* Not supported for now. UITT clearing is an involved process */
#define UIPI_CLEAR_TARGET_TABLE		_IO(UINTR_UIPI_FD_BASE, 1)

/* Syscall register handler flags */
#define UINTR_HANDLER_FLAG_WAITING_NONE		0x0
#define UINTR_HANDLER_FLAG_WAITING_RECEIVER	0x1000
#define UINTR_HANDLER_FLAG_WAITING_SENDER	0x2000
#define UINTR_HANDLER_FLAG_WAITING_ANY		(UINTR_HANDLER_FLAG_WAITING_SENDER | \
						 UINTR_HANDLER_FLAG_WAITING_RECEIVER)

#endif
