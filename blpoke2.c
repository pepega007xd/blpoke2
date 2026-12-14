// SPDX-License-Identifier: GPL-2.0
/*
 * blpoke2 - full-range brightness for AMD ATIF-limited laptop panels
 *
 * The panel's ATIF table reports a non-zero minimum input signal (20/255 on
 * the target machine).  amdgpu therefore clamps the backlight to that value
 * and ABM is configured with a non-zero minimum as well.
 *
 * This module hooks the three conversion helpers in amdgpu's display code to
 * map the userspace backlight range linearly onto the full 16-bit PWM range,
 * and reprograms the ABM table with min_abm_backlight = 0 so the firmware
 * does not clamp the low end.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/math64.h>
#include <linux/backlight.h>
#include <linux/suspend.h>
#include <linux/notifier.h>
#include <linux/mutex.h>

#define BL_MAX 65535U
#define MP_MAX 100000U
#define BL_LUT_SIZE 256

/*
 * CIE L* lightness curve, generated with:
 *
 *   L = 100 * i / 256
 *   Y = L / 903.2962                  if L <= 8
 *   Y = ((L + 16) / 116)^3            otherwise
 *   lut[i] = round(65535 * Y)
 *
 * This maps a perceptually uniform slider position to PWM duty.  The table
 * is interpolated, so the full 16-bit userspace range remains usable.
 */
static const u16 bl_perceptual_lut[BL_LUT_SIZE + 1] = {
	0x0000, 0x001c, 0x0039, 0x0055, 0x0071, 0x008e, 0x00aa, 0x00c6, 0x00e3, 0x00ff, 0x011b, 0x0138,
	0x0154, 0x0170, 0x018d, 0x01a9, 0x01c5, 0x01e2, 0x01fe, 0x021a, 0x0237, 0x0253, 0x0271, 0x028f,
	0x02ae, 0x02ce, 0x02ef, 0x0311, 0x0335, 0x0359, 0x037e, 0x03a5, 0x03cc, 0x03f4, 0x041e, 0x0449,
	0x0475, 0x04a2, 0x04d0, 0x04ff, 0x0530, 0x0562, 0x0595, 0x05c9, 0x05ff, 0x0636, 0x066e, 0x06a7,
	0x06e2, 0x071e, 0x075b, 0x079a, 0x07da, 0x081c, 0x085f, 0x08a3, 0x08e9, 0x0930, 0x0979, 0x09c4,
	0x0a0f, 0x0a5d, 0x0aab, 0x0afc, 0x0b4e, 0x0ba1, 0x0bf6, 0x0c4d, 0x0ca5, 0x0cff, 0x0d5b, 0x0db8,
	0x0e17, 0x0e78, 0x0eda, 0x0f3e, 0x0fa4, 0x100c, 0x1075, 0x10e0, 0x114d, 0x11bc, 0x122c, 0x129f,
	0x1313, 0x1389, 0x1401, 0x147b, 0x14f7, 0x1575, 0x15f5, 0x1677, 0x16fa, 0x1780, 0x1808, 0x1891,
	0x191d, 0x19ab, 0x1a3b, 0x1acd, 0x1b61, 0x1bf7, 0x1c90, 0x1d2a, 0x1dc7, 0x1e66, 0x1f07, 0x1faa,
	0x2050, 0x20f7, 0x21a1, 0x224d, 0x22fc, 0x23ad, 0x2460, 0x2515, 0x25cd, 0x2687, 0x2744, 0x2803,
	0x28c4, 0x2988, 0x2a4e, 0x2b16, 0x2be2, 0x2caf, 0x2d7f, 0x2e52, 0x2f27, 0x2ffe, 0x30d8, 0x31b5,
	0x3294, 0x3376, 0x345b, 0x3542, 0x362c, 0x3718, 0x3807, 0x38f9, 0x39ee, 0x3ae5, 0x3bdf, 0x3cdb,
	0x3ddb, 0x3edd, 0x3fe2, 0x40ea, 0x41f5, 0x4302, 0x4412, 0x4526, 0x463c, 0x4755, 0x4871, 0x498f,
	0x4ab1, 0x4bd6, 0x4cfe, 0x4e28, 0x4f56, 0x5087, 0x51ba, 0x52f1, 0x542b, 0x5568, 0x56a8, 0x57eb,
	0x5931, 0x5a7b, 0x5bc7, 0x5d17, 0x5e6a, 0x5fc0, 0x6119, 0x6276, 0x63d6, 0x6539, 0x669f, 0x6808,
	0x6975, 0x6ae6, 0x6c59, 0x6dd0, 0x6f4a, 0x70c8, 0x7249, 0x73cd, 0x7555, 0x76e0, 0x786f, 0x7a01,
	0x7b97, 0x7d30, 0x7ecd, 0x806d, 0x8211, 0x83b8, 0x8563, 0x8712, 0x88c4, 0x8a7a, 0x8c33, 0x8df0,
	0x8fb1, 0x9175, 0x933d, 0x9509, 0x96d8, 0x98ab, 0x9a82, 0x9c5d, 0x9e3b, 0xa01e, 0xa204, 0xa3ee,
	0xa5dc, 0xa7cd, 0xa9c3, 0xabbc, 0xadb9, 0xafbb, 0xb1c0, 0xb3c9, 0xb5d6, 0xb7e7, 0xb9fc, 0xbc15,
	0xbe32, 0xc053, 0xc279, 0xc4a2, 0xc6cf, 0xc901, 0xcb36, 0xcd70, 0xcfae, 0xd1f0, 0xd436, 0xd680,
	0xd8cf, 0xdb21, 0xdd78, 0xdfd4, 0xe233, 0xe497, 0xe6ff, 0xe96b, 0xebdc, 0xee51, 0xf0ca, 0xf348,
	0xf5ca, 0xf851, 0xfadc, 0xfd6b, 0xffff,
};

