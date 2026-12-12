// SPDX-License-Identifier: GPL-2.0-only
/*
 * KCAL colour control for the DSPP PCC.
 *
 * Offers the usual KCAL files in /sys/devices/platform/kcal_ctrl.0, which
 * KCAL apps and kernel managers look for, and turns them into one 3x3
 * colour matrix. The colour processing code applies that matrix on top of
 * the PCC userspace sets (night light, colour modes), so those keep working.
 *
 * Colour, saturation, hue and value are linear in the PCC's first order
 * coefficients (1.0 = 1 << 15). Contrast and invert also add a constant to
 * each channel, through the PCC's constant term, where full white is the
 * same 1 << 15.
 */

#include <linux/device.h>
#include <linux/fixp-arith.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>

#include "sde_color_processing.h"
#include "sde_kcal.h"

/* Ranges of the KCAL interface, as KCAL apps expect them */
#define KCAL_RGB_MIN		1
#define KCAL_RGB_MAX		256	/* full channel */
#define KCAL_MIN_DEFAULT	35	/* lowest any channel goes */
#define KCAL_SAT_MIN		128	/* grayscale */
#define KCAL_SAT_NEUTRAL	255
#define KCAL_SAT_MAX		383	/* twice the saturation */
#define KCAL_HUE_MAX		1536	/* a full turn */
#define KCAL_VAL_MIN		128	/* half the value */
#define KCAL_VAL_NEUTRAL	255
#define KCAL_VAL_MAX		383
#define KCAL_CONT_MIN		128	/* flat gray */
#define KCAL_CONT_NEUTRAL	255
#define KCAL_CONT_MAX		383	/* twice the contrast */

/* KCAL_RGB_MAX << KCAL_RGB_SHIFT == SDE_KCAL_ONE */
#define KCAL_RGB_SHIFT		7

/*
 * Rec. 709 luma weights in Q15, rounded so they add up to exactly 1.0.
 * Saturation and hue turn around the gray axis these define, so they keep
 * the brightness of each colour.
 */
#define LUMA_R	6967
#define LUMA_G	23435
#define LUMA_B	2366

/*
 * Middle row of the hue rotation's sine term. The other rows follow from
 * the luma weights; this one is what keeps luma unchanged:
 * ((lr^2 + lb(1 - lr)) / lg, lr - lb, -(lr(1 - lb) + lb^2) / lg) in Q15.
 */
#define HUE_SIN_GR	4676
#define HUE_SIN_GG	4601
#define HUE_SIN_GB	(-9277)

struct kcal_state {
	u32 rgb[3];
	u32 min;
	bool enable;
	u32 sat;
	u32 hue;
	u32 val;
	u32 cont;
	bool invert;
};

static struct kcal_state kcal = {
	.rgb = { KCAL_RGB_MAX, KCAL_RGB_MAX, KCAL_RGB_MAX },
	.min = KCAL_MIN_DEFAULT,
	.enable = true,
	.sat = KCAL_SAT_NEUTRAL,
	.hue = 0,
	.val = KCAL_VAL_NEUTRAL,
	.cont = KCAL_CONT_NEUTRAL,
	.invert = false,
};

/* Serialises sysfs writers */
static DEFINE_MUTEX(kcal_lock);

/* The matrix the commit path reads */
static DEFINE_SPINLOCK(kcal_matrix_lock);
static s32 kcal_matrix[3][3];
static s32 kcal_offset[3];
static bool kcal_matrix_active;

static struct platform_device *kcal_pdev;

static s32 q15_mul(s64 a, s64 b)
{
	return (s32)((a * b + (1 << 14)) >> 15);
}

static void mat_mul(s32 out[3][3], const s32 a[3][3], const s32 b[3][3])
{
	int i, j, k;

	for (i = 0; i < 3; i++) {
		for (j = 0; j < 3; j++) {
			s64 sum = 0;

			for (k = 0; k < 3; k++)
				sum += (s64)a[i][k] * b[k][j];
			out[i][j] = (s32)((sum + (1 << 14)) >> 15);
		}
	}
}

static void mat_identity(s32 m[3][3])
{
	int i, j;

	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++)
			m[i][j] = i == j ? SDE_KCAL_ONE : 0;
}

/* Saturation around the gray axis: 0 is grayscale, 1.0 leaves it */
static void mat_saturation(s32 m[3][3], s32 s)
{
	static const s32 luma[3] = { LUMA_R, LUMA_G, LUMA_B };
	int i, j;

	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++)
			m[i][j] = luma[j] + q15_mul(s,
				(i == j ? SDE_KCAL_ONE : 0) - luma[j]);
}

