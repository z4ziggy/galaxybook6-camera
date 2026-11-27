// SPDX-License-Identifier: GPL-2.0
/*
 * SmartSens SC200PC 2MP raw camera sensor driver (Intel IPU, ACPI SSLC2000).
 *
 * Register sequence and control layout derived from the vendor Windows
 * driver (sc200pc.sys, module KAFC917) shipped on the Samsung Galaxy Book6.
 * Exposure units, gain/digital-gain registers, black level and group-hold
 * behaviour were verified on hardware.
 */

#include <linux/acpi.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define SC200PC_REG_RESET		CCI_REG8(0x0103)
#define SC200PC_REG_STREAM		CCI_REG8(0x0100)
#define SC200PC_REG_CHIP_ID		CCI_REG16(0x3107)
#define SC200PC_CHIP_ID			0x0b71

#define SC200PC_REG_VTS			CCI_REG16(0x320e)
#define SC200PC_VTS_MAX			0x7ff0

#define SC200PC_REG_EXP_H		CCI_REG8(0x3e00)
#define SC200PC_REG_EXP_M		CCI_REG8(0x3e01)
#define SC200PC_REG_EXP_L		CCI_REG8(0x3e02)
/* Exposure registers count half lines; the control is in lines. */
#define SC200PC_EXPOSURE_MIN		2
/* Exposure beyond VTS - ~141 lines makes the sensor stretch the frame */
#define SC200PC_EXPOSURE_MARGIN		144
/*
 * Low light: exposure may grow up to this frame length (15 fps); the frame
 * is lengthened as needed so long exposure is preferred over noisy gain.
 */
#define SC200PC_VTS_LOWLIGHT		4520

#define SC200PC_REG_DGAIN_COARSE	CCI_REG8(0x3e06)
#define SC200PC_REG_DGAIN_FINE		CCI_REG8(0x3e07)
#define SC200PC_REG_AGAIN		CCI_REG16(0x3e08)
/*
 * Linear total gain control in 1/16 steps: 16 = 1x. Analogue gain covers
 * 1x..15.5x; sc200pc_write_gain() can continue into digital gain (coarse
 * 0x3e06, fine 0x3e07) but GAIN_MAX keeps it analogue-only (less noise).
 */
#define SC200PC_GAIN_MIN		16
#define SC200PC_AGAIN_MAX		248
#define SC200PC_GAIN_MAX		248	/* analogue only: digital gain is too noisy */

#define SC200PC_REG_GROUP_HOLD		CCI_REG8(0x3812)
#define SC200PC_GROUP_HOLD_START	0x00
#define SC200PC_GROUP_HOLD_LAUNCH	0x30
/*
 * Group launch timing. The vendor table sets 0x01, which applies grouped
 * writes immediately (mid-frame: a brightness step that shows up as a
 * coloured line when it splits a Bayer row pair). Bits [1:0] = 0b11 defer
 * the launch to the frame boundary (measured: 40/80 -> ~4/80 mixed frames).
 */
#define SC200PC_REG_GROUP_HOLD_MODE	CCI_REG8(0x3802)
#define SC200PC_GROUP_HOLD_MODE_SYNC	0x03
#define SC200PC_REG_FLIP		CCI_REG8(0x3221)
#define SC200PC_HFLIP_MASK		0x06
#define SC200PC_VFLIP_MASK		0x60
#define SC200PC_REG_TEST_PATTERN	CCI_REG8(0x4501)
#define SC200PC_TEST_PATTERN_BIT	BIT(3)

#define SC200PC_MCLK			26000000
#define SC200PC_DATA_LANES		2
#define SC200PC_LINK_FREQ		390000000ULL
/* link_freq * 2 (DDR) * lanes / 10 bits per pixel */
#define SC200PC_PIXEL_RATE		(SC200PC_LINK_FREQ * 2 * SC200PC_DATA_LANES / 10)

#define SC200PC_WIDTH			1928
#define SC200PC_HEIGHT			1088
/* HTS register 0x47e is in units of 2 pixel clocks */
#define SC200PC_LINE_LENGTH		(0x047e * 2)
#define SC200PC_VTS_DEF			2260	/* 30 fps */

