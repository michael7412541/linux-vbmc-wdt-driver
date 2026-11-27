// SPDX-License-Identifier: GPL-2.0
/*
 * vbmc_guardian.c - Virtual BMC Hardware Monitor & Watchdog Linux Kernel Driver
 *
 * A comprehensive reference Linux kernel driver demonstrating core embedded/BMC
 * firmware engineering concepts without requiring physical board hardware:
 *   - Platform Device / Driver model & Device Tree (of_match_table) binding
 *   - Dual MMIO abstraction: real ioread32/iowrite32 or simulated register bank
 *   - Write-1-to-Clear (W1C) interrupt status & magic-key watchdog registers
 *   - Top-half periodic hardware simulation timer (atomic/softirq context)
 *   - Bottom-half Workqueue (process context) for autonomous thermal mitigation
 *   - Synchronization: spin_lock_irqsave (IRQ/timer safe) & mutex (user ioctl)
 *   - Character device (/dev/vbmc0 via miscdevice): read, unlocked_ioctl, poll
 *   - Asynchronous event notification via wait_queue_head_t (zero-polling wakeup)
 *   - Linux Watchdog Subsystem integration (/dev/watchdogX) when enabled
 *   - Sysfs telemetry/control attributes & Debugfs raw hex register dump
 */

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>
#include <linux/watchdog.h>
#include <linux/workqueue.h>

#include "vbmc_regs.h"
#include "vbmc_ioctl.h"

#define DRIVER_NAME	"vbmc_guardian"
#define SIM_TICK_MS	1000U

static bool auto_create_pdev = true;
module_param_named(virtual_device, auto_create_pdev, bool, 0444);
MODULE_PARM_DESC(virtual_device,
		 "Automatically instantiate virtual platform_device (default: true)");

static unsigned int initial_timeout = VBMC_DEFAULT_WDT_TIMEOUT_S;
module_param(initial_timeout, uint, 0444);
MODULE_PARM_DESC(initial_timeout,
		 "Initial watchdog timeout in seconds (default: 15)");

/**
 * struct vbmc_priv - Per-device driver private state
 * @dev:          Pointer to platform &pdev->dev
 * @mmio_base:    Mapped physical MMIO address (NULL when running in virtual sim mode)
 * @sim_regs:     Simulated 32-bit hardware register bank (16 registers)
 * @wdt_unlocked: True immediately after VBMC_WDT_KEY_UNLOCK is written
 * @reg_lock:     Spinlock protecting register bank across timer (softirq) & process ctx
 * @ioctl_lock:   Mutex serializing multi-step user-space configuration operations
 * @sim_timer:    Periodic kernel timer emulating ADC sampling & WDT countdown
 * @alert_work:   Bottom-half workqueue item for thermal mitigation & logging
 * @event_wq:     Wait queue waking poll()/select()/epoll() readers on new IRQ events
 * @miscdev:      Character device registration (/dev/vbmc0)
 * @dbg_dir:      Debugfs directory (/sys/kernel/debug/vbmc_guardian)
 * @wdd:          Standard Linux Watchdog core device
 */
struct vbmc_priv {
	struct device		*dev;
	void __iomem		*mmio_base;
	u32			sim_regs[VBMC_REG_SPACE_SIZE / sizeof(u32)];
	bool			wdt_unlocked;

	spinlock_t		reg_lock;
	struct mutex		ioctl_lock;

	struct timer_list	sim_timer;
	struct work_struct	alert_work;
	wait_queue_head_t	event_wq;

	struct miscdevice	miscdev;
	struct dentry		*dbg_dir;

#if IS_ENABLED(CONFIG_WATCHDOG_CORE)
	struct watchdog_device	wdd;
#endif
};

static struct platform_device *vbmc_sim_pdev;

/* --------------------------------------------------------------------------
 * Hardware Register Access Layer (Real MMIO + Virtual Register Bank Emulation)
 * -------------------------------------------------------------------------- */

static inline u32 vbmc_idx(u32 offset)
{
	return (offset & 0x3CU) >> 2;
}

/* Caller must hold priv->reg_lock */
static u32 vbmc_readl_locked(struct vbmc_priv *priv, u32 offset)
{
	if (priv->mmio_base)
		return ioread32(priv->mmio_base + offset);

	return priv->sim_regs[vbmc_idx(offset)];
}

/*
 * Caller must hold priv->reg_lock.
 * Emulates hardware register side effects:
 *   - VBMC_REG_IRQ_STATUS: Write-1-to-Clear (W1C) semantics
 *   - VBMC_REG_WDT_KEY:    Magic unlock / reload sequence
 *   - VBMC_REG_WDT_LOAD:   Requires prior unlock key in virtual hardware
 */
