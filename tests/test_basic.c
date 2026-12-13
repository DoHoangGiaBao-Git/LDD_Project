/*
 * tests/test_basic.c
 * Simple functional & edge-case test suite for sbpipe driver (TC01 - TC10).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <assert.h>
#include <sys/wait.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define CAP  4096

static void noop_handler(int sig)
{
	(void)sig;
}

/*
 * TC01: Basic FIFO order and full capacity (4096 bytes)
 * Verifies: Data comes out in exact FIFO order and buffer holds up to 4096 bytes.
 */
static void test_tc01_fifo_capacity(void)
{
	int fd_r = open(DEV0, O_RDONLY | O_NONBLOCK);
	int fd_w = open(DEV0, O_WRONLY | O_NONBLOCK);
	char wbuf[CAP], rbuf[CAP];

	assert(fd_r >= 0 && fd_w >= 0);
	for (int i = 0; i < CAP; i++)
		wbuf[i] = (char)(i & 0xFF);

	assert(write(fd_w, wbuf, CAP) == CAP);
	assert(read(fd_r, rbuf, CAP) == CAP);
	assert(memcmp(wbuf, rbuf, CAP) == 0);

	close(fd_w);
	close(fd_r);
	printf("[PASS] TC01: FIFO order & capacity (4096B)\n");
}

/*
 * TC02: Reject lseek() on pipe device
 * Verifies: Calling lseek() returns -1 and sets errno to ESPIPE.
 */
static void test_tc02_lseek_espipe(void)
{
	int fd = open(DEV0, O_RDWR);
	assert(fd >= 0);

	errno = 0;
	assert(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);

	close(fd);
	printf("[PASS] TC02: lseek() rejected with ESPIPE\n");
}

/*
 * TC03: Blocking read() when buffer is empty
 * Verifies: Reader sleeps on empty pipe and wakes up immediately when writer writes.
 */
static void test_tc03_blocking_read(void)
{
	int fd_r = open(DEV0, O_RDONLY);
	int fd_w = open(DEV0, O_WRONLY);
	char buf[16] = {0};

	assert(fd_r >= 0 && fd_w >= 0);

	if (fork() == 0) {
		close(fd_r);
		usleep(100000); /* Wait 100ms so parent blocks in read() */
		assert(write(fd_w, "HELLO", 5) == 5);
		close(fd_w);
		exit(0);
	}

	close(fd_w);
	assert(read(fd_r, buf, sizeof(buf)) == 5);
	assert(strcmp(buf, "HELLO") == 0);

	wait(NULL);
	close(fd_r);
	printf("[PASS] TC03: Blocking read() wakes on write()\n");
}

/*
 * TC04: Blocking write() when buffer is full
 * Verifies: Writer sleeps on full pipe (4096B) until reader drains space.
 */
static void test_tc04_blocking_write(void)
{
	int fd_r = open(DEV0, O_RDONLY);
	int fd_w = open(DEV0, O_WRONLY);
	char full[CAP] = {0};

	assert(fd_r >= 0 && fd_w >= 0);
	assert(write(fd_w, full, CAP) == CAP); /* Fill buffer completely */

	if (fork() == 0) {
		char tmp[100];
		close(fd_w);
		usleep(100000); /* Wait 100ms so parent blocks in write() */
		assert(read(fd_r, tmp, sizeof(tmp)) == 100);
		close(fd_r);
		exit(0);
	}

	/* Blocks until child reads 100 bytes */
	assert(write(fd_w, "AFTER_FREE", 10) == 10);

	wait(NULL);
	assert(read(fd_r, full, CAP) == (CAP - 100 + 10)); /* Drain leftover data */
	close(fd_w);
	close(fd_r);
	printf("[PASS] TC04: Blocking write() wakes on read()\n");
}

/*
 * TC05: EOF (return 0) when all writers close
 * Verifies: Blocked reader wakes up and read() returns 0 when last write fd closes.
 */
static void test_tc05_eof_on_close(void)
{
	int fd_r = open(DEV0, O_RDONLY);
	int fd_w = open(DEV0, O_WRONLY);
	char buf[16];

	assert(fd_r >= 0 && fd_w >= 0);

	if (fork() == 0) {
		close(fd_r);
		usleep(100000); /* Wait 100ms then close the only write fd */
		close(fd_w);
		exit(0);
	}

	close(fd_w); /* Parent must close its copy of write fd */
	assert(read(fd_r, buf, sizeof(buf)) == 0); /* Expect EOF */

	wait(NULL);
	close(fd_r);
	printf("[PASS] TC05: EOF (0) returned when all writers closed\n");
}

/*
 * TC06: Non-blocking I/O (O_NONBLOCK)
 * Verifies: read() on empty and write() on full immediately fail with EAGAIN.
 */
static void test_tc06_nonblock_eagain(void)
{
	int fd_r = open(DEV0, O_RDONLY | O_NONBLOCK);
	int fd_w = open(DEV0, O_WRONLY | O_NONBLOCK);
	char full[CAP] = {0};

	assert(fd_r >= 0 && fd_w >= 0);

	/* Empty read -> EAGAIN */
	errno = 0;
	assert(read(fd_r, full, 10) == -1 && errno == EAGAIN);

	/* Full write -> EAGAIN */
	assert(write(fd_w, full, CAP) == CAP);
	errno = 0;
	assert(write(fd_w, "X", 1) == -1 && errno == EAGAIN);

	assert(read(fd_r, full, CAP) == CAP); /* Drain */
	close(fd_w);
	close(fd_r);
	printf("[PASS] TC06: O_NONBLOCK returns EAGAIN on empty/full\n");
}

/*
 * TC07: Signal interruption (-ERESTARTSYS -> EINTR)
 * Verifies: Sleeping read() and write() return -1 with errno == EINTR on signal.
 */
