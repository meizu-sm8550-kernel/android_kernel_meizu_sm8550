// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2017 Sean Young <sean@mess.org>
 */

#include <linux/clk.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pwm.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <media/rc-core.h>

#define DRIVER_NAME	"pwm-ir-tx"
#define DEVICE_NAME	"PWM IR Transmitter"

struct pwm_ir {
	struct pwm_device *pwm;
	struct clk *clk;
	struct pinctrl *pinctrl;
	struct pinctrl_state *active;
	struct pinctrl_state *sleep;
	unsigned int carrier;
	unsigned int duty_cycle;
};

static const struct of_device_id pwm_ir_of_match[] = {
	{ .compatible = "pwm-ir-tx", },
	{ },
};
MODULE_DEVICE_TABLE(of, pwm_ir_of_match);

static int pwm_ir_set_duty_cycle(struct rc_dev *dev, u32 duty_cycle)
{
	struct pwm_ir *pwm_ir = dev->priv;

	pwm_ir->duty_cycle = duty_cycle;

	return 0;
}

static int pwm_ir_set_carrier(struct rc_dev *dev, u32 carrier)
{
	struct pwm_ir *pwm_ir = dev->priv;

	if (!carrier)
		return -EINVAL;

	if (pwm_ir->clk) {
		if (carrier > 37000 && carrier < 39000)
			carrier = 38000;
		else if (carrier != 36000)
			/* Flyme keeps the last carrier for other frequencies. */
			return 0;
	}

	pwm_ir->carrier = carrier;

	return 0;
}

static int pwm_ir_tx(struct rc_dev *dev, unsigned int *txbuf,
		     unsigned int count)
{
	struct pwm_ir *pwm_ir = dev->priv;
	struct pwm_device *pwm = pwm_ir->pwm;
	int i, duty, period;
	ktime_t edge;
	long delta;

	period = DIV_ROUND_CLOSEST(NSEC_PER_SEC, pwm_ir->carrier);
	duty = DIV_ROUND_CLOSEST(pwm_ir->duty_cycle * period, 100);

	pwm_config(pwm, duty, period);

	edge = ktime_get();

	for (i = 0; i < count; i++) {
		if (i % 2) // space
			pwm_disable(pwm);
		else
			pwm_enable(pwm);

		edge = ktime_add_us(edge, txbuf[i]);
		delta = ktime_us_delta(edge, ktime_get());
		if (delta > 0)
			usleep_range(delta, delta + 10);
	}

	pwm_disable(pwm);

	return count;
}

static int pwm_ir_tx_clock(struct rc_dev *dev, unsigned int *txbuf,
			   unsigned int count)
{
	struct pwm_ir *pwm_ir = dev->priv;
	unsigned int i;
	int ret, sleep_ret;

	ret = clk_set_rate(pwm_ir->clk, pwm_ir->carrier);
	if (ret)
		return ret;

	ret = clk_prepare_enable(pwm_ir->clk);
	if (ret)
		return ret;

	/* Enabling the GP clock programs its M/N divider and resets the duty. */
	ret = clk_set_duty_cycle(pwm_ir->clk, pwm_ir->duty_cycle, 100);
	if (ret)
		goto disable_clk;

	for (i = 0; i < count; i++) {
		struct pinctrl_state *state = i % 2 ? pwm_ir->sleep : pwm_ir->active;
		ktime_t end = ktime_add_us(ktime_get(), txbuf[i]);
		s32 delta;

		ret = pinctrl_select_state(pwm_ir->pinctrl, state);
		if (ret)
			break;

		delta = ktime_us_delta(end, ktime_get());
		if (delta > 0)
			udelay(delta);
	}

	sleep_ret = pinctrl_select_state(pwm_ir->pinctrl, pwm_ir->sleep);
	if (!ret)
		ret = sleep_ret;
disable_clk:
	clk_disable_unprepare(pwm_ir->clk);
	return ret ? ret : count;
}

static int pwm_ir_get_clock(struct device *dev, struct pwm_ir *pwm_ir)
{
	pwm_ir->clk = devm_clk_get(dev, "gpio-pwm-clk");
	if (IS_ERR(pwm_ir->clk))
		return PTR_ERR(pwm_ir->clk);

	pwm_ir->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(pwm_ir->pinctrl))
		return PTR_ERR(pwm_ir->pinctrl);

	pwm_ir->active = pinctrl_lookup_state(pwm_ir->pinctrl, "ir_active");
	if (IS_ERR(pwm_ir->active))
		return PTR_ERR(pwm_ir->active);

	pwm_ir->sleep = pinctrl_lookup_state(pwm_ir->pinctrl, "ir_sleep");
	if (IS_ERR(pwm_ir->sleep))
		return PTR_ERR(pwm_ir->sleep);

	return pinctrl_select_state(pwm_ir->pinctrl, pwm_ir->sleep);
}

static int pwm_ir_probe(struct platform_device *pdev)
{
	struct pwm_ir *pwm_ir;
	struct rc_dev *rcdev;
	int rc;

	pwm_ir = devm_kzalloc(&pdev->dev, sizeof(*pwm_ir), GFP_KERNEL);
	if (!pwm_ir)
		return -ENOMEM;

	if (of_property_match_string(pdev->dev.of_node, "clock-names",
				     "gpio-pwm-clk") >= 0) {
		rc = pwm_ir_get_clock(&pdev->dev, pwm_ir);
		if (rc)
			return dev_err_probe(&pdev->dev, rc,
					     "failed to set up IR clock and pins\n");
	} else {
		pwm_ir->pwm = devm_pwm_get(&pdev->dev, NULL);
		if (IS_ERR(pwm_ir->pwm))
			return PTR_ERR(pwm_ir->pwm);
	}

	pwm_ir->carrier = 38000;
	pwm_ir->duty_cycle = 50;

	rcdev = devm_rc_allocate_device(&pdev->dev, RC_DRIVER_IR_RAW_TX);
	if (!rcdev)
		return -ENOMEM;

	rcdev->priv = pwm_ir;
	rcdev->driver_name = DRIVER_NAME;
	rcdev->device_name = DEVICE_NAME;
	rcdev->tx_ir = pwm_ir->clk ? pwm_ir_tx_clock : pwm_ir_tx;
	rcdev->s_tx_duty_cycle = pwm_ir_set_duty_cycle;
	rcdev->s_tx_carrier = pwm_ir_set_carrier;

	rc = devm_rc_register_device(&pdev->dev, rcdev);
	if (rc < 0)
		dev_err(&pdev->dev, "failed to register rc device\n");

	return rc;
}

static struct platform_driver pwm_ir_driver = {
	.probe = pwm_ir_probe,
	.driver = {
		.name	= DRIVER_NAME,
		.of_match_table = of_match_ptr(pwm_ir_of_match),
	},
};
module_platform_driver(pwm_ir_driver);

MODULE_DESCRIPTION("PWM IR Transmitter");
MODULE_AUTHOR("Sean Young <sean@mess.org>");
MODULE_LICENSE("GPL");