static void vbmc_writel_locked(struct vbmc_priv *priv, u32 offset, u32 val)
{
	if (priv->mmio_base) {
		iowrite32(val, priv->mmio_base + offset);
		return;
	}

	switch (offset) {
	case VBMC_REG_CHIP_ID:
	case VBMC_REG_STATUS:
	case VBMC_REG_WDT_COUNT:
	case VBMC_REG_TEMP_DATA:
	case VBMC_REG_FAN_RPM:
	case VBMC_REG_VOLT_12V:
	case VBMC_REG_BITE_CNT:
		/* Read-only hardware registers ignore CPU writes */
		break;

	case VBMC_REG_IRQ_STATUS:
		/* Hardware Write-1-to-Clear (W1C) behavior */
		priv->sim_regs[vbmc_idx(offset)] &= ~val;
		break;

	case VBMC_REG_WDT_KEY:
		if (val == VBMC_WDT_KEY_RELOAD) {
			u32 load = priv->sim_regs[vbmc_idx(VBMC_REG_WDT_LOAD)];

			priv->sim_regs[vbmc_idx(VBMC_REG_WDT_COUNT)] = load;
			priv->wdt_unlocked = false;
		} else if (val == VBMC_WDT_KEY_UNLOCK) {
			priv->wdt_unlocked = true;
		} else {
			priv->wdt_unlocked = false;
		}
		break;

	case VBMC_REG_WDT_LOAD:
		if (priv->wdt_unlocked) {
			u32 clamped = clamp_val(val, VBMC_MIN_WDT_TIMEOUT_S,
						VBMC_MAX_WDT_TIMEOUT_S);
			priv->sim_regs[vbmc_idx(VBMC_REG_WDT_LOAD)] = clamped;
			priv->sim_regs[vbmc_idx(VBMC_REG_WDT_COUNT)] = clamped;
			priv->wdt_unlocked = false;
		}
		break;

	default:
		priv->sim_regs[vbmc_idx(offset)] = val;
		break;
	}
}

static void vbmc_hw_init_defaults(struct vbmc_priv *priv, u32 wdt_timeout)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->reg_lock, flags);

	memset(priv->sim_regs, 0, sizeof(priv->sim_regs));
	priv->sim_regs[vbmc_idx(VBMC_REG_CHIP_ID)]   = VBMC_CHIP_ID_VAL;
	priv->sim_regs[vbmc_idx(VBMC_REG_CTRL)]      = VBMC_CTRL_MON_EN |
						       VBMC_CTRL_IRQ_GLB_EN;
	priv->sim_regs[vbmc_idx(VBMC_REG_STATUS)]    = VBMC_STAT_READY;
	priv->sim_regs[vbmc_idx(VBMC_REG_IRQ_MASK)]  = VBMC_EVT_TEMP_WARN |
						       VBMC_EVT_TEMP_CRIT |
						       VBMC_EVT_FAN_FAULT |
						       VBMC_EVT_VOLT_DROOP |
						       VBMC_EVT_WDT_BARK |
						       VBMC_EVT_WDT_BITE;
	priv->sim_regs[vbmc_idx(VBMC_REG_WDT_LOAD)]  = wdt_timeout;
	priv->sim_regs[vbmc_idx(VBMC_REG_WDT_COUNT)] = wdt_timeout;
	priv->sim_regs[vbmc_idx(VBMC_REG_TEMP_DATA)] = VBMC_DEFAULT_TEMP_MC;
	priv->sim_regs[vbmc_idx(VBMC_REG_TEMP_WARN)] = VBMC_DEFAULT_WARN_MC;
	priv->sim_regs[vbmc_idx(VBMC_REG_TEMP_CRIT)] = VBMC_DEFAULT_CRIT_MC;
	priv->sim_regs[vbmc_idx(VBMC_REG_FAN_RPM)]   = VBMC_DEFAULT_FAN_RPM;
	priv->sim_regs[vbmc_idx(VBMC_REG_VOLT_12V)]  = VBMC_DEFAULT_VOLT_12V_MV;

	spin_unlock_irqrestore(&priv->reg_lock, flags);
}

/* --------------------------------------------------------------------------
 * Top-Half (Timer / SoftIRQ) & Bottom-Half (Workqueue / Process Context)
 * -------------------------------------------------------------------------- */

/*
 * Bottom-half handler running in process context (system_wq).
 * Performs autonomous BMC thermal protection and structured event logging.
 */
