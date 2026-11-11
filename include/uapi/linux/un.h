/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _LINUX_UN_H
#define _LINUX_UN_H

#include <linux/socket.h>

#define UNIX_PATH_MAX	108

struct sockaddr_un {
	__kernel_sa_family_t sun_family; /* AF_UNIX */
	char sun_path[UNIX_PATH_MAX];	/* pathname */
};

#define SIOCUNIXFILE (SIOCPROTOPRIVATE + 0) /* open a socket file with O_PATH */

/*
 * SIOCUNIXUINTR - bind a UINTR receiver task to a unix socket.
 *
 * Argument is a pointer to struct unix_uintr_bind:
 *   @pid > 0 : bind the socket to the task identified by @pid, notified
 *              on vector @uvec.  When data is queued on this socket the
 *              kernel sends a user interrupt to that task on @uvec.
 *   @pid == 0: unbind any previously bound task (@uvec ignored).
 *
 * @uvec lets the receiver distinguish notification sources: its handler
 * receives the vector number as an argument, so a task that is notified
 * by several sources (this socket, the tty Ctrl-C path, other sockets)
 * registers one vector per source and dispatches on the vector.
 * @uvec must be registered by the receiver (uintr_vector_fd) before the
 * bind, otherwise the bind fails with EINVAL.
 *
 * The normal sk_data_ready() wakeup still happens, so poll/epoll
 * semantics are unchanged.
 */
#define SIOCUNIXUINTR (SIOCPROTOPRIVATE + 1) /* bind UINTR receiver to socket */

struct unix_uintr_bind {
	__s32	pid;	/* receiver pid, 0 to unbind */
	__u32	uvec;	/* vector to notify on (0..63) */
};

#endif /* _LINUX_UN_H */
