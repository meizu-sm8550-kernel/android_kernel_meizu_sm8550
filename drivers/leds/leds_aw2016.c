// SPDX-License-Identifier: GPL-2.0-only
/* AWINIC AW2016 RGB LED driver for the Meizu aw_light interface. */
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/kref.h>
#include <linux/leds.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define AW_RESET	0x00
#define AW_GCR1		0x01
#define AW_GCR2		0x04
#define AW_LEDEN	0x30
#define AW_LCFG(ch)	(0x31 + (ch))
#define AW_PWM(ch)	(0x34 + (ch))
#define AW_T0(ch)	(0x37 + 3 * (ch))
#define AW_T1(ch)	(0x38 + 3 * (ch))
#define AW_SYNC		BIT(3)
#define AW_RGB		GENMASK(2, 0)
#define AW_ACTIVE	0x03
#define AW_STANDBY	0x02
#define AW_BREATH_EFFECT	0x2016

struct aw2016 {
	struct i2c_client *client;
	struct miscdevice misc;
	struct led_classdev cdev;
	struct mutex lock;
	struct kref ref;
	struct work_struct effect_work;
	unsigned int effect_id;
	u8 rgb[3];
	u8 imax[3];
	u8 sync_imax;
	u8 led_current;
	u8 timing[4];
	bool log_io;
};

/* aw_light effect IDs select per-channel LCFG register values. */
static const u8 aw2016_colors[][3] = {
	{ 0, 0, 0 },		/* off */
	{ 0xff, 0xff, 0xff },	/* pure white */
	{ 0xff, 0, 0 },		/* pure red */
	{ 0, 0xff, 0 },		/* pure green */
	{ 0, 0, 0xff },		/* pure blue */
	{ 0xff, 0xff, 0xff },	/* factory test */
	{ 0xf4, 0xf8, 0xf4 },	/* white */
	{ 0xf6, 0, 0 },		/* red */
	{ 0, 0xf4, 0 },		/* green */
	{ 0, 0xfa, 0xfa },	/* blue */
	{ 0xfa, 0xf4, 0 },	/* orange */
	{ 0xf8, 0xff, 0 },	/* yellow */
	{ 0xfa, 0xf5, 0xfa },	/* pink */
	{ 0xf2, 0xf5, 0 },	/* tender green */
	{ 0, 0xf9, 0xf3 },	/* purple */
	{ 0xf3, 0, 0xf8 },	/* cyan */
};

static int aw_read(struct aw2016 *aw, u8 reg)
{
	int i, ret;

	for (i = 0; i < 5; i++) {
		ret = i2c_smbus_read_byte_data(aw->client, reg);
		if (ret >= 0)
			break;
	}
	if (aw->log_io)
		dev_info(&aw->client->dev, "read %02x: %d\n", reg, ret);
	return ret;
}

static int aw_write(struct aw2016 *aw, u8 reg, u8 val)
{
	int i, ret;

	for (i = 0; i < 5; i++) {
		ret = i2c_smbus_write_byte_data(aw->client, reg, val);
		if (!ret)
			break;
	}
	if (aw->log_io)
		dev_info(&aw->client->dev, "write %02x=%02x: %d\n", reg, val, ret);
	return ret;
}

static int aw_enable(struct aw2016 *aw)
{
	int val = aw_read(aw, AW_GCR1);

	if (val < 0)
		return val;
	if (val & BIT(0))
		return 0;
	val = aw_write(aw, AW_GCR1, AW_ACTIVE);
	if (!val)
		usleep_range(2000, 2500);
	return val;
}

static int aw_channels(struct aw2016 *aw, u8 mask, bool enable)
{
	int val = aw_read(aw, AW_LEDEN);

	if (val < 0)
		return val;
	if (enable)
		val |= mask | AW_SYNC;
	else
		val &= ~(mask | AW_SYNC);
	return aw_write(aw, AW_LEDEN, val);
}

static int aw_stop(struct aw2016 *aw, u8 mask, bool restart)
{
	int ch, ret;

	for (ch = 0; ch < 3; ch++) {
		if (!(mask & BIT(ch)))
			continue;
		ret = aw_channels(aw, BIT(ch), false);
		if (ret)
			return ret;
		if (restart)
			usleep_range(1500, 2000);
	}
	if (restart)
		return 0;
	ret = aw_read(aw, AW_LEDEN);
	if (ret < 0)
		return ret;
	return ret ? 0 : aw_write(aw, AW_GCR1, AW_STANDBY);
}