static void test_tc07_signal_eintr(void)
{
	struct sigaction sa = { .sa_handler = noop_handler, .sa_flags = 0 };
	int fd_r = open(DEV0, O_RDONLY);
	int fd_w = open(DEV0, O_WRONLY);
	char full[CAP] = {0};
	pid_t parent = getpid();

	assert(sigaction(SIGUSR1, &sa, NULL) == 0);
	assert(fd_r >= 0 && fd_w >= 0);

	/* 1. Interrupt sleeping read() */
	if (fork() == 0) {
		usleep(100000);
		kill(parent, SIGUSR1);
		exit(0);
	}
	errno = 0;
	assert(read(fd_r, full, 10) == -1 && errno == EINTR);
	wait(NULL);

	/* 2. Interrupt sleeping write() */
	assert(write(fd_w, full, CAP) == CAP);
	if (fork() == 0) {
		usleep(100000);
		kill(parent, SIGUSR1);
		exit(0);
	}
	errno = 0;
	assert(write(fd_w, "X", 1) == -1 && errno == EINTR);
	wait(NULL);

	assert(read(fd_r, full, CAP) == CAP); /* Drain */
	close(fd_w);
	close(fd_r);
	printf("[PASS] TC07: Signal interruption returns EINTR\n");
}

/*
 * TC08: Invalid user-space pointer (-EFAULT)
 * Verifies: Bad pointers fail with EFAULT and do not corrupt existing pipe data.
 */
static void test_tc08_efault_safe(void)
{
	int fd_r = open(DEV0, O_RDONLY);
	int fd_w = open(DEV0, O_WRONLY);
	char buf[16] = {0};

	assert(fd_r >= 0 && fd_w >= 0);
	assert(write(fd_w, "INTACT", 6) == 6);

	/* Pass invalid user addresses */
	void *volatile bad_ptr = (void *)0x1;
	errno = 0;
	assert(write(fd_w, bad_ptr, 5) == -1 && errno == EFAULT);
	errno = 0;
	assert(read(fd_r, bad_ptr, 5) == -1 && errno == EFAULT);

	/* Existing data must still be readable and uncorrupted */
	assert(read(fd_r, buf, sizeof(buf)) == 6 && strcmp(buf, "INTACT") == 0);

	close(fd_w);
	close(fd_r);
	printf("[PASS] TC08: Invalid pointer returns EFAULT & preserves buffer\n");
}

/*
 * TC09: poll() event reporting (POLLIN, POLLOUT, POLLHUP)
 * Verifies: poll() reflects empty, partial, full, and writer-closed states accurately.
 */
static void test_tc09_poll_events(void)
{
	int fd_r = open(DEV0, O_RDONLY | O_NONBLOCK);
	int fd_w = open(DEV0, O_WRONLY | O_NONBLOCK);
	char full[CAP] = {0};
	struct pollfd pfds[2] = {
		{ .fd = fd_r, .events = POLLIN },
		{ .fd = fd_w, .events = POLLOUT }
	};

	assert(fd_r >= 0 && fd_w >= 0);

	/* Empty -> only POLLOUT */
	assert(poll(pfds, 2, 100) == 1);
	assert(!(pfds[0].revents & POLLIN) && (pfds[1].revents & POLLOUT));

	/* Partial data -> both POLLIN and POLLOUT */
	assert(write(fd_w, "DATA", 4) == 4);
	assert(poll(pfds, 2, 100) == 2);
	assert((pfds[0].revents & POLLIN) && (pfds[1].revents & POLLOUT));

	/* Full -> only POLLIN */
	assert(write(fd_w, full, CAP - 4) == CAP - 4);
	assert(poll(pfds, 2, 100) == 1);
	assert((pfds[0].revents & POLLIN) && !(pfds[1].revents & POLLOUT));

	/* Drain and close writer -> POLLHUP on reader */
	assert(read(fd_r, full, CAP) == CAP);
	close(fd_w);
	assert(poll(&pfds[0], 1, 100) == 1 && (pfds[0].revents & POLLHUP));

	close(fd_r);
	printf("[PASS] TC09: poll() events (POLLIN / POLLOUT / POLLHUP)\n");
}

/*
 * TC10: Device isolation (/dev/sbpipe0 vs /dev/sbpipe1)
 * Verifies: Two device nodes maintain completely independent buffers.
 */
static void test_tc10_device_isolation(void)
{
	int w0 = open(DEV0, O_WRONLY);
	int r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	int w1 = open(DEV1, O_WRONLY);
	int r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	char buf[16] = {0};

	assert(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0);
	assert(write(w0, "DEV0", 4) == 4);

	/* DEV1 must remain empty while DEV0 has data */
	errno = 0;
	assert(read(r1, buf, sizeof(buf)) == -1 && errno == EAGAIN);
	assert(read(r0, buf, sizeof(buf)) == 4 && strcmp(buf, "DEV0") == 0);

	close(w0);
	close(r0);
	close(w1);
	close(r1);
	printf("[PASS] TC10: Device isolation (sbpipe0 vs sbpipe1)\n");
}

int main(void)
{
	printf("=== Running sbpipe Basic Test Suite (TC01 - TC10) ===\n");
	test_tc01_fifo_capacity();
	test_tc02_lseek_espipe();
	test_tc03_blocking_read();
	test_tc04_blocking_write();
	test_tc05_eof_on_close();
	test_tc06_nonblock_eagain();
	test_tc07_signal_eintr();
	test_tc08_efault_safe();
	test_tc09_poll_events();
	test_tc10_device_isolation();
	printf("=== ALL 10 BASIC TESTS PASSED ===\n");
	return 0;
}