#define SC200PC_MBUS_CODE		MEDIA_BUS_FMT_SBGGR10_1X10

static const s64 link_freq_menu_items[] = { SC200PC_LINK_FREQ };

static const char * const sc200pc_supply_names[] = {
	"avdd", "dovdd", "dvdd",
};

static const char * const sc200pc_test_pattern_menu[] = {
	"Disabled",
	"Color Bar",
};

static const struct reg_sequence sc200pc_mode_1928x1088[] = {
#include "regs.inc"
};

struct sc200pc {
	struct device *dev;
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	/* Cluster: written together in one group hold (keep in this order) */
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *vflip;
	struct clk *img_clk;
	struct gpio_desc *reset;
	struct gpio_desc *powerdown;
	struct regulator_bulk_data supplies[ARRAY_SIZE(sc200pc_supply_names)];
};

static inline struct sc200pc *to_sc200pc(struct v4l2_subdev *sd)
{
	return container_of(sd, struct sc200pc, sd);
}

static void sc200pc_write_gain(struct sc200pc *sensor, u32 gain, int *ret)
{
	static const u8 coarse_code[] = { 0x00, 0x01, 0x03, 0x07 };
	u32 again = min(gain, (u32)SC200PC_AGAIN_MAX);
	unsigned int ai = 0, di = 0;
	u32 dgain;

	/* Analogue: coarse 1/2/4/8x times fine 16..31 (/16) */
	while (ai < 3 && again >= 32) {
		again >>= 1;
		ai++;
	}
	again = clamp(again, 16U, 31U);

	/* Remaining factor in 1/128 units, applied digitally */
	dgain = DIV_ROUND_CLOSEST(gain * 128, again << ai);
	while (di < 2 && dgain >= 256) {
		dgain >>= 1;
		di++;
	}
	dgain = clamp(dgain, 128U, 254U);

	cci_write(sensor->regmap, SC200PC_REG_AGAIN,
		  (coarse_code[ai] << 8) | again, ret);
	cci_write(sensor->regmap, SC200PC_REG_DGAIN_COARSE, coarse_code[di], ret);
	cci_write(sensor->regmap, SC200PC_REG_DGAIN_FINE, dgain, ret);
}

static int sc200pc_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct sc200pc *sensor = container_of(ctrl->handler, struct sc200pc,
					      ctrl_handler);
	u32 val, vts;
	int ret = 0;

	if (!pm_runtime_get_if_in_use(sensor->dev))
		return 0;

	cci_write(sensor->regmap, SC200PC_REG_GROUP_HOLD,
		  SC200PC_GROUP_HOLD_START, &ret);

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		/* Cluster master: exposure, gain and frame length together */
		vts = max(SC200PC_HEIGHT + sensor->vblank->val,
			  sensor->exposure->val + SC200PC_EXPOSURE_MARGIN);
		cci_write(sensor->regmap, SC200PC_REG_VTS, vts, &ret);
		val = sensor->exposure->val << 1;
		cci_write(sensor->regmap, SC200PC_REG_EXP_H, (val >> 12) & 0x0f, &ret);
		cci_write(sensor->regmap, SC200PC_REG_EXP_M, (val >> 4) & 0xff, &ret);
		cci_write(sensor->regmap, SC200PC_REG_EXP_L, (val << 4) & 0xf0, &ret);
		sc200pc_write_gain(sensor, sensor->gain->val, &ret);
		break;
	case V4L2_CID_HFLIP:
	case V4L2_CID_VFLIP:
		val = (sensor->hflip->val ? SC200PC_HFLIP_MASK : 0) |
		      (sensor->vflip->val ? SC200PC_VFLIP_MASK : 0);
		cci_update_bits(sensor->regmap, SC200PC_REG_FLIP,
				SC200PC_HFLIP_MASK | SC200PC_VFLIP_MASK, val, &ret);
		break;
	case V4L2_CID_TEST_PATTERN:
		cci_update_bits(sensor->regmap, SC200PC_REG_TEST_PATTERN,
				SC200PC_TEST_PATTERN_BIT,
				ctrl->val ? SC200PC_TEST_PATTERN_BIT : 0, &ret);
		break;
	default:
		break;
	}

	cci_write(sensor->regmap, SC200PC_REG_GROUP_HOLD,
		  SC200PC_GROUP_HOLD_LAUNCH, &ret);

	pm_runtime_put(sensor->dev);

	return ret;
}