static int aw_times(struct aw2016 *aw, int ch)
{
	int ret;

	ret = aw_write(aw, AW_T0(ch), aw->timing[0] << 4 | aw->timing[1]);
	if (ret)
		return ret;
	return aw_write(aw, AW_T1(ch), aw->timing[2] << 4 | aw->timing[3]);
}

/* All high-level programming sequences run under aw->lock. */
static int aw_effect(struct aw2016 *aw, unsigned int id)
{
	int ret, ch;

	ret = aw_enable(aw);
	if (ret)
		return ret;
	ret = aw_stop(aw, AW_RGB, id != 0);
	if (ret || !id)
		return ret;
	ret = aw_write(aw, AW_GCR2, aw->sync_imax);
	if (ret)
		return ret;
	for (ch = 0; ch < 3; ch++) {
		ret = aw_write(aw, AW_PWM(ch), 0xff);
		if (ret)
			return ret;
		ret = aw_write(aw, AW_LCFG(ch), aw2016_colors[id][ch]);
		if (ret)
			return ret;
		ret = aw_times(aw, ch);
		if (ret)
			return ret;
	}
	return aw_channels(aw, AW_RGB, true);
}

static void aw_effect_work(struct work_struct *work)
{
	struct aw2016 *aw = container_of(work, struct aw2016, effect_work);
	int ret;

	mutex_lock(&aw->lock);
	if (aw->client) {
		ret = aw_effect(aw, aw->effect_id);
		if (ret) {
			aw_write(aw, AW_GCR1, AW_STANDBY);
			dev_err(&aw->client->dev, "effect %u failed: %d\n", aw->effect_id, ret);
		}
	}
	mutex_unlock(&aw->lock);
}

static int aw_queue_effect(struct aw2016 *aw, unsigned long id)
{
	if (id >= ARRAY_SIZE(aw2016_colors))
		return -EINVAL;
	aw->effect_id = id;
	schedule_work(&aw->effect_work);
	return 0;
}

/* Finish an earlier HAL preset before applying a direct register change. */
static void aw_lock_after_effect(struct aw2016 *aw)
{
	flush_work(&aw->effect_work);
	mutex_lock(&aw->lock);
}

static int aw_blink(struct aw2016 *aw, u8 mask, bool on)
{
	bool white = mask == AW_RGB;
	int ch, ret;
	u8 cfg;

	ret = aw_enable(aw);
	if (ret)
		return ret;
	if (!on)
		return aw_stop(aw, mask, false);
	ret = aw_write(aw, AW_GCR2, white ? aw->sync_imax : aw->imax[__ffs(mask)]);
	if (ret)
		return ret;
	cfg = white ? (aw->led_current + 1) | 0x10 : aw->led_current | 0x18;
	for (ch = 0; ch < 3; ch++) {
		if (!(mask & BIT(ch)))
			continue;
		ret = aw_write(aw, AW_PWM(ch), aw->cdev.max_brightness);
		if (ret)
			return ret;
		ret = aw_times(aw, ch);
		if (ret)
			return ret;
		ret = aw_write(aw, AW_LCFG(ch), cfg);
		if (ret)
			return ret;
	}
	return aw_channels(aw, mask, true);
}

static int aw_manual(struct aw2016 *aw, int ch, u8 pwm, bool sync)
{
	int ret;

	ret = aw_write(aw, AW_GCR2, sync ? aw->sync_imax : aw->imax[ch]);
	if (ret)
		return ret;
	ret = aw_write(aw, AW_LCFG(ch), sync ? aw->led_current : aw->led_current | 0x0c);
	if (ret)
		return ret;
	ret = aw_write(aw, AW_PWM(ch), pwm);
	if (ret)
		return ret;
	return aw_channels(aw, BIT(ch), true);
}

static int aw_set_channel(struct aw2016 *aw, int ch, u8 value)
{
	int ret = aw_enable(aw);

	if (!ret) {
		if (value)
			ret = aw_manual(aw, ch, value, false);
		else
			ret = aw_stop(aw, BIT(ch), false);
	}
	if (!ret)
		aw->rgb[ch] = value;
	return ret;
}

