// SPDX-License-Identifier: GPL-2.0
#include "pr.h"

#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 12, 0)
static inline int fixp_linear_interpolate(int x0, int y0, int x1, int y1, int x)
{
	if (y0 == y1 || x == x0)
		return y0;
	if (x1 == x0 || x == x1)
		return y1;

	return y0 + ((y1 - y0) * (x - x0) / (x1 - x0));
}
#else
#include <linux/bug.h> /* fixp-arith.h needs it, but doesn't include it */
#include <linux/fixp-arith.h>
#endif

#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/types.h>

#include "ec.h"
#include "fan.h"
#include "features.h"
#include "util.h"

/* ========================================================================== */

static const uint16_t qc71_fan_rpm_addrs[] = {
	FAN_RPM_1_ADDR,
	FAN_RPM_2_ADDR,
};

static const uint16_t qc71_fan_pwm_addrs[] = {
	FAN_PWM_1_ADDR,
	FAN_PWM_2_ADDR,
};

static const uint16_t qc71_fan_temp_addrs[] = {
	FAN_TEMP_1_ADDR,
	FAN_TEMP_2_ADDR,
};

/* ========================================================================== */

static DEFINE_MUTEX(fan_lock);

/*
 * The value written to the fan control byte to hand the fans back to the EC. On EC firmware with
 * the third fan interface (BIOS_CTRL_2_FAN_V3) it also selects the performance mode: 0xA0 is the
 * "office" mode (lower power limits, office fan table) and 0x00 the "gaming" mode. Upstream always
 * wrote 0xA0, which is kept as the default.
 */
static uint8_t qc71_fan_auto_ctrl = QC71_FAN_AUTO_OFFICE;

/* ========================================================================== */

static int qc71_fan_get_status(void)
{
	return ec_read_byte(FAN_CTRL_ADDR);
}

/* 'fan_lock' must be held */
static int qc71_fan_get_mode_unlocked(void)
{
	int err;

	lockdep_assert_held(&fan_lock);

	err = ec_read_byte(CTRL_1_ADDR);
	if (err < 0)
		return err;

	if (err & CTRL_1_MANUAL_MODE) {
		err = qc71_fan_get_status();
		if (err < 0)
			return err;

		if (err == qc71_fan_auto_ctrl) {
			err = 2; /* automatic fan control */
		} else if (err & FAN_CTRL_FAN_BOOST) {
			err = qc71_fan_get_pwm(0);

			if (err < 0)
				return err;

			if (err == FAN_MAX_PWM)
				err = 0; /* disengaged */
			else
				err = 1; /* manual */

		} else if (err & FAN_CTRL_AUTO) {
			err = 2; /* automatic fan control */
		} else {
			err = 1; /* manual */
		}
	} else {
		err = 2; /* automatic fan control */
	}

	return err;
}

/* ========================================================================== */

int qc71_fan_get_rpm(uint8_t fan_index)
{
	union qc71_ec_result res;
	int err;

	if (fan_index >= ARRAY_SIZE(qc71_fan_rpm_addrs))
		return -EINVAL;

	err = qc71_ec_read(qc71_fan_rpm_addrs[fan_index], &res);

	if (err)
		return err;

	return res.bytes.b1 << 8 | res.bytes.b2;
}

int qc71_fan_query_abnorm(void)
{
	int res = ec_read_byte(CTRL_1_ADDR);

	if (res < 0)
		return res;

	return !!(res & CTRL_1_FAN_ABNORMAL);
}

int qc71_fan_get_pwm(uint8_t fan_index)
{
	int err;

	if (fan_index >= ARRAY_SIZE(qc71_fan_pwm_addrs))
		return -EINVAL;

	err = ec_read_byte(qc71_fan_pwm_addrs[fan_index]);
	if (err < 0)
		return err;

	return fixp_linear_interpolate(0, 0, FAN_MAX_PWM, U8_MAX, err);
}