static u32 perceptual_forward(u32 user)
{
	u64 v;
	u32 idx, frac, a, b;

	if (user >= BL_MAX)
		return BL_MAX;

	v = (u64)user * BL_LUT_SIZE;
	idx = v / BL_MAX;
	frac = v % BL_MAX;
	a = bl_perceptual_lut[idx];
	b = bl_perceptual_lut[idx + 1];

	return a + (u32)div_u64((u64)(b - a) * frac, BL_MAX);
}

static u32 perceptual_inverse(u32 pwm)
{
	u32 lo = 0, hi = BL_LUT_SIZE, mid, frac;

	if (pwm >= BL_MAX)
		return BL_MAX;

	while (hi - lo > 1) {
		mid = (lo + hi) / 2;
		if (bl_perceptual_lut[mid] <= pwm)
			lo = mid;
		else
			hi = mid;
	}

	if (bl_perceptual_lut[hi] == bl_perceptual_lut[lo])
		return div_u64((u64)lo * BL_MAX, BL_LUT_SIZE);

	frac = div_u64((u64)(pwm - bl_perceptual_lut[lo]) * BL_MAX,
		       bl_perceptual_lut[hi] - bl_perceptual_lut[lo]);
	return div_u64((u64)lo * BL_MAX + frac, BL_LUT_SIZE);
}

struct mp_data { u32 user; };
struct pwm_data { u32 mp; u32 inst; };
struct user_data { u32 brightness; };

/* Must match struct dmcu_iram_parameters from amdgpu's power_helpers.h. */
struct dmcu_iram_parameters {
	unsigned int *backlight_lut_array;
	unsigned int backlight_lut_array_size;
	bool backlight_ramping_override;
	unsigned int backlight_ramping_reduction;
	unsigned int backlight_ramping_start;
	unsigned int min_abm_backlight;
	unsigned int set;
};

static bool debug;
module_param(debug, bool, 0644);
MODULE_PARM_DESC(debug, "Enable verbose debug logging");

static DEFINE_MUTEX(abm_lock);
static void *res_pool;
static void *mod_power;
static bool (*init_abm_config)(void *res_pool,
			       struct dmcu_iram_parameters params,
			       unsigned int inst);

