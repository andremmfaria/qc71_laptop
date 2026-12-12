#ifndef QC71_LAPTOP_FAN_H
#define QC71_LAPTOP_FAN_H

#include <linux/init.h>
#include <linux/types.h>

/* ========================================================================== */

#define FAN_MAX_PWM        200
#define FAN_CTRL_MAX_LEVEL   7
#define FAN_CTRL_LEVEL(level) (128 + (level))

#define QC71_FAN_AUTO_OFFICE 0xA0
#define QC71_FAN_AUTO_GAMING 0x00

/* ========================================================================== */

int qc71_fan_get_rpm(uint8_t fan_index);
int qc71_fan_query_abnorm(void);
int qc71_fan_get_pwm(uint8_t fan_index);
int qc71_fan_set_pwm(uint8_t fan_index, uint8_t pwm);
int qc71_fan_get_temp(uint8_t fan_index);
int qc71_fan_get_mode(void);
int qc71_fan_set_mode(uint8_t mode);
uint8_t qc71_fan_get_auto_ctrl(void);
int qc71_fan_set_auto_ctrl(uint8_t value);
int qc71_fan_get_boost(void);
int qc71_fan_set_boost(bool on);
void qc71_fan_boost_changed(void);
void qc71_fan_init_auto_ctrl(void);

#endif /* QC71_LAPTOP_FAN_H */
