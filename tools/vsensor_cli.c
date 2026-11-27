// SPDX-License-Identifier: GPL-2.0
/*
 * vsensor_cli - user-space tool for /dev/vsensorN.
 *
 *   vsensor_cli [-d /dev/vsensorN] CMD [ARG]   (default /dev/vsensor0)
 *
 *   vsensor_cli read  [N]   blocking read of N samples (default 10)
 *   vsensor_cli poll  [N]   O_NONBLOCK + poll(2) with a 1 s timeout
 *   vsensor_cli period MS   set the sampling period
 *   vsensor_cli stats       print driver counters
 *   vsensor_cli flush       drop everything in the FIFO
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vsensor_ioctl.h"

#define DEFAULT_DEV "/dev/" VSENSOR_DEV_PREFIX "0"

static void print_sample(const struct vsensor_sample *s, __u32 *expected)
{
	int mc = s->value_mc;

	printf("seq=%-6u t=%llu.%09llu  %s%d.%03d C",
	       s->seq,
	       (unsigned long long)(s->timestamp_ns / 1000000000ULL),
	       (unsigned long long)(s->timestamp_ns % 1000000000ULL),
	       mc < 0 ? "-" : "", abs(mc) / 1000, abs(mc) % 1000);
	if (*expected && s->seq != *expected)
		printf("   <-- gap: %u sample(s) dropped", s->seq - *expected);
	putchar('\n');
	*expected = s->seq + 1;
}

static int cmd_read(int fd, int n)
{
	struct vsensor_sample s[8];
	__u32 expected = 0;
	int got = 0;

	while (got < n) {
		ssize_t r = read(fd, s, sizeof(s));

		if (r < 0) {
			perror("read");
			return 1;
		}
		for (size_t i = 0; i < r / sizeof(s[0]) && got < n; i++, got++)
			print_sample(&s[i], &expected);
	}
	return 0;
}

static int cmd_poll(int fd, int n)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	struct vsensor_sample s;
	__u32 expected = 0;
	int got = 0;

	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

	while (got < n) {
		int pr = poll(&pfd, 1, 1000);

		if (pr < 0) {
			perror("poll");
			return 1;
		}
		if (pr == 0) {
			fprintf(stderr, "poll: timed out after 1 s\n");
			return 1;
		}
		/* Drain everything that's ready, one sample at a time. */
		for (;;) {
			ssize_t r = read(fd, &s, sizeof(s));

			if (r < 0 && errno == EAGAIN)
				break;
			if (r < 0) {
				perror("read");
				return 1;
			}
			print_sample(&s, &expected);
			if (++got == n)
				break;
		}
	}
	return 0;
}

static int cmd_stats(int fd)
{
	struct vsensor_stats st;

	if (ioctl(fd, VSENSOR_IOC_GET_STATS, &st) < 0) {
		perror("ioctl GET_STATS");
		return 1;
	}
	printf("period_ms  : %u\n", st.period_ms);
	printf("produced   : %llu\n", (unsigned long long)st.produced);
	printf("consumed   : %llu\n", (unsigned long long)st.consumed);
	printf("overruns   : %llu\n", (unsigned long long)st.overruns);
	printf("i2c_errors : %llu\n", (unsigned long long)st.i2c_errors);
	printf("fifo_level : %u\n", st.fifo_level);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-d DEV] read [N] | poll [N] | period MS | stats | flush\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *dev = DEFAULT_DEV;
	int fd, ret = 0;

	if (argc > 2 && !strcmp(argv[1], "-d")) {
		dev = argv[2];
		argv += 2;
		argc -= 2;
	}
	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	fd = open(dev, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s (is the driver bound?)\n", dev,
			strerror(errno));
		return 1;
	}

	if (!strcmp(argv[1], "read")) {
		ret = cmd_read(fd, argc > 2 ? atoi(argv[2]) : 10);
	} else if (!strcmp(argv[1], "poll")) {
		ret = cmd_poll(fd, argc > 2 ? atoi(argv[2]) : 10);
	} else if (!strcmp(argv[1], "period") && argc > 2) {
		__u32 ms = (__u32)strtoul(argv[2], NULL, 10);

		if (ioctl(fd, VSENSOR_IOC_SET_PERIOD, &ms) < 0) {
			perror("ioctl SET_PERIOD");
			ret = 1;
		}
	} else if (!strcmp(argv[1], "stats")) {
		ret = cmd_stats(fd);
	} else if (!strcmp(argv[1], "flush")) {
		if (ioctl(fd, VSENSOR_IOC_FLUSH) < 0) {
			perror("ioctl FLUSH");
			ret = 1;
		}
	} else {
		usage(argv[0]);
		ret = 2;
	}

	close(fd);
	return ret;
}