static int aw_sync_rgb(struct aw2016 *aw, unsigned int rgb)
{
	u8 pwm[] = { rgb >> 16, rgb >> 8, rgb };
	int ch, ret;

	ret = aw_enable(aw);
	if (ret)
		return ret;
	if (!rgb) {
		ret = aw_stop(aw, AW_RGB, false);
	} else {
		for (ch = 0; ch < 3; ch++) {
			ret = aw_manual(aw, ch, pwm[ch], true);
			if (ret) {
				aw_stop(aw, AW_RGB, false);
				return ret;
			}
		}
	}
	if (!ret)
		memcpy(aw->rgb, pwm, sizeof(pwm));
	return ret;
}

static int aw_brightness_set(struct led_classdev *cdev, enum led_brightness value)
{
	struct aw2016 *aw = container_of(cdev, struct aw2016, cdev);
	int ret;

	aw_lock_after_effect(aw);
	ret = aw_sync_rgb(aw, value * 0x010101);
	mutex_unlock(&aw->lock);
	return ret;
}

static struct aw2016 *aw_from_led(struct device *dev)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);

	return container_of(cdev, struct aw2016, cdev);
}

static ssize_t effect_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	unsigned int id;
	int ret;

	ret = kstrtouint(buf, 10, &id);
	if (ret)
		return ret;
	mutex_lock(&aw->lock);
	ret = aw_queue_effect(aw, id);
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(effect);

static ssize_t blink_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	unsigned int id;
	int ret;

	if (kstrtouint(buf, 10, &id) || id > 4)
		return -EINVAL;
	aw_lock_after_effect(aw);
	ret = aw_blink(aw, id == 0 || id == 4 ? AW_RGB : BIT(id - 1), id != 0);
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(blink);

static ssize_t led_time_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw2016 *aw = aw_from_led(dev);
	ssize_t len;

	mutex_lock(&aw->lock);
	len = sysfs_emit(buf, "%u %u %u %u\n", aw->timing[0], aw->timing[1],
			 aw->timing[2], aw->timing[3]);
	mutex_unlock(&aw->lock);
	return len;
}

static ssize_t led_time_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	int t[4], i;

	if (sscanf(buf, "%d %d %d %d", &t[0], &t[1], &t[2], &t[3]) != 4)
		return -EINVAL;
	aw_lock_after_effect(aw);
	for (i = 0; i < ARRAY_SIZE(t); i++)
		aw->timing[i] = clamp(t[i], 0, 15);
	mutex_unlock(&aw->lock);
	return len;
}
static DEVICE_ATTR_RW(led_time);

static ssize_t rgb_brightness_show(struct device *dev, struct device_attribute *attr,
				   char *buf)
{
	struct aw2016 *aw = aw_from_led(dev);
	ssize_t len;

	mutex_lock(&aw->lock);
	len = sysfs_emit(buf, "red brightness: %u \ngreen brightness: %u \nblue brightness: %u \n",
			 aw->rgb[0], aw->rgb[1], aw->rgb[2]);
	mutex_unlock(&aw->lock);
	return len;
}

static ssize_t rgb_brightness_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	int ch, value, ret;

	if (sscanf(buf, "%d %d", &ch, &value) != 2 || ch < 1 || ch > 3)
		return -EINVAL;
	aw_lock_after_effect(aw);
	ret = aw_set_channel(aw, ch - 1, clamp(value, 0, 255));
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_RW(rgb_brightness);

static ssize_t sync_brightness_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	unsigned int imax, rgb;
	int ret;

	if (sscanf(buf, "%u %x", &imax, &rgb) != 2 || imax > 3 || rgb > 0xffffff)
		return -EINVAL;
	aw_lock_after_effect(aw);
	aw->sync_imax = imax;
	ret = aw_sync_rgb(aw, rgb);
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(sync_brightness);

static ssize_t imax_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const int ma[] = { 15, 30, 5, 10 };
	struct aw2016 *aw = aw_from_led(dev);
	ssize_t len;

	mutex_lock(&aw->lock);
	len = sysfs_emit(buf, "red: 0x%x,%umA \ngreen: 0x%x,%umA \nblue: 0x%x,%umA \n",
			 aw->imax[0], ma[aw->imax[0]], aw->imax[1], ma[aw->imax[1]],
			 aw->imax[2], ma[aw->imax[2]]);
	mutex_unlock(&aw->lock);
	return len;
}

static ssize_t imax_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	unsigned int ch, val;

	if (sscanf(buf, "%u %u", &ch, &val) != 2 || ch < 1 || ch > 3 || val > 3)
		return -EINVAL;
	aw_lock_after_effect(aw);
	aw->imax[ch - 1] = val;
	aw->sync_imax = val;
	mutex_unlock(&aw->lock);
	return len;
}
static DEVICE_ATTR_RW(imax);

