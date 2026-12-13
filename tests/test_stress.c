/*
 * tests/test_stress.c
 * Minimal multi-threaded stress test for sbpipe:
 * - 4 Writers + 4 Readers running concurrently for 60 seconds (default).
 * - Uses 32-byte packets (<= 64B) to verify atomic write guarantee.
 * - Verifies zero corruption (magic + checksum), zero lost, and zero duplicate packets.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdatomic.h>
#include <pthread.h>

#define DEV_PATH    "/dev/sbpipe0"
#define NUM_WRITERS 4
#define NUM_READERS 4
#define PKT_SIZE    32          /* <= 64 bytes: exercises atomic write requirement */
#define MAGIC       0x53425050U /* "SBPP" */

/* 32-byte fixed packet structure */
struct __attribute__((packed)) packet {
	uint32_t magic;
	uint32_t writer_id;
	uint32_t seq;
	uint32_t payload[4]; /* 16 bytes */
	uint32_t checksum;
};

static atomic_bool stop_flag = false;
static atomic_uint_fast64_t total_sent = 0;
static atomic_uint_fast64_t total_recv = 0;
static atomic_uint_fast64_t sent_seq_sum = 0;
static atomic_uint_fast64_t recv_seq_sum = 0;
static atomic_uint_fast64_t err_count = 0;

/* Simple XOR checksum to detect byte interleaving or corruption */
static uint32_t calc_checksum(const struct packet *p)
{
	return p->magic ^ p->writer_id ^ p->seq ^
	       p->payload[0] ^ p->payload[1] ^ p->payload[2] ^ p->payload[3];
}

/* Writer thread: sends 32-byte atomic packets continuously until stop_flag is set */
static void *writer_fn(void *arg)
{
	uint32_t wid = (uint32_t)(uintptr_t)arg;
	int fd = open(DEV_PATH, O_WRONLY);
	struct packet pkt;
	uint32_t seq = 0;

	if (fd < 0) {
		perror("writer open");
		atomic_fetch_add(&err_count, 1);
		return NULL;
	}

	while (!atomic_load(&stop_flag)) {
		pkt.magic = MAGIC;
		pkt.writer_id = wid;
		pkt.seq = seq;
		for (int i = 0; i < 4; i++)
			pkt.payload[i] = (wid << 24) | (seq + i);
		pkt.checksum = calc_checksum(&pkt);

		/* 32B <= 64B: driver must write all 32 bytes atomically */
		ssize_t nw = write(fd, &pkt, PKT_SIZE);
		if (nw != PKT_SIZE) {
			if (nw < 0 && errno == EINTR)
				continue;
			fprintf(stderr, "[FAIL] Writer %u partial/failed write: %zd\n", wid, nw);
			atomic_fetch_add(&err_count, 1);
			break;
		}

		atomic_fetch_add(&total_sent, 1);
		atomic_fetch_add(&sent_seq_sum, seq);
		seq++;
	}

	close(fd);
	return NULL;
}

/* Reader thread: reads 32-byte packets and verifies integrity until EOF */
static void *reader_fn(void *arg)
{
	(void)arg;
	int fd = open(DEV_PATH, O_RDONLY);
	struct packet pkt;
	uint8_t *buf = (uint8_t *)&pkt;

	if (fd < 0) {
		perror("reader open");
		atomic_fetch_add(&err_count, 1);
		return NULL;
	}

	while (1) {
		/* Reassemble full 32-byte packet across potential partial reads */
		size_t off = 0;
		while (off < PKT_SIZE) {
			ssize_t nr = read(fd, buf + off, PKT_SIZE - off);
			if (nr == 0) {
				if (off != 0) {
					fprintf(stderr, "[FAIL] Truncated packet at EOF (%zuB)\n", off);
					atomic_fetch_add(&err_count, 1);
				}
				goto out; /* Clean EOF after all writers close */
			}
			if (nr < 0) {
				if (errno == EINTR)
					continue;
				atomic_fetch_add(&err_count, 1);
				goto out;
			}
			off += (size_t)nr;
		}

		/* Verify magic word, writer ID, and XOR checksum */
		if (pkt.magic != MAGIC || pkt.writer_id >= NUM_WRITERS ||
		    pkt.checksum != calc_checksum(&pkt)) {
			fprintf(stderr, "[CORRUPT] Bad packet: magic=0x%x wid=%u seq=%u\n",
				pkt.magic, pkt.writer_id, pkt.seq);
			atomic_fetch_add(&err_count, 1);
			continue;
		}

		atomic_fetch_add(&total_recv, 1);
		atomic_fetch_add(&recv_seq_sum, pkt.seq);
	}

out:
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int seconds = (argc > 1) ? atoi(argv[1]) : 60;
	pthread_t writers[NUM_WRITERS], readers[NUM_READERS];

	printf("=== Running sbpipe Stress Test (%dW / %dR, %ds) ===\n",
	       NUM_WRITERS, NUM_READERS, seconds);

	for (int i = 0; i < NUM_READERS; i++)
		pthread_create(&readers[i], NULL, reader_fn, NULL);
	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_create(&writers[i], NULL, writer_fn, (void *)(uintptr_t)i);

	/* Run for specified duration, abort early if corruption occurs */
	for (int s = 1; s <= seconds; s++) {
		sleep(1);
		if (atomic_load(&err_count) > 0)
			break;
		if (s % 10 == 0 || s == seconds)
			printf("  [%2d/%2ds] Packets verified: %lu\n",
			       s, seconds, (unsigned long)atomic_load(&total_recv));
	}

	/* Stop writers and close their fds -> wakes readers with EOF */
	atomic_store(&stop_flag, true);
	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_join(writers[i], NULL);
	for (int i = 0; i < NUM_READERS; i++)
		pthread_join(readers[i], NULL);

	uint64_t s_cnt = atomic_load(&total_sent);
	uint64_t r_cnt = atomic_load(&total_recv);
	uint64_t s_sum = atomic_load(&sent_seq_sum);
	uint64_t r_sum = atomic_load(&recv_seq_sum);
	uint64_t errs  = atomic_load(&err_count);

	printf("Summary: Sent=%lu | Recv=%lu | SeqSumMatch=%s | Errors=%lu\n",
	       (unsigned long)s_cnt, (unsigned long)r_cnt,
	       (s_sum == r_sum) ? "YES" : "NO", (unsigned long)errs);

	/* Fail if any packet was corrupted, lost, or duplicated */
	if (errs != 0 || s_cnt != r_cnt || s_sum != r_sum || s_cnt == 0) {
		fprintf(stderr, "=== STRESS TEST FAILED ===\n");
		return EXIT_FAILURE;
	}

	printf("=== PASS: STRESS TEST PASSED ===\n");
	return EXIT_SUCCESS;
}