static const struct v4l2_ctrl_ops sc200pc_ctrl_ops = {
	.s_ctrl = sc200pc_set_ctrl,
};

static int sc200pc_init_controls(struct sc200pc *sensor)
{
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *ctrl;
	s64 hblank = SC200PC_LINE_LENGTH - SC200PC_WIDTH;
	s64 exposure_max = SC200PC_VTS_LOWLIGHT - SC200PC_EXPOSURE_MARGIN;
	s64 exposure_def = SC200PC_VTS_DEF - SC200PC_EXPOSURE_MARGIN;
	int ret;

	v4l2_ctrl_handler_init(hdl, 12);

	ctrl = v4l2_ctrl_new_int_menu(hdl, &sc200pc_ctrl_ops, V4L2_CID_LINK_FREQ,
				      0, 0, link_freq_menu_items);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops, V4L2_CID_PIXEL_RATE,
			  SC200PC_PIXEL_RATE, SC200PC_PIXEL_RATE, 1,
			  SC200PC_PIXEL_RATE);

	ctrl = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops, V4L2_CID_HBLANK,
				 hblank, hblank, 1, hblank);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->vblank = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops, V4L2_CID_VBLANK,
					   SC200PC_VTS_DEF - SC200PC_HEIGHT,
					   SC200PC_VTS_MAX - SC200PC_HEIGHT, 1,
					   SC200PC_VTS_DEF - SC200PC_HEIGHT);

	sensor->exposure = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     SC200PC_EXPOSURE_MIN, exposure_max,
					     1, exposure_def);

	sensor->gain = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops,
					 V4L2_CID_ANALOGUE_GAIN,
					 SC200PC_GAIN_MIN, SC200PC_GAIN_MAX, 1,
					 SC200PC_GAIN_MIN);

	sensor->hflip = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops,
					  V4L2_CID_HFLIP, 0, 1, 1, 0);
	sensor->vflip = v4l2_ctrl_new_std(hdl, &sc200pc_ctrl_ops,
					  V4L2_CID_VFLIP, 0, 1, 1, 0);

	v4l2_ctrl_new_std_menu_items(hdl, &sc200pc_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(sc200pc_test_pattern_menu) - 1,
				     0, 0, sc200pc_test_pattern_menu);

	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret)
		return ret;

	v4l2_ctrl_new_fwnode_properties(hdl, &sc200pc_ctrl_ops, &props);

	if (hdl->error)
		return hdl->error;

	v4l2_ctrl_cluster(3, &sensor->exposure);

	sensor->sd.ctrl_handler = hdl;

	return 0;
}

static void sc200pc_fill_format(struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = SC200PC_WIDTH;
	fmt->height = SC200PC_HEIGHT;
	fmt->code = SC200PC_MBUS_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int sc200pc_enable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	struct sc200pc *sensor = to_sc200pc(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret)
		return ret;

	ret = cci_write(sensor->regmap, SC200PC_REG_RESET, 0x01, NULL);
	if (ret)
		goto out;
	usleep_range(10000, 11000);

	ret = regmap_multi_reg_write(sensor->regmap, sc200pc_mode_1928x1088,
				     ARRAY_SIZE(sc200pc_mode_1928x1088));
	if (ret) {
		dev_err(sensor->dev, "failed to write mode registers: %d\n", ret);
		goto out;
	}

	ret = cci_write(sensor->regmap, SC200PC_REG_GROUP_HOLD_MODE,
			SC200PC_GROUP_HOLD_MODE_SYNC, NULL);
	if (ret)
		goto out;

	ret = __v4l2_ctrl_handler_setup(sd->ctrl_handler);
	if (ret)
		goto out;

	ret = cci_write(sensor->regmap, SC200PC_REG_STREAM, 0x01, NULL);

out:
	if (ret)
		pm_runtime_put(sensor->dev);

	return ret;
}

