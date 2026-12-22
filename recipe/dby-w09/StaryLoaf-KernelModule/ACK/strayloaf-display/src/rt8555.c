// SPDX-License-Identifier: GPL-2.0

#include <linux/backlight.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>

#define RT8555_REG_BRT_LSB	0x04
#define RT8555_REG_BRT_MSB	0x05

#define RT8555_BRT_MAX		0x3FF
#define RT8555_BRT_MSB_MASK	0x03

#define RT8555_RAW_MIN_DEFAULT	7
#define RT8555_RAW_MAX_DEFAULT	982

struct rt8555 {
	struct i2c_client *client;
	struct gpio_desc *enable;
	unsigned int raw_min;
	unsigned int raw_max;
};

static int rt8555_write_brightness(struct rt8555 *priv, unsigned int level)
{
	int ret;

	ret = i2c_smbus_write_byte_data(priv->client, RT8555_REG_BRT_LSB,
					level & 0xff);
	if (ret)
		return ret;

	return i2c_smbus_write_byte_data(priv->client, RT8555_REG_BRT_MSB,
					 (level >> 8) & RT8555_BRT_MSB_MASK);
}

static int rt8555_read_brightness(struct rt8555 *priv)
{
	int lsb, msb;

	lsb = i2c_smbus_read_byte_data(priv->client, RT8555_REG_BRT_LSB);
	if (lsb < 0)
		return lsb;

	msb = i2c_smbus_read_byte_data(priv->client, RT8555_REG_BRT_MSB);
	if (msb < 0)
		return msb;

	return ((msb & RT8555_BRT_MSB_MASK) << 8) | lsb;
}

static unsigned int rt8555_level_to_raw(const struct rt8555 *priv,
					unsigned int level)
{
	if (!level)
		return 0;

	return priv->raw_min +
	       (unsigned int)((u64)(priv->raw_max - priv->raw_min) *
			      (level - 1) / (RT8555_BRT_MAX - 1));
}

static unsigned int rt8555_raw_to_level(const struct rt8555 *priv,
					unsigned int raw)
{
	u64 span = priv->raw_max - priv->raw_min;

	if (!raw)
		return 0;

	if (raw <= priv->raw_min)
		return 1;

	if (raw >= priv->raw_max)
		return RT8555_BRT_MAX;

	return 1 + (unsigned int)(((u64)(raw - priv->raw_min) *
				   (RT8555_BRT_MAX - 1) + span / 2) / span);
}

static int rt8555_update_status(struct backlight_device *bl)
{
	struct rt8555 *priv = bl_get_data(bl);
	unsigned int level = backlight_get_brightness(bl);

	return rt8555_write_brightness(priv, rt8555_level_to_raw(priv, level));
}

static const struct backlight_ops rt8555_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = rt8555_update_status,
};

static int rt8555_probe(struct i2c_client *client)
{
	struct backlight_properties props;
	struct backlight_device *bl;
	struct rt8555 *priv;
	int level;

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	priv->raw_min = RT8555_RAW_MIN_DEFAULT;
	priv->raw_max = RT8555_RAW_MAX_DEFAULT;

	of_property_read_u32(client->dev.of_node, "richtek,min-brightness",
			     &priv->raw_min);
	of_property_read_u32(client->dev.of_node, "richtek,max-brightness",
			     &priv->raw_max);
	if (priv->raw_max > RT8555_BRT_MAX || priv->raw_min >= priv->raw_max)
		return dev_err_probe(&client->dev, -EINVAL,
				     "invalid brightness range %u..%u\n",
				     priv->raw_min, priv->raw_max);

	priv->enable = devm_gpiod_get_optional(&client->dev, "enable",
					      GPIOD_OUT_HIGH);
	if (IS_ERR(priv->enable))
		return dev_err_probe(&client->dev, PTR_ERR(priv->enable),
				     "cannot get enable GPIO\n");

	level = rt8555_read_brightness(priv);
	if (level < 0)
		return dev_err_probe(&client->dev, level,
				     "cannot read brightness\n");

	memset(&props, 0, sizeof(props));
	props.type = BACKLIGHT_PLATFORM;
	props.max_brightness = RT8555_BRT_MAX;
	props.brightness = rt8555_raw_to_level(priv, level);
	props.scale = BACKLIGHT_SCALE_LINEAR;

	bl = devm_backlight_device_register(&client->dev, "rt8555-backlight",
					   &client->dev, priv,
					   &rt8555_bl_ops, &props);
	if (IS_ERR(bl))
		return dev_err_probe(&client->dev, PTR_ERR(bl),
				     "cannot register backlight device\n");

	i2c_set_clientdata(client, priv);

	return 0;
}

static void rt8555_remove(struct i2c_client *client)
{
	struct rt8555 *priv = i2c_get_clientdata(client);

	rt8555_write_brightness(priv, 0);

	if (priv->enable)
		gpiod_set_value_cansleep(priv->enable, 0);
}

static const struct i2c_device_id rt8555_ids[] = {
	{ .name = "rt8555" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rt8555_ids);

static const struct of_device_id rt8555_match_table[] = {
	{ .compatible = "richtek,rt8555" },
	{ }
};
MODULE_DEVICE_TABLE(of, rt8555_match_table);

static struct i2c_driver rt8555_driver = {
	.driver = {
		.name = "rt8555",
		.of_match_table = rt8555_match_table,
	},
	.probe = rt8555_probe,
	.remove = rt8555_remove,
	.id_table = rt8555_ids,
};

module_i2c_driver(rt8555_driver);

MODULE_DESCRIPTION("Richtek RT8555 Backlight Driver");
MODULE_LICENSE("GPL");