static void vbmc_alert_work_fn(struct work_struct *work)
{
	struct vbmc_priv *priv = container_of(work, struct vbmc_priv, alert_work);
	unsigned long flags;
	u32 irq_pending, ctrl;
	s32 temp_mc;

	spin_lock_irqsave(&priv->reg_lock, flags);
	irq_pending = vbmc_readl_locked(priv, VBMC_REG_IRQ_STATUS);
	ctrl = vbmc_readl_locked(priv, VBMC_REG_CTRL);
	temp_mc = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_DATA);

	/* Autonomous Firmware Failsafe: engage emergency 100% fan boost on CRIT */
	if ((irq_pending & VBMC_EVT_TEMP_CRIT) && !(ctrl & VBMC_CTRL_FAN_BOOST)) {
		ctrl |= VBMC_CTRL_FAN_BOOST;
		vbmc_writel_locked(priv, VBMC_REG_CTRL, ctrl);
		spin_unlock_irqrestore(&priv->reg_lock, flags);

		dev_warn(priv->dev,
			 "THERMAL CRITICAL (%d.%03d C)! Engaging emergency 100%% fan boost\n",
			 temp_mc / 1000, abs(temp_mc % 1000));
		return;
	}
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	if (irq_pending & VBMC_EVT_WDT_BARK)
		dev_warn(priv->dev, "Watchdog BARK pre-timeout! System ping overdue\n");

	if (irq_pending & VBMC_EVT_WDT_BITE)
		dev_err(priv->dev, "Watchdog BITE expired! Simulated BMC reset counter incremented\n");

	if (irq_pending & VBMC_EVT_FAN_FAULT)
		dev_warn(priv->dev, "Cooling fan tachometer fault detected (0 RPM)\n");

	if (irq_pending & VBMC_EVT_VOLT_DROOP)
		dev_warn(priv->dev, "12V power rail UVLO droop detected\n");
}

/*
 * Top-half periodic hardware simulation callback (runs in atomic softirq context).
 * Updates simulated physical sensors, decrements WDT counter, latches IRQ bits,
 * wakes sleeping user-space poll() waiters, and schedules bottom-half work.
 */
static void vbmc_timer_cb(struct timer_list *t)
{
	struct vbmc_priv *priv = container_of(t, struct vbmc_priv, sim_timer);
	unsigned long flags;
	u32 ctrl, status, faults, mask, old_irq, new_events = 0;
	s32 temp, warn_th, crit_th, jitter;
	u32 fan_rpm, volt_mv;

	/* Small pseudo-random ADC noise (-250 mC .. +250 mC) */
	jitter = (s32)(get_random_u32() % 501U) - 250;

	spin_lock_irqsave(&priv->reg_lock, flags);

	ctrl    = vbmc_readl_locked(priv, VBMC_REG_CTRL);
	faults  = vbmc_readl_locked(priv, VBMC_REG_FAULT_INJ);
	mask    = vbmc_readl_locked(priv, VBMC_REG_IRQ_MASK);
	old_irq = vbmc_readl_locked(priv, VBMC_REG_IRQ_STATUS);
	warn_th = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_WARN);
	crit_th = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_CRIT);
	temp    = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_DATA);

	status = VBMC_STAT_READY;

	if (ctrl & VBMC_CTRL_MON_EN) {
		/* 1. Thermal physics simulation */
		if (faults & VBMC_FAULT_OVERTEMP) {
			if (temp < crit_th + 6000)
				temp += 18000; /* Rapid thermal runaway */
		} else if (ctrl & VBMC_CTRL_FAN_BOOST) {
			if (temp > VBMC_DEFAULT_TEMP_MC + 2000)
				temp -= 6500;
			else
				temp = VBMC_DEFAULT_TEMP_MC + jitter;
		} else {
			temp = VBMC_DEFAULT_TEMP_MC + jitter;
		}
		priv->sim_regs[vbmc_idx(VBMC_REG_TEMP_DATA)] = (u32)temp;

		/* Clear emergency fan boost once temperature recovers safely */
		if (!(faults & VBMC_FAULT_OVERTEMP) &&
		    (ctrl & VBMC_CTRL_FAN_BOOST) &&
		    temp < (warn_th - 10000)) {
			ctrl &= ~VBMC_CTRL_FAN_BOOST;
			priv->sim_regs[vbmc_idx(VBMC_REG_CTRL)] = ctrl;
		}

		/* 2. Fan tachometer simulation */
		if (faults & VBMC_FAULT_FAN_STALL)
			fan_rpm = 0;
		else if (ctrl & VBMC_CTRL_FAN_BOOST)
			fan_rpm = VBMC_BOOST_FAN_RPM + (get_random_u32() % 80U);
		else
			fan_rpm = VBMC_DEFAULT_FAN_RPM + (get_random_u32() % 50U);
		priv->sim_regs[vbmc_idx(VBMC_REG_FAN_RPM)] = fan_rpm;

		/* 3. 12V Power rail simulation */
		if (faults & VBMC_FAULT_UVLO_12V)
			volt_mv = 10200U;
		else
			volt_mv = VBMC_DEFAULT_VOLT_12V_MV + (get_random_u32() % 30U);
		priv->sim_regs[vbmc_idx(VBMC_REG_VOLT_12V)] = volt_mv;

		/* 4. Evaluate sensor comparators */
		if (temp >= warn_th)
			new_events |= VBMC_EVT_TEMP_WARN;
		if (temp >= crit_th) {
			new_events |= VBMC_EVT_TEMP_CRIT;
			status |= VBMC_STAT_THERM_TRIP;
		}
		if (fan_rpm < 500U) {
			new_events |= VBMC_EVT_FAN_FAULT;
			status |= VBMC_STAT_FAN_ALERT;
		}
		if (volt_mv < 11000U)
			new_events |= VBMC_EVT_VOLT_DROOP;
	}

	/* 5. Hardware Watchdog countdown engine */
	if (ctrl & VBMC_CTRL_WDT_EN) {
		u32 cnt  = priv->sim_regs[vbmc_idx(VBMC_REG_WDT_COUNT)];
		u32 load = priv->sim_regs[vbmc_idx(VBMC_REG_WDT_LOAD)];

		status |= VBMC_STAT_WDT_RUNNING;
		if (cnt > 0)
			cnt--;

		if (cnt > 0 && cnt <= VBMC_WDT_BARK_MARGIN_S)
			new_events |= VBMC_EVT_WDT_BARK;

		if (cnt == 0) {
			new_events |= VBMC_EVT_WDT_BITE;
			priv->sim_regs[vbmc_idx(VBMC_REG_BITE_CNT)]++;
			cnt = load; /* Auto-reload after simulated reset */
		}
		priv->sim_regs[vbmc_idx(VBMC_REG_WDT_COUNT)] = cnt;
	}

	priv->sim_regs[vbmc_idx(VBMC_REG_STATUS)] = status;

	/* Latch newly asserted events if global IRQ and individual mask enabled */
	if (ctrl & VBMC_CTRL_IRQ_GLB_EN) {
		u32 masked_new = new_events & mask;
		u32 rising_edges = masked_new & ~old_irq;

		priv->sim_regs[vbmc_idx(VBMC_REG_IRQ_STATUS)] = old_irq | masked_new;
		spin_unlock_irqrestore(&priv->reg_lock, flags);

		if (rising_edges) {
			wake_up_interruptible(&priv->event_wq);
			schedule_work(&priv->alert_work);
		}
	} else {
		spin_unlock_irqrestore(&priv->reg_lock, flags);
	}

	mod_timer(&priv->sim_timer, jiffies + msecs_to_jiffies(SIM_TICK_MS));
}

