// SPDX-License-Identifier: GPL-2.0-only
/*
 * uds_uintr_test.c - Verify that a Unix domain socket can deliver a
 *		      user-mode interrupt (UINTR) to a bound receiver
 *		      task when data becomes available.
 *
 * The kernel change adds the SIOCUNIXUINTR ioctl to AF_UNIX sockets.
 * A receiver task binds itself to a socket; whenever data is queued on
 * that socket the kernel sends a UINTR (in addition to the normal
 * sk_data_ready wakeup).  This test exercises that path end to end.
 *
 * Subtests:
 *   1. Functional: bind -> sender writes -> receiver UINTR handler
 *      fires -> receiver reads the data and checks the payload.
 *   2. Latency:    measure send->UINTR-handler latency over N rounds
 *      and print p50/p90/p99 (rdtsc -> usec).
 *   3. Ctrl-C:     after the UDS rounds the receiver stays alive and
 *      waits for a second UINTR source: the parent simulates Ctrl-C by
 *      writing 0x03 to a pty master whose foreground process group is
 *      the receiver.  Requires kernel.uintr_isig_mode = 1.  The child
 *      only exits after this interrupt is delivered.
 *   4. Error paths:
 *      - bind a pid that does not exist      -> expect ESRCH
 *      - bind a task that is not a UINTR recv-> expect EINVAL
 *      - unbind (pid == 0)                   -> expect 0
 *
 * The UINTR handler is compiled with -mgeneral-regs-only and must not
 * touch the FPU; only integer ops and rdtsc are used inside it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <x86gprintrin.h>

#include "uintr_common.h"

#ifndef SIOCUNIXUINTR
#define SIOCUNIXUINTR (0x89E0 + 1)
#endif

#ifndef __LINUX_UN_H_UINTR_BIND
struct unix_uintr_bind {
	int	pid;	/* receiver pid, 0 to unbind */
	unsigned int uvec;	/* vector to notify on (0..63) */
};
#endif

#define ROUNDS		2000
#define SPIN_LIMIT	200000000UL
#define PAYLOAD		"hello-uintr"

/*
 * Vector convention: each notification source gets its own vector so the
 * handler can dispatch on its @vector argument instead of any shared
 * "phase" state.  The kernel's tty isig path (uintr_notify_pgrp) always
 * posts on the lowest registered vector, so vector 0 is reserved for
 * Ctrl-C; the UDS socket is bound to vector 1 explicitly.
 */
#define UVEC_CTRLC	0
#define UVEC_UDS	1
#define UVEC_SIG	2

/* The signal used for the any-signal doorbell phase. */
#define DOORBELL_SIG	SIGUSR1

struct shm {
	volatile int	receiver_ready;
	volatile int	notified;
	volatile int	got_data;
	volatile int	ctrlc_skip;	/* parent: isig_mode != 1 */
	volatile int	wait_ctrlc;	/* receiver armed for Ctrl-C */
	volatile int	got_ctrlc;
	volatile int	sig_skip;	/* parent: uintr_signal_mode != 1 */
	volatile int	wait_sig;	/* receiver armed for doorbell */
	volatile int	got_sig;
	volatile int	sig_usr1_pending;	/* handler: sigpending check */
	volatile int	unexpected;	/* handler: unknown vector count */
	unsigned long long t_send[ROUNDS];
	unsigned long long t_recv[ROUNDS];
	unsigned long long t_ctrlc_send;
	unsigned long long t_ctrlc_recv;
	unsigned long long t_sig_send;
	unsigned long long t_sig_recv;
	int		round;
};

static struct shm *sh;
static unsigned long long cyc_per_us;
static int uvec_fd_ctrlc = -1;
static int uvec_fd_uds = -1;
static int uvec_fd_sig = -1;

/* ------------------------------------------------------------------ */
/* UINTR handler: dispatch by vector, no phase variable		*/
/* ------------------------------------------------------------------ */