/* Hue rotation around the gray axis, keeping luma */
static void mat_hue(s32 m[3][3], u32 hue)
{
	static const s32 luma[3] = { LUMA_R, LUMA_G, LUMA_B };
	static const s32 sin_term[3][3] = {
		{ -LUMA_R, -LUMA_G, SDE_KCAL_ONE - LUMA_B },
		{ HUE_SIN_GR, HUE_SIN_GG, HUE_SIN_GB },
		{ -(SDE_KCAL_ONE - LUMA_R), LUMA_G, LUMA_B },
	};
	/* Q31 to Q15, rounded, so cos(0) is exactly 1.0 */
	s32 c = (s32)(((s64)fixp_cos32_rad(hue, KCAL_HUE_MAX) + (1 << 15)) >> 16);
	s32 s = (s32)(((s64)fixp_sin32_rad(hue, KCAL_HUE_MAX) + (1 << 15)) >> 16);
	int i, j;

	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++)
			m[i][j] = luma[j] +
				q15_mul(c, (i == j ? SDE_KCAL_ONE : 0) - luma[j]) +
				q15_mul(s, sin_term[i][j]);
}

/* Called with kcal_lock held */
static void kcal_update_matrix(void)
{
	s32 sat[3][3], hue[3][3], m[3][3];
	s32 s = DIV_ROUND_CLOSEST((s32)(kcal.sat - KCAL_SAT_MIN) * SDE_KCAL_ONE,
				  KCAL_SAT_NEUTRAL - KCAL_SAT_MIN);
	s32 v = DIV_ROUND_CLOSEST(kcal.val * SDE_KCAL_ONE, KCAL_VAL_NEUTRAL);
	s32 k = DIV_ROUND_CLOSEST((s32)(kcal.cont - KCAL_CONT_MIN) * SDE_KCAL_ONE,
				  KCAL_CONT_NEUTRAL - KCAL_CONT_MIN);
	s32 offset[3];
	bool active = false;
	int i, j;

	mat_saturation(sat, s);
	if (kcal.hue && kcal.hue != KCAL_HUE_MAX) {
		mat_hue(hue, kcal.hue);
		mat_mul(m, sat, hue);
	} else {
		memcpy(m, sat, sizeof(m));
	}

	/* Channel gains, so they set the white point of the result */
	for (i = 0; i < 3; i++) {
		s32 gain = max(kcal.rgb[i], kcal.min) << KCAL_RGB_SHIFT;

		gain = q15_mul(gain, v);
		for (j = 0; j < 3; j++)
			m[i][j] = q15_mul(m[i][j], gain);
	}

	/* Contrast around mid gray: k * x + (1 - k) / 2 */
	for (i = 0; i < 3; i++) {
		for (j = 0; j < 3; j++)
			m[i][j] = q15_mul(m[i][j], k);
		offset[i] = (SDE_KCAL_ONE - k) / 2;
	}

	/* Invert last: 1 - x */
	if (kcal.invert) {
		for (i = 0; i < 3; i++) {
			for (j = 0; j < 3; j++)
				m[i][j] = -m[i][j];
			offset[i] = SDE_KCAL_ONE - offset[i];
		}
	}

	for (i = 0; i < 3; i++) {
		if (offset[i])
			active = true;
		for (j = 0; j < 3; j++)
			if (m[i][j] != (i == j ? SDE_KCAL_ONE : 0))
				active = true;
	}

	spin_lock(&kcal_matrix_lock);
	memcpy(kcal_matrix, m, sizeof(m));
	memcpy(kcal_offset, offset, sizeof(offset));
	kcal_matrix_active = kcal.enable && active;
	spin_unlock(&kcal_matrix_lock);

	sde_cp_pcc_override_changed();
}

bool sde_kcal_get_transform(s32 m[3][3], s32 offset[3])
{
	bool active;

	spin_lock(&kcal_matrix_lock);
	active = kcal_matrix_active;
	if (active) {
		memcpy(m, kcal_matrix, sizeof(kcal_matrix));
		memcpy(offset, kcal_offset, sizeof(kcal_offset));
	}
	spin_unlock(&kcal_matrix_lock);

	if (!active) {
		mat_identity(m);
		memset(offset, 0, sizeof(kcal_offset));
	}
	return active;
}