/* --------------------------------------------------------------------------
 * Helper: Snapshot Telemetry Struct
 * -------------------------------------------------------------------------- */

static void vbmc_collect_telemetry(struct vbmc_priv *priv,
				   struct vbmc_telemetry *out)
{
	unsigned long flags;
	u32 ctrl;

	memset(out, 0, sizeof(*out));

	spin_lock_irqsave(&priv->reg_lock, flags);
	ctrl                 = vbmc_readl_locked(priv, VBMC_REG_CTRL);
	out->temp_mc         = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_DATA);
	out->fan_rpm         = vbmc_readl_locked(priv, VBMC_REG_FAN_RPM);
	out->volt_12v_mv     = vbmc_readl_locked(priv, VBMC_REG_VOLT_12V);
	out->wdt_timeleft_s  = vbmc_readl_locked(priv, VBMC_REG_WDT_COUNT);
	out->irq_status      = vbmc_readl_locked(priv, VBMC_REG_IRQ_STATUS);
	out->wdt_boot_status = vbmc_readl_locked(priv, VBMC_REG_BITE_CNT);
	out->fan_boost_active = (ctrl & VBMC_CTRL_FAN_BOOST) ? 1U : 0U;
	spin_unlock_irqrestore(&priv->reg_lock, flags);
}

/* --------------------------------------------------------------------------
 * Character Device File Operations (/dev/vbmc0)
 * -------------------------------------------------------------------------- */

static int vbmc_chr_open(struct inode *inode, struct file *filp)
{
	/* misc_open sets filp->private_data to &priv->miscdev */
	struct vbmc_priv *priv = container_of(filp->private_data,
					      struct vbmc_priv, miscdev);
	filp->private_data = priv;
	return 0;
}

static ssize_t vbmc_chr_read(struct file *filp, char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct vbmc_priv *priv = filp->private_data;
	struct vbmc_telemetry t;
	char kbuf[256];
	int len;

	vbmc_collect_telemetry(priv, &t);

	len = scnprintf(kbuf, sizeof(kbuf),
			"temp_mc=%d\nfan_rpm=%u\nvolt_12v_mv=%u\n"
			"wdt_timeleft_s=%u\nirq_status=0x%02x\n"
			"wdt_bites=%u\nfan_boost=%u\n",
			t.temp_mc, t.fan_rpm, t.volt_12v_mv,
			t.wdt_timeleft_s, t.irq_status,
			t.wdt_boot_status, t.fan_boost_active);

	return simple_read_from_buffer(buf, count, ppos, kbuf, len);
}

