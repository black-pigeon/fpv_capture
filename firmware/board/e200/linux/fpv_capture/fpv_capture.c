// SPDX-License-Identifier: GPL-2.0
/* E200 selected-channel capture. DMA is armed before PL START; every failed
 * transfer terminates the provider before resetting the shared PL FIFO. */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <asm/unaligned.h>
#include "fpv_capture.h"

#define REG_ID      0x00
#define REG_VERSION 0x04
#define REG_COMMAND 0x08
#define REG_STATUS  0x0c
#define REG_CHANNEL 0x10
#define REG_STD     0x14
#define REG_ENABLE  0x18
#define REG_CFO     0x20
#define REG_LOCK    0x30
#define REG_EVENTS  0x34
#define REG_MASK    0x38
#define REG_ERROR   0x3c
#define REG_FRAMES  0x40
#define REG_FAULT   0x50
#define REG_AUTO    0x58
#define REG_EXPECTED 0x5c
#define REG_TUNE    0x60
#define REG_EPOCH   0x64
#define REG_SNAP_EPOCH 0x68
#define REG_QUALITY 0xb0
#define REG_SNAP_FLAGS 0xd0
#define REG_PIXEL_FORMAT 0xd4
#define REG_WIDE_SOURCE 0xd8
#define REG_FEATURES 0xdc
#define FEATURE_CONTINUOUS BIT(0)
#define FEATURE_WIDE BIT(1)
#define FEATURE_WIDE_HOLD BIT(2)
#define CMD_CREDIT BIT(6)
#define FPV_STREAM_SLOTS 4
#define REG_DETECT  0x80
#define CMD_BEGIN_TUNE BIT(4)
#define CMD_COMMIT_TUNE BIT(5)
#define CMD_APPLY   BIT(0)
#define CMD_START   BIT(1)
#define CMD_ABORT   BIT(2)
#define CMD_SNAPSHOT BIT(3)
#define STATUS_SNAPSHOT_PENDING BIT(4)
#define STATUS_READY BIT(3)
#define STATUS_CAPTURE_BUSY BIT(0)
#define STATUS_COMMAND_PENDING BIT(1)
#define STATUS_TRANSFER_PENDING GENMASK(2, 0)
#define STATUS_BUSY (STATUS_TRANSFER_PENDING | STATUS_SNAPSHOT_PENDING)
#define WIDE_ACTIVE BIT(0)
#define WIDE_STREAM_FAULT BIT(1)
#define WIDE_WARMUP_MS 40
#define WIDE_CONFIRM_MS 10

struct fpv_slot {
	void *buffer;
	dma_addr_t addr;
};

struct fpv_capture {
	struct miscdevice misc;
	struct mutex mutex;
	struct kref refs;
	struct completion complete;
	void __iomem *regs;
	struct dma_chan *chan;
	struct device *dma_dev;
	void *buffer;
	dma_addr_t dma_addr;
	struct fpv_capture_config config;
	u32 auto_mask;
	u32 pixel_format;
	u32 version, features;
	struct fpv_slot slots[FPV_STREAM_SLOTS];
	spinlock_t stream_lock;
	wait_queue_head_t stream_wait;
	unsigned int head, queued;
	u32 stream_expected, stream_height, packet_error, packet_footer;
	size_t stream_len;
	int stream_error;
	/* Session is owned by mutex, arm/queue/error by stream_lock. A
	 * reading slot stays queued until copy_to_user returns. */
	bool stream_session, stream_armed;
	bool opened, gone, broken, dma_stop_failed;
};

static bool fpv_has_wide(const struct fpv_capture *fpv)
{
	return fpv->version == 8 || (fpv->features & FEATURE_WIDE);
}

static bool fpv_stream_holds_standard(const struct fpv_capture *fpv)
{
	return (fpv->features & FEATURE_WIDE_HOLD) &&
	       fpv->pixel_format == FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE;
}

static int fpv_stream_start(struct fpv_capture *fpv);

static void fpv_free(struct kref *ref)
{
	kfree(container_of(ref, struct fpv_capture, refs));
}

static int fpv_wait_idle(struct fpv_capture *fpv)
{
	u32 value;

	return readl_poll_timeout(fpv->regs + REG_STATUS, value,
		!(value & STATUS_BUSY) && (value & STATUS_READY), 20, 100000);
}

/* Idle may still describe the state preceding a command. Confirm the
 * transaction's state and epoch before allowing RF access or frame capture.
 * A command which left both unchanged may be retried; an unexpected epoch
 * is never accepted or retried as a different tuning transaction. */
static int fpv_tune_command(struct fpv_capture *fpv, u32 command,
                           u32 expected_tune, u32 expected_epoch)
{
	u32 value, previous_epoch = expected_epoch - expected_tune;
	int attempt, ret;

	for (attempt = 0; attempt < 3; attempt++) {
		ret = fpv_wait_idle(fpv);
		if (ret)
			return ret;
		if (attempt) {
			value = readl(fpv->regs + REG_TUNE);
			if (value == expected_tune &&
			    readl(fpv->regs + REG_EPOCH) == expected_epoch)
				return fpv_wait_idle(fpv);
			if (value != !expected_tune ||
			    readl(fpv->regs + REG_EPOCH) != previous_epoch)
				return -ESTALE;
		}
		writel(command, fpv->regs + REG_COMMAND);
		ret = readl_poll_timeout(fpv->regs + REG_TUNE, value,
			value == expected_tune, 20, 100000);
		if (!ret) {
			ret = fpv_wait_idle(fpv);
			if (ret)
				return ret;
			return readl(fpv->regs + REG_EPOCH) == expected_epoch ?
				0 : -ESTALE;
		}
		if (readl(fpv->regs + REG_EPOCH) != previous_epoch)
			return -ESTALE;
		pr_warn_ratelimited("fpv-capture: command %#x not acknowledged "
			"(tune=%u epoch=%u status=%#x), attempt %u/3\n",
			command, readl(fpv->regs + REG_TUNE),
			readl(fpv->regs + REG_EPOCH),
			readl(fpv->regs + REG_STATUS), attempt + 1);
	}
	return ret;
}

