// SPDX-License-Identifier: GPL-2.0
/*
 * Sonos ZP100 TI TMS320VC5402 DSP driver (/dev/dsp_dev).
 *
 * A Linux 6.6 reimplementation of the playback half of the stock
 * /modules/audiodev.o (dspdev.c): HPI boot of the DSP code, the mailbox
 * set-up commands, and the output queue protocol that feeds PCM into the
 * DSP buffer. Differences from stock:
 *  - chunks are copied to the HPI by the CPU instead of DMAC channel 3
 *    (same protocol, ~2% CPU at 44.1 kHz stereo);
 *  - the DSP reset/enable lines belong to the M16, which zp100d owns, so the
 *    init script asks zp100d to reset and enable the DSP before loading us;
 *  - the DSP code is loaded with request_firmware() from a file extracted
 *    from the unit's own stock firmware (tools/zp100-dsp-extract.py), never
 *    shipped in this tree;
 *  - a poll timer keeps the DSP fed even if its interrupt is not delivered,
 *    and an interrupt flood switches to polling only.
 *
 * Status and control: /proc/driver/audio/dsp (write "boot" to re-run boot).
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
#include <linux/delay.h>
#include <linux/poll.h>
#include <linux/jiffies.h>
#include <linux/capability.h>
#include <linux/sh_intc.h>

#include "zp100_dsp_core.h"
#include "zp100_dsp.h"

#define DRV "zp100-dsp"

static char *fw_name = "zp100-dsp.bin";
module_param(fw_name, charp, 0444);
MODULE_PARM_DESC(fw_name, "DSP code file for request_firmware()");

static int irq = evt2irq(0x2a0);	/* DSP HINT on IRL1 (stock IRQ 5) */
module_param(irq, int, 0444);
MODULE_PARM_DESC(irq, "DSP interrupt, -1 = poll only");

static ulong hpi_phys = 0x04000000;	/* CS1 / area 1 */
module_param(hpi_phys, ulong, 0444);

static int ring_kb = 64;
module_param(ring_kb, int, 0444);
MODULE_PARM_DESC(ring_kb, "Host PCM ring in KiB (power of two, 8..256)");

static bool autoboot = true;
module_param(autoboot, bool, 0444);

static int poll_ms = 10;
module_param(poll_ms, int, 0644);
MODULE_PARM_DESC(poll_ms, "Service interval while audio is queued");

static int boot_timeout_ms = 1000;
module_param(boot_timeout_ms, int, 0644);

static bool eq = true;
module_param(eq, bool, 0444);
MODULE_PARM_DESC(eq, "Add the band EQ stages to the DSP program (only if the firmware matches)");

static int cap_kb = 32;
module_param(cap_kb, int, 0444);
MODULE_PARM_DESC(cap_kb, "Line-in capture ring in KiB (power of two, 4..256)");

/* Line-in monitor delay. It starts playing once mon_ms of audio is waiting
 * and never lets more than mon_max_ms wait. Read at "monitor 1". */
static int mon_ms = 6;
module_param(mon_ms, int, 0644);
MODULE_PARM_DESC(mon_ms, "Line-in monitor: ms queued before it starts");
static int mon_max_ms = 15;
module_param(mon_max_ms, int, 0644);
MODULE_PARM_DESC(mon_max_ms, "Line-in monitor: most ms ever queued");

static bool close_drain = true;
module_param(close_drain, bool, 0644);
MODULE_PARM_DESC(close_drain, "Wait for queued PCM to play when the last writer closes");

enum zd_state { ZD_OFF, ZD_BOOTING, ZD_RUNNING, ZD_FAILED };
static const char *const zd_state_names[] = { "off", "booting", "running", "failed" };

static struct {
	struct mutex lock;		/* HPI and core state */
	struct mutex mbox_lock;		/* one mailbox command at a time */
	struct mutex boot_lock;
	struct zdsp z;
	void __iomem *base;
	u8 *ring;
	u8 *cap;
	int cap_users;
	wait_queue_head_t wq;
	struct delayed_work poll;
	enum zd_state state;
	int irq_on;		/* IRQ requested */
	int irq_enabled;	/* IRQ unmasked: only while audio is queued */
	int irq_storm;
	spinlock_t irq_lock;
	unsigned long irq_count;
	unsigned long irq_win;
	unsigned int irq_win_count;
	int writers;
	const char *fw_state;
	u32 code_words, load_words;
	u16 sections;
	char last_err[80];
	struct proc_dir_entry *proc_dir;
} zd;