int qc71_fan_set_pwm(uint8_t fan_index, uint8_t pwm)
{
	if (fan_index >= ARRAY_SIZE(qc71_fan_pwm_addrs))
		return -EINVAL;

	return ec_write_byte(qc71_fan_pwm_addrs[fan_index],
			     fixp_linear_interpolate(0, 0,
						     U8_MAX, FAN_MAX_PWM,
						     pwm));
}

int qc71_fan_get_temp(uint8_t fan_index)
{
	if (fan_index >= ARRAY_SIZE(qc71_fan_temp_addrs))
		return -EINVAL;

	return ec_read_byte(qc71_fan_temp_addrs[fan_index]);
}

int qc71_fan_get_mode(void)
{
	int err = mutex_lock_interruptible(&fan_lock);

	if (err)
		return err;

	err = qc71_fan_get_mode_unlocked();

	mutex_unlock(&fan_lock);
	return err;
}

/*
 * Under manual fan control the EC applies the gaming power limits whatever the selected mode. In
 * office mode, write the EC's own office defaults to the custom power limit registers, which the
 * EC honours while its manual control bit is set (and clears when it is cleared).
 * 'fan_lock' must be held.
 */
static int qc71_fan_apply_manual_power_limits(void)
{
	int pl1 = 0, pl2 = 0, err;

	if (!qc71_features.perf_mode)
		return 0;

	if (qc71_fan_auto_ctrl == QC71_FAN_AUTO_OFFICE) {
		pl1 = ec_read_byte(OFFICE_PL1_DEFAULT_ADDR);
		if (pl1 < 0)
			return pl1;
		pl2 = ec_read_byte(OFFICE_PL2_DEFAULT_ADDR);
		if (pl2 < 0)
			return pl2;
	}

	err = ec_write_byte(PL1_ADDR, pl1);
	if (err < 0)
		return err;

	return ec_write_byte(PL2_ADDR, pl2);
}

int qc71_fan_set_mode(uint8_t mode)
{
	int err, oldpwm;

	err = mutex_lock_interruptible(&fan_lock);
	if (err)
		return err;

	switch (mode) {
	case 0:
		err = ec_write_byte(FAN_CTRL_ADDR, FAN_CTRL_FAN_BOOST);
		if (err)
			goto out;

		err = qc71_fan_set_pwm(0, FAN_MAX_PWM);
		break;
	case 1:
		oldpwm = err = qc71_fan_get_pwm(0);
		if (err < 0)
			goto out;

		err = ec_write_byte(FAN_CTRL_ADDR, FAN_CTRL_FAN_BOOST);
		if (err < 0)
			goto out;

		err = qc71_fan_set_pwm(0, oldpwm);
		if (err < 0) {
			/* try to restore automatic fan control */
			int restore_err = ec_write_byte(FAN_CTRL_ADDR, qc71_fan_auto_ctrl);

			if (restore_err < 0)
				pr_warn("failed to restore automatic fan control: %d\n", restore_err);
		}

		break;
	case 2:
		err = ec_write_byte(FAN_CTRL_ADDR, qc71_fan_auto_ctrl);
		break;
	default:
		err = -EINVAL;
		break;
	}

	if (err >= 0 && mode != 2) {
		int pl_err = qc71_fan_apply_manual_power_limits();

		if (pl_err < 0)
			pr_warn("failed to set the power limits for manual fan control: %d\n", pl_err);
	}

out:
	mutex_unlock(&fan_lock);
	return err;
}

/* ========================================================================== */

/*
 * The selected value for automatic fan control. While the fans are automatic it is taken from the
 * EC, because the performance key beside the power button toggles office mode (bit 7) in the EC
 * itself, without any event: 0xA0 and 0x20 alternate on the A62.
 */
