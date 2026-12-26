// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that TCP sockets sharing one UINTR vector can be distinguished by
 * application cookies in the uvecfd shared-ready page.
 *
 * Each cookie is the address of the per-connection variable that holds the
 * fd, the same shape as a real application passing a connection object
 * pointer as its cookie.  A cookie therefore decodes straight back to fd.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <x86gprintrin.h>

#include "uintr_common.h"

#ifndef SIOCUINTR
#define SIOCUINTR (0x89E0 + 2)
#endif

struct sock_uintr_bind {
	int pid;
	unsigned int uvec;
	uint64_t cookie;
};

#define NR_SOCKS	3
#define TCP_UVEC	2
#define SPIN_LIMIT	100000000UL

static struct uintr_sock_ready_area *ready_area;
static unsigned int ready_interrupts;
static unsigned int unexpected_vectors;

static uint64_t fd_cookie(const int *fd)
{
	return (uint64_t)(uintptr_t)fd;
}

static int cookie_fd(uint64_t cookie)
{
	return *(const int *)(uintptr_t)cookie;
}

static void __attribute__((interrupt))
uintr_handler(struct __uintr_frame *ui_frame, unsigned long long vector)
{
	if (vector == TCP_UVEC)
		__atomic_add_fetch(&ready_interrupts, 1, __ATOMIC_RELAXED);
	else
		__atomic_add_fetch(&unexpected_vectors, 1, __ATOMIC_RELAXED);
}

static int read_uintr_mode(void)
{
	char buf[16];
	int fd, n;

	fd = open("/proc/sys/kernel/uintr_mode", O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return atoi(buf);
}

static int make_listener(unsigned short *port)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
		.sin_port = 0,
	};
	socklen_t len = sizeof(addr);
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(fd, NR_SOCKS) < 0 ||
	    getsockname(fd, (struct sockaddr *)&addr, &len) < 0) {
		close(fd);
		return -1;
	}
	*port = ntohs(addr.sin_port);
	return fd;
}

static int connect_and_accept(int listener, unsigned short port, int *receiver)
{
	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
		.sin_port = htons(port),
	};
	int sender, one = 1;

	sender = socket(AF_INET, SOCK_STREAM, 0);
	if (sender < 0)
		return -1;
	setsockopt(sender, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	if (connect(sender, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(sender);
		return -1;
	}
	*receiver = accept(listener, NULL, NULL);
	if (*receiver < 0) {
		close(sender);
		return -1;
	}
	if (fcntl(*receiver, F_SETFL, O_NONBLOCK) < 0) {
		close(sender);
		close(*receiver);
		*receiver = -1;
		return -1;
	}
	return sender;
}

static bool cookie_seen(const uint64_t *seen, int count, uint64_t cookie)
{
	int i;

	for (i = 0; i < count; i++)
		if (seen[i] == cookie)
			return true;
	return false;
}

static int claim_ready(uint64_t *seen, int capacity)
{
	int count = 0;
	unsigned int word;

	for (word = 0; word < UINTR_SOCK_READY_WORDS; word++) {
		uint64_t bits;

		bits = __atomic_fetch_and(&ready_area->ready[word], 0,
					  __ATOMIC_ACQ_REL);
		while (bits) {
			unsigned int bit = __builtin_ctzll(bits);
			unsigned int slot = word * 64 + bit;
			uint64_t cookie = 0;

			if (slot < UINTR_SOCK_READY_SLOTS)
				cookie = __atomic_load_n(&ready_area->cookies[slot],
							 __ATOMIC_ACQUIRE);
			bits &= bits - 1;
			if (!cookie)
				continue;
			if (count == capacity)
				return -1;
			seen[count++] = cookie;
		}
	}
	return count;
}

static int wait_for_cookies(const uint64_t *wanted, int wanted_count,
			    unsigned int old_interrupts, uint64_t *seen,
			    int *seen_count)
{
	unsigned long spin;

	*seen_count = 0;
	for (spin = 0; spin < SPIN_LIMIT; spin++) {
		int i, n;
		bool all_seen = true;

		n = claim_ready(seen + *seen_count, 16 - *seen_count);
		if (n < 0)
			return -1;
		*seen_count += n;
		for (i = 0; i < wanted_count; i++)
			if (!cookie_seen(seen, *seen_count, wanted[i]))
				all_seen = false;
		if (all_seen && __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED) > old_interrupts)
			return 0;
		cpu_relax();
	}
	return -1;
}

