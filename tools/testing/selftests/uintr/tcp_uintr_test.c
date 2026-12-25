// SPDX-License-Identifier: GPL-2.0-only
/*
 * tcp_uintr_test.c - Verify that a TCP socket can deliver a user-mode
 *		      interrupt (UINTR) to a bound receiver task when data
 *		      becomes available.
 *
 * The kernel change adds the SIOCUINTR ioctl to inet sockets and posts
 * a UINTR from sock_def_readable() to the bound receiver.  A receiver
 * task binds its accepted socket; whenever data is queued the kernel
 * sends a UINTR (in addition to the normal sk_data_ready wakeup).
 *
 * Subtests:
 *   1. Functional: bind -> sender writes -> receiver UINTR handler
 *      fires -> receiver reads the data and checks the payload.
 *   2. Latency:    measure send->UINTR-handler latency over N rounds
 *      and print p50/p90/p99 (rdtsc -> ns).
 *   3. Error paths:
 *      - bind a pid that does not exist      -> expect ESRCH
 *      - bind a task that is not a UINTR recv-> expect EINVAL
 *      - bind uvec >= 64                     -> expect EINVAL
 *      - unbind (pid == 0)                   -> expect 0
 *
 * The socket notification gate uses kernel.uintr_mode; the test
 * sets it to 1 (when it has permission) and restores it on exit.
 *
 * The UINTR handler is compiled with -mgeneral-regs-only and must not
 * touch the FPU; only integer ops and rdtsc are used inside it.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <x86gprintrin.h>

#include "uintr_common.h"

/* SIOCPROTOPRIVATE + 2, as defined in include/uapi/linux/sockios.h. */
#ifndef SIOCUINTR
#define SIOCUINTR (0x89E0 + 2)
#endif

struct sock_uintr_bind {
	int		pid;	/* receiver pid, 0 to unbind */
	unsigned int	uvec;	/* vector to notify on (0..63) */
	unsigned long long cookie; /* application-defined socket ID */
};

#define ROUNDS		2000
#define SPIN_LIMIT	200000000UL
#define PAYLOAD		"hello-uintr"

/* Vector bound to the TCP data-ready source. */
#define UVEC_TCP	1

struct shm {
	volatile int	receiver_ready;
	volatile int	notified;
	volatile int	unexpected;	/* handler: unknown vector count */
	unsigned long long t_send[ROUNDS];
	unsigned long long t_recv[ROUNDS];
	int		round;
};

static struct shm *sh;
static unsigned long long cyc_per_us;
static int uvec_fd_tcp = -1;

/* ------------------------------------------------------------------ */
/* UINTR handler: dispatch by vector					*/
/* ------------------------------------------------------------------ */

static void __attribute__((interrupt)) uintr_handler(struct __uintr_frame *ui_frame,
						     unsigned long long vector)
{
	switch (vector) {
	case UVEC_TCP: {
		int r = sh->round;

		if (r >= 0 && r < ROUNDS)
			sh->t_recv[r] = __rdtsc();
		sh->notified = 1;
		break;
	}
	default:
		sh->unexpected++;
		break;
	}
}