static u16 zd_rd(void *hw, unsigned int reg)
{
	return ioread16(zd.base + reg);
}

static void zd_wr(void *hw, unsigned int reg, u16 val)
{
	iowrite16(val, zd.base + reg);
}

static int zd_pending(void)
{
	/* Line-in needs the input requests serviced even when nothing plays. */
	return zdsp_ring_fill(&zd.z) || zdsp_dsp_buffered(&zd.z) ||
	       zd.z.cap_on || zd.z.mon_on;
}

/*
 * The DSP raises HINT continuously (line-in requests, ~360/s) even when
 * nothing plays. Every serviced interrupt is an HPI access, and CS1 waits
 * on HRDY with no timeout: if the DSP stops (reset, clock gone) during an
 * access the SH-4 bus never completes and the whole board freezes. So the
 * IRQ is unmasked only while audio is queued; idle, the HPI is not touched.
 */
static void zd_irq_set(int on)
{
	unsigned long flags;

	spin_lock_irqsave(&zd.irq_lock, flags);
	if (!zd.irq_on) {
		/* not requested, or zd_stop() is freeing it */
	} else if (on && !zd.irq_enabled && !zd.irq_storm) {
		zd.irq_enabled = 1;
		enable_irq(irq);
	} else if (!on && zd.irq_enabled) {
		zd.irq_enabled = 0;
		disable_irq_nosync(irq);
	}
	spin_unlock_irqrestore(&zd.irq_lock, flags);
}

static void zd_service(void)
{
	int pending;

	mutex_lock(&zd.lock);
	if (zd.state != ZD_RUNNING) {
		mutex_unlock(&zd.lock);
		return;
	}
	zdsp_service(&zd.z);
	pending = zd_pending();
	mutex_unlock(&zd.lock);

	wake_up_interruptible_all(&zd.wq);
	/* Follow what is queued now; a writer may have raced us either way. */
	zd_irq_set(pending);
	if (pending)
		mod_delayed_work(system_wq, &zd.poll, msecs_to_jiffies(poll_ms));
}

static void zd_poll_fn(struct work_struct *w)
{
	zd_service();
}

/* 44.1 kHz stereo s16 is 176.4 bytes per ms. */
static u32 zd_ms_bytes(int ms)
{
	if (ms < 1)
		ms = 1;
	if (ms > 200)
		ms = 200;
	return ((u32)ms * 1764 / 10) & ~3u;
}

static void zd_kick(void)
{
	zd_irq_set(1);
	mod_delayed_work(system_wq, &zd.poll, 0);
}

static void zd_set_monitor(int on)
{
	mutex_lock(&zd.lock);
	zdsp_monitor(&zd.z, on, zd_ms_bytes(mon_ms), zd_ms_bytes(mon_max_ms));
	mutex_unlock(&zd.lock);
	wake_up_interruptible_all(&zd.wq);
	zd_kick();
}

static void zd_set_capture(struct file *f, int on)
{
	int was = f->private_data != NULL;

	if (!zd.cap || on == was)
		return;
	f->private_data = on ? (void *)1 : NULL;
	mutex_lock(&zd.lock);
	if (on && zd.cap_users++ == 0) {
		zdsp_cap_flush(&zd.z);
		zd.z.cap_on = 1;
	} else if (!on && --zd.cap_users == 0) {
		zd.z.cap_on = 0;
		zdsp_cap_flush(&zd.z);
	}
	mutex_unlock(&zd.lock);
	wake_up_interruptible_all(&zd.wq);
	zd_kick();
}

static irqreturn_t zd_irq_hard(int i, void *d)
{
	/* Clear HINT first: the IRL line is level-triggered. Writing HPIC does
	 * not disturb HPIA, so this is safe while the thread is mid-transfer. */
	iowrite16(ZDSP_HPIC_ACK, zd.base + ZDSP_HPIC);
	zd.irq_count++;
	if (time_after(jiffies, zd.irq_win + HZ)) {
		zd.irq_win = jiffies;
		zd.irq_win_count = 0;
	}
	if (++zd.irq_win_count > 5000) {
		spin_lock(&zd.irq_lock);
		if (zd.irq_enabled) {
			zd.irq_enabled = 0;
			disable_irq_nosync(i);
		}
		zd.irq_storm = 1;
		spin_unlock(&zd.irq_lock);
		return IRQ_HANDLED;
	}
	return IRQ_WAKE_THREAD;
}