static ssize_t led_funcs_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	int func, ch, val, ret = -EINVAL;

	if (sscanf(buf, "%d %d %d", &func, &ch, &val) != 3 || ch < 1 || ch > 3)
		return -EINVAL;
	ch--;
	aw_lock_after_effect(aw);
	switch (func) {
	case 1:
		ret = aw_set_channel(aw, ch, clamp(val, 0, 255));
		break;
	case 2:
		if (val == 0 || val == 1)
			ret = aw_blink(aw, BIT(ch), val);
		break;
	case 3:
		if (val >= 0 && val <= 3) {
			aw->imax[ch] = val;
			ret = 0;
		}
		break;
	}
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(led_funcs);

static bool aw_valid_reg(unsigned int reg)
{
	return reg <= AW_GCR2 || (reg >= AW_LEDEN && reg <= 0x3f);
}

static ssize_t reg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw2016 *aw = aw_from_led(dev);
	int reg, ret;
	ssize_t len = 0;

	mutex_lock(&aw->lock);
	for (reg = 0; reg <= 0x3f; reg++) {
		if (!aw_valid_reg(reg))
			continue;
		ret = aw_read(aw, reg);
		if (ret < 0) {
			len = ret;
			break;
		}
		len += sysfs_emit_at(buf, len, "reg:0x%02x=0x%02x\n", reg, ret);
	}
	mutex_unlock(&aw->lock);
	return len;
}

static ssize_t reg_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	unsigned int reg, val;
	int ret;

	if (sscanf(buf, "%x %x", &reg, &val) != 2 || !aw_valid_reg(reg) || val > 255)
		return -EINVAL;
	aw_lock_after_effect(aw);
	ret = aw_write(aw, reg, val);
	mutex_unlock(&aw->lock);
	return ret ? ret : len;
}
static DEVICE_ATTR_RW(reg);

static ssize_t i2c_log_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t len)
{
	struct aw2016 *aw = aw_from_led(dev);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	mutex_lock(&aw->lock);
	aw->log_io = enable;
	mutex_unlock(&aw->lock);
	return len;
}
static DEVICE_ATTR_WO(i2c_log);

static struct attribute *aw_attrs[] = {
	&dev_attr_blink.attr, &dev_attr_led_time.attr, &dev_attr_reg.attr,
	&dev_attr_imax.attr, &dev_attr_rgb_brightness.attr, &dev_attr_led_funcs.attr,
	&dev_attr_sync_brightness.attr, &dev_attr_effect.attr, &dev_attr_i2c_log.attr,
	NULL,
};
ATTRIBUTE_GROUPS(aw);

struct aw2016_file {
	struct aw2016 *aw;
	int retries;
	int timeout;
};

static void aw_free(struct kref *ref)
{
	kfree(container_of(ref, struct aw2016, ref));
}

static int aw_open(struct inode *inode, struct file *file)
{
	struct aw2016 *aw = container_of(file->private_data, struct aw2016, misc);
	struct aw2016_file *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	kref_get(&aw->ref);
	ctx->aw = aw;
	ctx->retries = -1;
	ctx->timeout = -1;
	file->private_data = ctx;
	return nonseekable_open(inode, file);
}

static int aw_release(struct inode *inode, struct file *file)
{
	struct aw2016_file *ctx = file->private_data;

	kref_put(&ctx->aw->ref, aw_free);
	kfree(ctx);
	return 0;
}

static int aw_transfer(struct aw2016_file *ctx, struct i2c_msg *msgs, int count)
{
	struct i2c_client *client = ctx->aw->client;
	struct i2c_adapter *adap;
	int i, retries, timeout, ret;

	if (!client)
		return -ENODEV;
	for (i = 0; i < count; i++)
		if (msgs[i].addr != client->addr)
			return -EINVAL;

	/* Scope the HAL's retry and timeout settings to its own transfer. */
	adap = client->adapter;
	i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
	retries = adap->retries;
	timeout = adap->timeout;
	if (ctx->retries >= 0)
		adap->retries = ctx->retries;
	if (ctx->timeout >= 0)
		adap->timeout = ctx->timeout;
	ret = __i2c_transfer(adap, msgs, count);
	adap->timeout = timeout;
	adap->retries = retries;
	i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
	return ret;
}

