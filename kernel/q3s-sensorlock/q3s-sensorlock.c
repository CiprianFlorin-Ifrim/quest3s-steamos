// SPDX-License-Identifier: GPL-2.0
/*
 * q3s-sensorlock: the Quest 3S's microphone sensor lock without TrustZone (task 16, docs/design/prd-16-audio.md).
 *
 * Meta's sensorlock.ko binds "meta,sensorlock", provides the regulator "dmic-sensorlock" (child node regulators/dmic,
 * its vin-supply is L11B at 1.8 V) that the LPASS codec takes as cdc-vdd-dmic-supply, takes the power key's signal
 * (interrupt "sensorlock_power_irq", GPIO 106, input only) and offers the lock state to userspace. Each enable and
 * disable of the regulator is a request to its TrustZone app, which SteamOS does not run (the user's rule: TrustZone
 * serves nothing else here), so its probe fails and the codec and the sound card stay deferred.
 *
 * This driver binds the same node in place of Meta's (which is not loaded) and keeps the same parts:
 *   - the regulator "dmic-sensorlock" on the dmic child node, with "vin" as its supply, so the regulator core switches
 *     L11B with it and passes the codec's voltage and current requests to L11B (no voltage operations of its own);
 *   - the power interrupt: while the lock is engaged the codec's enable is refused, as Meta's app refuses it. The
 *     line (GPIO 106) reads high in normal use on Android, idle and while recording (task 16.1), so the lock is
 *     engaged while it is low. A supply already on is not forced off: L11B may feed other parts;
 *   - the lock state in sysfs (locked, power_events) for userspace, in place of Meta's character device.
 * The difference: the guarantee comes from Linux, not from TrustZone.
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

struct q3s_sensorlock {
	struct device *dev;
	struct regulator_dev *rdev;
	struct mutex lock;
	bool enabled;      /* what the codec asked for */
	bool locked;       /* the power signal engages the lock */
	unsigned int events;
	int irq;
};

static int dmic_enable(struct regulator_dev *rdev)
{
	struct q3s_sensorlock *s = rdev_get_drvdata(rdev);
	int ret = 0;

	mutex_lock(&s->lock);
	if (s->locked) {
		dev_info(s->dev, "microphone supply refused: the sensor lock is engaged\n");
		ret = -EACCES;
	} else {
		s->enabled = true;
	}
	mutex_unlock(&s->lock);
	return ret;
}

static int dmic_disable(struct regulator_dev *rdev)
{
	struct q3s_sensorlock *s = rdev_get_drvdata(rdev);

	mutex_lock(&s->lock);
	s->enabled = false;
	mutex_unlock(&s->lock);
	return 0;
}

static int dmic_is_enabled(struct regulator_dev *rdev)
{
	struct q3s_sensorlock *s = rdev_get_drvdata(rdev);

	return s->enabled;
}

static const struct regulator_ops dmic_ops = {
	.enable = dmic_enable,
	.disable = dmic_disable,
	.is_enabled = dmic_is_enabled,
};

static struct regulator_desc dmic_desc = {
	.name = "dmic-sensorlock",
	.supply_name = "vin",
	.of_match = "dmic",
	.ops = &dmic_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
};

/* The power signal: the lock is engaged while the line is low (its level from the GPIO controller; without that,
 * the lock stays released). */
static irqreturn_t power_irq_thread(int irq, void *data)
{
	struct q3s_sensorlock *s = data;
	bool asserted = true;

	if (irq_get_irqchip_state(irq, IRQCHIP_STATE_LINE_LEVEL, &asserted))
		asserted = true;
	mutex_lock(&s->lock);
	s->events++;
	s->locked = !asserted;
	mutex_unlock(&s->lock);
	dev_info(s->dev, "power signal %s: the sensor lock is %s\n", asserted ? "high" : "low",
		 asserted ? "released" : "engaged");
	return IRQ_HANDLED;
}

static ssize_t locked_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q3s_sensorlock *s = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", s->locked);
}
static DEVICE_ATTR_RO(locked);

static ssize_t power_events_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q3s_sensorlock *s = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", s->events);
}
static DEVICE_ATTR_RO(power_events);

static struct attribute *q3s_sensorlock_attrs[] = {
	&dev_attr_locked.attr,
	&dev_attr_power_events.attr,
	NULL,
};
ATTRIBUTE_GROUPS(q3s_sensorlock);

static int q3s_sensorlock_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { };
	struct q3s_sensorlock *s;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	mutex_init(&s->lock);
	platform_set_drvdata(pdev, s);

	/* The regulator core finds regulators/dmic through of_match and regulators_node, and its vin-supply there. */
	dmic_desc.regulators_node = "regulators";
	config.dev = dev;
	config.driver_data = s;
	s->rdev = devm_regulator_register(dev, &dmic_desc, &config);
	if (IS_ERR(s->rdev))
		return dev_err_probe(dev, PTR_ERR(s->rdev), "regulator dmic-sensorlock\n");

	s->irq = platform_get_irq_byname(pdev, "sensorlock_power_irq");
	if (s->irq < 0)
		return s->irq;
	ret = devm_request_threaded_irq(dev, s->irq, NULL, power_irq_thread,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING, "q3s-sensorlock", s);
	if (ret)
		return dev_err_probe(dev, ret, "power interrupt\n");

	/* The interrupt reports changes only: take the line's level at probe as the starting state. */
	{
		bool asserted = true;

		if (!irq_get_irqchip_state(s->irq, IRQCHIP_STATE_LINE_LEVEL, &asserted)) {
			mutex_lock(&s->lock);
			s->locked = !asserted;
			mutex_unlock(&s->lock);
		}
	}
	dev_info(dev, "dmic-sensorlock registered (supply vin), power signal on irq %d, lock %s\n", s->irq,
		 s->locked ? "engaged" : "released");
	return 0;
}

static const struct of_device_id q3s_sensorlock_of_match[] = {
	{ .compatible = "meta,sensorlock" },
	{ }
};
MODULE_DEVICE_TABLE(of, q3s_sensorlock_of_match);

static struct platform_driver q3s_sensorlock_driver = {
	.probe = q3s_sensorlock_probe,
	.driver = {
		.name = "q3s-sensorlock",
		.of_match_table = q3s_sensorlock_of_match,
		.dev_groups = q3s_sensorlock_groups,
	},
};
module_platform_driver(q3s_sensorlock_driver);

MODULE_DESCRIPTION("Quest 3S microphone sensor lock without TrustZone");
MODULE_LICENSE("GPL");