static irqreturn_t zd_irq_thread(int i, void *d)
{
	zd_service();
	return IRQ_HANDLED;
}

static void zd_fail(const char *msg, int err)
{
	snprintf(zd.last_err, sizeof(zd.last_err), "%s (%d)", msg, err);
	pr_err(DRV ": %s (%d)\n", msg, err);
}

/* Send one mailbox command and wait for the DSP to mark it done. */
static int zd_mbox(const struct zdsp_cmd *c, u16 *result)
{
	unsigned long deadline;
	int done = 0;

	mutex_lock(&zd.mbox_lock);
	mutex_lock(&zd.lock);
	if (zd.state != ZD_RUNNING && zd.state != ZD_BOOTING) {
		mutex_unlock(&zd.lock);
		mutex_unlock(&zd.mbox_lock);
		return -EIO;
	}
	zdsp_mbox_start(&zd.z, c);
	mutex_unlock(&zd.lock);
	deadline = jiffies + msecs_to_jiffies(250);
	do {
		usleep_range(500, 1000);
		mutex_lock(&zd.lock);
		if (zd.state != ZD_RUNNING && zd.state != ZD_BOOTING) {
			mutex_unlock(&zd.lock);
			mutex_unlock(&zd.mbox_lock);
			return -EIO;
		}
		done = zdsp_mbox_done(&zd.z, result);
		mutex_unlock(&zd.lock);
	} while (!done && time_before(jiffies, deadline));
	if (!done) {
		mutex_lock(&zd.lock);
		done = zd.state == ZD_RUNNING || zd.state == ZD_BOOTING ?
		       zdsp_mbox_done(&zd.z, result) : 0;
		if (!done)
			zd.z.st.mbox_timeouts++;
		mutex_unlock(&zd.lock);
	}
	mutex_unlock(&zd.mbox_lock);
	return done ? 0 : -ETIMEDOUT;
}

static int zd_send(struct zdsp_cmd *cmds, int n)
{
	int i, ret;

	for (i = 0; i < n; i++) {
		ret = zd_mbox(&cmds[i], NULL);
		if (ret)
			return ret;
	}
	return 0;
}

static int zd_apply_volume(void)
{
	struct zdsp_cmd cmds[3];
	int n;

	mutex_lock(&zd.lock);
	n = zdsp_set_volume(&zd.z, zd.z.vol, zd.z.loudness, cmds);
	mutex_unlock(&zd.lock);
	return zd_send(cmds, n);
}