static int aw_rdwr(struct aw2016_file *ctx, void __user *arg)
{
	struct i2c_rdwr_ioctl_data rdwr;
	struct i2c_msg *msgs;
	u8 __user **buffers;
	int i, prepared = 0, ret;

	if (copy_from_user(&rdwr, arg, sizeof(rdwr)))
		return -EFAULT;
	if (!rdwr.msgs || !rdwr.nmsgs || rdwr.nmsgs > I2C_RDWR_IOCTL_MAX_MSGS)
		return -EINVAL;
	msgs = memdup_user(rdwr.msgs, sizeof(*msgs) * rdwr.nmsgs);
	if (IS_ERR(msgs))
		return PTR_ERR(msgs);
	buffers = kcalloc(rdwr.nmsgs, sizeof(*buffers), GFP_KERNEL);
	if (!buffers) {
		ret = -ENOMEM;
		goto free_msgs;
	}

	for (i = 0; i < rdwr.nmsgs; i++) {
		if (msgs[i].flags & ~(I2C_M_RD | I2C_M_RECV_LEN) ||
		    msgs[i].len > 8192) {
			ret = -EINVAL;
			goto out;
		}
		buffers[i] = (u8 __user *)msgs[i].buf;
		if ((msgs[i].flags & I2C_M_RD) && !(msgs[i].flags & I2C_M_RECV_LEN)) {
			msgs[i].buf = kzalloc(msgs[i].len, GFP_KERNEL);
			if (!msgs[i].buf) {
				ret = -ENOMEM;
				goto out;
			}
		} else {
			msgs[i].buf = memdup_user(buffers[i], msgs[i].len);
			if (IS_ERR(msgs[i].buf)) {
				ret = PTR_ERR(msgs[i].buf);
				goto out;
			}
		}
		msgs[i].flags |= I2C_M_DMA_SAFE;
		prepared++;
		if (msgs[i].flags & I2C_M_RECV_LEN) {
			if (!(msgs[i].flags & I2C_M_RD) || !msgs[i].len ||
			    !msgs[i].buf[0] || msgs[i].len < msgs[i].buf[0] + I2C_SMBUS_BLOCK_MAX) {
				ret = -EINVAL;
				goto out;
			}
			msgs[i].len = msgs[i].buf[0];
		}
	}

	aw_lock_after_effect(ctx->aw);
	ret = aw_transfer(ctx, msgs, rdwr.nmsgs);
	mutex_unlock(&ctx->aw->lock);
	for (i = 0; i < ret; i++) {
		if ((msgs[i].flags & I2C_M_RD) &&
		    copy_to_user(buffers[i], msgs[i].buf, msgs[i].len)) {
			ret = -EFAULT;
			break;
		}
	}
out:
	while (prepared--)
		kfree(msgs[prepared].buf);
	kfree(buffers);
free_msgs:
	kfree(msgs);
	return ret;
}

static long aw_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct aw2016_file *ctx = file->private_data;
	struct aw2016 *aw = ctx->aw;
	int ret = 0;

	if (cmd == I2C_RDWR)
		return aw_rdwr(ctx, (void __user *)arg);

	mutex_lock(&aw->lock);
	if (!aw->client) {
		ret = -ENODEV;
		goto out;
	}
	switch (cmd) {
	case AW_BREATH_EFFECT:
		ret = aw_queue_effect(aw, arg);
		break;
	case I2C_TIMEOUT:
		/* The aw_light HAL requests two 10 ms units. */
		if (arg > INT_MAX / 10)
			ret = -EINVAL;
		else
			ctx->timeout = msecs_to_jiffies(arg * 10);
		break;
	case I2C_RETRIES:
		if (arg > INT_MAX)
			ret = -EINVAL;
		else
			ctx->retries = arg;
		break;
	default:
		ret = -ENOTTY;
	}
out:
	mutex_unlock(&aw->lock);
	return ret;
}

static const struct file_operations aw_fops = {
	.owner = THIS_MODULE,
	.open = aw_open,
	.release = aw_release,
	.unlocked_ioctl = aw_ioctl,
	.llseek = no_llseek,
};