static __poll_t vbmc_chr_poll(struct file *filp, poll_table *wait)
{
	struct vbmc_priv *priv = filp->private_data;
	unsigned long flags;
	__poll_t mask = 0;
	u32 irq_status;

	poll_wait(filp, &priv->event_wq, wait);

	spin_lock_irqsave(&priv->reg_lock, flags);
	irq_status = vbmc_readl_locked(priv, VBMC_REG_IRQ_STATUS);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	if (irq_status != 0)
		mask |= EPOLLIN | EPOLLRDNORM | EPOLLPRI;

	return mask;
}

static long vbmc_chr_ioctl(struct file *filp, unsigned int cmd,
			   unsigned long arg)
{
	struct vbmc_priv *priv = filp->private_data;
	void __user *argp = (void __user *)arg;
	unsigned long flags;
	long ret = 0;

	if (_IOC_TYPE(cmd) != VBMC_IOC_MAGIC)
		return -ENOTTY;

	mutex_lock(&priv->ioctl_lock);

	switch (cmd) {
	case VBMC_IOC_GET_TELEMETRY: {
		struct vbmc_telemetry t;

		vbmc_collect_telemetry(priv, &t);
		if (copy_to_user(argp, &t, sizeof(t)))
			ret = -EFAULT;
		break;
	}

	case VBMC_IOC_GET_THRESH: {
		struct vbmc_thresholds th;

		spin_lock_irqsave(&priv->reg_lock, flags);
		th.temp_warn_mc = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_WARN);
		th.temp_crit_mc = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_CRIT);
		spin_unlock_irqrestore(&priv->reg_lock, flags);

		if (copy_to_user(argp, &th, sizeof(th)))
			ret = -EFAULT;
		break;
	}

	case VBMC_IOC_SET_THRESH: {
		struct vbmc_thresholds th;

		if (copy_from_user(&th, argp, sizeof(th))) {
			ret = -EFAULT;
			break;
		}
		if (th.temp_warn_mc >= th.temp_crit_mc ||
		    th.temp_warn_mc < 0 || th.temp_crit_mc > 150000) {
			ret = -EINVAL;
			break;
		}

		spin_lock_irqsave(&priv->reg_lock, flags);
		vbmc_writel_locked(priv, VBMC_REG_TEMP_WARN, (u32)th.temp_warn_mc);
		vbmc_writel_locked(priv, VBMC_REG_TEMP_CRIT, (u32)th.temp_crit_mc);
		spin_unlock_irqrestore(&priv->reg_lock, flags);
		break;
	}

	case VBMC_IOC_INJECT_FAULT: {
		u32 fault_mask;

		if (copy_from_user(&fault_mask, argp, sizeof(fault_mask))) {
			ret = -EFAULT;
			break;
		}

		spin_lock_irqsave(&priv->reg_lock, flags);
		vbmc_writel_locked(priv, VBMC_REG_FAULT_INJ, fault_mask);
		spin_unlock_irqrestore(&priv->reg_lock, flags);

		/* Trigger immediate hardware timer evaluation for fast response */
		mod_timer(&priv->sim_timer, jiffies + msecs_to_jiffies(50));
		break;
	}

	case VBMC_IOC_CLEAR_EVENTS: {
		u32 clr_mask;

		if (copy_from_user(&clr_mask, argp, sizeof(clr_mask))) {
			ret = -EFAULT;
			break;
		}

		spin_lock_irqsave(&priv->reg_lock, flags);
		/* Uses hardware W1C register semantics */
		vbmc_writel_locked(priv, VBMC_REG_IRQ_STATUS, clr_mask);
		spin_unlock_irqrestore(&priv->reg_lock, flags);
		break;
	}

	case VBMC_IOC_WDT_PING:
		spin_lock_irqsave(&priv->reg_lock, flags);
		vbmc_writel_locked(priv, VBMC_REG_WDT_KEY, VBMC_WDT_KEY_RELOAD);
		spin_unlock_irqrestore(&priv->reg_lock, flags);
		break;

	case VBMC_IOC_WDT_SET_TIMEOUT: {
		u32 timeout_s;
		u32 ctrl;

		if (copy_from_user(&timeout_s, argp, sizeof(timeout_s))) {
			ret = -EFAULT;
			break;
		}
		if (timeout_s != 0 &&
		    (timeout_s < VBMC_MIN_WDT_TIMEOUT_S ||
		     timeout_s > VBMC_MAX_WDT_TIMEOUT_S)) {
			ret = -EINVAL;
			break;
		}

		spin_lock_irqsave(&priv->reg_lock, flags);
		ctrl = vbmc_readl_locked(priv, VBMC_REG_CTRL);
		if (timeout_s == 0) {
			ctrl &= ~VBMC_CTRL_WDT_EN;
			vbmc_writel_locked(priv, VBMC_REG_CTRL, ctrl);
		} else {
			vbmc_writel_locked(priv, VBMC_REG_WDT_KEY, VBMC_WDT_KEY_UNLOCK);
			vbmc_writel_locked(priv, VBMC_REG_WDT_LOAD, timeout_s);
			ctrl |= VBMC_CTRL_WDT_EN;
			vbmc_writel_locked(priv, VBMC_REG_CTRL, ctrl);
		}
		spin_unlock_irqrestore(&priv->reg_lock, flags);
		break;
	}

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&priv->ioctl_lock);
	return ret;
}

