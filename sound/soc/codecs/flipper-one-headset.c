// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Flipper FZCO
/*
 * Flipper One headset jack detection through the MCU
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/input-event-codes.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <linux/mfd/flipper-one-mcu.h>

#include <sound/jack.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

#define FO_HS_HPPRESENT		BIT(0)
#define FO_HS_MICPRESENT	BIT(1)
#define FO_HS_BTN_A		BIT(2)
#define FO_HS_BTN_B		BIT(3)
#define FO_HS_BTN_C		BIT(4)
#define FO_HS_BTN_D		BIT(5)

#define FO_HS_JACK_MASK		(SND_JACK_HEADSET | SND_JACK_BTN_0 | \
				 SND_JACK_BTN_1 | SND_JACK_BTN_2 | \
				 SND_JACK_BTN_3)

/*
 * The MCU senses the headset mic line, biased by the codec, to detect the
 * microphone and the buttons. Route the codec mic bias to this widget.
 */
#define FO_HS_MIC_DETECT	"Mic Detect"

struct fo_headset {
	struct device *dev;
	struct regmap *regmap;
	/* Serializes the fields below against the IRQ thread */
	struct mutex lock;
	struct snd_soc_component *component;
	struct snd_soc_jack *jack;
	unsigned int state;
};

static void fo_headset_update_bias(struct fo_headset *hs)
	__must_hold(&hs->lock)
{
	struct snd_soc_dapm_context *dapm;

	if (!hs->component)
		return;

	dapm = snd_soc_component_to_dapm(hs->component);

	if (hs->state & FO_HS_HPPRESENT)
		snd_soc_dapm_force_enable_pin(dapm, FO_HS_MIC_DETECT);
	else
		snd_soc_dapm_disable_pin(dapm, FO_HS_MIC_DETECT);

	snd_soc_dapm_sync(dapm);
}

static void fo_headset_report(struct fo_headset *hs)
	__must_hold(&hs->lock)
{
	int report = 0;

	if (!hs->jack)
		return;

	if (hs->state & FO_HS_HPPRESENT)
		report |= SND_JACK_HEADPHONE;
	if (hs->state & FO_HS_MICPRESENT)
		report |= SND_JACK_MICROPHONE;
	if (hs->state & FO_HS_BTN_A)
		report |= SND_JACK_BTN_0;
	if (hs->state & FO_HS_BTN_B)
		report |= SND_JACK_BTN_1;
	if (hs->state & FO_HS_BTN_C)
		report |= SND_JACK_BTN_2;
	if (hs->state & FO_HS_BTN_D)
		report |= SND_JACK_BTN_3;

	snd_soc_jack_report(hs->jack, report, FO_HS_JACK_MASK);
}

static irqreturn_t fo_headset_irq(int irq, void *data)
{
	struct fo_headset *hs = data;
	unsigned int state, changed;
	int ret;

	ret = regmap_read(hs->regmap, FOMCU_REG_INPUT_HEADSET, &state);
	if (ret) {
		dev_err(hs->dev, "Failed to read headset state: %d\n", ret);
		return IRQ_NONE;
	}

	guard(mutex)(&hs->lock);

	changed = hs->state ^ state;
	hs->state = state;

	if (changed & FO_HS_HPPRESENT)
		fo_headset_update_bias(hs);

	fo_headset_report(hs);

	return IRQ_HANDLED;
}

static int fo_headset_set_jack(struct snd_soc_component *component,
			       struct snd_soc_jack *jack, void *data)
{
	struct fo_headset *hs = snd_soc_component_get_drvdata(component);

	if (jack) {
		snd_jack_set_key(jack->jack, SND_JACK_BTN_0, KEY_PLAYPAUSE);
		snd_jack_set_key(jack->jack, SND_JACK_BTN_1, KEY_VOLUMEUP);
		snd_jack_set_key(jack->jack, SND_JACK_BTN_2, KEY_VOLUMEDOWN);
		snd_jack_set_key(jack->jack, SND_JACK_BTN_3, KEY_VOICECOMMAND);
	}

	guard(mutex)(&hs->lock);

	hs->jack = jack;
	fo_headset_report(hs);

	return 0;
}

static int fo_headset_get_jack_type(struct snd_soc_component *component)
{
	return FO_HS_JACK_MASK;
}

static int fo_headset_component_probe(struct snd_soc_component *component)
{
	struct fo_headset *hs = snd_soc_component_get_drvdata(component);

	guard(mutex)(&hs->lock);

	hs->component = component;
	fo_headset_update_bias(hs);

	return 0;
}

static void fo_headset_component_remove(struct snd_soc_component *component)
{
	struct fo_headset *hs = snd_soc_component_get_drvdata(component);

	guard(mutex)(&hs->lock);

	/* The card frees its jacks without detaching them first */
	hs->jack = NULL;
	hs->component = NULL;
}

/*
 * The MCU reads the DC level of the mic line, not audio: model it as a
 * consumer of the bias rather than an audio endpoint.
 */
static const struct snd_soc_dapm_widget fo_headset_dapm_widgets[] = {
	SND_SOC_DAPM_SUPPLY(FO_HS_MIC_DETECT, SND_SOC_NOPM, 0, 0, NULL, 0),
};

static const struct snd_soc_component_driver fo_headset_component_driver = {
	.name			= "flipper-one-headset",
	.probe			= fo_headset_component_probe,
	.remove			= fo_headset_component_remove,
	.set_jack		= fo_headset_set_jack,
	.get_jack_type		= fo_headset_get_jack_type,
	.dapm_widgets		= fo_headset_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(fo_headset_dapm_widgets),
};

static int fo_headset_probe(struct platform_device *pdev)
{
	struct fomcu_device *fomcu = dev_get_drvdata(pdev->dev.parent);
	struct device *dev = &pdev->dev;
	struct fo_headset *hs;
	int irq, ret;

	hs = devm_kzalloc(dev, sizeof(*hs), GFP_KERNEL);
	if (!hs)
		return -ENOMEM;

	hs->dev = dev;
	hs->regmap = fomcu->regmap;
	platform_set_drvdata(pdev, hs);

	ret = devm_mutex_init(dev, &hs->lock);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_threaded_irq(dev, irq, NULL, fo_headset_irq,
					IRQF_ONESHOT | IRQF_NO_SUSPEND,
					"flipper-one-headset", hs);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request IRQ\n");

	/* The MCU only interrupts on changes: start from the current state */
	fo_headset_irq(irq, hs);

	ret = devm_snd_soc_register_component(dev, &fo_headset_component_driver,
					      NULL, 0);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register component\n");

	return 0;
}

static const struct of_device_id fo_headset_of_match[] = {
	{ .compatible = "flipper,one-headset-jack" },
	{ }
};
MODULE_DEVICE_TABLE(of, fo_headset_of_match);

static const struct platform_device_id fo_headset_id_table[] = {
	{ "flipper-one-headset", },
	{ }
};
MODULE_DEVICE_TABLE(platform, fo_headset_id_table);

static struct platform_driver fo_headset_driver = {
	.driver = {
		.name = "flipper-one-headset",
		.of_match_table = fo_headset_of_match,
	},
	.probe = fo_headset_probe,
	.id_table = fo_headset_id_table,
};
module_platform_driver(fo_headset_driver);

MODULE_DESCRIPTION("Flipper One headset jack detection driver");
MODULE_AUTHOR("Alexey Charkov <alchark@flipper.net>");
MODULE_LICENSE("GPL");