static void consume_ready(void)
{
	uint64_t tmp[16];

	while (claim_ready(tmp, 16) > 0)
		;
}

static int wait_for_interrupt(unsigned int old_interrupts)
{
	unsigned long spin;

	for (spin = 0; spin < SPIN_LIMIT; spin++) {
		if (__atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED) >
		    old_interrupts)
			return 0;
		cpu_relax();
	}
	return -1;
}

/* Wait until @wanted shows up in the ready bits, regardless of interrupt count. */
static int wait_for_cookie(uint64_t wanted, uint64_t *seen, int *seen_count)
{
	unsigned long spin;

	*seen_count = 0;
	for (spin = 0; spin < SPIN_LIMIT; spin++) {
		int n = claim_ready(seen + *seen_count, 16 - *seen_count);

		if (n < 0)
			return -1;
		*seen_count += n;
		if (cookie_seen(seen, *seen_count, wanted))
			return 0;
		cpu_relax();
	}
	return -1;
}

static int check_cookies(const uint64_t *seen, int seen_count,
			 const uint64_t *wanted, int wanted_count)
{
	int i;

	if (seen_count != wanted_count) {
		fprintf(stderr, "expected %d cookies, got %d\n",
			wanted_count, seen_count);
		return -1;
	}
	for (i = 0; i < wanted_count; i++) {
		if (!cookie_seen(seen, seen_count, wanted[i])) {
			fprintf(stderr, "missing cookie %#llx\n",
				(unsigned long long)wanted[i]);
			return -1;
		}
	}
	return 0;
}

static int drain_socket(int fd)
{
	char buf[128];
	ssize_t n;

	do {
		n = recv(fd, buf, sizeof(buf), 0);
	} while (n > 0);
	if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
		perror("recv");
		return -1;
	}
	return 0;
}