static const struct file_operations vbmc_chr_fops = {
	.owner          = THIS_MODULE,
	.open           = vbmc_chr_open,
	.read           = vbmc_chr_read,
	.poll           = vbmc_chr_poll,
	.unlocked_ioctl = vbmc_chr_ioctl,
	.llseek         = default_llseek,
};

/* --------------------------------------------------------------------------
 * Standard Linux Watchdog Subsystem Integration (/dev/watchdogX)
 * -------------------------------------------------------------------------- */

#if IS_ENABLED(CONFIG_WATCHDOG_CORE)
static int vbmc_wdt_start(struct watchdog_device *wdd)
{
	struct vbmc_priv *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&priv->reg_lock, flags);
	vbmc_writel_locked(priv, VBMC_REG_WDT_KEY, VBMC_WDT_KEY_UNLOCK);
	vbmc_writel_locked(priv, VBMC_REG_WDT_LOAD, wdd->timeout);
	ctrl = vbmc_readl_locked(priv, VBMC_REG_CTRL) | VBMC_CTRL_WDT_EN;
	vbmc_writel_locked(priv, VBMC_REG_CTRL, ctrl);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return 0;
}

static int vbmc_wdt_stop(struct watchdog_device *wdd)
{
	struct vbmc_priv *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;
	u32 ctrl;

	spin_lock_irqsave(&priv->reg_lock, flags);
	ctrl = vbmc_readl_locked(priv, VBMC_REG_CTRL) & ~VBMC_CTRL_WDT_EN;
	vbmc_writel_locked(priv, VBMC_REG_CTRL, ctrl);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return 0;
}

static int vbmc_wdt_ping(struct watchdog_device *wdd)
{
	struct vbmc_priv *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&priv->reg_lock, flags);
	vbmc_writel_locked(priv, VBMC_REG_WDT_KEY, VBMC_WDT_KEY_RELOAD);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return 0;
}

static int vbmc_wdt_set_timeout(struct watchdog_device *wdd,
				unsigned int timeout)
{
	struct vbmc_priv *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&priv->reg_lock, flags);
	vbmc_writel_locked(priv, VBMC_REG_WDT_KEY, VBMC_WDT_KEY_UNLOCK);
	vbmc_writel_locked(priv, VBMC_REG_WDT_LOAD, timeout);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	wdd->timeout = timeout;
	return 0;
}

static unsigned int vbmc_wdt_get_timeleft(struct watchdog_device *wdd)
{
	struct vbmc_priv *priv = watchdog_get_drvdata(wdd);
	unsigned long flags;
	u32 left;

	spin_lock_irqsave(&priv->reg_lock, flags);
	left = vbmc_readl_locked(priv, VBMC_REG_WDT_COUNT);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return left;
}

static const struct watchdog_info vbmc_wdt_info = {
	.options  = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE,
	.identity = "Virtual BMC Guardian Watchdog",
};

static const struct watchdog_ops vbmc_wdt_ops = {
	.owner        = THIS_MODULE,
	.start        = vbmc_wdt_start,
	.stop         = vbmc_wdt_stop,
	.ping         = vbmc_wdt_ping,
	.set_timeout  = vbmc_wdt_set_timeout,
	.get_timeleft = vbmc_wdt_get_timeleft,
};
#endif /* IS_ENABLED(CONFIG_WATCHDOG_CORE) */

/* --------------------------------------------------------------------------
 * Sysfs Attributes (/sys/devices/platform/vbmc_guardian/telemetry/)
 * -------------------------------------------------------------------------- */

static ssize_t temp_mc_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct vbmc_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	s32 val;

	spin_lock_irqsave(&priv->reg_lock, flags);
	val = (s32)vbmc_readl_locked(priv, VBMC_REG_TEMP_DATA);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return sysfs_emit(buf, "%d\n", val);
}
static DEVICE_ATTR_RO(temp_mc);

static ssize_t fan_rpm_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct vbmc_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&priv->reg_lock, flags);
	val = vbmc_readl_locked(priv, VBMC_REG_FAN_RPM);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(fan_rpm);

static ssize_t volt_12v_mv_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct vbmc_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&priv->reg_lock, flags);
	val = vbmc_readl_locked(priv, VBMC_REG_VOLT_12V);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(volt_12v_mv);

