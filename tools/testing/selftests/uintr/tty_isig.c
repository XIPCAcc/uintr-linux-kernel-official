// SPDX-License-Identifier: GPL-2.0-only
/*
 * tty_isig.c - Test that Ctrl-C delivers a UINTR instead of SIGINT when
 *              kernel.uintr_isig_mode is set.
 *
 * The kernel delivers tty-generated signals (^C/^\/^Z) to the foreground
 * process group using exactly one mechanism, selected by the sysctl
 * kernel.uintr_isig_mode:
 *
 *   0 - SIGINT only (traditional behaviour, default)
 *   1 - user interrupt only, no signal
 *
 * This test registers a UINTR handler and vector, enables UIF, then spins in
 * user space waiting for Ctrl-C. It checks that the mechanism selected by the
 * sysctl is the one that actually fired, and that the other one did not.
 *
 * Prerequisites:
 *   - UINTR-capable CPU and kernel (CONFIG_X86_USER_INTERRUPTS=y)
 *
 * Run in the foreground of a terminal and press Ctrl-C.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "uintr_common.h"

static volatile sig_atomic_t sigint_received;
static volatile int uintr_received;
static int nerrs;

static void sigint_handler(int sig)
{
	sigint_received = 1;
}

static void __attribute__((interrupt)) uintr_handler(struct __uintr_frame *ui_frame,
						     unsigned long long vector)
{
	uintr_received = 1;
	_stui();
}

static int read_isig_mode(void)
{
	char buf[16];
	int fd, n, mode = -1;

	fd = open("/proc/sys/kernel/uintr_isig_mode", O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	if (n > 0) {
		buf[n] = '\0';
		mode = atoi(buf);
	}
	close(fd);
	return mode;
}

static int setup_uintr(void)
{
	int uvec_fd;

	if (uintr_register_handler(uintr_handler, 0)) {
		printf("[SKIP]\t%s:%d\n", __func__, __LINE__);
		return -1;
	}

	uvec_fd = uintr_vector_fd(0, 0);
	if (uvec_fd < 0) {
		uintr_unregister_handler(0);
		printf("[SKIP]\t%s:%d\n", __func__, __LINE__);
		return -1;
	}

	return uvec_fd;
}

static int setup_sigint(void)
{
	struct sigaction sa;

	sigemptyset(&sa.sa_mask);
	sa.sa_handler = sigint_handler;
	sa.sa_flags = 0;

	return sigaction(SIGINT, &sa, NULL);
}

int main(void)
{
	int uvec_fd, mode;
	int wait_for = 1000000;

	if (!uintr_supported())
		return EXIT_SUCCESS;

	mode = read_isig_mode();
	if (mode < 0) {
		printf("[SKIP]\t/proc/sys/kernel/uintr_isig_mode not available\n");
		return EXIT_SUCCESS;
	}
	printf("[INFO]\tCtrl-C delivery mode: %s\n",
	       mode ? "UINTR only" : "signal only");

	printf("[INFO]\tRun in foreground and press Ctrl-C\n");

	uvec_fd = setup_uintr();
	if (uvec_fd < 0)
		return EXIT_SUCCESS;

	if (setup_sigint()) {
		perror("sigaction");
		close(uvec_fd);
		uintr_unregister_handler(0);
		return EXIT_FAILURE;
	}

	_stui();
	printf("[INFO]\tUIF enabled. Waiting for Ctrl-C...\n");

	/*
	 * Spin in user space with UIF=1 so a kernel-posted UINTR is delivered
	 * immediately. In signal mode the SIGINT handler is what fires.
	 */
	while (wait_for-- && !sigint_received && !uintr_received)
		cpu_delay();

	printf("[RESULT]\tSIGINT=%d UINTR=%d (mode=%d)\n",
	       sigint_received, uintr_received, mode);

	if (mode == 1) {
		if (uintr_received && !sigint_received)
			printf("[OK]\tCtrl-C: UINTR delivered, no signal\n");
		else if (sigint_received)
			printf("[FAIL]\tCtrl-C: signal delivered in UINTR-only mode\n");
		else
			printf("[FAIL]\tCtrl-C: no UINTR delivered\n");
	} else {
		if (sigint_received && !uintr_received)
			printf("[OK]\tCtrl-C: signal delivered, no UINTR\n");
		else if (uintr_received)
			printf("[FAIL]\tCtrl-C: UINTR delivered in signal-only mode\n");
		else
			printf("[FAIL]\tCtrl-C: no SIGINT delivered\n");
	}
	nerrs += !!((mode == 1 && !uintr_received) ||
		    (mode == 0 && !sigint_received));

	close(uvec_fd);
	uintr_unregister_handler(0);

	return nerrs ? EXIT_FAILURE : EXIT_SUCCESS;
}