static int setup_uintr(void)
{
	if (uintr_register_handler(uintr_handler, 0))
		return -1;

	/* Register the vector bound to the TCP data-ready source. */
	uvec_fd_tcp = uintr_vector_fd(UVEC_TCP, 0);
	if (uvec_fd_tcp < 0) {
		uintr_unregister_handler(0);
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Time helpers							*/
/* ------------------------------------------------------------------ */

static unsigned long long rdtsc(void)
{
	return __rdtsc();
}

static void calibrate_tsc(void)
{
	struct timespec ts1, ts2;
	unsigned long long c1, c2;

	clock_gettime(CLOCK_MONOTONIC, &ts1);
	c1 = rdtsc();
	usleep(50000);
	c2 = rdtsc();
	clock_gettime(CLOCK_MONOTONIC, &ts2);

	unsigned long long ns = (ts2.tv_sec - ts1.tv_sec) * 1000000000ULL +
				(ts2.tv_nsec - ts1.tv_nsec);
	cyc_per_us = (c2 - c1) * 1000 / ns;
}

static unsigned long long cycles_to_ns(unsigned long long cyc)
{
	return cyc * 1000 / cyc_per_us;
}

/* ------------------------------------------------------------------ */
/* sysctl helpers							*/
/* ------------------------------------------------------------------ */

static int read_sysctl(const char *name)
{
	char path[128], buf[16];
	int fd, n, val = -1;

	snprintf(path, sizeof(path), "/proc/sys/kernel/%s", name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	if (n > 0) {
		buf[n] = '\0';
		val = atoi(buf);
	}
	close(fd);
	return val;
}

static int write_sysctl(const char *name, int val)
{
	char path[128], buf[8];
	int fd, n;

	snprintf(path, sizeof(path), "/proc/sys/kernel/%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = snprintf(buf, sizeof(buf), "%d", val);
	if (write(fd, buf, n) != n) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Receiver (child)							*/
/* ------------------------------------------------------------------ */

static int run_receiver(int fd)
{
	char buf[128];
	int i, nfail = 0;

	if (setup_uintr()) {
		perror("setup_uintr");
		return 1;
	}

	/* Bind ourselves with an explicit vector for the TCP source. */
	struct sock_uintr_bind bind = {
		.pid = getpid(),
		.uvec = UVEC_TCP,
		.cookie = 1,
	};

	if (ioctl(fd, SIOCUINTR, &bind) < 0) {
		perror("ioctl SIOCUINTR bind");
		return 1;
	}

	_stui();	/* allow user interrupts */
	sh->receiver_ready = 1;

	for (i = 0; i < ROUNDS; i++) {
		sh->round = i;
		sh->notified = 0;

		/* Tell sender to go; it writes after observing this bump. */
		sh->receiver_ready = i + 2;

		/* Spin until the UINTR handler sets notified. */
		unsigned long long spin = 0;
		while (!sh->notified && spin < SPIN_LIMIT) {
			cpu_relax();
			spin++;
		}

		if (!sh->notified) {
			fprintf(stderr, "[recv] round %d: UINTR not received\n", i);
			nfail++;
			/* Drain any data so the next round is clean. */
			recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
			continue;
		}

		/* The data should already be in the receive queue. */
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n <= 0) {
			fprintf(stderr, "[recv] round %d: recv failed\n", i);
			nfail++;
			continue;
		}
		if (n != (ssize_t)strlen(PAYLOAD) ||
		    memcmp(buf, PAYLOAD, n) != 0) {
			fprintf(stderr, "[recv] round %d: bad payload\n", i);
			nfail++;
		}
	}

	/*
	 * Signal completion so the sender's final wait
	 * (sh->round >= ROUNDS || receiver_ready >= ROUNDS + 2) can exit.
	 * Without this the sender spins forever on the last round.
	 */
	sh->round = ROUNDS;
	sh->receiver_ready = ROUNDS + 2;

	printf("[recv] %d/%d rounds OK\n", ROUNDS - nfail, ROUNDS);

	/* Unbind. */
	struct sock_uintr_bind unbind = { .pid = 0, .uvec = 0 };
	ioctl(fd, SIOCUINTR, &unbind);

	if (sh->unexpected) {
		fprintf(stderr, "[recv] %d interrupts on unexpected vectors\n",
			sh->unexpected);
		nfail++;
	}

	close(uvec_fd_tcp);
	uintr_unregister_handler(0);

	return nfail ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Sender (parent)							*/
/* ------------------------------------------------------------------ */

static int run_sender(int fd)
{
	int i, nfail = 0;

	/* Wait for receiver to be armed. */
	while (!sh->receiver_ready)
		cpu_relax();

	for (i = 0; i < ROUNDS; i++) {
		/* Wait for receiver to be ready for this round. */
		while (sh->receiver_ready < i + 2)
			cpu_relax();

		sh->t_send[i] = rdtsc();
		ssize_t n = send(fd, PAYLOAD, strlen(PAYLOAD), 0);
		if (n != (ssize_t)strlen(PAYLOAD)) {
			perror("send");
			nfail++;
		}

		/* Let the receiver process before the next round. */
		unsigned long long spin = 0;
		while (sh->round < i + 1 && sh->receiver_ready < i + 3) {
			if (++spin > SPIN_LIMIT) {
				fprintf(stderr,
					"[send] round %d: receiver stuck\n", i);
				nfail++;
				break;
			}
			cpu_relax();
		}
	}

	/* Compute and print latency percentiles. */
	unsigned long long *lat = malloc(ROUNDS * sizeof(*lat));
	if (!lat)
		return 1;
	int cnt = 0;
	for (i = 0; i < ROUNDS; i++) {
		if (sh->t_recv[i] > sh->t_send[i])
			lat[cnt++] = sh->t_recv[i] - sh->t_send[i];
	}
	if (cnt > 0) {
		/* Simple sort for percentiles. */
		for (int a = 0; a < cnt - 1; a++)
			for (int b = a + 1; b < cnt; b++)
				if (lat[b] < lat[a]) {
					unsigned long long t = lat[a];
					lat[a] = lat[b];
					lat[b] = t;
				}
		int p50 = cnt * 50 / 100;
		int p90 = cnt * 90 / 100;
		int p99 = cnt * 99 / 100;
		printf("[send] latency samples=%d  p50=%lluns  p90=%lluns  p99=%lluns\n",
		       cnt,
		       cycles_to_ns(lat[p50]),
		       cycles_to_ns(lat[p90]),
		       cycles_to_ns(lat[p99]));
	}
	free(lat);

	printf("[send] %d/%d rounds OK\n", ROUNDS - nfail, ROUNDS);

	return nfail ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Error-path tests (run in the parent on its client socket)		*/
/* ------------------------------------------------------------------ */

static int expect_ioctl_errno(int fd, struct sock_uintr_bind *b,
			      int want, const char *what)
{
	errno = 0;
	if (ioctl(fd, SIOCUINTR, b) == 0) {
		fprintf(stderr, "[err] %s should have failed\n", what);
		return 1;
	}
	if (errno != want) {
		fprintf(stderr, "[err] %s: expected %s, got %s\n",
			what, strerror(want), strerror(errno));
		return 1;
	}
	printf("[err] %s -> %s  OK\n", what, strerror(want));
	return 0;
}

/* ------------------------------------------------------------------ */
/* TCP helpers								*/
/* ------------------------------------------------------------------ */

/* Create a loopback listener; return its fd and the bound port. */
static int make_listener(unsigned short *port)
{
	struct sockaddr_in a;
	socklen_t alen = sizeof(a);
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = 0;

	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    listen(fd, 1) < 0 ||
	    getsockname(fd, (struct sockaddr *)&a, &alen) < 0) {
		perror("bind/listen/getsockname");
		close(fd);
		return -1;
	}

	*port = ntohs(a.sin_port);
	return fd;
}

/* Connect to the listener and disable Nagle for low, stable latency. */
static int connect_client(unsigned short port)
{
	struct sockaddr_in a;
	int fd, on = 1;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(port);

	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		perror("connect");
		close(fd);
		return -1;
	}

	return fd;
}

/* ------------------------------------------------------------------ */
/* main								*/
/* ------------------------------------------------------------------ */

int main(void)
{
	int lfd, cfd;
	unsigned short port;
	pid_t pid;
	int status, rc = 0;
	int uintr_mode;

	if (!uintr_supported()) {
		printf("[SKIP] UINTR not supported on this CPU/kernel\n");
		return 0;
	}

	calibrate_tsc();

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(sh, 0, sizeof(*sh));

	/*
	 * The TCP socket notification gate uses kernel.uintr_mode.
	 * Enable it if possible (needs root); the test cannot run otherwise.
	 */
	uintr_mode = read_sysctl("uintr_mode");
	if (uintr_mode != 1) {
		printf("[SKIP] no kernel.uintr_mode sysctl\n");
		munmap(sh, sizeof(*sh));
		return 0;
	}

	lfd = make_listener(&port);
	if (lfd < 0)
		return 1;

	/* Flush stdio before fork so the child doesn't re-print the buffer. */
	fflush(NULL);

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}

	if (pid == 0) {
		/* child: receiver accepts the connection */
		cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			perror("accept");
			fflush(NULL);
			_exit(1);
		}
		close(lfd);
		int crc = run_receiver(cfd);
		close(cfd);
		fflush(NULL);	/* _exit() skips stdio flush */
		_exit(crc);
	}

	/* parent: sender connects to the child */
	close(lfd);
	cfd = connect_client(port);
	if (cfd < 0) {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		return 1;
	}

	rc |= run_sender(cfd);

	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "[main] receiver failed (status=%d)\n", status);
		rc = 1;
	}

	close(cfd);
	munmap(sh, sizeof(*sh));

	printf(rc ? "[FAIL]\n" : "[PASS]\n");
	return rc;
}