#define bl_dbg(fmt, ...) do { if (debug) pr_info("blpoke2: " fmt, ##__VA_ARGS__); } while (0)

static int mp_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct mp_data *d = (void *)ri->data;

	d->user = (u32)regs_get_kernel_argument(regs, 1);
	return 0;
}

static int mp_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct mp_data *d = (void *)ri->data;
	u64 mp = div_u64((u64)d->user * MP_MAX, BL_MAX);

	bl_dbg("user %u -> millipercent %llu\n", d->user, mp);
	regs_set_return_value(regs, mp);
	return 0;
}

static int pwm_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pwm_data *d = (void *)ri->data;

	d->mp = (u32)regs_get_kernel_argument(regs, 1);
	d->inst = (u32)regs_get_kernel_argument(regs, 2);
	return 0;
}

static int pwm_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct pwm_data *d = (void *)ri->data;
	u32 pwm;

	if (d->inst != 0)
		return 0;

	if (d->mp >= MP_MAX)
		pwm = BL_MAX;
	else
		pwm = perceptual_forward(div_u64((u64)d->mp * BL_MAX, MP_MAX));
	bl_dbg("millipercent %u -> pwm %u\n", d->mp, pwm);
	regs_set_return_value(regs, pwm);
	return 0;
}

static int user_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct user_data *d = (void *)ri->data;

	d->brightness = (u32)regs_get_kernel_argument(regs, 1);
	return 0;
}

static int user_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct user_data *d = (void *)ri->data;

	/* Convert the hardware PWM value back to the perceptual slider scale. */
	regs_set_return_value(regs, perceptual_inverse(d->brightness));
	return 0;
}

static int capture_mod_power(struct kprobe *kp, struct pt_regs *regs)
{
	mod_power = (void *)regs_get_kernel_argument(regs, 0);
	return 0;
}

static int capture_res_pool(struct kprobe *kp, struct pt_regs *regs)
{
	res_pool = (void *)regs_get_kernel_argument(regs, 0);
	return 0;
}

static struct kretprobe mp_kr = {
	.kp.symbol_name = "convert_brightness_to_millipercent",
	.entry_handler = mp_entry,
	.handler = mp_ret,
	.data_size = sizeof(struct mp_data),
	.maxactive = 8,
};

static struct kretprobe pwm_kr = {
	.kp.symbol_name = "backlight_millipercent_to_pwm",
	.entry_handler = pwm_entry,
	.handler = pwm_ret,
	.data_size = sizeof(struct pwm_data),
	.maxactive = 8,
};

static struct kretprobe user_kr = {
	.kp.symbol_name = "convert_brightness_to_user",
	.entry_handler = user_entry,
	.handler = user_ret,
	.data_size = sizeof(struct user_data),
	.maxactive = 8,
};

static struct kprobe capture_mp_kp = {
	.symbol_name = "mod_power_set_backlight_percent",
	.pre_handler = capture_mod_power,
};

static struct kprobe abm_kp = {
	.symbol_name = "dmub_init_abm_config",
	.pre_handler = capture_res_pool,
};

static unsigned long resolve_symbol(const char *name)
{
	struct kprobe kp = { .symbol_name = name };
	unsigned long addr;
	int ret;

	ret = register_kprobe(&kp);
	if (ret)
		return 0;
	addr = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return addr;
}

static int apply_abm_min(void)
{
	unsigned int linear_lut[16];
	struct dmcu_iram_parameters params;
	int i;
	int ret = 0;

	mutex_lock(&abm_lock);
	if (!res_pool || !init_abm_config) {
		ret = -ENODEV;
		goto out;
	}

	for (i = 0; i < 16; i++)
		linear_lut[i] = BL_MAX * i / 15;

	params.set = 0;
	params.backlight_ramping_override = false;
	params.backlight_ramping_start = 0xCCCC;
	params.backlight_ramping_reduction = 0xCCCCCCCC;
	params.backlight_lut_array_size = 16;
	params.backlight_lut_array = linear_lut;
	params.min_abm_backlight = 0;

	if (!init_abm_config(res_pool, params, 0)) {
		ret = -EIO;
		goto out;
	}
	bl_dbg("ABM min_abm_backlight set to 0\n");
out:
	mutex_unlock(&abm_lock);
	return ret;
}