/* Snapshot commands are exclusive. Both a previous pending handshake and
 * this request consume the same interruptible deadline, including no-clock
 * operation. No snapshot is requested during probe. */
static int fpv_snapshot_wait(struct fpv_capture *fpv, unsigned long deadline)
{
	for (;;) {
		if (signal_pending(current))
			return -ERESTARTSYS;
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		/* ABI9 snapshots use a separate mailbox and need not wait
		 * for TLAST. Keep legacy snapshot timing outside a stream. */
		if (!(readl(fpv->regs + REG_STATUS) &
		      (fpv->stream_session ? STATUS_SNAPSHOT_PENDING : STATUS_BUSY)))
			return 0;
		usleep_range(1000, 2000);
	}
}

/* Packets already in DDR predate the current snapshot. Reject the whole
 * queue if the detector changed, even when both ends see the same standard. */
static void fpv_stream_check_source(struct fpv_capture *fpv, u32 state, u32 lock_mask)
{
	unsigned int ch = fpv->config.channel;
	unsigned long flags;
	bool auto_standard = fpv->auto_mask & BIT(ch);
	bool detected = state & FPV_CAPTURE_DETECT_VALID;
	bool wide_ok;

	if (!fpv->stream_session)
		return;
	wide_ok = fpv->pixel_format != FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE ||
		  (readl(fpv->regs + REG_WIDE_SOURCE) & (WIDE_ACTIVE | WIDE_STREAM_FAULT)) ==
		  WIDE_ACTIVE;
	if (fpv_stream_holds_standard(fpv)) {
		if (wide_ok && (!auto_standard || !detected ||
		    !((state ^ fpv->stream_expected) & FPV_CAPTURE_DETECT_NTSC)))
			return;
	} else if (wide_ok && (lock_mask & BIT(ch)) &&
		   (!auto_standard || (detected &&
		    (state & (GENMASK(31, 8) | FPV_CAPTURE_DETECT_NTSC)) == fpv->stream_expected))) {
		return;
	}
	spin_lock_irqsave(&fpv->stream_lock, flags);
	fpv->stream_armed = false;
	if (!fpv->stream_error)
		fpv->stream_error = -ENOLINK;
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
}

static int fpv_snapshot(struct fpv_capture *fpv,
			struct fpv_capture_detect *detect,
			unsigned long deadline)
{
	int i, ret;

	ret = fpv_snapshot_wait(fpv, deadline);
	if (ret)
		return ret;
	writel(CMD_SNAPSHOT, fpv->regs + REG_COMMAND);
	ret = fpv_snapshot_wait(fpv, deadline);
	if (ret)
		return ret;
	detect->auto_mask = fpv->auto_mask;
	/* The AXI copies remain stable until another snapshot command. */
	for (i = 0; i < 4; i++) {
		detect->channel[i].state = readl(fpv->regs + REG_DETECT + 12 * i);
		detect->channel[i].field_samples = readl(fpv->regs + REG_DETECT + 12 * i + 4);
		detect->channel[i].line_samples = readl(fpv->regs + REG_DETECT + 12 * i + 8);
	}
	return 0;
}

static int fpv_detect_standard(struct fpv_capture *fpv, u32 *state,
			       unsigned long deadline)
{
	struct fpv_capture_detect detect;
	int ret;

	for (;;) {
		ret = fpv_snapshot(fpv, &detect, deadline);
		if (ret)
			return ret;
		*state = detect.channel[fpv->config.channel].state;
		/* detected_valid is the detector's stable classification. LOCK is
		 * decoder lock, independently required before arming DMA. */
		if ((*state & FPV_CAPTURE_DETECT_VALID) &&
		    (readl(fpv->regs + REG_LOCK) & BIT(fpv->config.channel)))
			return 0;
		usleep_range(1000, 2000);
	}
}

static int fpv_recover(struct fpv_capture *fpv)
{
	unsigned long flags;
	int ret;

	/* Serialize against the completion callback's submit/credit pair.
	 * Drop the lock before terminating, which synchronizes that callback. */
	spin_lock_irqsave(&fpv->stream_lock, flags);
	fpv->stream_armed = false;
	fpv->stream_error = -ECANCELED;
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
	ret = dmaengine_terminate_sync(fpv->chan);
	fpv->dma_stop_failed = !!ret;
	if (ret) {
		fpv->broken = true;
		return ret;
	}
	/* No callback can access these slots after successful synchronization. */
	fpv->stream_session = false;
	fpv->head = 0;
	fpv->queued = 0;
	writel(CMD_ABORT, fpv->regs + REG_COMMAND);
	ret = fpv_wait_idle(fpv);
	fpv->broken = !!ret;
	return ret;
}