static int zd_boot(void)
{
	const struct firmware *fw = NULL;
	struct zdsp_fw f;
	char err[64];
	unsigned long deadline;
	u16 flag = 0;
	int ret, i;

	mutex_lock(&zd.boot_lock);
	mutex_lock(&zd.lock);
	zd.state = ZD_BOOTING;
	zd.last_err[0] = '\0';
	zdsp_ring_discard(&zd.z);
	mutex_unlock(&zd.lock);
	wake_up_interruptible_all(&zd.wq);

	ret = request_firmware(&fw, fw_name, NULL);
	if (ret) {
		zd.fw_state = "missing";
		zd_fail("DSP code file not found", ret);
		goto fail;
	}
	ret = zdsp_fw_parse(fw->data, fw->size, &f, err, sizeof(err));
	if (ret) {
		zd.fw_state = "bad";
		zd_fail(err, ret);
		goto fail;
	}
	zd.code_words = f.code_words;
	zd.load_words = f.load_words;
	zd.sections = f.sections;

	mutex_lock(&zd.lock);
	zdsp_fw_tables(&zd.z, &f);
	ret = zdsp_load(&zd.z, &f);
	mutex_unlock(&zd.lock);
	release_firmware(fw);
	fw = NULL;
	if (ret == -ENODEV) {
		zd.fw_state = "not_loaded";
		zd_fail("no answer on the HPI (DSP held in reset?)", ret);
		goto fail;
	}
	if (ret) {
		zd.fw_state = "not_loaded";
		zd_fail("code download failed", ret);
		goto fail;
	}

	usleep_range(500, 1000);
	deadline = jiffies + msecs_to_jiffies(boot_timeout_ms);
	do {
		mutex_lock(&zd.lock);
		flag = zdsp_sys_flag(&zd.z);
		mutex_unlock(&zd.lock);
		if (flag == ZDSP_SYS_READY)
			break;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, deadline));
	if (flag != ZDSP_SYS_READY) {
		zd.fw_state = "no_ready";
		zd_fail("DSP did not report ready at 0x406", flag);
		ret = -ETIMEDOUT;
		goto fail;
	}

	for (i = 0; i < ARRAY_SIZE(zdsp_boot_cmds); i++) {
		ret = zd_mbox(&zdsp_boot_cmds[i], NULL);
		if (ret) {
			zd.fw_state = "no_ready";
			zd_fail("set-up command timed out", zdsp_boot_cmds[i].cmd);
			goto fail;
		}
	}
	mutex_lock(&zd.lock);
	zdsp_read(&zd.z, ZDSP_PARAM_BASE, zd.z.params, ZDSP_PARAM_WORDS);
	zd.z.dsp_bass = zd.z.dsp_treble = 0x7fff;	/* resend tone */
	zd.state = ZD_RUNNING;
	mutex_unlock(&zd.lock);
	zd.fw_state = "loaded";

	ret = zd_apply_volume();
	if (ret)
		zd_fail("volume command timed out", ret);

	if (irq >= 0 && !zd.irq_on && !zd.irq_storm) {
		zd.irq_enabled = 0;
		ret = request_threaded_irq(irq, zd_irq_hard, zd_irq_thread,
					   IRQF_ONESHOT | IRQF_NO_AUTOEN, DRV, &zd);
		if (ret)
			zd_fail("cannot get DSP IRQ, polling only", ret);
		else
			zd.irq_on = 1;
	}
	pr_info(DRV ": DSP running (%u sections, %u words, tables %s, irq %s)\n",
		zd.sections, zd.load_words, zd.z.have_tables ? "stock" : "fallback",
		zd.irq_on ? "on" : "off");
	mutex_unlock(&zd.boot_lock);
	return 0;

fail:
	release_firmware(fw);
	mutex_lock(&zd.lock);
	zd.state = ZD_FAILED;
	mutex_unlock(&zd.lock);
	wake_up_interruptible_all(&zd.wq);
	mutex_unlock(&zd.boot_lock);
	return ret;
}

/*
 * Stop all HPI access before anything may stop the DSP (M16 reset, amp
 * standby). Afterwards nothing touches CS1 until the next boot.
 */
static void zd_stop(void)
{
	mutex_lock(&zd.boot_lock);
	mutex_lock(&zd.lock);
	zd.state = ZD_OFF;
	zdsp_ring_discard(&zd.z);
	mutex_unlock(&zd.lock);
	wake_up_interruptible_all(&zd.wq);
	if (zd.irq_on) {
		unsigned long flags;

		/* Mask and forget the IRQ first so zd_irq_set() cannot unmask it. */
		spin_lock_irqsave(&zd.irq_lock, flags);
		if (zd.irq_enabled)
			disable_irq_nosync(irq);
		zd.irq_enabled = 0;
		zd.irq_on = 0;
		spin_unlock_irqrestore(&zd.irq_lock, flags);
		free_irq(irq, &zd);	/* waits for a running handler thread */
	}
	cancel_delayed_work_sync(&zd.poll);
	mutex_lock(&zd.mbox_lock);	/* wait out a mailbox command in flight */
	mutex_unlock(&zd.mbox_lock);
	zd.fw_state = "stopped";
	mutex_unlock(&zd.boot_lock);
	pr_info(DRV ": stopped, HPI idle\n");
}

/* ---------- /dev/dsp_dev ---------- */

static int zd_open(struct inode *ino, struct file *f)
{
	/* misc_open() left the miscdevice here; this driver uses private_data
	 * as the file's "capturing" flag. */
	f->private_data = NULL;
	if (f->f_mode & FMODE_WRITE) {
		mutex_lock(&zd.lock);
		zd.writers++;
		mutex_unlock(&zd.lock);
	}
	return 0;
}

static long zd_wait_empty(unsigned int ms)
{
	return wait_event_interruptible_timeout(zd.wq,
		zd.state != ZD_RUNNING || !zd_pending(), msecs_to_jiffies(ms));
}