static int capture_power_paths(void)
{
	struct backlight_device *bd;
	unsigned long addr;
	bool (*hw_init)(void *mod_power);
	int ret;

	bd = backlight_device_get_by_name("amdgpu_bl1");
	if (!bd)
		return -ENODEV;

	ret = register_kprobe(&capture_mp_kp);
	if (ret)
		return ret;
	backlight_device_set_brightness(bd, bd->props.brightness);
	unregister_kprobe(&capture_mp_kp);
	if (!mod_power)
		return -ENODEV;

	addr = resolve_symbol("mod_power_hw_init_backlight");
	if (!addr)
		return -ENOENT;
	hw_init = (void *)addr;

	bl_dbg("mod_power=%p, res_pool before=%p\n", mod_power, res_pool);
	if (!hw_init(mod_power))
		return -EIO;
	bl_dbg("res_pool after=%p\n", res_pool);
	return res_pool ? 0 : -ENODEV;
}

static void reapply_brightness(void)
{
	struct backlight_device *bd;
	int ret;

	bd = backlight_device_get_by_name("amdgpu_bl1");
	if (!bd) {
		pr_warn("blpoke2: resume: amdgpu_bl1 not found\n");
		return;
	}

	ret = backlight_device_set_brightness(bd, bd->props.brightness);
	if (ret)
		pr_warn("blpoke2: resume: failed to reapply brightness %u: %d\n",
			bd->props.brightness, ret);
	else
		bl_dbg("resume: brightness %u re-applied\n", bd->props.brightness);
}


static int pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	if (action == PM_POST_SUSPEND || action == PM_POST_HIBERNATION) {
		int ret = apply_abm_min();

		/*
		 * Re-sending the ABM configuration resets the firmware's backlight
		 * output.  amdgpu has already restored its requested level at this
		 * point, so push that level again after changing the ABM minimum.
		 */
		if (ret)
			pr_warn("blpoke2: resume: ABM reconfiguration failed: %d\n", ret);
		reapply_brightness();
	}
	return NOTIFY_OK;
}

static struct notifier_block pm_nb = {
	.notifier_call = pm_notify,
};

static int __init blpoke2_init(void)
{
	int ret;

	ret = register_kretprobe(&mp_kr);
	if (ret)
		return ret;
	ret = register_kretprobe(&pwm_kr);
	if (ret)
		goto err_mp;
	ret = register_kretprobe(&user_kr);
	if (ret)
		goto err_pwm;
	ret = register_kprobe(&abm_kp);
	if (ret)
		goto err_user;

	init_abm_config = (void *)abm_kp.addr;

	ret = capture_power_paths();
	if (ret)
		pr_warn("blpoke2: could not capture amdgpu power path: %d\n", ret);
	else
		apply_abm_min();

	ret = register_pm_notifier(&pm_nb);
	if (ret)
		goto err_abm;

	pr_info("blpoke2: full-range brightness enabled (0..%u)\n", BL_MAX);
	return 0;

err_abm:
	unregister_kprobe(&abm_kp);
err_user:
	unregister_kretprobe(&user_kr);
err_pwm:
	unregister_kretprobe(&pwm_kr);
err_mp:
	unregister_kretprobe(&mp_kr);
	return ret;
}

static void __exit blpoke2_exit(void)
{
	unregister_pm_notifier(&pm_nb);
	unregister_kprobe(&abm_kp);
	unregister_kretprobe(&user_kr);
	unregister_kretprobe(&pwm_kr);
	unregister_kretprobe(&mp_kr);
	pr_info("blpoke2: unloaded\n");
}

module_init(blpoke2_init);
module_exit(blpoke2_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Full-range backlight for AMD ATIF min-signal limited panels");
MODULE_SOFTDEP("pre: amdgpu");
