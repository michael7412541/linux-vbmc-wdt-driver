// SPDX-License-Identifier: GPL-2.0
/*
 * vbmc_daemon.c - Event-driven User-space BMC Health Monitor & Watchdog Daemon
 *
 * Demonstrates real-world embedded Linux firmware daemon architecture:
 *   1. Uses poll() on /dev/vbmc0 with a keepalive timeout — zero CPU busy-wait,
 *      instantaneous wakeup (<1 ms) when the kernel driver latches an IRQ event.
 *   2. Periodically kicks the hardware watchdog (VBMC_IOC_WDT_PING) only after
 *      verifying daemon health loop responsiveness.
 *   3. Acknowledges latched hardware interrupts via Write-1-to-Clear (W1C) IOCTL.
 *   4. Handles SIGINT/SIGTERM gracefully, disabling the watchdog cleanly on exit.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "vbmc_ioctl.h"

#define DEV_PATH		"/dev/vbmc0"
#define WDT_TIMEOUT_SEC		12U
#define PING_INTERVAL_MS	4000

static volatile sig_atomic_t keep_running = 1;

static void sig_handler(int signo)
{
	(void)signo;
	keep_running = 0;
}

static void log_timestamp(void)
{
	struct timespec ts;
	struct tm tm_now;

	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm_now);
	printf("[%02d:%02d:%02d.%03ld] ",
	       tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
	       ts.tv_nsec / 1000000L);
}

int main(void)
{
	struct sigaction sa;
	int fd;
	__u32 wdt_sec = WDT_TIMEOUT_SEC;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	fd = open(DEV_PATH, O_RDWR);
	if (fd < 0) {
		perror("vbmc_daemon: open " DEV_PATH);
		return EXIT_FAILURE;
	}

	if (ioctl(fd, VBMC_IOC_WDT_SET_TIMEOUT, &wdt_sec) < 0) {
		perror("vbmc_daemon: enable WDT");
		close(fd);
		return EXIT_FAILURE;
	}

	log_timestamp();
	printf("vbmc_daemon started (WDT=%us, poll interval=%dms)\n",
	       wdt_sec, PING_INTERVAL_MS);

	while (keep_running) {
		struct pollfd pfd = {
			.fd     = fd,
			.events = POLLIN | POLLPRI,
		};
		int rc = poll(&pfd, 1, PING_INTERVAL_MS);

		if (rc < 0) {
			if (errno == EINTR)
				continue;
			perror("vbmc_daemon: poll");
			break;
		}

		if (rc > 0 && (pfd.revents & (POLLIN | POLLPRI))) {
			struct vbmc_telemetry t;

			if (ioctl(fd, VBMC_IOC_GET_TELEMETRY, &t) == 0 &&
			    t.irq_status != 0) {
				__u32 ack = t.irq_status;

				log_timestamp();
				printf("ALERT IRQ=0x%02x | Temp=%d.%02dC | Fan=%u RPM (Boost=%u) | 12V=%umV\n",
				       t.irq_status,
				       t.temp_mc / 1000, abs(t.temp_mc % 1000) / 10,
				       t.fan_rpm, t.fan_boost_active, t.volt_12v_mv);

				/* Acknowledge handled IRQ bits via W1C */
				ioctl(fd, VBMC_IOC_CLEAR_EVENTS, &ack);
			}
		}

		/* Periodic watchdog keepalive kick */
		if (ioctl(fd, VBMC_IOC_WDT_PING) < 0)
			perror("vbmc_daemon: WDT ping failed");
	}

	/* Graceful shutdown: disarm watchdog so system doesn't falsely bite */
	wdt_sec = 0;
	ioctl(fd, VBMC_IOC_WDT_SET_TIMEOUT, &wdt_sec);
	log_timestamp();
	printf("vbmc_daemon stopped cleanly (WDT disarmed).\n");

	close(fd);
	return EXIT_SUCCESS;
}