static ssize_t kcal_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "%u %u %u\n",
			  kcal.rgb[0], kcal.rgb[1], kcal.rgb[2]);
}

static ssize_t kcal_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	u32 r, g, b;

	if (sscanf(buf, "%u %u %u", &r, &g, &b) != 3)
		return -EINVAL;
	if (r < KCAL_RGB_MIN || r > KCAL_RGB_MAX ||
	    g < KCAL_RGB_MIN || g > KCAL_RGB_MAX ||
	    b < KCAL_RGB_MIN || b > KCAL_RGB_MAX)
		return -EINVAL;

	mutex_lock(&kcal_lock);
	kcal.rgb[0] = r;
	kcal.rgb[1] = g;
	kcal.rgb[2] = b;
	kcal_update_matrix();
	mutex_unlock(&kcal_lock);
	return count;
}
static DEVICE_ATTR_RW(kcal);

/* One number in [lo, hi] */
static ssize_t kcal_store_u32(const char *buf, size_t count, u32 *field,
			      u32 lo, u32 hi)
{
	u32 v;
	int ret = kstrtou32(buf, 10, &v);

	if (ret)
		return ret;
	if (v < lo || v > hi)
		return -EINVAL;

	mutex_lock(&kcal_lock);
	*field = v;
	kcal_update_matrix();
	mutex_unlock(&kcal_lock);
	return count;
}

#define KCAL_U32_ATTR(_name, _field, _lo, _hi)				\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	return sysfs_emit(buf, "%u\n", kcal._field);			\
}									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	return kcal_store_u32(buf, count, &kcal._field, _lo, _hi);	\
}									\
static DEVICE_ATTR_RW(_name)

KCAL_U32_ATTR(kcal_min, min, KCAL_RGB_MIN, KCAL_RGB_MAX);
KCAL_U32_ATTR(kcal_sat, sat, KCAL_SAT_MIN, KCAL_SAT_MAX);
KCAL_U32_ATTR(kcal_hue, hue, 0, KCAL_HUE_MAX);
KCAL_U32_ATTR(kcal_val, val, KCAL_VAL_MIN, KCAL_VAL_MAX);
KCAL_U32_ATTR(kcal_cont, cont, KCAL_CONT_MIN, KCAL_CONT_MAX);

static ssize_t kcal_store_bool(const char *buf, size_t count, bool *field)
{
	bool v;
	int ret = kstrtobool(buf, &v);

	if (ret)
		return ret;

	mutex_lock(&kcal_lock);
	*field = v;
	kcal_update_matrix();
	mutex_unlock(&kcal_lock);
	return count;
}

#define KCAL_BOOL_ATTR(_name, _field)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	return sysfs_emit(buf, "%d\n", kcal._field);			\
}									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	return kcal_store_bool(buf, count, &kcal._field);		\
}									\
static DEVICE_ATTR_RW(_name)

KCAL_BOOL_ATTR(kcal_enable, enable);
KCAL_BOOL_ATTR(kcal_invert, invert);

static struct attribute *kcal_attrs[] = {
	&dev_attr_kcal.attr,
	&dev_attr_kcal_min.attr,
	&dev_attr_kcal_enable.attr,
	&dev_attr_kcal_sat.attr,
	&dev_attr_kcal_hue.attr,
	&dev_attr_kcal_val.attr,
	&dev_attr_kcal_cont.attr,
	&dev_attr_kcal_invert.attr,
	NULL,
};

static const struct attribute_group kcal_attr_group = {
	.attrs = kcal_attrs,
};

int sde_kcal_init(void)
{
	int ret;

	kcal_pdev = platform_device_register_simple("kcal_ctrl", 0, NULL, 0);
	if (IS_ERR(kcal_pdev)) {
		ret = PTR_ERR(kcal_pdev);
		kcal_pdev = NULL;
		return ret;
	}

	ret = sysfs_create_group(&kcal_pdev->dev.kobj, &kcal_attr_group);
	if (ret) {
		platform_device_unregister(kcal_pdev);
		kcal_pdev = NULL;
		return ret;
	}

	mutex_lock(&kcal_lock);
	kcal_update_matrix();
	mutex_unlock(&kcal_lock);
	return 0;
}

void sde_kcal_exit(void)
{
	if (!kcal_pdev)
		return;

	sysfs_remove_group(&kcal_pdev->dev.kobj, &kcal_attr_group);
	platform_device_unregister(kcal_pdev);
	kcal_pdev = NULL;
}