static int aw_read_dt(struct aw2016 *aw)
{
	static const char *const imax_props[] = {
		"aw2016,r_imax", "aw2016,g_imax", "aw2016,b_imax",
	};
	static const char *const time_props[] = {
		"aw2016,rise-time-ms", "aw2016,hold-time-ms",
		"aw2016,fall-time-ms", "aw2016,off-time-ms",
	};
	struct device_node *np = aw->client->dev.of_node;
	u32 val;
	int i;

	if (of_property_read_string(np, "aw2016,name", &aw->cdev.name) ||
	    of_property_read_u32(np, "aw2016,numbers", &val) || val != 3 ||
	    of_property_read_u32(np, "aw2016,max-brightness", &val) || !val || val > 255)
		return -EINVAL;
	aw->cdev.max_brightness = val;
	if (of_property_read_u32(np, "aw2016,led-current", &val) || val > 15)
		return -EINVAL;
	aw->led_current = val;
	for (i = 0; i < ARRAY_SIZE(imax_props); i++) {
		if (of_property_read_u32(np, imax_props[i], &val) || val > 3)
			return -EINVAL;
		aw->imax[i] = val;
		aw->rgb[i] = 0xff;
	}
	aw->sync_imax = aw->imax[0];
	for (i = 0; i < ARRAY_SIZE(time_props); i++) {
		if (of_property_read_u32(np, time_props[i], &val) || val > 15)
			return -EINVAL;
		aw->timing[i] = val;
	}
	return 0;
}

static int aw_probe(struct i2c_client *client)
{
	struct aw2016 *aw;
	int ret, i;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C |
				     I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;
	aw = kzalloc(sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;
	aw->client = client;
	mutex_init(&aw->lock);
	kref_init(&aw->ref);
	INIT_WORK(&aw->effect_work, aw_effect_work);

	ret = aw_read_dt(aw);
	if (ret)
		goto free;
	for (i = 0; i < 5; i++) {
		ret = aw_read(aw, AW_RESET);
		if (ret == 0x09)
			break;
	}
	if (ret < 0)
		goto free;
	if (ret != 0x09) {
		dev_err(&client->dev, "unexpected AW2016 chip ID %#x\n", ret);
		ret = -ENODEV;
		goto free;
	}
	ret = aw_write(aw, AW_RESET, 0x55);
	if (ret)
		goto free;
	usleep_range(5000, 5500);

	aw->cdev.groups = aw_groups;
	aw->cdev.brightness_set_blocking = aw_brightness_set;
	ret = led_classdev_register(&client->dev, &aw->cdev);
	if (ret)
		goto free;
	aw->misc.minor = MISC_DYNAMIC_MINOR;
	aw->misc.name = "aw2016_led";
	aw->misc.fops = &aw_fops;
	aw->misc.parent = &client->dev;
	ret = misc_register(&aw->misc);
	if (ret) {
		led_classdev_unregister(&aw->cdev);
		cancel_work_sync(&aw->effect_work);
		aw_write(aw, AW_GCR1, AW_STANDBY);
		goto free;
	}
	i2c_set_clientdata(client, aw);
	return 0;
free:
	kref_put(&aw->ref, aw_free);
	return ret;
}

static int aw_remove(struct i2c_client *client)
{
	struct aw2016 *aw = i2c_get_clientdata(client);

	misc_deregister(&aw->misc);
	led_classdev_unregister(&aw->cdev);
	mutex_lock(&aw->lock);
	aw_write(aw, AW_GCR1, AW_STANDBY);
	aw->client = NULL;
	mutex_unlock(&aw->lock);
	cancel_work_sync(&aw->effect_work);
	kref_put(&aw->ref, aw_free);
	return 0;
}

static void aw_shutdown(struct i2c_client *client)
{
	struct aw2016 *aw = i2c_get_clientdata(client);

	aw_lock_after_effect(aw);
	aw_write(aw, AW_GCR1, AW_STANDBY);
	mutex_unlock(&aw->lock);
}

static const struct i2c_device_id aw_ids[] = {
	{ "aw2016_led", 0 }, {}
};
MODULE_DEVICE_TABLE(i2c, aw_ids);

static const struct of_device_id aw_of_match[] = {
	{ .compatible = "awinic,aw2016_led" }, {}
};
MODULE_DEVICE_TABLE(of, aw_of_match);

static struct i2c_driver aw_driver = {
	.driver = {
		.name = "aw2016_led",
		.of_match_table = aw_of_match,
	},
	.probe_new = aw_probe,
	.remove = aw_remove,
	.shutdown = aw_shutdown,
	.id_table = aw_ids,
};
module_i2c_driver(aw_driver);

MODULE_DESCRIPTION("AWINIC AW2016 RGB LED driver for Meizu aw_light");
MODULE_LICENSE("GPL");