static void __attribute__((interrupt)) uintr_handler(struct __uintr_frame *ui_frame,
						     unsigned long long vector)
{
	switch (vector) {
	case UVEC_UDS: {
		int r = sh->round;

		if (r >= 0 && r < ROUNDS)
			sh->t_recv[r] = __rdtsc();
		sh->notified = 1;
		break;
	}
	case UVEC_CTRLC:
		sh->t_ctrlc_recv = __rdtsc();
		sh->got_ctrlc = 1;
		break;
	case UVEC_SIG: {
		/*
		 * Any-signal doorbell: the signal itself stays pending;
		 * find out which one arrived via sigpending().
		 */
		sigset_t set;

		sh->t_sig_recv = __rdtsc();
		sigpending(&set);
		sh->sig_usr1_pending = sigismember(&set, DOORBELL_SIG);
		sh->got_sig = 1;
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

	/* Vector 0 (lowest) catches the tty isig kernel notifications. */
	uvec_fd_ctrlc = uintr_vector_fd(UVEC_CTRLC, 0);
	if (uvec_fd_ctrlc < 0)
		goto err;
	/* Vector 1 is bound to the UDS data-ready source. */
	uvec_fd_uds = uintr_vector_fd(UVEC_UDS, 0);
	if (uvec_fd_uds < 0)
		goto err;
	/* Vector 2 is the any-signal doorbell (uintr_signal_uvec). */
	uvec_fd_sig = uintr_vector_fd(UVEC_SIG, 0);
	if (uvec_fd_sig < 0)
		goto err;
	return 0;
err:
	if (uvec_fd_ctrlc >= 0)
		close(uvec_fd_ctrlc);
	if (uvec_fd_uds >= 0)
		close(uvec_fd_uds);
	uintr_unregister_handler(0);
	return -1;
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

/*
 * Give the child its own session with the pty slave as controlling
 * terminal, and make it the foreground process group.  Then a 0x03
 * written to the pty master runs __isig() against this task.
 */
static int setup_ctty(const char *slave_name)
{
	struct termios t;
	int slave;

	if (setsid() < 0) {
		perror("setsid");
		return -1;
	}

	slave = open(slave_name, O_RDWR);
	if (slave < 0) {
		perror("open slave");
		return -1;
	}

	if (tcgetattr(slave, &t) == 0) {
		t.c_lflag |= ISIG;
		t.c_lflag &= ~ECHO;
		t.c_cc[VINTR] = 0x03;
		tcsetattr(slave, TCSANOW, &t);
	}

	if (tcsetpgrp(slave, getpid()) < 0) {
		perror("tcsetpgrp");
		close(slave);
		return -1;
	}

	return slave;
}

/*
 * Wait for the Ctrl-C UINTR (vector UVEC_CTRLC) triggered by the parent
 * writing 0x03 to the pty master.  The child only exits after this
 * second interrupt source has been delivered (or the sysctl made us
 * skip).  No phase flag: the handler recognizes the source by vector.
 */
static int wait_ctrlc_uintr(void)
{
	unsigned long long spin = 0;

	if (sh->ctrlc_skip) {
		printf("[recv] Ctrl-C phase skipped (isig_mode != 1)\n");
		return 0;
	}

	_stui();
	__atomic_store_n(&sh->wait_ctrlc, 1, __ATOMIC_RELEASE);

	while (!sh->got_ctrlc && spin < SPIN_LIMIT) {
		cpu_relax();
		spin++;
	}

	if (!sh->got_ctrlc) {
		fprintf(stderr, "[recv] Ctrl-C UINTR not received\n");
		return 1;
	}

	printf("[recv] Ctrl-C UINTR received on vector %d, "
	       "write->handler latency %lluns\n",
	       UVEC_CTRLC,
	       cycles_to_ns(sh->t_ctrlc_recv - sh->t_ctrlc_send));
	return 0;
}

/*
 * Any-signal doorbell phase: the child blocks DOORBELL_SIG so no signal
 * frame is ever built; the kernel's complete_signal() hook posts a UINTR
 * on vector UVEC_SIG when the parent kill()s it.  The handler then
 * discovers which signal arrived via sigpending().
 */
static int wait_sig_doorbell(void)
{
	unsigned long long spin = 0;
	sigset_t set;

	if (sh->sig_skip) {
		printf("[recv] doorbell phase skipped (uintr_signal_mode != 1)\n");
		return 0;
	}

	/* Block the signal: doorbell-only semantics, no signal frame. */
	sigemptyset(&set);
	sigaddset(&set, DOORBELL_SIG);
	if (sigprocmask(SIG_BLOCK, &set, NULL) < 0) {
		perror("sigprocmask");
		return 1;
	}

	_stui();
	__atomic_store_n(&sh->wait_sig, 1, __ATOMIC_RELEASE);

	while (!sh->got_sig && spin < SPIN_LIMIT) {
		cpu_relax();
		spin++;
	}

	if (!sh->got_sig) {
		fprintf(stderr, "[recv] doorbell UINTR not received\n");
		return 1;
	}
	if (!sh->sig_usr1_pending) {
		fprintf(stderr, "[recv] doorbell fired but SIGUSR1 not pending\n");
		return 1;
	}

	printf("[recv] doorbell UINTR received on vector %d, "
	       "kill->handler latency %lluns (SIGUSR1 was pending)\n",
	       UVEC_SIG,
	       cycles_to_ns(sh->t_sig_recv - sh->t_sig_send));
	return 0;
}

static int run_receiver(int fd, const char *slave_name)
{
	char buf[128];
	int i, nfail = 0;
	int slave = -1;

	/* New session + ctty first, so Ctrl-C targets only this task. */
	if (slave_name) {
		slave = setup_ctty(slave_name);
		if (slave < 0)
			return 1;
	}

	if (setup_uintr()) {
		perror("setup_uintr");
		return 1;
	}

	/* Bind ourselves with an explicit vector for the UDS source. */
	struct unix_uintr_bind bind = { .pid = getpid(), .uvec = UVEC_UDS };

	if (ioctl(fd, SIOCUNIXUINTR, &bind) < 0) {
		perror("ioctl SIOCUNIXUINTR bind");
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

	/*
	 * Stay alive for the Ctrl-C phase: exit only after the second
	 * UINTR source (tty isig path) has fired the handler.
	 */
	nfail += wait_ctrlc_uintr();

	/* Third source: any-signal doorbell via kill(). */
	nfail += wait_sig_doorbell();

	/* Unbind. */
	struct unix_uintr_bind unbind = { .pid = 0, .uvec = 0 };
	ioctl(fd, SIOCUNIXUINTR, &unbind);

	if (sh->unexpected) {
		fprintf(stderr, "[recv] %d interrupts on unexpected vectors\n",
			sh->unexpected);
		nfail++;
	}

	if (slave >= 0)
		close(slave);
	close(uvec_fd_sig);
	close(uvec_fd_uds);
	close(uvec_fd_ctrlc);
	uintr_unregister_handler(0);

	return nfail ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Sender (parent)							*/
/* ------------------------------------------------------------------ */

static int run_sender(int fd, int master, pid_t child)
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

	/*
	 * Ctrl-C phase: wait for the receiver to re-arm, then simulate
	 * a Ctrl-C by writing VINTR (0x03) to the pty master.  The tty
	 * workqueue runs __isig() and, with kernel.uintr_isig_mode = 1,
	 * posts a UINTR to the foreground process group (the receiver).
	 */
	if (!sh->ctrlc_skip) {
		unsigned long long spin = 0;

		while (!__atomic_load_n(&sh->wait_ctrlc, __ATOMIC_ACQUIRE)) {
			if (++spin > SPIN_LIMIT) {
				fprintf(stderr,
					"[send] receiver never armed for Ctrl-C\n");
				nfail++;
				goto out;
			}
			cpu_relax();
		}

		sh->t_ctrlc_send = rdtsc();
		if (write(master, "\003", 1) != 1) {
			perror("write pty master");
			nfail++;
		}
	}

	/*
	 * Doorbell phase: wait for the receiver to arm, then send it a
	 * signal.  complete_signal() posts a UINTR on uintr_signal_uvec
	 * in addition to queueing the signal.
	 */
	if (!sh->sig_skip) {
		unsigned long long spin = 0;

		while (!__atomic_load_n(&sh->wait_sig, __ATOMIC_ACQUIRE)) {
			if (++spin > SPIN_LIMIT) {
				fprintf(stderr,
					"[send] receiver never armed for doorbell\n");
				nfail++;
				goto out;
			}
			cpu_relax();
		}

		sh->t_sig_send = rdtsc();
		if (kill(child, DOORBELL_SIG) < 0) {
			perror("kill");
			nfail++;
		}
	}

out:
	return nfail ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Error-path tests (run in the parent before forking the sender)	*/
/* ------------------------------------------------------------------ */

static int expect_ioctl_errno(int fd, struct unix_uintr_bind *b,
			      int want, const char *what)
{
	errno = 0;
	if (ioctl(fd, SIOCUNIXUINTR, b) == 0) {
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

static int run_error_tests(int fd)
{
	int rc = 0;

	/* init (pid 1) is not a UINTR receiver. */
	struct unix_uintr_bind b1 = { .pid = 1, .uvec = UVEC_UDS };
	rc |= expect_ioctl_errno(fd, &b1, EINVAL, "bind non-receiver pid");

	/* Non-existent pid. */
	struct unix_uintr_bind b2 = { .pid = 0x7fff0000, .uvec = UVEC_UDS };
	rc |= expect_ioctl_errno(fd, &b2, ESRCH, "bind bogus pid");

	/* Vector out of range (>= 64). */
	struct unix_uintr_bind b3 = { .pid = getpid(), .uvec = 64 };
	rc |= expect_ioctl_errno(fd, &b3, EINVAL, "bind uvec out of range");

	/*
	 * Vector not registered: the parent task is not a UINTR receiver
	 * at all, so no vector can be bound to it.
	 */
	struct unix_uintr_bind b4 = { .pid = getpid(), .uvec = 63 };
	rc |= expect_ioctl_errno(fd, &b4, EINVAL, "bind unregistered uvec");

	/* Unbind on a socket with nothing bound.  Expect 0. */
	struct unix_uintr_bind b5 = { .pid = 0, .uvec = 0 };
	errno = 0;
	if (ioctl(fd, SIOCUNIXUINTR, &b5) < 0) {
		fprintf(stderr, "[err] unbind failed: %s\n", strerror(errno));
		rc = 1;
	} else {
		printf("[err] unbind (no prior bind) -> 0  OK\n");
	}

	return rc;
}

/* ------------------------------------------------------------------ */
/* main								*/
/* ------------------------------------------------------------------ */

int main(void)
{
	int sv[2];
	pid_t pid;
	int status, rc = 0;
	int master = -1;
	char *slave_name = NULL;
	int isig_mode, restore_isig = 0;
	int sig_mode, sig_uvec, restore_sig = 0;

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
	 * Ctrl-C UINTR requires kernel.uintr_isig_mode = 1.  Try to set
	 * it (needs root); if we cannot, run the UDS phases only.
	 */
	isig_mode = read_sysctl("uintr_isig_mode");
	if (isig_mode < 0) {
		printf("[INFO] no uintr_isig_mode sysctl, skip Ctrl-C phase\n");
		sh->ctrlc_skip = 1;
	} else if (isig_mode != 1) {
		if (write_sysctl("uintr_isig_mode", 1) == 0) {
			restore_isig = 1;
			printf("[INFO] set kernel.uintr_isig_mode=1 (will restore)\n");
		} else {
			printf("[INFO] isig_mode=%d, cannot set 1 (%s), "
			       "skip Ctrl-C phase\n",
			       isig_mode, strerror(errno));
			sh->ctrlc_skip = 1;
		}
	}

	/*
	 * Any-signal doorbell requires kernel.uintr_signal_mode = 1 and
	 * uintr_signal_uvec = UVEC_SIG.  Same root/skip policy.
	 */
	sig_mode = read_sysctl("uintr_signal_mode");
	sig_uvec = read_sysctl("uintr_signal_uvec");
	if (sig_mode < 0 || sig_uvec < 0) {
		printf("[INFO] no uintr_signal sysctls, skip doorbell phase\n");
		sh->sig_skip = 1;
	} else if (sig_mode != 1 || sig_uvec != UVEC_SIG) {
		if (write_sysctl("uintr_signal_mode", 1) == 0 &&
		    write_sysctl("uintr_signal_uvec", UVEC_SIG) == 0) {
			restore_sig = 1;
			printf("[INFO] set uintr_signal_mode=1 uvec=%d (will restore)\n",
			       UVEC_SIG);
		} else {
			printf("[INFO] cannot set uintr_signal sysctls (%s), "
			       "skip doorbell phase\n", strerror(errno));
			sh->sig_skip = 1;
		}
	}

	/* pty for the simulated Ctrl-C (master written by parent). */
	if (!sh->ctrlc_skip) {
		master = posix_openpt(O_RDWR | O_NOCTTY);
		if (master < 0 || grantpt(master) || unlockpt(master)) {
			perror("posix_openpt/grantpt/unlockpt");
			sh->ctrlc_skip = 1;
			if (master >= 0) {
				close(master);
				master = -1;
			}
		} else {
			slave_name = ptsname(master);
		}
	}

	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) {
		perror("socketpair");
		return 1;
	}

	/* Error-path tests on the socket before any receiver binds. */
	rc |= run_error_tests(sv[0]);

	/* Flush stdio before fork so the child doesn't re-print the buffer. */
	fflush(NULL);

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}

	if (pid == 0) {
		/* child: receiver uses sv[1] */
		close(sv[0]);
		if (master >= 0)
			close(master);
		int crc = run_receiver(sv[1], slave_name);
		fflush(NULL);	/* _exit() skips stdio flush */
		_exit(crc);
	}

	/* parent: sender uses sv[0] */
	close(sv[1]);
	rc |= run_sender(sv[0], master, pid);

	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "[main] receiver failed (status=%d)\n", status);
		rc = 1;
	}

	if (restore_sig) {
		write_sysctl("uintr_signal_mode", sig_mode);
		write_sysctl("uintr_signal_uvec", sig_uvec);
	}
	if (restore_isig)
		write_sysctl("uintr_isig_mode", isig_mode);

	if (master >= 0)
		close(master);
	close(sv[0]);
	munmap(sh, sizeof(*sh));

	printf(rc ? "[FAIL]\n" : "[PASS]\n");
	return rc;
}