static unsigned int zd_drain_ms(void)
{
	/* Ring plus DSP buffer at 44.1 kHz stereo (176400 B/s), plus slack. */
	return (unsigned int)((zd.z.ring_size + 2 * ZDSP_OUTBUF_WORDS) / 176) + 1000;
}

static int zd_release(struct inode *ino, struct file *f)
{
	int last = 0;

	zd_set_capture(f, 0);
	if (f->f_mode & FMODE_WRITE) {
		mutex_lock(&zd.lock);
		last = --zd.writers == 0;
		mutex_unlock(&zd.lock);
	}
	if (last && close_drain)
		zd_wait_empty(zd_drain_ms());
	return 0;
}

static ssize_t zd_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	size_t done = 0;
	long ret;

	if (count & 1)
		return -EINVAL;
	while (done < count) {
		u8 *p;
		u32 span;

		mutex_lock(&zd.lock);
		if (zd.state != ZD_RUNNING) {
			mutex_unlock(&zd.lock);
			/* Stopped (amp standby) fails at once: zp100d finishes the
			 * reboot before set_amp returns, so only a boot already in
			 * progress is worth waiting for. */
			if (done || (f->f_flags & O_NONBLOCK) || zd.state != ZD_BOOTING)
				return done ? done : -EIO;
			ret = wait_event_interruptible_timeout(zd.wq,
				zd.state == ZD_RUNNING || zd.state == ZD_FAILED,
				msecs_to_jiffies(boot_timeout_ms + 2000));
			if (ret < 0)
				return ret;
			if (zd.state != ZD_RUNNING)
				return -EIO;
			continue;
		}
		if (zd.z.mon_on) {
			/* Line-in has the output: other sources wait. */
			mutex_unlock(&zd.lock);
			if (done || (f->f_flags & O_NONBLOCK))
				return done ? done : -EAGAIN;
			ret = wait_event_interruptible(zd.wq,
				zd.state != ZD_RUNNING || !zd.z.mon_on);
			if (ret)
				return ret;
			continue;
		}
		span = zdsp_ring_wspan(&zd.z, &p);
		if (span > count - done)
			span = count - done;
		span &= ~1u;
		if (span) {
			if (copy_from_user(p, buf + done, span)) {
				mutex_unlock(&zd.lock);
				return done ? done : -EFAULT;
			}
			zdsp_ring_commit(&zd.z, span);
			done += span;
			zdsp_service(&zd.z);
			mutex_unlock(&zd.lock);
			zd_irq_set(1);
			mod_delayed_work(system_wq, &zd.poll, msecs_to_jiffies(poll_ms));
			continue;
		}
		mutex_unlock(&zd.lock);
		if (f->f_flags & O_NONBLOCK)
			return done ? done : -EAGAIN;
		ret = wait_event_interruptible(zd.wq,
			zd.state != ZD_RUNNING || zdsp_ring_space(&zd.z) >= 2);
		if (ret)
			return done ? done : ret;
	}
	return done;
}