static ssize_t fault_inject_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct vbmc_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&priv->reg_lock, flags);
	val = vbmc_readl_locked(priv, VBMC_REG_FAULT_INJ);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	return sysfs_emit(buf, "0x%02x\n", val);
}

static ssize_t fault_inject_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct vbmc_priv *priv = dev_get_drvdata(dev);
	unsigned long flags;
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;

	spin_lock_irqsave(&priv->reg_lock, flags);
	vbmc_writel_locked(priv, VBMC_REG_FAULT_INJ, val);
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	mod_timer(&priv->sim_timer, jiffies + msecs_to_jiffies(50));
	return count;
}
static DEVICE_ATTR_RW(fault_inject);

static struct attribute *vbmc_sysfs_attrs[] = {
	&dev_attr_temp_mc.attr,
	&dev_attr_fan_rpm.attr,
	&dev_attr_volt_12v_mv.attr,
	&dev_attr_fault_inject.attr,
	NULL,
};

static const struct attribute_group vbmc_attr_group = {
	.name  = "telemetry",
	.attrs = vbmc_sysfs_attrs,
};

/* --------------------------------------------------------------------------
 * Debugfs Raw Register Dump (/sys/kernel/debug/vbmc_guardian/regdump)
 * -------------------------------------------------------------------------- */

