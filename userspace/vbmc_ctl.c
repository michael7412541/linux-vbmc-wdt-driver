// SPDX-License-Identifier: GPL-2.0
/*
 * vbmc_ctl.c - User-space diagnostic & fault-injection CLI for /dev/vbmc0
 *
 * Usage examples:
 *   sudo ./vbmc_ctl status
 *   sudo ./vbmc_ctl thresh 70000 85000
 *   sudo ./vbmc_ctl fault overtemp
 *   sudo ./vbmc_ctl fault clear
 *   sudo ./vbmc_ctl wait-irq 5000
 *   sudo ./vbmc_ctl wdt-timeout 10
 *   sudo ./vbmc_ctl wdt-ping
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "vbmc_ioctl.h"

#define DEFAULT_DEV_PATH "/dev/vbmc0"

static void print_irq_flags(__u32 irq)
{
	if (irq == 0) {
		printf("NONE");
		return;
	}
	if (irq & VBMC_EVT_TEMP_WARN)
		printf("TEMP_WARN ");
	if (irq & VBMC_EVT_TEMP_CRIT)
		printf("TEMP_CRIT ");
	if (irq & VBMC_EVT_FAN_FAULT)
		printf("FAN_FAULT ");
	if (irq & VBMC_EVT_VOLT_DROOP)
		printf("VOLT_DROOP ");
	if (irq & VBMC_EVT_WDT_BARK)
		printf("WDT_BARK ");
	if (irq & VBMC_EVT_WDT_BITE)
		printf("WDT_BITE ");
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s <command> [args]\n\n"
		"Commands:\n"
		"  status                     Read live BMC sensor telemetry & IRQ state\n"
		"  thresh <warn_mC> <crit_mC> Configure thermal thresholds (millidegrees C)\n"
		"  fault <type>               Inject hardware fault: overtemp|fan|uvlo|clear\n"
		"  clear-irq                  Clear latched W1C hardware IRQ status bits\n"
		"  wait-irq [timeout_ms]      Sleep via poll() until hardware IRQ fires\n"
		"  wdt-timeout <sec>          Enable WDT with timeout in seconds (0=disable)\n"
		"  wdt-ping                   Send watchdog keepalive reload key\n",
		prog);
}

int main(int argc, char **argv)
{
	int fd;
	int ret = 0;

	if (argc < 2) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	fd = open(DEFAULT_DEV_PATH, O_RDWR);
	if (fd < 0) {
		perror("Failed to open " DEFAULT_DEV_PATH);
		return EXIT_FAILURE;
	}

	if (strcmp(argv[1], "status") == 0) {
		struct vbmc_telemetry t;
		struct vbmc_thresholds th;

		if (ioctl(fd, VBMC_IOC_GET_TELEMETRY, &t) < 0 ||
		    ioctl(fd, VBMC_IOC_GET_THRESH, &th) < 0) {
			perror("ioctl(GET_TELEMETRY/GET_THRESH)");
			close(fd);
			return EXIT_FAILURE;
		}

		printf("=== Virtual BMC Guardian Telemetry ===\n");
		printf("Temperature   : %d.%03d C (Warn: %d.%01d C, Crit: %d.%01d C)\n",
		       t.temp_mc / 1000, abs(t.temp_mc % 1000),
		       th.temp_warn_mc / 1000, abs(th.temp_warn_mc % 1000) / 100,
		       th.temp_crit_mc / 1000, abs(th.temp_crit_mc % 1000) / 100);
		printf("Fan Speed     : %u RPM %s\n", t.fan_rpm,
		       t.fan_boost_active ? "[EMERGENCY 100% BOOST]" : "[Normal]");
		printf("12V Power Rail: %u.%03u V\n",
		       t.volt_12v_mv / 1000, t.volt_12v_mv % 1000);
		printf("WDT Timeleft  : %u s (Bite resets: %u)\n",
		       t.wdt_timeleft_s, t.wdt_boot_status);
		printf("Latched IRQs  : 0x%02x (", t.irq_status);
		print_irq_flags(t.irq_status);
		printf(")\n");

	} else if (strcmp(argv[1], "thresh") == 0 && argc == 4) {
		struct vbmc_thresholds th;

		th.temp_warn_mc = (__s32)strtol(argv[2], NULL, 10);
		th.temp_crit_mc = (__s32)strtol(argv[3], NULL, 10);

		if (ioctl(fd, VBMC_IOC_SET_THRESH, &th) < 0) {
			perror("ioctl(VBMC_IOC_SET_THRESH)");
			ret = EXIT_FAILURE;
		} else {
			printf("Updated thresholds: warn=%d mC, crit=%d mC\n",
			       th.temp_warn_mc, th.temp_crit_mc);
		}

	} else if (strcmp(argv[1], "fault") == 0 && argc == 3) {
		__u32 mask = 0;

		if (strcmp(argv[2], "overtemp") == 0) {
			mask = VBMC_FAULT_OVERTEMP;
		} else if (strcmp(argv[2], "fan") == 0) {
			mask = VBMC_FAULT_FAN_STALL;
		} else if (strcmp(argv[2], "uvlo") == 0) {
			mask = VBMC_FAULT_UVLO_12V;
		} else if (strcmp(argv[2], "clear") == 0) {
			mask = VBMC_FAULT_NONE;
		} else {
			fprintf(stderr, "Unknown fault type: %s\n", argv[2]);
			close(fd);
			return EXIT_FAILURE;
		}

		if (ioctl(fd, VBMC_IOC_INJECT_FAULT, &mask) < 0) {
			perror("ioctl(VBMC_IOC_INJECT_FAULT)");
			ret = EXIT_FAILURE;
		} else {
			printf("Fault injection mask set to 0x%02x\n", mask);
		}

	} else if (strcmp(argv[1], "clear-irq") == 0) {
		__u32 clr = 0xFFU;

		if (ioctl(fd, VBMC_IOC_CLEAR_EVENTS, &clr) < 0) {
			perror("ioctl(VBMC_IOC_CLEAR_EVENTS)");
			ret = EXIT_FAILURE;
		} else {
			printf("Cleared all latched hardware IRQ status bits (W1C)\n");
		}

	} else if (strcmp(argv[1], "wait-irq") == 0) {
		int timeout_ms = (argc >= 3) ? (int)strtol(argv[2], NULL, 10) : 5000;
		struct pollfd pfd = {
			.fd     = fd,
			.events = POLLIN | POLLPRI,
		};

		printf("Waiting up to %d ms for hardware interrupt via poll()...\n",
		       timeout_ms);
		int rc = poll(&pfd, 1, timeout_ms);

		if (rc < 0) {
			perror("poll");
			ret = EXIT_FAILURE;
		} else if (rc == 0) {
			printf("Timeout: no hardware interrupt asserted.\n");
			ret = 2;
		} else {
			struct vbmc_telemetry t;

			if (ioctl(fd, VBMC_IOC_GET_TELEMETRY, &t) == 0) {
				printf("IRQ Woke poll()! revents=0x%x, irq_status=0x%02x (",
				       pfd.revents, t.irq_status);
				print_irq_flags(t.irq_status);
				printf(")\n");
			}
		}

	} else if (strcmp(argv[1], "wdt-timeout") == 0 && argc == 3) {
		__u32 sec = (__u32)strtoul(argv[2], NULL, 10);

		if (ioctl(fd, VBMC_IOC_WDT_SET_TIMEOUT, &sec) < 0) {
			perror("ioctl(VBMC_IOC_WDT_SET_TIMEOUT)");
			ret = EXIT_FAILURE;
		} else {
			printf("Watchdog timeout configured to %u s\n", sec);
		}

	} else if (strcmp(argv[1], "wdt-ping") == 0) {
		if (ioctl(fd, VBMC_IOC_WDT_PING) < 0) {
			perror("ioctl(VBMC_IOC_WDT_PING)");
			ret = EXIT_FAILURE;
		} else {
			printf("Watchdog counter reloaded successfully.\n");
		}

	} else {
		usage(argv[0]);
		ret = EXIT_FAILURE;
	}

	close(fd);
	return ret;
}
