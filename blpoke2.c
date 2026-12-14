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

	pwm = d->mp >= MP_MAX ? BL_MAX : div_u64((u64)d->mp * BL_MAX, MP_MAX);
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

	/* Our PWM values are already in the userspace 0..65535 range. */
	regs_set_return_value(regs, d->brightness);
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