static int vbmc_regdump_show(struct seq_file *m, void *v)
{
	struct vbmc_priv *priv = m->private;
	unsigned long flags;
	u32 snap[VBMC_REG_SPACE_SIZE / sizeof(u32)];
	unsigned int i;

	static const char * const reg_names[] = {
		"CHIP_ID   ", "CTRL      ", "STATUS    ", "IRQ_MASK  ",
		"IRQ_STATUS", "WDT_LOAD  ", "WDT_COUNT ", "WDT_KEY   ",
		"TEMP_DATA ", "TEMP_WARN ", "TEMP_CRIT ", "FAN_RPM   ",
		"VOLT_12V  ", "FAULT_INJ ", "BITE_CNT  ", "RESERVED  ",
	};

	spin_lock_irqsave(&priv->reg_lock, flags);
	for (i = 0; i < ARRAY_SIZE(snap); i++)
		snap[i] = vbmc_readl_locked(priv, i * sizeof(u32));
	spin_unlock_irqrestore(&priv->reg_lock, flags);

	seq_puts(m, "Offset  Register     Hex Value\n");
	seq_puts(m, "------  -----------  ----------\n");
	for (i = 0; i < ARRAY_SIZE(snap); i++) {
		seq_printf(m, "0x%02x    %s   0x%08x\n",
			   (unsigned int)(i * sizeof(u32)),
			   reg_names[i], snap[i]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(vbmc_regdump);

/* --------------------------------------------------------------------------
 * Platform Driver Probe / Remove & Device Tree Binding
 * -------------------------------------------------------------------------- */

static int vbmc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vbmc_priv *priv;
	struct resource *res;
	u32 wdt_timeout = initial_timeout;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	platform_set_drvdata(pdev, priv);

	spin_lock_init(&priv->reg_lock);
	mutex_init(&priv->ioctl_lock);
	init_waitqueue_head(&priv->event_wq);
	INIT_WORK(&priv->alert_work, vbmc_alert_work_fn);

	/* Optional Device Tree property override (timeout-sec) */
	if (dev->of_node)
		of_property_read_u32(dev->of_node, "timeout-sec", &wdt_timeout);

	wdt_timeout = clamp_val(wdt_timeout, VBMC_MIN_WDT_TIMEOUT_S,
				VBMC_MAX_WDT_TIMEOUT_S);

	/* If bound via Device Tree with physical MMIO resource, map it; else use sim */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (res) {
		priv->mmio_base = devm_ioremap_resource(dev, res);
		if (IS_ERR(priv->mmio_base))
			return PTR_ERR(priv->mmio_base);
		dev_info(dev, "Mapped physical MMIO register aperture %pR\n", res);
	} else {
		vbmc_hw_init_defaults(priv, wdt_timeout);
		dev_info(dev, "Initialized virtual MMIO hardware register bank (ChipID=0x%08x)\n",
			 VBMC_CHIP_ID_VAL);
	}

	/* 1. Register /dev/vbmc0 character device */
	priv->miscdev.minor = MISC_DYNAMIC_MINOR;
	priv->miscdev.name  = "vbmc0";
	priv->miscdev.fops  = &vbmc_chr_fops;
	priv->miscdev.parent = dev;

	ret = misc_register(&priv->miscdev);
	if (ret) {
		dev_err(dev, "Failed to register miscdevice /dev/vbmc0: %d\n", ret);
		return ret;
	}

	/* 2. Register Sysfs telemetry attribute group */
	ret = sysfs_create_group(&dev->kobj, &vbmc_attr_group);
	if (ret) {
		dev_err(dev, "Failed to create sysfs group: %d\n", ret);
		goto err_dereg_misc;
	}

	/* 3. Register Linux Watchdog Subsystem device (if kernel supports it) */
#if IS_ENABLED(CONFIG_WATCHDOG_CORE)
	priv->wdd.info        = &vbmc_wdt_info;
	priv->wdd.ops         = &vbmc_wdt_ops;
	priv->wdd.min_timeout = VBMC_MIN_WDT_TIMEOUT_S;
	priv->wdd.max_timeout = VBMC_MAX_WDT_TIMEOUT_S;
	priv->wdd.timeout     = wdt_timeout;
	priv->wdd.parent      = dev;
	watchdog_set_drvdata(&priv->wdd, priv);
	watchdog_init_timeout(&priv->wdd, wdt_timeout, dev);

	ret = devm_watchdog_register_device(dev, &priv->wdd);
	if (ret)
		dev_warn(dev, "Watchdog core registration skipped (%d); IOCTL WDT active\n",
			 ret);
#endif

	/* 4. Create Debugfs register dump (non-fatal if debugfs is disabled) */
	priv->dbg_dir = debugfs_create_dir(DRIVER_NAME, NULL);
	if (!IS_ERR_OR_NULL(priv->dbg_dir))
		debugfs_create_file("regdump", 0444, priv->dbg_dir,
				    priv, &vbmc_regdump_fops);

	/* 5. Start periodic hardware simulation timer */
	timer_setup(&priv->sim_timer, vbmc_timer_cb, 0);
	mod_timer(&priv->sim_timer, jiffies + msecs_to_jiffies(SIM_TICK_MS));

	dev_info(dev, "Virtual BMC Guardian ready (/dev/vbmc0, WDT timeout=%us)\n",
		 wdt_timeout);
	return 0;

err_dereg_misc:
	misc_deregister(&priv->miscdev);
	return ret;
}

static void vbmc_teardown(struct platform_device *pdev)
{
	struct vbmc_priv *priv = platform_get_drvdata(pdev);

	/*
	 * Strict teardown ordering to avoid use-after-free:
	 *   1. Stop top-half timer so no new work or wakeups are queued.
	 *   2. Flush/cancel bottom-half workqueue item synchronously.
	 *   3. Remove user-facing interfaces (debugfs, sysfs, chardev).
	 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	timer_delete_sync(&priv->sim_timer);
#else
	del_timer_sync(&priv->sim_timer);
#endif
	cancel_work_sync(&priv->alert_work);

	debugfs_remove_recursive(priv->dbg_dir);
	sysfs_remove_group(&pdev->dev.kobj, &vbmc_attr_group);
	misc_deregister(&priv->miscdev);

	dev_info(&pdev->dev, "Virtual BMC Guardian unloaded cleanly\n");
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
static void vbmc_remove(struct platform_device *pdev)
{
	vbmc_teardown(pdev);
}
#else
static int vbmc_remove(struct platform_device *pdev)
{
	vbmc_teardown(pdev);
	return 0;
}
#endif

static const struct of_device_id vbmc_of_match[] = {
	{ .compatible = "acme,vbmc-guardian" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, vbmc_of_match);

static struct platform_driver vbmc_platform_driver = {
	.probe  = vbmc_probe,
	.remove = vbmc_remove,
	.driver = {
		.name           = DRIVER_NAME,
		.of_match_table = vbmc_of_match,
	},
};

/* --------------------------------------------------------------------------
 * Module Init / Exit
 * -------------------------------------------------------------------------- */

static int __init vbmc_module_init(void)
{
	int ret;

	ret = platform_driver_register(&vbmc_platform_driver);
	if (ret)
		return ret;

	/*
	 * On x86_64 PCs / cloud VMs without a Device Tree node for this virtual IP,
	 * self-instantiate a platform_device so the driver binds immediately.
	 */
	if (auto_create_pdev) {
		vbmc_sim_pdev = platform_device_register_simple(DRIVER_NAME, -1,
								NULL, 0);
		if (IS_ERR(vbmc_sim_pdev)) {
			ret = PTR_ERR(vbmc_sim_pdev);
			vbmc_sim_pdev = NULL;
			platform_driver_unregister(&vbmc_platform_driver);
			return ret;
		}
	}

	return 0;
}

static void __exit vbmc_module_exit(void)
{
	if (vbmc_sim_pdev)
		platform_device_unregister(vbmc_sim_pdev);

	platform_driver_unregister(&vbmc_platform_driver);
}

module_init(vbmc_module_init);
module_exit(vbmc_module_exit);

MODULE_AUTHOR("michael7412541");
MODULE_DESCRIPTION("Virtual BMC Hardware Monitor & Watchdog Linux Driver");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