static int fpv_apply(struct fpv_capture *fpv,
		     const struct fpv_capture_config *cfg, u32 auto_mask, u32 pixel_format)
{
	int i, ret = fpv_wait_idle(fpv);

	if (ret)
		return ret;
	writel(cfg->channel, fpv->regs + REG_CHANNEL);
	writel(cfg->standard_mask, fpv->regs + REG_STD);
	writel(cfg->enable_mask, fpv->regs + REG_ENABLE);
	writel(auto_mask, fpv->regs + REG_AUTO);
	for (i = 0; i < 4; i++)
		writel(cfg->cfo[i], fpv->regs + REG_CFO + 4 * i);
	if (fpv->version >= 7) {
		u32 mode = pixel_format >= FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE ? 3 : pixel_format;

		writel(mode, fpv->regs + REG_PIXEL_FORMAT);
	}
	writel(CMD_APPLY, fpv->regs + REG_COMMAND);
	return fpv_wait_idle(fpv);
}

static void fpv_done(void *arg)
{
	struct fpv_capture *fpv = arg;

	complete(&fpv->complete);
}

static int fpv_open(struct inode *inode, struct file *file)
{
	struct fpv_capture *fpv = container_of(file->private_data,
					     struct fpv_capture, misc);
	int ret = 0;

	mutex_lock(&fpv->mutex);
	if (fpv->gone)
		ret = -ENODEV;
	else if (fpv->opened)
		ret = -EBUSY;
	else {
		fpv->opened = true;
		kref_get(&fpv->refs);
		file->private_data = fpv;
	}
	mutex_unlock(&fpv->mutex);
	return ret;
}

static int fpv_release(struct inode *inode, struct file *file)
{
	struct fpv_capture *fpv = file->private_data;

	mutex_lock(&fpv->mutex);
	if (!fpv->gone && fpv->stream_session)
		fpv_recover(fpv);
	fpv->opened = false;
	mutex_unlock(&fpv->mutex);
	kref_put(&fpv->refs, fpv_free);
	return 0;
}