static int sc200pc_disable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   u32 pad, u64 streams_mask)
{
	struct sc200pc *sensor = to_sc200pc(sd);

	cci_write(sensor->regmap, SC200PC_REG_STREAM, 0x00, NULL);
	pm_runtime_put(sensor->dev);

	return 0;
}

static int sc200pc_set_format(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_format *fmt)
{
	sc200pc_fill_format(&fmt->format);
	*v4l2_subdev_state_get_format(state, fmt->pad) = fmt->format;

	return 0;
}

static int sc200pc_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = SC200PC_MBUS_CODE;

	return 0;
}

static int sc200pc_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0 || fse->code != SC200PC_MBUS_CODE)
		return -EINVAL;

	fse->min_width = SC200PC_WIDTH;
	fse->max_width = SC200PC_WIDTH;
	fse->min_height = SC200PC_HEIGHT;
	fse->max_height = SC200PC_HEIGHT;

	return 0;
}

static int sc200pc_get_selection(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = SC200PC_WIDTH;
		sel->r.height = SC200PC_HEIGHT;
		return 0;
	}

	return -EINVAL;
}

static int sc200pc_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state)
{
	sc200pc_fill_format(v4l2_subdev_state_get_format(state, 0));

	return 0;
}

static const struct v4l2_subdev_video_ops sc200pc_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops sc200pc_pad_ops = {
	.set_fmt = sc200pc_set_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.enum_mbus_code = sc200pc_enum_mbus_code,
	.enum_frame_size = sc200pc_enum_frame_size,
	.get_selection = sc200pc_get_selection,
	.enable_streams = sc200pc_enable_streams,
	.disable_streams = sc200pc_disable_streams,
};

static const struct v4l2_subdev_ops sc200pc_subdev_ops = {
	.video = &sc200pc_video_ops,
	.pad = &sc200pc_pad_ops,
};

static const struct media_entity_operations sc200pc_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static const struct v4l2_subdev_internal_ops sc200pc_internal_ops = {
	.init_state = sc200pc_init_state,
};

static int sc200pc_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct sc200pc *sensor = to_sc200pc(sd);

	gpiod_set_value_cansleep(sensor->powerdown, 1);
	gpiod_set_value_cansleep(sensor->reset, 1);
	regulator_bulk_disable(ARRAY_SIZE(sensor->supplies), sensor->supplies);
	clk_disable_unprepare(sensor->img_clk);

	return 0;
}

static int sc200pc_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct sc200pc *sensor = to_sc200pc(sd);
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(sensor->supplies), sensor->supplies);
	if (ret) {
		dev_err(dev, "failed to enable regulators: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(sensor->img_clk);
	if (ret) {
		dev_err(dev, "failed to enable clock: %d\n", ret);
		regulator_bulk_disable(ARRAY_SIZE(sensor->supplies),
				       sensor->supplies);
		return ret;
	}

	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(sensor->powerdown, 0);
	gpiod_set_value_cansleep(sensor->reset, 0);
	usleep_range(10000, 11000);

	return 0;
}

static int sc200pc_identify(struct sc200pc *sensor)
{
	u64 val;
	int ret;

	ret = cci_read(sensor->regmap, SC200PC_REG_CHIP_ID, &val, NULL);
	if (ret)
		return dev_err_probe(sensor->dev, ret, "failed to read chip id\n");

	dev_info(sensor->dev, "chip id 0x%04llx\n", val);
	if (val != SC200PC_CHIP_ID && val != swab16(SC200PC_CHIP_ID))
		return dev_err_probe(sensor->dev, -ENXIO,
				     "unexpected chip id 0x%04llx\n", val);

	return 0;
}

static int sc200pc_check_hwcfg(struct sc200pc *sensor)
{
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct device *dev = sensor->dev;
	struct fwnode_handle *ep;
	unsigned long bitmap;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "waiting for fwnode graph endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	dev_info(dev, "%u CSI-2 lanes, %u link frequencies (first %llu)\n",
		 bus_cfg.bus.mipi_csi2.num_data_lanes,
		 bus_cfg.nr_of_link_frequencies,
		 bus_cfg.nr_of_link_frequencies ? bus_cfg.link_frequencies[0] : 0);

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != SC200PC_DATA_LANES) {
		ret = dev_err_probe(dev, -EINVAL, "unsupported lane count %u\n",
				    bus_cfg.bus.mipi_csi2.num_data_lanes);
		goto out;
	}

	ret = v4l2_link_freq_to_bitmap(dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       link_freq_menu_items,
				       ARRAY_SIZE(link_freq_menu_items), &bitmap);
out:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int sc200pc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sc200pc *sensor;
	unsigned long rate;
	unsigned int i;
	int ret;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;
	v4l2_i2c_subdev_init(&sensor->sd, client, &sc200pc_subdev_ops);

	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return PTR_ERR(sensor->regmap);

	sensor->img_clk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(sensor->img_clk))
		return dev_err_probe(dev, PTR_ERR(sensor->img_clk),
				     "failed to get clock\n");

	rate = clk_get_rate(sensor->img_clk);
	if (rate != SC200PC_MCLK)
		dev_warn(dev, "unexpected clock rate %lu\n", rate);

	sensor->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset))
		return dev_err_probe(dev, PTR_ERR(sensor->reset),
				     "failed to get reset gpio\n");

	sensor->powerdown = devm_gpiod_get_optional(dev, "powerdown",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->powerdown))
		return dev_err_probe(dev, PTR_ERR(sensor->powerdown),
				     "failed to get powerdown gpio\n");

	for (i = 0; i < ARRAY_SIZE(sc200pc_supply_names); i++)
		sensor->supplies[i].supply = sc200pc_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(sensor->supplies),
				      sensor->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ret = sc200pc_power_on(dev);
	if (ret)
		return ret;

	ret = sc200pc_identify(sensor);
	if (ret)
		goto err_power_off;

	ret = sc200pc_check_hwcfg(sensor);
	if (ret)
		goto err_power_off;

	ret = sc200pc_init_controls(sensor);
	if (ret)
		goto err_ctrl_free;

	sensor->sd.internal_ops = &sc200pc_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.ops = &sc200pc_entity_ops;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_ctrl_free;

	sensor->sd.state_lock = sensor->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto err_entity_cleanup;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register subdev\n");
		goto err_pm;
	}

	pm_runtime_idle(dev);

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&sensor->sd);
err_entity_cleanup:
	media_entity_cleanup(&sensor->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
err_power_off:
	sc200pc_power_off(dev);

	return ret;
}

static void sc200pc_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct sc200pc *sensor = to_sc200pc(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(sensor->dev);
	if (!pm_runtime_status_suspended(sensor->dev)) {
		sc200pc_power_off(sensor->dev);
		pm_runtime_set_suspended(sensor->dev);
	}
}

static DEFINE_RUNTIME_DEV_PM_OPS(sc200pc_pm_ops, sc200pc_power_off,
				 sc200pc_power_on, NULL);

static const struct acpi_device_id sc200pc_acpi_ids[] = {
	{ "SSLC2000" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, sc200pc_acpi_ids);

static struct i2c_driver sc200pc_i2c_driver = {
	.driver = {
		.name = "sc200pc",
		.pm = pm_sleep_ptr(&sc200pc_pm_ops),
		.acpi_match_table = sc200pc_acpi_ids,
	},
	.probe = sc200pc_probe,
	.remove = sc200pc_remove,
};

module_i2c_driver(sc200pc_i2c_driver);

MODULE_DESCRIPTION("SmartSens SC200PC camera sensor driver");
MODULE_LICENSE("GPL");