static __poll_t zd_poll(struct file *f, poll_table *pt)
{
	__poll_t mask = 0;

	poll_wait(f, &zd.wq, pt);
	if (zd.state != ZD_RUNNING)
		return EPOLLERR;
	if (zdsp_ring_space(&zd.z) >= 2 && !zd.z.mon_on)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (f->private_data && zdsp_cap_fill(&zd.z))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static long zd_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *up = (void __user *)arg;
	struct zdsp_cmd cmds[3];
	int n, ret = 0;

	switch (cmd) {
	case ZP100_DSP_FLUSH:
		mutex_lock(&zd.lock);
		zdsp_ring_discard(&zd.z);
		mutex_unlock(&zd.lock);
		zd_wait_empty(500);
		return 0;
	case ZP100_DSP_DRAIN:
		ret = zd_wait_empty(zd_drain_ms());
		return ret < 0 ? ret : 0;
	case ZP100_DSP_GET_DELAY: {
		int32_t d;

		mutex_lock(&zd.lock);
		d = (int32_t)(zdsp_ring_fill(&zd.z) + 2 * zdsp_dsp_buffered(&zd.z));
		mutex_unlock(&zd.lock);
		return put_user(d, (int32_t __user *)up);
	}
	case ZP100_DSP_GET_CAPTURED: {
		int32_t c;

		mutex_lock(&zd.lock);
		c = (int32_t)zdsp_cap_fill(&zd.z);
		mutex_unlock(&zd.lock);
		return put_user(c, (int32_t __user *)up);
	}
	case ZP100_DSP_CAPTURE: {
		int32_t on;

		if (get_user(on, (int32_t __user *)up))
			return -EFAULT;
		if (!zd.cap)
			return -ENODEV;
		zd_set_capture(f, on != 0);
		return 0;
	}
	case ZP100_DSP_GET_VOLUME:
		return put_user((int32_t)zd.z.vol, (int32_t __user *)up);
	case ZP100_DSP_SET_VOLUME: {
		struct zp100_dsp_volume v;

		if (copy_from_user(&v, up, sizeof(v)))
			return -EFAULT;
		if (v.vol < ZDSP_VOL_MIN || v.vol > ZDSP_VOL_MAX)
			return -EINVAL;
		mutex_lock(&zd.lock);
		n = zdsp_set_volume(&zd.z, v.vol, v.loudness, cmds);
		mutex_unlock(&zd.lock);
		return zd.state == ZD_RUNNING ? zd_send(cmds, n) : 0;
	}
	case ZP100_DSP_SET_TONE: {
		struct zp100_dsp_tone t;

		if (copy_from_user(&t, up, sizeof(t)))
			return -EFAULT;
		if (t.which != 0 && t.which != 1)
			return -EINVAL;
		mutex_lock(&zd.lock);
		n = zdsp_set_tone(&zd.z, t.which, t.value, cmds);
		mutex_unlock(&zd.lock);
		return zd.state == ZD_RUNNING ? zd_send(cmds, n) : 0;
	}
	case ZP100_DSP_SET_EQ:
	case ZP100_DSP_SET_EQ10: {
		struct zp100_dsp_eq10 e;	/* SET_EQ's struct is its first part */
		u8 on[ZDSP_EQ_BANDS];
		int bands = cmd == ZP100_DSP_SET_EQ ? ZP100_DSP_EQ_BANDS : ZP100_DSP_EQ10_BANDS;
		int b;

		BUILD_BUG_ON(ZP100_DSP_EQ10_BANDS != ZDSP_EQ_BANDS);
		memset(&e, 0, sizeof(e));
		if (copy_from_user(&e, up, _IOC_SIZE(cmd)))
			return -EFAULT;
		if (e.mask & ~((1 << bands) - 1))
			return -EINVAL;
		for (b = 0; b < ZDSP_EQ_BANDS; b++)
			on[b] = (e.mask >> b) & 1;
		mutex_lock(&zd.lock);
		zdsp_set_eq(&zd.z, on, e.coef);
		ret = (zd.state == ZD_RUNNING && !zd.z.eq_installed) ? -EOPNOTSUPP : 0;
		mutex_unlock(&zd.lock);
		return ret;
	}
	case ZP100_DSP_SET_WARM: {
		struct zp100_dsp_warm w;

		if (copy_from_user(&w, up, sizeof(w)))
			return -EFAULT;
		mutex_lock(&zd.lock);
		zdsp_set_warm(&zd.z, w.k2, w.k3, w.kl);
		mutex_unlock(&zd.lock);
		return 0;
	}
	case ZP100_DSP_RAW_CMD: {
		struct zp100_dsp_cmd r;
		struct zdsp_cmd c;
		u16 res = 0;
		int i;

		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (copy_from_user(&r, up, sizeof(r)))
			return -EFAULT;
		if (zd.state != ZD_RUNNING)
			return -EIO;
		c.cmd = (u16)r.cmd;
		for (i = 0; i < 4; i++)
			c.arg[i] = (u16)r.arg[i];
		ret = zd_mbox(&c, &res);
		r.result = res;
		if (copy_to_user(up, &r, sizeof(r)))
			return -EFAULT;
		return ret;
	}
	}
	return -ENOTTY;
}

static ssize_t zd_read(struct file *f, char __user *buf, size_t count, loff_t *ppos)
{
	long ret;

	if (!f->private_data)
		return -EINVAL;		/* ZP100_DSP_CAPTURE first */
	count &= ~3u;			/* whole stereo frames */
	if (!count)
		return 0;
	for (;;) {
		u8 *p;
		u32 span;

		mutex_lock(&zd.lock);
		if (zd.state != ZD_RUNNING) {
			mutex_unlock(&zd.lock);
			return -EIO;
		}
		span = zdsp_cap_rspan(&zd.z, &p);
		if (span) {
			if (span > count)
				span = count;
			if (copy_to_user(buf, p, span)) {
				mutex_unlock(&zd.lock);
				return -EFAULT;
			}
			zdsp_cap_consume(&zd.z, span);
			mutex_unlock(&zd.lock);
			return span;
		}
		mutex_unlock(&zd.lock);
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(zd.wq,
			zd.state != ZD_RUNNING || zdsp_cap_fill(&zd.z));
		if (ret)
			return ret;
	}
}