int main(void)
{
	int rx[NR_SOCKS] = { -1, -1, -1 };
	int tx[NR_SOCKS] = { -1, -1, -1 };
	int rebound_fd = -1;
	uint64_t cookies[NR_SOCKS];
	uint64_t first[1], second[2], rebound[1];
	struct sock_uintr_bind bind;
	uint64_t seen[16];
	unsigned int old_interrupts, mid_interrupts;
	unsigned long spin;
	int listener = -1, uvecfd = -1;
	unsigned short port;
	int seen_count, i;
	int ret = 1;

	for (i = 0; i < NR_SOCKS; i++)
		cookies[i] = fd_cookie(&rx[i]);
	first[0] = cookies[1];
	second[0] = cookies[0];
	second[1] = cookies[2];
	rebound[0] = fd_cookie(&rebound_fd);

	if (!uintr_supported()) {
		printf("[SKIP] UINTR is not supported\n");
		return 0;
	}
	if (read_uintr_mode() != 1) {
		printf("[SKIP] kernel.uintr_mode is not enabled\n");
		return 0;
	}

	listener = make_listener(&port);
	if (listener < 0) {
		perror("make_listener");
		goto out;
	}
	if (uintr_register_handler(uintr_handler, 0)) {
		perror("uintr_register_handler");
		goto out;
	}
	uvecfd = uintr_vector_fd(TCP_UVEC, 0);
	if (uvecfd < 0) {
		perror("uintr_vector_fd");
		goto out;
	}
	ready_area = mmap(NULL, sizeof(*ready_area), PROT_READ | PROT_WRITE,
			  MAP_SHARED, uvecfd, 0);
	if (ready_area == MAP_FAILED) {
		perror("mmap uvecfd");
		goto out;
	}

	for (i = 0; i < NR_SOCKS; i++) {
		tx[i] = connect_and_accept(listener, port, &rx[i]);
		if (tx[i] < 0) {
			perror("connect_and_accept");
			goto out;
		}
	}
	close(listener);
	listener = -1;

	memset(&bind, 0, sizeof(bind));
	bind.pid = getpid();
	bind.uvec = TCP_UVEC;
	if (ioctl(rx[0], SIOCUINTR, &bind) == 0 || errno != EINVAL) {
		fprintf(stderr, "zero cookie should fail with EINVAL\n");
		goto out;
	}

	for (i = 0; i < NR_SOCKS; i++) {
		bind.cookie = cookies[i];
		if (ioctl(rx[i], SIOCUINTR, &bind) < 0) {
			perror("SIOCUINTR bind");
			goto out;
		}
	}
	_stui();

	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (send(tx[1], "a", 1, 0) != 1 ||
	    wait_for_cookies(first, 1, old_interrupts, seen, &seen_count) ||
	    check_cookies(seen, seen_count, first, 1)) {
		fprintf(stderr, "single-socket cookie notification failed\n");
		goto out;
	}
	if (drain_socket(cookie_fd(first[0])))
		goto out;
	printf("[OK] one socket -> fd %d via cookie %#llx\n",
	       cookie_fd(first[0]), (unsigned long long)first[0]);

	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (send(tx[0], "b", 1, 0) != 1 || send(tx[2], "c", 1, 0) != 1 ||
	    wait_for_cookies(second, 2, old_interrupts, seen, &seen_count) ||
	    check_cookies(seen, seen_count, second, 2)) {
		fprintf(stderr, "multi-socket cookie notification failed\n");
		goto out;
	}
	if (drain_socket(cookie_fd(second[0])) ||
	    drain_socket(cookie_fd(second[1])))
		goto out;
	printf("[OK] two sockets sharing vector %d produced distinct cookies\n",
	       TCP_UVEC);

	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	for (i = 0; i < 4; i++)
		if (send(tx[1], "d", 1, 0) != 1)
			goto out;
	if (wait_for_cookies(first, 1, old_interrupts, seen, &seen_count) ||
	    check_cookies(seen, seen_count, first, 1)) {
		fprintf(stderr, "coalesced cookie notification failed\n");
		goto out;
	}
	if (drain_socket(cookie_fd(first[0])))
		goto out;
	printf("[OK] repeated notifications coalesced into one ready bit\n");

	memset(&bind, 0, sizeof(bind));
	if (ioctl(rx[1], SIOCUINTR, &bind) < 0) {
		perror("SIOCUINTR unbind");
		goto out;
	}
	/* Rebind through a different cookie so stale events stay detectable. */
	rebound_fd = rx[1];
	bind.pid = getpid();
	bind.uvec = TCP_UVEC;
	bind.cookie = rebound[0];
	if (ioctl(rx[1], SIOCUINTR, &bind) < 0) {
		perror("SIOCUINTR rebind");
		goto out;
	}
	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (send(tx[1], "e", 1, 0) != 1 ||
	    wait_for_cookies(rebound, 1, old_interrupts, seen, &seen_count) ||
	    check_cookies(seen, seen_count, rebound, 1)) {
		fprintf(stderr, "slot reuse returned a stale cookie\n");
		goto out;
	}
	if (drain_socket(cookie_fd(rebound[0])))
		goto out;
	printf("[OK] rebound slot returned only its new cookie\n");

	/*
	 * Coalescing: while a ready bit is still pending (not consumed by the
	 * receiver), further events must not post another interrupt.
	 */
	consume_ready();
	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (send(tx[0], "f", 1, 0) != 1 ||
	    wait_for_interrupt(old_interrupts)) {
		fprintf(stderr, "read-ready interrupt missing\n");
		goto out;
	}
	mid_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (send(tx[0], "g", 1, 0) != 1) {
		perror("send");
		goto out;
	}
	for (spin = 0; spin < 5000000; spin++)
		cpu_relax();
	if (__atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED) !=
	    mid_interrupts) {
		fprintf(stderr, "interrupt sent while ready bit was still set\n");
		goto out;
	}
	if (claim_ready(seen, 16) != 1 ||
	    check_cookies(seen, 1, &cookies[0], 1)) {
		fprintf(stderr, "pending ready bit did not yield the cookie\n");
		goto out;
	}
	if (drain_socket(rx[0]))
		goto out;
	printf("[OK] pending ready bit suppressed a second interrupt\n");

	/*
	 * State change: the sender's FIN moves the receiver to CLOSE_WAIT and
	 * calls sk_state_change(), which notifies the bound socket.
	 */
	consume_ready();
	old_interrupts = __atomic_load_n(&ready_interrupts, __ATOMIC_RELAXED);
	if (shutdown(tx[0], SHUT_WR) < 0) {
		perror("shutdown");
		goto out;
	}
	if (wait_for_cookies(&cookies[0], 1, old_interrupts, seen,
			     &seen_count) ||
	    check_cookies(seen, seen_count, &cookies[0], 1)) {
		fprintf(stderr, "state-change notification failed\n");
		goto out;
	}
	if (drain_socket(rx[0]))
		goto out;
	printf("[OK] state change notified the bound socket\n");

	/*
	 * Write space: fill the send buffer until EAGAIN, then let ACKs free
	 * it, which calls sk_stream_write_space() and notifies the socket.
	 */
	{
		int sndbuf = 4096;
		char fillbuf[4096];
		size_t sent = 0, got = 0;

		consume_ready();
		setsockopt(rx[2], SOL_SOCKET, SO_SNDBUF, &sndbuf,
			   sizeof(sndbuf));
		memset(fillbuf, 'w', sizeof(fillbuf));
		for (;;) {
			ssize_t n = send(rx[2], fillbuf, sizeof(fillbuf), 0);

			if (n > 0) {
				sent += n;
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			perror("fill send buffer");
			goto out;
		}
		consume_ready();
		while (got < sent) {
			ssize_t n = recv(tx[2], fillbuf, sizeof(fillbuf), 0);

			if (n <= 0) {
				perror("recv write-space data");
				goto out;
			}
			got += n;
		}
		if (wait_for_cookie(cookies[2], seen, &seen_count) ||
		    check_cookies(seen, seen_count, &cookies[2], 1)) {
			fprintf(stderr, "write-space notification failed\n");
			goto out;
		}
		printf("[OK] write-space notification delivered after ACKs freed the send buffer\n");
	}

	ret = __atomic_load_n(&unexpected_vectors, __ATOMIC_RELAXED) ? 1 : 0;
out:
	_clui();
	memset(&bind, 0, sizeof(bind));
	for (i = 0; i < NR_SOCKS; i++) {
		if (rx[i] >= 0)
			ioctl(rx[i], SIOCUINTR, &bind);
		if (tx[i] >= 0)
			close(tx[i]);
		if (rx[i] >= 0)
			close(rx[i]);
	}
	if (listener >= 0)
		close(listener);
	if (ready_area && ready_area != MAP_FAILED)
		munmap(ready_area, sizeof(*ready_area));
	if (uvecfd >= 0)
		close(uvecfd);
	uintr_unregister_handler(0);
	if (__atomic_load_n(&unexpected_vectors, __ATOMIC_RELAXED))
		fprintf(stderr, "%u interrupts on unexpected vectors\n",
			__atomic_load_n(&unexpected_vectors, __ATOMIC_RELAXED));
	printf(ret ? "[FAIL]\n" : "[PASS]\n");
	return ret;
}