static long fpv_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct fpv_capture *fpv = file->private_data;
	struct fpv_capture_config cfg;
	struct fpv_capture_config_v2 cfg_v2 = {};
	struct fpv_capture_config_v3 cfg_v3 = {};
	struct fpv_capture_detect detect;
	struct fpv_capture_info info = {};
	struct fpv_capture_tune tune;
	struct fpv_capture_scan_status scan = {};
	u32 flags, pixel_format = FPV_CAPTURE_PIXEL_FORMAT_GRAY8;
	int i, ret;

	if (mutex_lock_interruptible(&fpv->mutex))
		return -ERESTARTSYS;
	ret = -ENODEV;
	if (fpv->gone)
		goto out;
	ret = -ENOTTY;
	if (cmd == FPV_CAPTURE_CONFIG || cmd == FPV_CAPTURE_CONFIG_V2 ||
	    cmd == FPV_CAPTURE_CONFIG_V3) {
		ret = -EFAULT;
		if (cmd == FPV_CAPTURE_CONFIG_V3) {
			if (copy_from_user(&cfg_v3, (void __user *)arg, sizeof(cfg_v3)))
				goto out;
			cfg_v2 = cfg_v3.config;
			cfg = cfg_v2.config;
			pixel_format = cfg_v3.pixel_format;
		} else if (cmd == FPV_CAPTURE_CONFIG_V2) {
			if (copy_from_user(&cfg_v2, (void __user *)arg, sizeof(cfg_v2)))
				goto out;
			cfg = cfg_v2.config;
		} else if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg))) {
			goto out;
		}
		/* The original ABI always selects manual standards, even if the
		 * previous caller configured automatic detection. */
		ret = -EINVAL;
		if (pixel_format > FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN ||
		    cfg.channel > 3 || cfg.standard_mask > 15 ||
		    cfg.enable_mask > 15 || cfg_v2.auto_mask > 15 ||
		    !(cfg.enable_mask & BIT(cfg.channel)) ||
		    cfg.timeout_ms < 100 || cfg.timeout_ms > 5000)
			goto out;
		for (i = 0; i < 4; i++)
			if (cfg.cfo[i] > 0xffff)
				goto out;
		if ((pixel_format != FPV_CAPTURE_PIXEL_FORMAT_GRAY8 && fpv->version < 7) ||
		    (pixel_format >= FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE && !fpv_has_wide(fpv))) {
			ret = -EOPNOTSUPP;
			goto out;
		}
		if (fpv->broken || fpv->stream_session) {
			ret = fpv_recover(fpv);
			if (ret)
				goto out;
		}
		ret = fpv_apply(fpv, &cfg, cfg_v2.auto_mask, pixel_format);
		if (!ret) {
			fpv->config = cfg;
			fpv->auto_mask = cfg_v2.auto_mask;
			fpv->pixel_format = pixel_format;
		} else {
			fpv->broken = true;
		}
	} else if (cmd == FPV_CAPTURE_TUNE) {
        ret = -EOPNOTSUPP;
        if (fpv->version < 6)
            goto out;
        ret = -EFAULT;
        if (copy_from_user(&tune, (void __user *)arg, sizeof(tune)))
            goto out;
        if (tune.action == FPV_CAPTURE_TUNE_BEGIN) {
            ret = -EBUSY;
            if (readl(fpv->regs + REG_TUNE))
                goto out;
            tune.epoch = readl(fpv->regs + REG_EPOCH) + 1;
            ret = fpv_recover(fpv);
            if (ret)
                goto out;
            ret = fpv_tune_command(fpv, CMD_BEGIN_TUNE, 1, tune.epoch);
        } else if (tune.action == FPV_CAPTURE_TUNE_COMMIT) {
            ret = -EINVAL;
            if (!readl(fpv->regs + REG_TUNE))
                goto out;
            tune.epoch = readl(fpv->regs + REG_EPOCH);
            ret = fpv_tune_command(fpv, CMD_COMMIT_TUNE, 0, tune.epoch);
        } else {
            ret = -EINVAL;
            goto out;
        }
        if (ret) {
            fpv->broken = true;
            goto out;
        }
        tune.epoch = readl(fpv->regs + REG_EPOCH);
        ret = copy_to_user((void __user *)arg, &tune, sizeof(tune)) ? -EFAULT : 0;
    } else if (cmd == FPV_CAPTURE_SCAN_STATUS) {
        ret = -EOPNOTSUPP;
        if (fpv->version < 6)
            goto out;
        ret = fpv_snapshot(fpv, &scan.detect,
            jiffies + msecs_to_jiffies(fpv->config.timeout_ms));
        if (ret)
            goto out;
        scan.epoch = readl(fpv->regs + REG_SNAP_EPOCH);
        flags = readl(fpv->regs + REG_SNAP_FLAGS);
        scan.tuning = (flags >> 8) & 1;
        scan.lock_mask = flags & 15;
        scan.fault_mask = (flags >> 4) & 15;
        for (i = 0; i < 4; i++) {
            scan.quality[i].counts = readl(fpv->regs + REG_QUALITY + 8*i);
            scan.quality[i].intervals = readl(fpv->regs + REG_QUALITY + 8*i + 4);
        }
        fpv_stream_check_source(fpv, scan.detect.channel[fpv->config.channel].state,
                                  scan.lock_mask);
        ret = copy_to_user((void __user *)arg, &scan, sizeof(scan)) ? -EFAULT : 0;
    } else if (cmd == FPV_CAPTURE_GET_CONFIG) {
		ret = copy_to_user((void __user *)arg, &fpv->config, sizeof(fpv->config)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_GET_CONFIG_V3) {
		cfg_v3.config.config = fpv->config;
		cfg_v3.config.auto_mask = fpv->auto_mask;
		cfg_v3.pixel_format = fpv->pixel_format;
		ret = copy_to_user((void __user *)arg, &cfg_v3, sizeof(cfg_v3)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_GET_CONFIG_V2) {
		cfg_v2.config = fpv->config;
		cfg_v2.auto_mask = fpv->auto_mask;
		ret = copy_to_user((void __user *)arg, &cfg_v2, sizeof(cfg_v2)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_DETECT) {
		ret = fpv_snapshot(fpv, &detect,
			jiffies + msecs_to_jiffies(fpv->config.timeout_ms));
		if (!ret)
			ret = copy_to_user((void __user *)arg, &detect, sizeof(detect)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_GET_CAPS) {
		u32 caps = fpv_has_wide(fpv) ? FPV_CAPTURE_CAP_SCAN_WIDE : 0;

		if (fpv->features & FEATURE_CONTINUOUS)
			caps |= FPV_CAPTURE_CAP_CONTINUOUS;
		if ((caps & FPV_CAPTURE_CAP_CONTINUOUS) &&
		    (fpv->features & FEATURE_WIDE_HOLD))
			caps |= FPV_CAPTURE_CAP_WIDE_HOLD;

		ret = copy_to_user((void __user *)arg, &caps, sizeof(caps)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_GET_PACKET_ERROR) {
		unsigned long flags;
		u32 reason;

		spin_lock_irqsave(&fpv->stream_lock, flags);
		reason = fpv->packet_error;
		spin_unlock_irqrestore(&fpv->stream_lock, flags);
		ret = copy_to_user((void __user *)arg, &reason, sizeof(reason)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_GET_PACKET_FOOTER) {
		unsigned long flags;
		u32 footer, reason;

		spin_lock_irqsave(&fpv->stream_lock, flags);
		reason = fpv->packet_error;
		footer = fpv->packet_footer;
		spin_unlock_irqrestore(&fpv->stream_lock, flags);
		ret = -ENODATA;
		if (reason == FPV_CAPTURE_PACKET_FOOTER)
			ret = copy_to_user((void __user *)arg, &footer, sizeof(footer)) ? -EFAULT : 0;
	} else if (cmd == FPV_CAPTURE_STREAM_START) {
		ret = fpv_stream_start(fpv);
	} else if (cmd == FPV_CAPTURE_STREAM_STOP) {
		ret = fpv->stream_session ? fpv_recover(fpv) : 0;
	} else if (cmd == FPV_CAPTURE_INFO) {
		info.status = readl(fpv->regs + REG_STATUS);
		info.lock_mask = readl(fpv->regs + REG_LOCK);
		info.fault_mask = readl(fpv->regs + REG_FAULT);
		info.last_error = readl(fpv->regs + REG_ERROR);
		for (i = 0; i < 4; i++)
			info.frame_count[i] = readl(fpv->regs + REG_FRAMES + 4 * i);
		ret = copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}
out:
	mutex_unlock(&fpv->mutex);
	return ret;
}

static u32 fpv_packet_error(struct fpv_capture *fpv, const u8 *p,
			     size_t len, u32 height, u32 standard)
{
	u32 meta, expected, payload;
	bool color = fpv->pixel_format != FPV_CAPTURE_PIXEL_FORMAT_GRAY8;

	/* Validate bounds before any header or trailer access. Shape/format also
	 * determine the armed transfer length, never untrusted packet words. */
	if (!p || fpv->config.channel > 3 || standard > 1 ||
	    height != (standard ? 480U : 576U) ||
	    fpv->pixel_format > FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN ||
	    (fpv->pixel_format >= FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE && !fpv_has_wide(fpv)) ||
	    (color && fpv->version < 7))
		return FPV_CAPTURE_PACKET_LENGTH;
	payload = 720U * height * (color ? 2U : 1U);
	if (len != payload + 20U || len > FPV_CAPTURE_MAX_PACKET_BYTES)
		return FPV_CAPTURE_PACKET_LENGTH;
	meta = get_unaligned_le32(p + 4);
	expected = ((color ? 3U : 2U) << 24) | (color ? BIT(19) : 0) |
		(fpv->config.channel << 17) | (standard << 16);
	if (get_unaligned_le32(p) != 0x46505647)
		return FPV_CAPTURE_PACKET_MAGIC;
	if ((meta & 0xffff0000) != expected)
		return FPV_CAPTURE_PACKET_TAG;
	if (get_unaligned_le32(p + 8) != ((720U << 16) | height) ||
	    get_unaligned_le32(p + 12) != payload / 4)
		return FPV_CAPTURE_PACKET_SHAPE;
	fpv->packet_footer = get_unaligned_le32(p + len - 4);
	if ((fpv->packet_footer & 0xffffff00) != 0x454e4400)
		return FPV_CAPTURE_PACKET_FOOTER;
	if ((fpv->packet_footer & 0xff) == 0x40)
		return FPV_CAPTURE_PACKET_REJECTED;
	if (fpv->packet_footer & 0xff)
		return FPV_CAPTURE_PACKET_FOOTER;
	return FPV_CAPTURE_PACKET_OK;
}

static void fpv_report_packet_error(struct fpv_capture *fpv)
{
	if (fpv->packet_error == FPV_CAPTURE_PACKET_FOOTER)
		pr_warn_ratelimited("fpv-capture: invalid frame footer %#010x (channel %u)\n",
				    fpv->packet_footer, fpv->config.channel);
}

static int fpv_wait_wide(struct fpv_capture *fpv, unsigned long deadline)
{
	unsigned long warm = 0;
	bool warming = false;

	for (;;) {
		u32 status;

		if (signal_pending(current))
			return -ERESTARTSYS;
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		status = readl(fpv->regs + REG_STATUS);
		if (!(status & STATUS_BUSY) && (status & STATUS_READY) &&
		    (readl(fpv->regs + REG_WIDE_SOURCE) & WIDE_ACTIVE)) {
			if (!warming)
				warm = jiffies + msecs_to_jiffies(WIDE_WARMUP_MS);
			else if (time_after_eq(jiffies, warm))
				return 0;
			warming = true;
		} else {
			warming = false;
		}
		usleep_range(1000, 2000);
	}
}

/* The radio mux freezes at START, but may unlock again before AXI drains
 * TLAST. Sample after command ack and early in capture: 10 ms is shorter
 * than even one active field, and a shortened error packet cannot validate. */
static int fpv_confirm_wide(struct fpv_capture *fpv, u64 until_ns,
			    unsigned long deadline)
{
	for (;;) {
		u32 status;

		if (signal_pending(current))
			return -ERESTARTSYS;
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		if (ktime_get_ns() >= until_ns)
			return -ENOLINK;
		status = readl(fpv->regs + REG_STATUS);
		if ((status & (STATUS_CAPTURE_BUSY | STATUS_COMMAND_PENDING)) == STATUS_CAPTURE_BUSY) {
			u32 source = readl(fpv->regs + REG_WIDE_SOURCE);

			/* TLAST may have arrived between the two MMIO reads. */
			if (!(readl(fpv->regs + REG_STATUS) & STATUS_CAPTURE_BUSY) ||
			    ktime_get_ns() >= until_ns || !(source & WIDE_ACTIVE))
				return -ENOLINK;
			return 0;
		}
		usleep_range(1000, 2000);
	}
}

static void fpv_stream_done(void *arg, const struct dmaengine_result *result);

/* Called with stream_lock. Simple mode must never see multiple pending
 * descriptors; submitting from completion avoids waiting for a read(). */
static int fpv_stream_arm(struct fpv_capture *fpv)
{
	struct dma_async_tx_descriptor *desc;
	struct fpv_slot *slot;
	unsigned int tail;
	u32 status;
	int ret;

	if (!fpv->stream_armed || fpv->queued == FPV_STREAM_SLOTS)
		return 0;
	status = readl(fpv->regs + REG_STATUS);
	if (!(status & STATUS_READY) || (status & STATUS_TRANSFER_PENDING))
		return -EIO;
	tail = (fpv->head + fpv->queued) % FPV_STREAM_SLOTS;
	slot = &fpv->slots[tail];
	/* Short TLAST cannot validate an old trailer. Clear just the packet
	 * guards, not the 0.8 MiB payload, on the completion fast path. */
	memset(slot->buffer, 0, 4);
	memset((u8 *)slot->buffer + fpv->stream_len - 4, 0, 4);
	dma_wmb();
	desc = dmaengine_prep_slave_single(fpv->chan, slot->addr, fpv->stream_len,
			DMA_DEV_TO_MEM, DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return -EIO;
	desc->callback_result = fpv_stream_done;
	desc->callback_param = fpv;
	ret = dma_submit_error(dmaengine_submit(desc));
	if (ret)
		return ret;
	dma_async_issue_pending(fpv->chan);
	writel(CMD_CREDIT, fpv->regs + REG_COMMAND);
	return 0;
}

static void fpv_stream_done(void *arg, const struct dmaengine_result *result)
{
	struct fpv_capture *fpv = arg;
	unsigned long flags;
	unsigned int tail;
	int ret = -EIO;

	spin_lock_irqsave(&fpv->stream_lock, flags);
	if (!fpv->stream_armed)
		goto out;
	if (!result || result->result != DMA_TRANS_NOERROR || result->residue)
		goto fail;
	tail = (fpv->head + fpv->queued) % FPV_STREAM_SLOTS;
	dma_rmb();
	ret = -EBADMSG;
	fpv->packet_error = fpv_packet_error(fpv, fpv->slots[tail].buffer,
					   fpv->stream_len, fpv->stream_height,
					   fpv->stream_expected & 1);
	if (fpv->packet_error == FPV_CAPTURE_PACKET_REJECTED) {
		/* Held-wide rejects signal a source fault or a confirmed mode
		 * change. The PL latches the fault until the stream is aborted. */
		if (fpv_stream_holds_standard(fpv)) {
			ret = -ENOLINK;
			goto fail;
		}
		/* The FPGA completed a correctly sized frame but marked its video
		 * raster invalid. Drop this frame and immediately reuse its slot.
		 * Transport and packet-integrity failures still stop the stream. */
		ret = fpv_stream_arm(fpv);
		if (!ret)
			goto out;
		goto fail;
	}
	if (fpv->packet_error)
		goto fail;
	fpv->queued++;
	ret = fpv_stream_arm(fpv);
	if (!ret)
		goto out;
fail:
	fpv->stream_error = ret;
	fpv->stream_armed = false;
out:
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
	wake_up_interruptible(&fpv->stream_wait);
}

static int fpv_stream_start(struct fpv_capture *fpv)
{
	unsigned long deadline, flags;
	u32 state = 0, standard;
	int ret;

	if (!(fpv->features & FEATURE_CONTINUOUS))
		return -EOPNOTSUPP;
	if (fpv->pixel_format != FPV_CAPTURE_PIXEL_FORMAT_UYVY422 &&
	    fpv->pixel_format != FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE)
		return -EINVAL;
	if (fpv->stream_session || readl(fpv->regs + REG_TUNE))
		return -EBUSY;
	if (fpv->broken)
		return -EIO;
	deadline = jiffies + msecs_to_jiffies(fpv->config.timeout_ms);
	standard = (fpv->config.standard_mask >> fpv->config.channel) & 1;
	if (fpv->auto_mask & BIT(fpv->config.channel)) {
		ret = fpv_detect_standard(fpv, &state, deadline);
		if (ret)
			return ret;
		standard = state & FPV_CAPTURE_DETECT_NTSC;
	}
	ret = fpv_wait_idle(fpv);
	if (ret)
		return ret;
	/* Wait for wide acquisition before granting the first DMA credit.
	 * PL holds the selected source until the session stops. */
	if (fpv->pixel_format == FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE &&
	    !(readl(fpv->regs + REG_WIDE_SOURCE) & WIDE_ACTIVE))
		return -EAGAIN;
	fpv->stream_expected = (state & GENMASK(31, 8)) | standard;
	fpv->stream_height = standard ? FPV_CAPTURE_NTSC_HEIGHT : FPV_CAPTURE_PAL_HEIGHT;
	fpv->stream_len = FPV_CAPTURE_WIDTH * fpv->stream_height * 2U + 20U;
	writel(fpv->stream_expected, fpv->regs + REG_EXPECTED);
	writel(7, fpv->regs + REG_EVENTS);
	fpv->stream_session = true;
	spin_lock_irqsave(&fpv->stream_lock, flags);
	fpv->head = 0;
	fpv->queued = 0;
	fpv->stream_error = 0;
	fpv->stream_armed = true;
	ret = fpv_stream_arm(fpv);
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
	if (ret)
		fpv_recover(fpv);
	return ret;
}

static ssize_t fpv_stream_read(struct fpv_capture *fpv, char __user *buf, size_t count)
{
	struct fpv_capture_detect detect;
	unsigned long flags, timeout, deadline;
	bool was_full;
	ssize_t ret;
	int err;

	if (count < fpv->stream_len)
		return -EMSGSIZE;
	timeout = msecs_to_jiffies(fpv->config.timeout_ms);
	deadline = jiffies + timeout;
	ret = wait_event_interruptible_timeout(fpv->stream_wait,
		READ_ONCE(fpv->queued) || READ_ONCE(fpv->stream_error),
		timeout);
	/* No slot was taken: a restarted syscall may resume this stream. */
	if (ret < 0)
		return ret;
	if (!ret) {
		ret = -ETIMEDOUT;
		goto recover;
	}
	/* Standalone START/read callers must not depend on SCAN_STATUS to
	 * discard a stale queue, including while a full queue has no DMA. */
	if (!READ_ONCE(fpv->stream_error)) {
		ret = fpv_snapshot(fpv, &detect, deadline);
		if (ret == -ERESTARTSYS)
			return ret;
		if (ret)
			goto recover;
		fpv_stream_check_source(fpv, detect.channel[fpv->config.channel].state,
					readl(fpv->regs + REG_SNAP_FLAGS) & 15);
	}
	spin_lock_irqsave(&fpv->stream_lock, flags);
	ret = fpv->stream_error;
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
	if (ret)
		goto recover;

	/* The mutex serializes readers and session changes. Callback can
	 * append, but cannot reuse head while the copy is in progress. */
	ret = copy_to_user(buf, fpv->slots[fpv->head].buffer, fpv->stream_len) ?
		-EFAULT : (ssize_t)fpv->stream_len;
	spin_lock_irqsave(&fpv->stream_lock, flags);
	was_full = fpv->queued == FPV_STREAM_SLOTS;
	fpv->head = (fpv->head + 1) % FPV_STREAM_SLOTS;
	fpv->queued--;
	err = fpv->stream_error;
	if (!err && was_full)
		err = fpv_stream_arm(fpv);
	if (err) {
		fpv->stream_error = err;
		fpv->stream_armed = false;
	}
	spin_unlock_irqrestore(&fpv->stream_lock, flags);
	if (!err)
		return ret;
	ret = err;
recover:
	fpv_recover(fpv);
	/* The completion path only saves the trailer while holding stream_lock. */
	if (ret == -EBADMSG)
		fpv_report_packet_error(fpv);
	return ret;
}

static ssize_t fpv_read(struct file *file, char __user *buf, size_t count,
			loff_t *position)
{
	struct fpv_capture *fpv = file->private_data;
	struct dma_async_tx_descriptor *desc;
	dma_cookie_t cookie;
	unsigned long deadline, remaining;
	long waited;
	ssize_t ret;
	u64 confirm_until = 0;
	u32 height, standard, state = 0;
	size_t len;
	bool strict_wide;

	if (file->f_flags & O_NONBLOCK)
		return -EOPNOTSUPP;
	if (mutex_lock_interruptible(&fpv->mutex))
		return -ERESTARTSYS;
	ret = -ENODEV;
	if (fpv->gone)
		goto out;
	ret = -EBUSY;
	if (fpv->version >= 6 && readl(fpv->regs + REG_TUNE))
		goto out;
	ret = -EIO;
	if (fpv->broken)
		goto out;
	if (fpv->stream_session) {
		ret = fpv_stream_read(fpv, buf, count);
		goto out;
	}
	strict_wide = fpv->pixel_format == FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN ||
		      (fpv->version >= 9 &&
		       fpv->pixel_format == FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE);
	deadline = jiffies + msecs_to_jiffies(fpv->config.timeout_ms);
	standard = (fpv->config.standard_mask >> fpv->config.channel) & 1;
	if (fpv->auto_mask & BIT(fpv->config.channel)) {
		ret = fpv_detect_standard(fpv, &state, deadline);
		if (ret)
			goto out;
		standard = state & FPV_CAPTURE_DETECT_NTSC;
	}
	height = standard ? 480 : 576;
	len = 720U * height *
		(fpv->pixel_format != FPV_CAPTURE_PIXEL_FORMAT_GRAY8 ? 2U : 1U) + 20U;
	ret = -EMSGSIZE;
	if (len > FPV_CAPTURE_MAX_PACKET_BYTES || count < len)
		goto out;
	if (strict_wide) {
		ret = fpv_wait_wide(fpv, deadline);
		if (ret)
			goto out;
	} else {
		ret = fpv_wait_idle(fpv);
		if (ret)
			goto recover;
	}
	/* Only the generation and expected standard belong in this token.
	 * PL rechecks it in radio; a stale or lost source produces a fixed-size
	 * error packet rather than changing the armed DMA transfer length. */
	writel((state & GENMASK(31, 8)) | standard, fpv->regs + REG_EXPECTED);
	/* A premature TLAST must not accidentally validate an older trailer. */
	memset(fpv->buffer, 0, len);
	reinit_completion(&fpv->complete);
	desc = dmaengine_prep_slave_single(fpv->chan, fpv->dma_addr, len,
			DMA_DEV_TO_MEM, DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	ret = -EIO;
	if (!desc)
		goto recover;
	desc->callback = fpv_done;
	desc->callback_param = fpv;
	cookie = dmaengine_submit(desc);
	ret = dma_submit_error(cookie);
	if (ret)
		goto recover;
	if (signal_pending(current)) {
		ret = -ERESTARTSYS;
		goto recover;
	}
	if (time_after_eq(jiffies, deadline)) {
		ret = -ETIMEDOUT;
		goto recover;
	}
	if (strict_wide && !(readl(fpv->regs + REG_WIDE_SOURCE) & WIDE_ACTIVE)) {
		ret = -ENOLINK;
		goto recover;
	}
	dma_async_issue_pending(fpv->chan);
	/* Ordered MMIO START follows provider programming of S2MM buffer/length. */
	writel(7, fpv->regs + REG_EVENTS);
	if (strict_wide)
		confirm_until = ktime_get_ns() + WIDE_CONFIRM_MS * NSEC_PER_MSEC;
	writel(CMD_START, fpv->regs + REG_COMMAND);
	if (strict_wide) {
		ret = fpv_confirm_wide(fpv, confirm_until, deadline);
		if (ret)
			goto recover;
	}
	remaining = jiffies;
	remaining = time_before(remaining, deadline) ? deadline - remaining : 0;
	waited = wait_for_completion_interruptible_timeout(&fpv->complete, remaining);
	if (waited <= 0) {
		ret = waited < 0 ? waited : -ETIMEDOUT;
		goto recover;
	}
	ret = -EIO;
	if (dma_async_is_tx_complete(fpv->chan, cookie, NULL, NULL) != DMA_COMPLETE)
		goto recover;
	ret = fpv_wait_idle(fpv);
	if (ret)
		goto recover;
	dma_rmb();
	ret = -EBADMSG;
	fpv->packet_error = fpv_packet_error(fpv, fpv->buffer, len, height, standard);
	if (fpv->packet_error) {
		fpv_report_packet_error(fpv);
		goto recover;
	}
	ret = copy_to_user(buf, fpv->buffer, len) ? -EFAULT : (ssize_t)len;
	goto out;
recover:
	/* Keep original error; broken prevents reuse when recovery itself fails. */
	fpv_recover(fpv);
out:
	mutex_unlock(&fpv->mutex);
	return ret;
}

static const struct file_operations fpv_fops = {
	.owner = THIS_MODULE,
	.open = fpv_open,
	.release = fpv_release,
	.read = fpv_read,
	.unlocked_ioctl = fpv_ioctl,
	.llseek = no_llseek,
};

static void fpv_free_stream_slots(struct fpv_capture *fpv)
{
	unsigned int i;

	/* Slot zero aliases the existing snapshot buffer. */
	for (i = 1; i < FPV_STREAM_SLOTS; i++) {
		if (fpv->slots[i].buffer)
			dma_free_coherent(fpv->dma_dev, FPV_CAPTURE_MAX_PACKET_BYTES,
				fpv->slots[i].buffer, fpv->slots[i].addr);
		fpv->slots[i].buffer = NULL;
	}
}

static void fpv_alloc_stream_slots(struct fpv_capture *fpv, struct device *dev)
{
	unsigned int i;

	if (!(fpv->features & FEATURE_CONTINUOUS))
		return;
	fpv->slots[0] = (struct fpv_slot) { fpv->buffer, fpv->dma_addr };
	for (i = 1; i < FPV_STREAM_SLOTS; i++) {
		fpv->slots[i].buffer = dma_alloc_coherent(fpv->dma_dev,
			FPV_CAPTURE_MAX_PACKET_BYTES, &fpv->slots[i].addr, GFP_KERNEL);
		if (!fpv->slots[i].buffer) {
			fpv_free_stream_slots(fpv);
			fpv->features &= ~FEATURE_CONTINUOUS;
			dev_warn(dev, "no DDR queue memory, using snapshot capture\n");
			return;
		}
	}
}

static int fpv_probe(struct platform_device *pdev)
{
	struct fpv_capture *fpv;
	int ret;

	fpv = kzalloc(sizeof(*fpv), GFP_KERNEL);
	if (!fpv)
		return -ENOMEM;
	mutex_init(&fpv->mutex);
	kref_init(&fpv->refs);
	init_completion(&fpv->complete);
	spin_lock_init(&fpv->stream_lock);
	init_waitqueue_head(&fpv->stream_wait);
	fpv->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(fpv->regs)) {
		ret = PTR_ERR(fpv->regs);
		goto free;
	}
	fpv->version = readl(fpv->regs + REG_VERSION);
	if (readl(fpv->regs + REG_ID) != 0x46505632 ||
	    (fpv->version < 5 || fpv->version > 9)) {
		ret = -ENODEV;
		goto free;
	}
	if (fpv->version >= 9)
		fpv->features = readl(fpv->regs + REG_FEATURES);
	fpv->chan = dma_request_chan(&pdev->dev, "rx");
	if (IS_ERR(fpv->chan)) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(fpv->chan), "rx DMA unavailable\n");
		goto free;
	}
	fpv->dma_dev = dmaengine_get_dma_device(fpv->chan);
	fpv->buffer = dma_alloc_coherent(fpv->dma_dev, FPV_CAPTURE_MAX_PACKET_BYTES,
					&fpv->dma_addr, GFP_KERNEL);
	if (!fpv->buffer) {
		ret = -ENOMEM;
		goto release_dma;
	}
	fpv_alloc_stream_slots(fpv, &pdev->dev);
	fpv->config = (struct fpv_capture_config) {
		.channel = 0, .standard_mask = 0, .enable_mask = 15,
		.timeout_ms = 1500, .cfo = {0xa000, 0xe000, 0x2000, 0x6000},
	};
	fpv->auto_mask = 15;
	/* Status is polled through INFO. Control IRQ is reserved for a later
	 * notification interface; DMA completion uses the DMAengine IRQ. */
	writel(0, fpv->regs + REG_MASK);
	/* AD9361/radio clock is initialized manually after boot. Probe must not
	 * require that clock: first CONFIG performs reset/apply after RF init. */
	fpv->broken = true;
	fpv->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR, .name = "fpv-capture",
		.fops = &fpv_fops, .parent = &pdev->dev,
	};
	ret = misc_register(&fpv->misc);
	if (ret)
		goto free_buffer;
	platform_set_drvdata(pdev, fpv);
	return 0;
free_buffer:
	fpv_free_stream_slots(fpv);
	dma_free_coherent(fpv->dma_dev, FPV_CAPTURE_MAX_PACKET_BYTES, fpv->buffer, fpv->dma_addr);
release_dma:
	dma_release_channel(fpv->chan);
free:
	kref_put(&fpv->refs, fpv_free);
	return ret;
}

static int fpv_remove(struct platform_device *pdev)
{
	struct fpv_capture *fpv = platform_get_drvdata(pdev);
	int ret;

	misc_deregister(&fpv->misc);
	mutex_lock(&fpv->mutex);
	fpv->gone = true;
	ret = fpv_recover(fpv);
	if (ret && fpv->dma_stop_failed) {
		dmaengine_synchronize(fpv->chan);
		dev_err(&pdev->dev, "DMA reset failed; retaining owned DDR buffers\n");
		goto unlock;
	}
	fpv_free_stream_slots(fpv);
	/* Surviving descriptors retain software state only. Releasing while the
	 * platform device is still alive also removes DMA core sysfs links. */
	dma_free_coherent(fpv->dma_dev, FPV_CAPTURE_MAX_PACKET_BYTES, fpv->buffer,
			  fpv->dma_addr);
	dma_release_channel(fpv->chan);
unlock:
	mutex_unlock(&fpv->mutex);
	kref_put(&fpv->refs, fpv_free);
	return 0;
}

static const struct of_device_id fpv_of_match[] = {
	{ .compatible = "fpv,e200-capture-1.0" }, {}
};
MODULE_DEVICE_TABLE(of, fpv_of_match);
static struct platform_driver fpv_driver = {
	.probe = fpv_probe, .remove = fpv_remove,
	.driver = { .name = "e200-fpv-capture", .of_match_table = fpv_of_match },
};
module_platform_driver(fpv_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("E200 shared-channel FPV DMA capture");