static const struct file_operations zd_fops = {
	.owner = THIS_MODULE,
	.open = zd_open,
	.release = zd_release,
	.write = zd_write,
	.read = zd_read,
	.poll = zd_poll,
	.unlocked_ioctl = zd_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice zd_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "dsp_dev",
	.fops = &zd_fops,
	.mode = 0666,
};

/* ---------- /proc/driver/audio/dsp ---------- */

static int zd_proc_show(struct seq_file *m, void *v)
{
	struct zdsp_stats st;
	u32 fill, buffered;
	u16 params[ZDSP_PARAM_WORDS];
	int i;

	mutex_lock(&zd.lock);
	st = zd.z.st;
	fill = zdsp_ring_fill(&zd.z);
	buffered = zdsp_dsp_buffered(&zd.z);
	memcpy(params, zd.z.params, sizeof(params));
	mutex_unlock(&zd.lock);

	seq_printf(m, "state=%s\n", zd_state_names[zd.state]);
	seq_printf(m, "fw=%s\n", zd.fw_state);
	seq_printf(m, "fw_name=%s\n", fw_name);
	seq_printf(m, "fw_sections=%u\nfw_words=%u\n", zd.sections, zd.load_words);
	seq_printf(m, "tables=%s\n", zd.z.have_tables ? "stock" : "fallback");
	seq_printf(m, "eq=%s\neq_stages=%d\n",
		   zd.z.eq_installed ? "installed" : !eq ? "off" :
		   zd.state == ZD_RUNNING ? "unsupported" : "pending",
		   zdsp_eq_stages(&zd.z));
	seq_printf(m, "warm=%s\nwarm_k=%d %d %d\n", zd.z.warm.on ? "on" : "off",
		   zd.z.warm.k2, zd.z.warm.k3, zd.z.warm.kl);
	seq_printf(m, "irq=%d\nirq_mode=%s\nirq_count=%lu\n", irq,
		   zd.irq_storm ? "storm_poll" : (zd.irq_on ? (zd.irq_enabled ? "irq" : "irq_idle") : "poll"),
		   zd.irq_count);
	seq_printf(m, "volume=%d\nvol_idx=%u\nloudness=%d\nbass=%d\ntreble=%d\nmax_effect=%u\n",
		   zd.z.vol, zd.z.vol_idx, zd.z.loudness, zd.z.bass, zd.z.treble, zd.z.max_effect);
	seq_printf(m, "writers=%d\nring_size=%u\nring_fill=%u\ndsp_buffered_words=%u\n",
		   zd.writers, zd.z.ring_size, fill, buffered);
	seq_printf(m, "rp=0x%04x\nwp=0x%04x\nfull=%d\n", zd.z.rp, zd.z.wp, zd.z.full);
	seq_printf(m, "bytes_to_dsp=%u\nchunks=%u\ndone_entries=%u\nin_acks=%u\n",
		   st.bytes_to_dsp, st.chunks, st.done_entries, st.in_acks);
	seq_printf(m, "ocq_full=%u\nunknown_entries=%u\nmbox_cmds=%u\nmbox_timeouts=%u\n",
		   st.ocq_full, st.unknown_entries, st.mbox_cmds, st.mbox_timeouts);
	seq_printf(m, "monitor=%d\nmonitor_hold=%d\nmonitor_prime=%u\nmonitor_target=%u\n",
		   zd.z.mon_on, zd.z.mon_hold, zd.z.mon_prime, zd.z.mon_target);
	seq_printf(m, "capture=%d\ncapture_size=%u\ncapture_fill=%u\n",
		   zd.z.cap_on, zd.z.cap_size, zdsp_cap_fill(&zd.z));
	seq_printf(m, "in_bytes=%u\nin_last=%u\nin_overruns=%u\nin_bad=%u\nmon_drops=%u\nmon_underruns=%u\n",
		   st.in_bytes, st.in_last, st.in_overruns, st.in_bad, st.mon_drops, st.mon_underruns);
	seq_puts(m, "params=");
	for (i = 0; i < ZDSP_PARAM_WORDS; i++)
		seq_printf(m, "%s%04x", i ? " " : "", params[i]);
	seq_printf(m, "\nlast_error=%s\n", zd.last_err);
	return 0;
}