uint8_t qc71_fan_get_auto_ctrl(void)
{
	int mode, status;

	if (mutex_lock_interruptible(&fan_lock))
		return READ_ONCE(qc71_fan_auto_ctrl);

	mode = qc71_fan_get_mode_unlocked();
	status = mode == 2 ? qc71_fan_get_status() : -1;
	if (status >= 0 && !(status & FAN_CTRL_FAN_BOOST))
		WRITE_ONCE(qc71_fan_auto_ctrl,
			   (status & 0x80) ? QC71_FAN_AUTO_OFFICE : QC71_FAN_AUTO_GAMING);

	mutex_unlock(&fan_lock);
	return READ_ONCE(qc71_fan_auto_ctrl);
}

/* Select the value used for automatic fan control, and apply it if the fans are automatic now. */
int qc71_fan_set_auto_ctrl(uint8_t value)
{
	int err;

	err = mutex_lock_interruptible(&fan_lock);
	if (err)
		return err;

	err = qc71_fan_get_mode_unlocked();
	if (err >= 0) {
		bool automatic = err == 2;

		WRITE_ONCE(qc71_fan_auto_ctrl, value);
		err = automatic ? ec_write_byte(FAN_CTRL_ADDR, value) :
				  qc71_fan_apply_manual_power_limits();
	}

	mutex_unlock(&fan_lock);
	return err;
}

/* Fan boost is the EC's own full speed state (0x751 bit 6), set through fan_boost. */
int qc71_fan_get_boost(void)
{
	int ctrl = ec_read_byte(CTRL_1_ADDR), status;

	if (ctrl < 0)
		return ctrl;
	if (ctrl & CTRL_1_MANUAL_MODE)
		return 0; /* the boost bit means manual duty control here */

	status = qc71_fan_get_status();
	if (status < 0)
		return status;

	return !!(status & FAN_CTRL_FAN_BOOST);
}

int qc71_fan_set_boost(bool on)
{
	int err;

	err = mutex_lock_interruptible(&fan_lock);
	if (err)
		return err;

	err = qc71_fan_get_mode_unlocked();
	if (err == 2)
		err = ec_write_byte(FAN_CTRL_ADDR, on ? FAN_CTRL_FAN_BOOST : qc71_fan_auto_ctrl);
	else if (err >= 0)
		err = -EBUSY; /* manual fan control is active */

	mutex_unlock(&fan_lock);
	return err;
}

/*
 * The EC reports a fan boost change. When boost ends the EC writes its own value to the fan
 * control byte, which may be a different performance mode; put the selected one back, as the
 * vendor's Windows software does.
 */
void qc71_fan_boost_changed(void)
{
	int ctrl, status;

	if (mutex_lock_interruptible(&fan_lock))
		return;

	ctrl = ec_read_byte(CTRL_1_ADDR);
	status = qc71_fan_get_status();
	if (ctrl >= 0 && status >= 0 && !(ctrl & CTRL_1_MANUAL_MODE) &&
	    !(status & FAN_CTRL_FAN_BOOST) && (status & 0x80) != (qc71_fan_auto_ctrl & 0x80)) {
		int err = ec_write_byte(FAN_CTRL_ADDR, qc71_fan_auto_ctrl);

		pr_info("fan boost off, restoring %#04x over %#04x: %d\n",
			qc71_fan_auto_ctrl, status, err);
	}

	mutex_unlock(&fan_lock);
}

/* Start from the mode the EC is in, or from its default mode while the fans are not automatic. */
void __init qc71_fan_init_auto_ctrl(void)
{
	int ctrl = ec_read_byte(CTRL_1_ADDR);
	int status = qc71_fan_get_status();
	int oem = ec_read_byte(BIOS_CTRL_2_ADDR);
	bool office;

	if (ctrl >= 0 && status >= 0 && !(ctrl & CTRL_1_MANUAL_MODE) &&
	    !(status & FAN_CTRL_FAN_BOOST))
		office = status & 0x80;
	else
		office = oem >= 0 && (oem & BIOS_CTRL_2_DEFAULT_MODE);

	qc71_fan_auto_ctrl = office ? QC71_FAN_AUTO_OFFICE : QC71_FAN_AUTO_GAMING;
	pr_info("performance mode: %s\n", office ? "office" : "gaming");
}
