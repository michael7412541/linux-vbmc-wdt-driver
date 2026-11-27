/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * vbmc_ioctl.h - User-space API (UAPI) definitions for Virtual BMC Guardian Driver
 *
 * Shared between the Linux kernel module (vbmc_guardian.ko) and user-space
 * tools (vbmc_ctl, vbmc_daemon).
 */

#ifndef _UAPI_VBMC_IOCTL_H_
#define _UAPI_VBMC_IOCTL_H_

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <linux/ioctl.h>
#include <linux/types.h>
#endif

#define VBMC_IOC_MAGIC		'B'

/* Interrupt / Event status flags (shared with IRQ_STATUS_REG) */
#define VBMC_EVT_TEMP_WARN	(1U << 0) /* Temp exceeded warning threshold */
#define VBMC_EVT_TEMP_CRIT	(1U << 1) /* Temp exceeded critical threshold */
#define VBMC_EVT_FAN_FAULT	(1U << 2) /* Fan stall / tach drop detected */
#define VBMC_EVT_VOLT_DROOP	(1U << 3) /* 12V rail undervoltage detected */
#define VBMC_EVT_WDT_BARK	(1U << 4) /* Watchdog pre-timeout warning (bark) */
#define VBMC_EVT_WDT_BITE	(1U << 5) /* Watchdog timeout expired (bite) */

/* Fault injection bitmask for testing */
#define VBMC_FAULT_NONE		0x00U
#define VBMC_FAULT_OVERTEMP	(1U << 0) /* Force thermal spike above critical */
#define VBMC_FAULT_FAN_STALL	(1U << 1) /* Force fan RPM drop to 0 */
#define VBMC_FAULT_UVLO_12V	(1U << 2) /* Force 12V rail droop to 10.2V */

/**
 * struct vbmc_telemetry - Snapshot of simulated BMC hardware sensors & state
 * @temp_mc:         Board temperature in millidegrees Celsius (e.g., 42500 = 42.5 C)
 * @fan_rpm:         Cooling fan speed in RPM
 * @volt_12v_mv:     Main 12V power rail in millivolts (e.g., 12050 = 12.05 V)
 * @wdt_timeleft_s:  Remaining watchdog countdown in seconds
 * @irq_status:      Latched interrupt event flags (VBMC_EVT_*)
 * @wdt_boot_status: Number of watchdog bite resets observed since driver load
 * @fan_boost_active:1 if emergency full-speed fan boost is engaged, 0 otherwise
 * @reserved:        Padding for 64-bit alignment
 */
struct vbmc_telemetry {
	__s32 temp_mc;
	__u32 fan_rpm;
	__u32 volt_12v_mv;
	__u32 wdt_timeleft_s;
	__u32 irq_status;
	__u32 wdt_boot_status;
	__u8  fan_boost_active;
	__u8  reserved[3];
};

/**
 * struct vbmc_thresholds - Configurable thermal protection thresholds
 * @temp_warn_mc: Warning threshold in millidegrees Celsius
 * @temp_crit_mc: Critical threshold in millidegrees Celsius
 */
struct vbmc_thresholds {
	__s32 temp_warn_mc;
	__s32 temp_crit_mc;
};

/* IOCTL commands */
#define VBMC_IOC_GET_TELEMETRY	_IOR(VBMC_IOC_MAGIC, 0x01, struct vbmc_telemetry)
#define VBMC_IOC_GET_THRESH	_IOR(VBMC_IOC_MAGIC, 0x02, struct vbmc_thresholds)
#define VBMC_IOC_SET_THRESH	_IOW(VBMC_IOC_MAGIC, 0x03, struct vbmc_thresholds)
#define VBMC_IOC_INJECT_FAULT	_IOW(VBMC_IOC_MAGIC, 0x04, __u32)
#define VBMC_IOC_CLEAR_EVENTS	_IOW(VBMC_IOC_MAGIC, 0x05, __u32)
#define VBMC_IOC_WDT_PING	_IO(VBMC_IOC_MAGIC,  0x06)
#define VBMC_IOC_WDT_SET_TIMEOUT _IOW(VBMC_IOC_MAGIC, 0x07, __u32)

#endif /* _UAPI_VBMC_IOCTL_H_ */
