/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vbmc_regs.h - Simulated Hardware MMIO Register Map for Virtual BMC Controller
 *
 * Models a realistic memory-mapped SoC/BMC hardware monitoring & watchdog block
 * with control bits, status flags, Write-1-to-Clear (W1C) interrupt registers,
 * magic unlock keys, and sensor data registers.
 */

#ifndef _VBMC_REGS_H_
#define _VBMC_REGS_H_

#include <linux/bits.h>
#include <linux/types.h>

/* Total simulated MMIO register aperture size (64 bytes = 16 x 32-bit regs) */
#define VBMC_REG_SPACE_SIZE	0x40

/* Register offsets (32-bit aligned) */
#define VBMC_REG_CHIP_ID	0x00 /* RO: Silicon ID (0x56424D43 = "VBMC") */
#define VBMC_REG_CTRL		0x04 /* RW: Global enable, WDT enable, Fan mode */
#define VBMC_REG_STATUS		0x08 /* RO: Live hardware status bits */
#define VBMC_REG_IRQ_MASK	0x0C /* RW: 1 = Enable IRQ bit, 0 = Masked */
#define VBMC_REG_IRQ_STATUS	0x10 /* W1C: Latched interrupt pending flags */
#define VBMC_REG_WDT_LOAD	0x14 /* RW: Watchdog reload timeout (seconds) */
#define VBMC_REG_WDT_COUNT	0x18 /* RO: Current watchdog countdown value */
#define VBMC_REG_WDT_KEY	0x1C /* WO: Magic key register for ping/unlock */
#define VBMC_REG_TEMP_DATA	0x20 /* RO: Signed temperature (millidegrees C) */
#define VBMC_REG_TEMP_WARN	0x24 /* RW: Thermal warning threshold (mC) */
#define VBMC_REG_TEMP_CRIT	0x28 /* RW: Thermal critical threshold (mC) */
#define VBMC_REG_FAN_RPM	0x2C /* RO: Fan tachometer reading (RPM) */
#define VBMC_REG_VOLT_12V	0x30 /* RO: 12V rail ADC reading (mV) */
#define VBMC_REG_FAULT_INJ	0x34 /* RW: Hardware simulation fault injection */
#define VBMC_REG_BITE_CNT	0x38 /* RO: Watchdog bite reset counter */

/* Chip ID constant */
#define VBMC_CHIP_ID_VAL	0x56424D43U

/* VBMC_REG_CTRL bit definitions */
#define VBMC_CTRL_MON_EN	BIT(0) /* Enable sensor ADC monitoring engine */
#define VBMC_CTRL_WDT_EN	BIT(1) /* Enable hardware watchdog countdown */
#define VBMC_CTRL_FAN_BOOST	BIT(2) /* Force cooling fan to 100% emergency PWM */
#define VBMC_CTRL_IRQ_GLB_EN	BIT(3) /* Global interrupt output enable */

/* VBMC_REG_STATUS bit definitions */
#define VBMC_STAT_READY		BIT(0) /* Controller initialized and ready */
#define VBMC_STAT_WDT_RUNNING	BIT(1) /* Watchdog timer currently active */
#define VBMC_STAT_THERM_TRIP	BIT(2) /* Live thermal critical trip asserted */
#define VBMC_STAT_FAN_ALERT	BIT(3) /* Live fan fault asserted */

/* VBMC_REG_WDT_KEY magic values (models real SoC WDT unlock sequences) */
#define VBMC_WDT_KEY_RELOAD	0x76543210U /* Kick / reload watchdog counter */
#define VBMC_WDT_KEY_UNLOCK	0x5A5AA5A5U /* Unlock WDT_LOAD modification */

/* Default operating parameters */
#define VBMC_DEFAULT_TEMP_MC		38500  /* 38.5 C nominal server inlet/board */
#define VBMC_DEFAULT_WARN_MC		75000  /* 75.0 C thermal warning */
#define VBMC_DEFAULT_CRIT_MC		88000  /* 88.0 C thermal critical trip */
#define VBMC_DEFAULT_FAN_RPM		3200   /* Nominal steady-state fan speed */
#define VBMC_BOOST_FAN_RPM		7800   /* Emergency full-blast fan speed */
#define VBMC_DEFAULT_VOLT_12V_MV	12050  /* 12.05 V nominal */
#define VBMC_DEFAULT_WDT_TIMEOUT_S	15U    /* Default 15s watchdog timeout */
#define VBMC_MIN_WDT_TIMEOUT_S		2U
#define VBMC_MAX_WDT_TIMEOUT_S		300U
#define VBMC_WDT_BARK_MARGIN_S		3U     /* Trigger bark IRQ 3s before bite */

#endif /* _VBMC_REGS_H_ */