static int zd_proc_open(struct inode *ino, struct file *f)
{
	return single_open(f, zd_proc_show, NULL);
}

static ssize_t zd_proc_write(struct file *f, const char __user *buf, size_t count, loff_t *ppos)
{
	char cmd[16];
	size_t n = min(count, sizeof(cmd) - 1);

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(cmd, buf, n))
		return -EFAULT;
	cmd[n] = '\0';
	if (strncmp(cmd, "boot", 4) == 0) {
		int ret = zd_boot();

		return ret ? ret : count;
	}
	if (strncmp(cmd, "stop", 4) == 0) {
		zd_stop();
		return count;
	}
	if (strncmp(cmd, "monitor ", 8) == 0 && (cmd[8] == '0' || cmd[8] == '1')) {
		zd_set_monitor(cmd[8] == '1');
		return count;
	}
	return -EINVAL;
}

static const struct proc_ops zd_proc_ops = {
	.proc_open = zd_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_write = zd_proc_write,
};

/* ---------- module ---------- */

static int __init zd_init(void)
{
	u32 ring_size;
	int ret;

	if (ring_kb < 8 || ring_kb > 256 || (ring_kb & (ring_kb - 1))) {
		pr_err(DRV ": ring_kb must be a power of two, 8..256\n");
		return -EINVAL;
	}
	if (cap_kb && (cap_kb < 4 || cap_kb > 256 || (cap_kb & (cap_kb - 1)))) {
		pr_err(DRV ": cap_kb must be 0 or a power of two, 4..256\n");
		return -EINVAL;
	}
	ring_size = (u32)ring_kb * 1024;

	mutex_init(&zd.lock);
	mutex_init(&zd.mbox_lock);
	mutex_init(&zd.boot_lock);
	spin_lock_init(&zd.irq_lock);
	init_waitqueue_head(&zd.wq);
	INIT_DELAYED_WORK(&zd.poll, zd_poll_fn);
	zd.state = ZD_OFF;
	zd.fw_state = "not_loaded";
	zd.irq_win = jiffies;

	zd.base = ioremap(hpi_phys, 16);
	if (!zd.base)
		return -ENOMEM;
	zd.ring = vmalloc(ring_size);
	if (!zd.ring) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	zdsp_init(&zd.z, NULL, zd_rd, zd_wr, zd.ring, ring_size);
	if (cap_kb) {
		zd.cap = vmalloc((u32)cap_kb * 1024);
		if (!zd.cap) {
			ret = -ENOMEM;
			goto err_ring;
		}
		zdsp_cap_init(&zd.z, zd.cap, (u32)cap_kb * 1024);
	}
	zd.z.eq_patch = eq;
	zdsp_fw_tables(&zd.z, NULL);

	ret = misc_register(&zd_misc);
	if (ret)
		goto err_cap;

	zd.proc_dir = proc_mkdir("driver/audio", NULL);
	if (zd.proc_dir)
		proc_create("dsp", 0644, zd.proc_dir, &zd_proc_ops);

	pr_info(DRV ": HPI at %#lx, irq %d, ring %u KiB\n", hpi_phys, irq, ring_kb);
	if (autoboot)
		zd_boot();	/* failure is reported in /proc; "boot" retries */
	return 0;

err_cap:
	vfree(zd.cap);
err_ring:
	vfree(zd.ring);
err_unmap:
	iounmap(zd.base);
	return ret;
}

static void __exit zd_exit(void)
{
	zd_stop();
	if (zd.proc_dir) {
		remove_proc_entry("dsp", zd.proc_dir);
		proc_remove(zd.proc_dir);
	}
	misc_deregister(&zd_misc);
	vfree(zd.cap);
	vfree(zd.ring);
	iounmap(zd.base);
}

module_init(zd_init);
module_exit(zd_exit);
MODULE_DESCRIPTION("Sonos ZP100 TMS320VC5402 DSP playback driver");
MODULE_LICENSE("GPL");
