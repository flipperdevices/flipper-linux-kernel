// SPDX-License-Identifier: GPL-2.0
/*
 * BQ257XX Battery Charger Driver
 * Copyright (C) 2025 Chris Morgan <macromorgan@hotmail.com>
 */

#include <linux/bitfield.h>
#include <linux/byteorder/generic.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/interrupt.h>
#include <linux/mfd/bq257xx.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

/* Forward declaration of driver data. */
struct bq257xx_chg;

/* Parts of the device state for bq257xx_get_state() to read */
#define BQ257XX_STATE_ONLINE	BIT(0)
#define BQ257XX_STATE_CHARGE	BIT(1)
#define BQ257XX_STATE_FAULTS	BIT(2)
#define BQ257XX_STATE_ALL	(BQ257XX_STATE_ONLINE | BQ257XX_STATE_CHARGE | \
				 BQ257XX_STATE_FAULTS)
/* Sampled on request only, as the loops toggle too often to notify about */
#define BQ257XX_STATE_REGULATION	BIT(3)

/* Input current available from a USB 2.0 port without negotiation */
#define BQ257XX_USB_DEFAULT_UA	500000

/* Cooling states, each taking a tenth off the battery's max charging current */
#define BQ257XX_COOLING_STATES	10

/* Battery temperature whose OCV table maps the charge control thresholds */
#define BQ257XX_OCV_TEMP_C	25

/*
 * Kick the 1s BQ25792 watchdog four times per period, so that traffic on the
 * shared bus or scheduling delays can't let it expire under a running system
 */
#define BQ25792_WDT_KICK_MS	250

/**
 * struct bq257xx_adc - an ADC channel
 * @reg: result register
 * @is_signed: the result is in two's complement
 * @scale: mV, mA or millidegrees Celsius per LSB, as a fraction
 * @offset: LSBs to add to the result before scaling
 * @label: what the channel measures
 */
struct bq257xx_adc {
	unsigned int reg;
	bool is_signed;
	int scale[2];
	int offset;
	const char *label;
};

/**
 * struct bq257xx_chip_info - chip specific routines
 * @properties: power supply properties the chip reports
 * @num_properties: number of entries in @properties
 * @adc_channels: ADC channels the chip offers, in the order of their DT index
 * @adc: how to read and scale each of @adc_channels
 * @num_adc_channels: number of entries in @adc_channels and @adc
 * @default_iindpm_uA: default input current limit in microamps
 * @irq_flags: interrupt trigger type
 * @reapply_limits: input changes reset the limits, so program them on each
 *		    event instead of only when the input current target changes
 * @bq257xx_hw_init: init function for hw
 * @bq257xx_hw_shutdown: shutdown function for hw
 * @bq257xx_get_state: update the BQ257XX_STATE_* parts of the hardware state
 * @bq257xx_get_ichg: get maximum charge current (in uA)
 * @bq257xx_set_ichg: set maximum charge current (in uA)
 * @bq257xx_get_vbatreg: get maximum charge voltage (in uV)
 * @bq257xx_set_vbatreg: set maximum charge voltage (in uV)
 * @bq257xx_get_iindpm: get maximum input current (in uA)
 * @bq257xx_set_iindpm: set maximum input current (in uA)
 * @bq257xx_set_vindpm: optional, set the input voltage limit for a source
 *			voltage (in uV)
 * @bq257xx_set_ico: optional, enable or disable input current optimization
 * @bq257xx_get_cur: get battery current from ADC (in uA)
 * @bq257xx_get_vbat: get battery voltage from ADC (in uV)
 * @bq257xx_get_min_vsys: get minimum system voltage (in uV)
 * @bq257xx_read_adc: read the raw value of an ADC channel
 * @bq257xx_wdt_kick: optional, reset the device watchdog, which hw_init
 *		      starts; returns 1 if it had expired and reset the device
 * @bq257xx_wdt_stop: stop the device watchdog, with bq257xx_wdt_kick
 * @bq257xx_set_vrechg: optional, program the recharge threshold for the
 *			charge voltage target and @charge_start, and charge
 *			again for them; offers the charge control thresholds
 *			with a battery OCV table
 */
struct bq257xx_chip_info {
	const enum power_supply_property *properties;
	size_t num_properties;
	const struct iio_chan_spec *adc_channels;
	const struct bq257xx_adc *adc;
	unsigned int num_adc_channels;
	int default_iindpm_uA;
	unsigned long irq_flags;
	bool reapply_limits;
	int (*bq257xx_hw_init)(struct bq257xx_chg *pdata);
	void (*bq257xx_hw_shutdown)(struct bq257xx_chg *pdata);
	int (*bq257xx_get_state)(struct bq257xx_chg *pdata, unsigned int what);
	int (*bq257xx_get_ichg)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_set_ichg)(struct bq257xx_chg *pdata, int ichg);
	int (*bq257xx_get_vbatreg)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_set_vbatreg)(struct bq257xx_chg *pdata, int vbatreg);
	int (*bq257xx_get_iindpm)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_set_iindpm)(struct bq257xx_chg *pdata, int iindpm);
	int (*bq257xx_set_vindpm)(struct bq257xx_chg *pdata, int vbus);
	int (*bq257xx_set_ico)(struct bq257xx_chg *pdata, bool enable);
	int (*bq257xx_get_cur)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_get_vbat)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_get_min_vsys)(struct bq257xx_chg *pdata, int *intval);
	int (*bq257xx_read_adc)(struct bq257xx_chg *pdata,
				const struct bq257xx_adc *adc, int *raw);
	int (*bq257xx_wdt_kick)(struct bq257xx_chg *pdata);
	int (*bq257xx_wdt_stop)(struct bq257xx_chg *pdata);
	int (*bq257xx_set_vrechg)(struct bq257xx_chg *pdata);
};

/**
 * struct bq257xx_chg - driver data for charger
 * @chip: hw specific functions
 * @bq: parent MFD device
 * @charger: power supply device
 * @dev: charger platform device
 * @online: charger input is present
 * @charging: charger is actively charging the battery
 * @full: charging has terminated with the battery full
 * @fast_charge: charger is in fast charge mode
 * @pre_charge: charger is in pre-charge mode
 * @overvoltage: overvoltage fault detected
 * @ov_fault: charger reports over voltage fault
 * @batoc_fault: charger reports battery over current fault
 * @oc_fault: charger reports over current fault
 * @temp_health: POWER_SUPPLY_HEALTH_* for the battery temperature range the
 *		 charger measures, 0 if normal or not measured
 * @iindpm_active: input current regulation is active
 * @vindpm_active: input voltage regulation is active
 * @treg_active: thermal regulation is active
 * @usb_type: USB type reported from parent power supply
 * @supplied: Status of parent power supply
 * @lock: protects the device state, notified_*, iindpm_*, ichg_target and
 *	  cooling_state fields
 * @notified_status: status last reported to userspace
 * @notified_health: health last reported to userspace
 * @notified_online: online state last reported to userspace
 * @notified_usb_type: USB type last reported to userspace
 * @iindpm_target: input current limit requested from the device (uA)
 * @iindpm_set: input current limit the device took for it, read back (uA)
 * @iindpm_supply: input current limit the supplier allows, 0 if none (uA)
 * @iindpm_user: input current limit set by userspace, 0 if none (uA)
 * @vbus_supply: input voltage the supplier last reported, 0 if none (uV)
 * @iindpm_max: maximum input current limit (uA)
 * @vbat_max: maximum charge voltage (uV)
 * @ichg_max: maximum charge current (uA)
 * @vsys_min: minimum system voltage (uV)
 * @iterm: charge termination current, 0 for the device default (uA)
 * @ichg_target: charge current set by userspace, 0 if none (uA)
 * @cooling_state: thermal throttling of the charge current, in tenths of
 *		   @ichg_max taken off
 * @vbatreg_target: charge voltage set by userspace, 0 if none (uV)
 * @temp_charge_min: no charging below this battery temperature (C)
 * @temp_charge_max: no charging above this battery temperature (C)
 * @temp_alert_min: charge with @alert_low_* below this battery temperature (C)
 * @temp_alert_max: charge with @alert_high_* above this battery temperature (C)
 * @alert_low_ichg: charge current below @temp_alert_min (uA)
 * @alert_low_vbatreg: charge voltage below @temp_alert_min (uV)
 * @alert_high_ichg: charge current above @temp_alert_max (uA)
 * @alert_high_vbatreg: charge voltage above @temp_alert_max (uV)
 * @wdt_work: kicks the device watchdog, and restores the device if it expired
 * @ocv_table: battery OCV table nearest to room temperature, for the charge
 *	       control thresholds, NULL if the battery has none
 * @ocv_table_len: number of entries in @ocv_table
 * @charge_start: capacity below which charging starts again, -1 without
 *		  @ocv_table for the device default (%)
 */
struct bq257xx_chg {
	const struct bq257xx_chip_info *chip;
	struct bq257xx_device *bq;
	struct power_supply *charger;
	struct device *dev;
	bool online;
	bool charging;
	bool full;
	bool fast_charge;
	bool pre_charge;
	bool overvoltage;
	bool ov_fault;
	bool batoc_fault;
	bool oc_fault;
	int temp_health;
	bool iindpm_active;
	bool vindpm_active;
	bool treg_active;
	int usb_type;
	int supplied;
	struct mutex lock;
	int notified_status;
	int notified_health;
	bool notified_online;
	int notified_usb_type;
	int iindpm_target;
	int iindpm_set;
	int iindpm_supply;
	int iindpm_user;
	int vbus_supply;
	u32 iindpm_max;
	u32 vbat_max;
	u32 ichg_max;
	u32 vsys_min;
	u32 iterm;
	int ichg_target;
	unsigned long cooling_state;
	int vbatreg_target;
	int temp_charge_min;
	int temp_charge_max;
	int temp_alert_min;
	int temp_alert_max;
	u32 alert_low_ichg;
	u32 alert_low_vbatreg;
	u32 alert_high_ichg;
	u32 alert_high_vbatreg;
	struct delayed_work wdt_work;
	const struct power_supply_battery_ocv_table *ocv_table;
	int ocv_table_len;
	int charge_start;
};

/**
 * bq25792_read16() - Read a 16-bit value from device register
 * @pdata: driver platform data
 * @reg: register address to read from
 * @val: pointer to store the register value
 *
 * Read a 16-bit big-endian value from the BQ25792 device via regmap
 * and convert to CPU byte order.
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25792_read16(struct bq257xx_chg *pdata, unsigned int reg, u16 *val)
{
	__be16 regval;
	int ret;

	ret = regmap_raw_read(pdata->bq->regmap, reg, &regval, sizeof(regval));
	if (ret)
		return ret;

	*val = be16_to_cpu(regval);
	return 0;
}

/**
 * bq25792_write16() - Write a 16-bit value to device register
 * @pdata: driver platform data
 * @reg: register address to write to
 * @val: 16-bit value to write in CPU byte order
 *
 * Convert the value to big-endian and write a 16-bit value to the
 * BQ25792 device via regmap.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_write16(struct bq257xx_chg *pdata, unsigned int reg, u16 val)
{
	__be16 regval = cpu_to_be16(val);
	int ret;

	ret = regmap_raw_write(pdata->bq->regmap, reg, &regval, sizeof(regval));
	if (ret)
		return ret;

	return 0;
}

/**
 * bq257xx_apply_ichg() - Program the charge current
 * @pdata: driver platform data
 *
 * Program the charge current set by userspace, or the (throttled) battery
 * maximum, whichever is lower.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq257xx_apply_ichg(struct bq257xx_chg *pdata)
{
	u32 throttled;
	int ichg;

	guard(mutex)(&pdata->lock);

	throttled = div_u64((u64)pdata->ichg_max *
			    (BQ257XX_COOLING_STATES - pdata->cooling_state),
			    BQ257XX_COOLING_STATES);
	ichg = min_t(u32, pdata->ichg_target ?: pdata->ichg_max, throttled);

	return pdata->chip->bq257xx_set_ichg(pdata, ichg);
}

/**
 * bq25703_get_state() - Get the current state of the device
 * @pdata: driver platform data
 * @what: BQ257XX_STATE_* parts of the state to update
 *
 * Get the current state of the charger. Check if the charger is
 * powered, what kind of charge state (if any) the device is in,
 * and if there are any active faults. All of it comes from a single
 * register, so update everything whatever was asked for.
 *
 * Return: Returns 0 on success, or error on failure to read device.
 */
static int bq25703_get_state(struct bq257xx_chg *pdata, unsigned int what)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_CHARGER_STATUS, &reg);
	if (ret)
		return ret;

	pdata->online = reg & BQ25703_STS_AC_STAT;
	pdata->fast_charge = reg & BQ25703_STS_IN_FCHRG;
	pdata->pre_charge = reg & BQ25703_STS_IN_PCHRG;
	pdata->charging = pdata->fast_charge || pdata->pre_charge;
	pdata->ov_fault = reg & BQ25703_STS_FAULT_ACOV;
	pdata->batoc_fault = reg & BQ25703_STS_FAULT_BATOC;
	pdata->overvoltage = pdata->ov_fault || pdata->batoc_fault;
	pdata->oc_fault = reg & BQ25703_STS_FAULT_ACOC;

	/* In OTG mode the bits report output regulation instead */
	pdata->iindpm_active = !(reg & BQ25703_STS_IN_OTG) &&
			       (reg & BQ25703_STS_IN_IINDPM);
	pdata->vindpm_active = !(reg & BQ25703_STS_IN_OTG) &&
			       (reg & BQ25703_STS_IN_VINDPM);

	return 0;
}

/**
 * bq25792_get_state() - Get the current state of the device
 * @pdata: driver platform data
 * @what: BQ257XX_STATE_* parts of the state to update
 *
 * Get the current state of the BQ25792 charger by reading the status
 * registers that hold the requested parts. Updates the online, charging,
 * overvoltage, fault and regulation status fields in the driver data
 * structure.
 *
 * Return: Returns 0 on success or error on failure to read device.
 */
static int bq25792_get_state(struct bq257xx_chg *pdata, unsigned int what)
{
	unsigned int reg;
	int ret;

	if (what & BQ257XX_STATE_ONLINE) {
		ret = regmap_read(pdata->bq->regmap,
				  BQ25792_REG1B_CHARGER_STATUS_0, &reg);
		if (ret)
			return ret;

		pdata->online = reg & BQ25792_REG1B_PG_STAT;
	}

	if (what & BQ257XX_STATE_CHARGE) {
		ret = regmap_read(pdata->bq->regmap,
				  BQ25792_REG1C_CHARGER_STATUS_1, &reg);
		if (ret)
			return ret;

		reg = FIELD_GET(BQ25792_REG1C_CHG_STAT_MASK, reg);
		pdata->full = reg == BQ25792_CHG_STAT_TERM_DONE;
		pdata->charging = reg != BQ25792_CHG_STAT_NOT_CHARGING &&
				  !pdata->full;
	}

	if (what & BQ257XX_STATE_FAULTS) {
		ret = regmap_read(pdata->bq->regmap,
				  BQ25792_REG20_FAULT_STATUS_0, &reg);
		if (ret)
			return ret;

		pdata->overvoltage = reg & BQ25792_REG20_OVERVOLTAGE_MASK;
		pdata->oc_fault = reg & BQ25792_REG20_OVERCURRENT_MASK;

		ret = regmap_read(pdata->bq->regmap,
				  BQ25792_REG1F_CHARGER_STATUS_4, &reg);
		if (ret)
			return ret;

		if (reg & BQ25792_REG1F_TS_HOT_STAT)
			pdata->temp_health = POWER_SUPPLY_HEALTH_HOT;
		else if (reg & BQ25792_REG1F_TS_COLD_STAT)
			pdata->temp_health = POWER_SUPPLY_HEALTH_COLD;
		else if (reg & BQ25792_REG1F_TS_WARM_STAT)
			pdata->temp_health = POWER_SUPPLY_HEALTH_WARM;
		else if (reg & BQ25792_REG1F_TS_COOL_STAT)
			pdata->temp_health = POWER_SUPPLY_HEALTH_COOL;
		else
			pdata->temp_health = 0;
	}

	if (what & BQ257XX_STATE_REGULATION) {
		u8 stat[3];
		bool otg;

		ret = regmap_bulk_read(pdata->bq->regmap,
				       BQ25792_REG1B_CHARGER_STATUS_0, stat,
				       ARRAY_SIZE(stat));
		if (ret)
			return ret;

		/* In OTG mode the DPM bits report output regulation instead */
		otg = FIELD_GET(BQ25792_REG1C_VBUS_STAT_MASK, stat[1]) ==
		      BQ25792_VBUS_STAT_OTG;
		pdata->iindpm_active = !otg &&
				       (stat[0] & BQ25792_REG1B_IINDPM_STAT);
		pdata->vindpm_active = !otg &&
				       (stat[0] & BQ25792_REG1B_VINDPM_STAT);
		pdata->treg_active = stat[2] & BQ25792_REG1D_TREG_STAT;
	}

	return 0;
}

/**
 * bq25703_get_min_vsys() - Get the minimum system voltage
 * @pdata: driver platform data
 * @intval: value for minimum voltage
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25703_get_min_vsys(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_MIN_VSYS,
			  &reg);
	if (ret)
		return ret;

	reg = FIELD_GET(BQ25703_MINVSYS_MASK, reg);
	*intval = (reg * BQ25703_MINVSYS_STEP_UV) + BQ25703_MINVSYS_MIN_UV;

	return ret;
}

/**
 * bq25792_get_min_vsys() - Get the minimum system voltage
 * @pdata: driver platform data
 * @intval: pointer to store the minimum voltage value
 *
 * Read the current minimum system voltage setting from the device
 * and return it in microvolts.
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25792_get_min_vsys(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25792_REG00_MIN_SYS_VOLTAGE, &reg);
	if (ret)
		return ret;

	reg = FIELD_GET(BQ25792_REG00_VSYSMIN_MASK, reg);
	*intval = (reg * BQ25792_MINVSYS_STEP_UV) + BQ25792_MINVSYS_MIN_UV;

	return ret;
}

/**
 * bq25703_set_min_vsys() - Set the minimum system voltage
 * @pdata: driver platform data
 * @vsys: voltage value to set in uV.
 *
 * This function takes a requested minimum system voltage value, clamps
 * it between the user defined minimum system value and the maximum supported
 * value by the charger, and then writes the value to the appropriate register.
 *
 * Return: Returns 0 on success or error if an error occurs.
 */
static int bq25703_set_min_vsys(struct bq257xx_chg *pdata, int vsys)
{
	unsigned int reg;
	int vsys_min = pdata->vsys_min;

	vsys = clamp(vsys, vsys_min, BQ25703_MINVSYS_MAX_UV);
	reg = ((vsys - BQ25703_MINVSYS_MIN_UV) / BQ25703_MINVSYS_STEP_UV);
	reg = FIELD_PREP(BQ25703_MINVSYS_MASK, reg);

	return regmap_write(pdata->bq->regmap, BQ25703_MIN_VSYS,
			    reg);
}

/**
 * bq25792_set_min_vsys() - Set the minimum system voltage
 * @pdata: driver platform data
 * @vsys: voltage value to set in uV
 *
 * Set the minimum system voltage by clamping the requested value
 * between device limits and writing to the appropriate register.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_min_vsys(struct bq257xx_chg *pdata, int vsys)
{
	unsigned int reg;
	int vsys_min = pdata->vsys_min;

	vsys = clamp(vsys, vsys_min, BQ25792_MINVSYS_MAX_UV);
	reg = ((vsys - BQ25792_MINVSYS_MIN_UV) / BQ25792_MINVSYS_STEP_UV);
	reg = FIELD_PREP(BQ25792_REG00_VSYSMIN_MASK, reg);

	return regmap_write(pdata->bq->regmap,
			    BQ25792_REG00_MIN_SYS_VOLTAGE, reg);
}

/**
 * bq25792_set_iterm() - Set the charge termination current
 * @pdata: driver platform data
 * @iterm: current value to set in uA
 *
 * Round up to the next step, towards ending the charge earlier.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_iterm(struct bq257xx_chg *pdata, u32 iterm)
{
	unsigned int reg;

	iterm = clamp(iterm, BQ25792_ITERM_MIN_UA, BQ25792_ITERM_MAX_UA);
	reg = DIV_ROUND_UP(iterm, BQ25792_ITERM_STEP_UA);

	return regmap_update_bits(pdata->bq->regmap,
				  BQ25792_REG09_TERMINATION_CONTROL,
				  BQ25792_REG09_ITERM_MASK,
				  FIELD_PREP(BQ25792_REG09_ITERM_MASK, reg));
}

/**
 * bq25792_vrechg_field() - Get the recharge threshold for the settings
 * @pdata: driver platform data
 *
 * Start charging again below the charge voltage target at the OCV of
 * @charge_start, or by 5% of the maximum charge voltage without an OCV
 * table. Round down, towards starting again sooner.
 *
 * Return: Returns the VRECHG field value.
 */
static u8 bq25792_vrechg_field(struct bq257xx_chg *pdata)
{
	int vreg = min_t(int, pdata->vbatreg_target ?: pdata->vbat_max,
			 pdata->vbat_max);
	int offset = pdata->vbat_max / 20;

	if (pdata->ocv_table && pdata->charge_start >= 0)
		offset = vreg - power_supply_cap2ocv_simple(pdata->ocv_table,
							    pdata->ocv_table_len,
							    pdata->charge_start);

	offset = clamp(offset, BQ25792_VRECHG_MIN_UV, BQ25792_VRECHG_MAX_UV);

	return (offset - BQ25792_VRECHG_MIN_UV) / BQ25792_VRECHG_STEP_UV;
}

/**
 * bq25792_set_vrechg() - Set the recharge threshold for new charge limits
 * @pdata: driver platform data
 *
 * Start a new charge cycle for the new limits too: after terminating, the
 * device charges again only once the battery drops below the recharge
 * threshold, even if the charge voltage has gone up since.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_vrechg(struct bq257xx_chg *pdata)
{
	struct regmap *regmap = pdata->bq->regmap;
	int ret;

	ret = regmap_update_bits(regmap, BQ25792_REG0A_RECHARGE_CONTROL,
				 BQ25792_REG0A_VRECHG_MASK,
				 FIELD_PREP(BQ25792_REG0A_VRECHG_MASK,
					    bq25792_vrechg_field(pdata)));
	if (ret)
		return ret;

	ret = regmap_update_bits(regmap, BQ25792_REG0F_CHARGER_CONTROL_0,
				 BQ25792_REG0F_EN_CHG, 0);
	if (ret)
		return ret;

	return regmap_update_bits(regmap, BQ25792_REG0F_CHARGER_CONTROL_0,
				  BQ25792_REG0F_EN_CHG, BQ25792_REG0F_EN_CHG);
}

/**
 * bq25703_get_cur() - Get the reported current from the battery
 * @pdata: driver platform data
 * @intval: value of reported battery current
 *
 * Read the reported current from the battery. Since value is always
 * positive set sign to negative if discharging.
 *
 * Return: Returns 0 on success or error if unable to read value.
 */
static int bq25703_get_cur(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = bq25703_get_state(pdata, BQ257XX_STATE_ONLINE);
	if (ret)
		return ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_ADCIBAT_CHG, &reg);
	if (ret < 0)
		return ret;

	if (pdata->online)
		*intval = FIELD_GET(BQ25703_ADCIBAT_CHG_MASK, reg) *
			  BQ25703_ADCIBAT_CHG_STEP_UA;
	else
		*intval = -(FIELD_GET(BQ25703_ADCIBAT_DISCHG_MASK, reg) *
			    BQ25703_ADCIBAT_DIS_STEP_UA);

	return ret;
}

/**
 * bq25792_get_cur() - Get the reported current from the battery
 * @pdata: driver platform data
 * @intval: pointer to store the battery current value
 *
 * Read the current ADC value from the device representing the battery
 * charge or discharge current and return it in microamps.
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25792_get_cur(struct bq257xx_chg *pdata, int *intval)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, BQ25792_REG33_IBAT_ADC, &reg);
	if (ret < 0)
		return ret;

	*intval = (s16)reg * BQ25792_ADCIBAT_STEP_UA;

	return ret;
}

/**
 * bq25703_get_ichg_cur() - Get the maximum reported charge current
 * @pdata: driver platform data
 * @intval: value of maximum reported charge current
 *
 * Get the maximum reported charge current from the battery.
 *
 * Return: Returns 0 on success or error if unable to read value.
 */
static int bq25703_get_ichg_cur(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_CHARGE_CURRENT, &reg);
	if (ret)
		return ret;

	*intval = FIELD_GET(BQ25703_ICHG_MASK, reg) * BQ25703_ICHG_STEP_UA;

	return ret;
}

/**
 * bq25792_get_ichg_cur() - Get the maximum reported charge current
 * @pdata: driver platform data
 * @intval: pointer to store the maximum charge current value
 *
 * Read the programmed maximum charge current limit from the device.
 *
 * Return: Returns 0 on success or error on failure to read value.
 */
static int bq25792_get_ichg_cur(struct bq257xx_chg *pdata, int *intval)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, BQ25792_REG03_CHARGE_CURRENT_LIMIT, &reg);
	if (ret)
		return ret;

	*intval = FIELD_GET(BQ25792_REG03_ICHG_MASK, reg) *
		  BQ25792_ICHG_STEP_UA;

	return ret;
}

/**
 * bq25703_set_ichg_cur() - Set the maximum charge current
 * @pdata: driver platform data
 * @ichg: current value to set in uA.
 *
 * This function takes a requested maximum charge current value, clamps
 * it between the minimum supported value by the charger and a user
 * defined maximum charging value, and then writes the value to the
 * appropriate register.
 *
 * Return: Returns 0 on success or error if an error occurs.
 */
static int bq25703_set_ichg_cur(struct bq257xx_chg *pdata, int ichg)
{
	unsigned int reg;
	int ichg_max = pdata->ichg_max;

	ichg = clamp(ichg, BQ25703_ICHG_MIN_UA, ichg_max);
	reg = FIELD_PREP(BQ25703_ICHG_MASK, (ichg / BQ25703_ICHG_STEP_UA));

	return regmap_write(pdata->bq->regmap, BQ25703_CHARGE_CURRENT,
			    reg);
}

/**
 * bq25792_set_ichg_cur() - Set the maximum charge current
 * @pdata: driver platform data
 * @ichg: current value to set in uA
 *
 * Set the maximum charge current by clamping the requested value
 * between device limits and writing to the appropriate register.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_ichg_cur(struct bq257xx_chg *pdata, int ichg)
{
	int ichg_max = pdata->ichg_max;
	u16 reg;

	ichg = clamp(ichg, BQ25792_ICHG_MIN_UA, ichg_max);
	reg = FIELD_PREP(BQ25792_REG03_ICHG_MASK,
			 (ichg / BQ25792_ICHG_STEP_UA));

	return bq25792_write16(pdata, BQ25792_REG03_CHARGE_CURRENT_LIMIT, reg);
}

/**
 * bq25703_get_chrg_volt() - Get the maximum set charge voltage
 * @pdata: driver platform data
 * @intval: maximum charge voltage value
 *
 * Return: Returns 0 on success or error if unable to read value.
 */
static int bq25703_get_chrg_volt(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_MAX_CHARGE_VOLT,
			  &reg);
	if (ret)
		return ret;

	*intval = FIELD_GET(BQ25703_MAX_CHARGE_VOLT_MASK, reg) *
		  BQ25703_VBATREG_STEP_UV;

	return ret;
}

/**
 * bq25792_get_chrg_volt() - Get the maximum set charge voltage
 * @pdata: driver platform data
 * @intval: pointer to store the maximum charge voltage value
 *
 * Read the current charge voltage limit from the device.
 *
 * Return: Returns 0 on success or error on failure to read value.
 */
static int bq25792_get_chrg_volt(struct bq257xx_chg *pdata, int *intval)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, BQ25792_REG01_CHARGE_VOLTAGE_LIMIT, &reg);
	if (ret)
		return ret;

	*intval = FIELD_GET(BQ25792_REG01_VREG_MASK, reg) *
		  BQ25792_VBATREG_STEP_UV;

	return ret;
}

/**
 * bq25703_set_chrg_volt() - Set the maximum charge voltage
 * @pdata: driver platform data
 * @vbat: voltage value to set in uV.
 *
 * This function takes a requested maximum charge voltage value, clamps
 * it between the minimum supported value by the charger and a user
 * defined maximum charging value, and then writes the value to the
 * appropriate register.
 *
 * Return: Returns 0 on success or error if an error occurs.
 */
static int bq25703_set_chrg_volt(struct bq257xx_chg *pdata, int vbat)
{
	unsigned int reg;
	int vbat_max = pdata->vbat_max;

	vbat = clamp(vbat, BQ25703_VBATREG_MIN_UV, vbat_max);

	reg = FIELD_PREP(BQ25703_MAX_CHARGE_VOLT_MASK,
			 (vbat / BQ25703_VBATREG_STEP_UV));

	return regmap_write(pdata->bq->regmap, BQ25703_MAX_CHARGE_VOLT,
			    reg);
}

/**
 * bq25792_set_chrg_volt() - Set the maximum charge voltage
 * @pdata: driver platform data
 * @vbat: voltage value to set in uV
 *
 * Set the maximum charge voltage by clamping the requested value
 * between device limits and writing to the appropriate register.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_chrg_volt(struct bq257xx_chg *pdata, int vbat)
{
	int vbat_max = pdata->vbat_max;
	u16 reg;

	vbat = clamp(vbat, BQ25792_VBATREG_MIN_UV, vbat_max);

	reg = FIELD_PREP(BQ25792_REG01_VREG_MASK,
			 (vbat / BQ25792_VBATREG_STEP_UV));

	return bq25792_write16(pdata, BQ25792_REG01_CHARGE_VOLTAGE_LIMIT, reg);
}

/**
 * bq25703_get_iindpm() - Get the maximum set input current
 * @pdata: driver platform data
 * @intval: maximum input current value
 *
 * Read the actual input current limit from the device into intval.
 * This can differ from the value programmed due to some autonomous
 * functions that may be enabled (but are not currently). This is why
 * there is a different register used.
 *
 * Return: Returns 0 on success or error if unable to read register
 * value.
 */
static int bq25703_get_iindpm(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_IIN_DPM, &reg);
	if (ret)
		return ret;

	reg = FIELD_GET(BQ25703_IINDPM_MASK, reg);
	*intval = (reg * BQ25703_IINDPM_STEP_UA) + BQ25703_IINDPM_OFFSET_UA;

	return ret;
}

/**
 * bq25792_get_iindpm() - Get the maximum set input current
 * @pdata: driver platform data
 * @intval: pointer to store the maximum input current value
 *
 * Read the current input current limit from the device.
 *
 * Return: Returns 0 on success or error on failure to read value.
 */
static int bq25792_get_iindpm(struct bq257xx_chg *pdata, int *intval)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, BQ25792_REG06_INPUT_CURRENT_LIMIT, &reg);
	if (ret)
		return ret;

	reg = FIELD_GET(BQ25792_REG06_IINDPM_MASK, reg);
	*intval = reg * BQ25792_IINDPM_STEP_UA;

	return ret;
}

/**
 * bq25703_set_iindpm() - Set the maximum input current
 * @pdata: driver platform data
 * @iindpm: current value in uA.
 *
 * This function takes a requested maximum input current value, clamps
 * it between the minimum supported value by the charger and a user
 * defined maximum input value, and then writes the value to the
 * appropriate register.
 *
 * Return: Returns 0 on success or error if an error occurs.
 */
static int bq25703_set_iindpm(struct bq257xx_chg *pdata, int iindpm)
{
	unsigned int reg;
	int iindpm_max = pdata->iindpm_max;

	iindpm = clamp(iindpm, BQ25703_IINDPM_MIN_UA, iindpm_max);

	reg = ((iindpm - BQ25703_IINDPM_OFFSET_UA) / BQ25703_IINDPM_STEP_UA);

	return regmap_write(pdata->bq->regmap, BQ25703_IIN_HOST,
			    FIELD_PREP(BQ25703_IINDPM_MASK, reg));
}

/**
 * bq25792_set_iindpm() - Set the maximum input current
 * @pdata: driver platform data
 * @iindpm: current value in uA
 *
 * Set the maximum input current by clamping the requested value
 * between device limits and writing to the appropriate register.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_iindpm(struct bq257xx_chg *pdata, int iindpm)
{
	u16 reg;
	int iindpm_max = pdata->iindpm_max;

	iindpm = clamp(iindpm, BQ25792_IINDPM_MIN_UA, iindpm_max);

	reg = iindpm / BQ25792_IINDPM_STEP_UA;

	return bq25792_write16(pdata, BQ25792_REG06_INPUT_CURRENT_LIMIT,
			       FIELD_PREP(BQ25792_REG06_IINDPM_MASK, reg));
}

/**
 * bq25792_set_vindpm() - Set the input voltage limit for a source voltage
 * @pdata: driver platform data
 * @vbus: voltage the source puts out (uV)
 *
 * Set VINDPM the way the device does on its own from the VBUS it measures
 * when a source plugs in: 1.4V below VBUS from 7V up, 0.7V below it under.
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_vindpm(struct bq257xx_chg *pdata, int vbus)
{
	int vindpm = vbus - (vbus >= 7000000 ? 1400000 : 700000);

	vindpm = clamp(vindpm, BQ25792_VINDPM_MIN_UV, BQ25792_VINDPM_MAX_UV);

	return regmap_write(pdata->bq->regmap, BQ25792_REG05_INPUT_VOLTAGE_LIMIT,
			    FIELD_PREP(BQ25792_REG05_VINDPM_MASK,
				       vindpm / BQ25792_VINDPM_STEP_UV));
}

/**
 * bq25792_set_ico() - Enable or disable the Input Current Optimizer
 * @pdata: driver platform data
 * @enable: whether the source needs its current limit found
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_set_ico(struct bq257xx_chg *pdata, bool enable)
{
	return regmap_update_bits(pdata->bq->regmap,
				  BQ25792_REG0F_CHARGER_CONTROL_0,
				  BQ25792_REG0F_EN_ICO,
				  enable ? BQ25792_REG0F_EN_ICO : 0);
}

/**
 * bq25703_get_vbat() - Get the reported voltage from the battery
 * @pdata: driver platform data
 * @intval: value of reported battery voltage
 *
 * Read value of battery voltage into intval.
 *
 * Return: Returns 0 on success or error if unable to read value.
 */
static int bq25703_get_vbat(struct bq257xx_chg *pdata, int *intval)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, BQ25703_ADCVSYSVBAT, &reg);
	if (ret)
		return ret;

	reg = FIELD_GET(BQ25703_ADCVBAT_MASK, reg);
	*intval = (reg * BQ25703_ADCVSYSVBAT_STEP) + BQ25703_ADCVSYSVBAT_OFFSET_UV;

	return ret;
}

/**
 * bq25792_get_vbat() - Get the reported voltage from the battery
 * @pdata: driver platform data
 * @intval: pointer to store the battery voltage value
 *
 * Read the current ADC value representing the battery voltage
 * and return it in microvolts.
 *
 * Return: Returns 0 on success or error on failure to read value.
 */
static int bq25792_get_vbat(struct bq257xx_chg *pdata, int *intval)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, BQ25792_REG3B_VBAT_ADC, &reg);
	if (ret)
		return ret;

	*intval = reg * BQ25792_ADCVSYSVBAT_STEP_UV;

	return ret;
}

/**
 * bq25703_read_adc() - Read the raw value of an ADC channel
 * @pdata: driver platform data
 * @adc: the channel
 * @raw: pointer to store the raw value
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25703_read_adc(struct bq257xx_chg *pdata,
			    const struct bq257xx_adc *adc, int *raw)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(pdata->bq->regmap, adc->reg, &reg);
	if (ret)
		return ret;

	/* Each register holds two results, with the channel's in the upper byte */
	*raw = FIELD_GET(GENMASK(15, 8), reg);

	return 0;
}

/**
 * bq25792_read_adc() - Read the raw value of an ADC channel
 * @pdata: driver platform data
 * @adc: the channel
 * @raw: pointer to store the raw value
 *
 * Return: Returns 0 on success or error on failure to read.
 */
static int bq25792_read_adc(struct bq257xx_chg *pdata,
			    const struct bq257xx_adc *adc, int *raw)
{
	u16 reg;
	int ret;

	ret = bq25792_read16(pdata, adc->reg, &reg);
	if (ret)
		return ret;

	*raw = adc->is_signed ? (s16)reg : reg;

	return 0;
}

/**
 * bq25703_hw_init() - Set all the required registers to init the charger
 * @pdata: driver platform data
 *
 * Initialize the BQ25703 by first disabling the watchdog timer (which
 * shuts off the charger in the absence of periodic writes). Then, set
 * the charge current, charge voltage, minimum system voltage, and
 * input current limit. Disable low power mode to allow ADCs and
 * interrupts. Enable the ADC, start the ADC, set the ADC scale to
 * full, and enable each individual ADC channel.
 *
 * Return: Returns 0 on success or error code on error.
 */
static int bq25703_hw_init(struct bq257xx_chg *pdata)
{
	struct regmap *regmap = pdata->bq->regmap;
	int ret = 0;

	regmap_update_bits(regmap, BQ25703_CHARGE_OPTION_0,
			   BQ25703_WDTMR_ADJ_MASK,
			   FIELD_PREP(BQ25703_WDTMR_ADJ_MASK,
			   BQ25703_WDTMR_DISABLE));

	ret = bq257xx_apply_ichg(pdata);
	if (ret)
		return ret;

	ret = pdata->chip->bq257xx_set_vbatreg(pdata, pdata->vbat_max);
	if (ret)
		return ret;

	ret = bq25703_set_min_vsys(pdata, pdata->vsys_min);
	if (ret)
		return ret;

	ret = pdata->chip->bq257xx_set_iindpm(pdata, pdata->iindpm_max);
	if (ret)
		return ret;

	/* Disable low power mode by writing 0 to the register. */
	regmap_update_bits(regmap, BQ25703_CHARGE_OPTION_0,
			   BQ25703_EN_LWPWR, 0);

	/* Enable the ADC. */
	regmap_update_bits(regmap, BQ25703_ADC_OPTION,
			   BQ25703_ADC_CONV_EN, BQ25703_ADC_CONV_EN);

	/* Start the ADC. */
	regmap_update_bits(regmap, BQ25703_ADC_OPTION,
			   BQ25703_ADC_START, BQ25703_ADC_START);

	/* Set the scale of the ADC. */
	regmap_update_bits(regmap, BQ25703_ADC_OPTION,
			   BQ25703_ADC_FULL_SCALE, BQ25703_ADC_FULL_SCALE);

	/* Enable each of the ADC channels available. */
	regmap_update_bits(regmap, BQ25703_ADC_OPTION,
			   BQ25703_ADC_CH_MASK,
			   (BQ25703_ADC_CMPIN_EN | BQ25703_ADC_VBUS_EN |
			   BQ25703_ADC_PSYS_EN | BQ25703_ADC_IIN_EN |
			   BQ25703_ADC_IDCHG_EN | BQ25703_ADC_ICHG_EN |
			   BQ25703_ADC_VSYS_EN | BQ25703_ADC_VBAT_EN));

	return ret;
}

/*
 * The JEITA_ISETC or JEITA_ISETH value for the largest of 20%, 40% or all of
 * ICHG within @ua, or 0 to stop charging
 */
static u8 bq25792_jeita_iset(struct bq257xx_chg *pdata, u32 ua)
{
	if (ua >= pdata->ichg_max)
		return 3;
	if ((u64)ua * 5 >= 2ULL * pdata->ichg_max)
		return 2;
	if ((u64)ua * 5 >= pdata->ichg_max)
		return 1;
	return 0;
}

/**
 * bq25792_set_jeita() - Program the battery charging temperature range
 * @pdata: driver platform data
 *
 * With the recommended 103AT network on TS, charging stops below 0C and above
 * 60C. TS_COOL (5 to 20C) and TS_WARM (40 to 55C) bound the full charge rate,
 * and the bands beyond them charge with 20%, 40% or all of ICHG, or not at
 * all, the warm one with VREG lowered by 100 to 800mV. Round towards less
 * charging where the device cannot follow the battery. Keep the device
 * defaults for a battery without temperature limits.
 *
 * Return: Returns 0 on success or error code on error.
 */
static int bq25792_set_jeita(struct bq257xx_chg *pdata)
{
	int cool = max(pdata->temp_alert_min, pdata->temp_charge_min);
	int warm = min(pdata->temp_alert_max, pdata->temp_charge_max);
	struct regmap *regmap = pdata->bq->regmap;
	u8 ts_cool, ts_warm, isetc, iseth, vset;
	u32 drop_mv;
	int ret;

	if (cool == INT_MIN && warm == INT_MAX)
		return 0;

	ts_cool = DIV_ROUND_UP(clamp(cool, 5, 20) - 5, 5);
	ts_warm = (clamp(warm, 40, 55) - 40) / 5;

	if (pdata->temp_charge_min > 0) {
		dev_warn(pdata->dev,
			 "Disabling charge at 0C-%dC, as the battery cannot charge below %dC\n",
			 5 * (ts_cool + 1), pdata->temp_charge_min);
		isetc = 0;
	} else if (pdata->alert_low_vbatreg < pdata->vbat_max) {
		dev_warn(pdata->dev,
			 "Disabling charge at 0C-%dC, as the battery cannot take voltage above %uuV at that temperature\n",
			 5 * (ts_cool + 1), pdata->alert_low_vbatreg);
		isetc = 0;
	} else {
		isetc = bq25792_jeita_iset(pdata, pdata->alert_low_ichg);
	}

	/* JEITA_VSET: 0 stops charging, 1 to 6 lower VREG, 7 keeps it */
	drop_mv = 0;
	if (pdata->alert_high_vbatreg < pdata->vbat_max)
		drop_mv = DIV_ROUND_UP(pdata->vbat_max - pdata->alert_high_vbatreg,
				       1000);
	if (pdata->temp_charge_max < 60 || drop_mv > 800)
		vset = 0;
	else if (drop_mv > 600)
		vset = 1;
	else if (drop_mv > 400)
		vset = 2;
	else
		vset = 7 - DIV_ROUND_UP(drop_mv, 100);

	iseth = vset ? bq25792_jeita_iset(pdata, pdata->alert_high_ichg) : 0;

	ret = regmap_update_bits(regmap, BQ25792_REG17_NTC_CONTROL_0,
				 BQ25792_REG17_JEITA_VSET_MASK |
				 BQ25792_REG17_JEITA_ISETH_MASK |
				 BQ25792_REG17_JEITA_ISETC_MASK,
				 FIELD_PREP(BQ25792_REG17_JEITA_VSET_MASK, vset) |
				 FIELD_PREP(BQ25792_REG17_JEITA_ISETH_MASK, iseth) |
				 FIELD_PREP(BQ25792_REG17_JEITA_ISETC_MASK, isetc));
	if (ret)
		return ret;

	return regmap_update_bits(regmap, BQ25792_REG18_NTC_CONTROL_1,
				  BQ25792_REG18_TS_COOL_MASK |
				  BQ25792_REG18_TS_WARM_MASK,
				  FIELD_PREP(BQ25792_REG18_TS_COOL_MASK, ts_cool) |
				  FIELD_PREP(BQ25792_REG18_TS_WARM_MASK, ts_warm));
}

/**
 * bq25792_hw_init() - Initialize BQ25792 hardware
 * @pdata: driver platform data
 *
 * Initialize the BQ25792 by disabling the watchdog, enabling discharge
 * current sensing without an OTG discharge current limit, and configuring
 * input current regulation.
 * Set the charge current, charge voltage, minimum system voltage,
 * termination current and input current limit from platform data. Enable
 * and configure the ADC to measure all available channels, and program the
 * battery charging temperature range.
 *
 * Return: Returns 0 on success or error code on error.
 */
static int bq25792_hw_init(struct bq257xx_chg *pdata)
{
	struct regmap *regmap = pdata->bq->regmap;
	int ret = 0;
	u8 reg;

	/*
	 * Start the watchdog, which bq257xx_wdt_work() kicks: if the system
	 * stops managing the device, it turns OTG off and charges on its own
	 */
	ret = regmap_write(regmap, BQ25792_REG10_CHARGER_CONTROL_1,
			   BQ25792_WATCHDOG_1S);
	if (ret)
		return ret;

	/*
	 * Enable battery discharge current sensing, input current regulation
	 * and ship FET functions. No OTG discharge current limit: JEITA
	 * scales it down along with the charge current, even though it
	 * shouldn't by the datasheet, and it breaks OTG output.
	 */
	ret = regmap_write(regmap, BQ25792_REG14_CHARGER_CONTROL_5,
			   BQ25792_REG14_SFET_PRESENT |
			   BQ25792_REG14_EN_IBAT |
			   BQ25792_IBAT_UNLIM |
			   BQ25792_REG14_EN_IINDPM);
	if (ret)
		return ret;

	if (pdata->vbat_max < 5000000) {
		/* 1S batteries */
		reg = FIELD_PREP(BQ25792_REG0A_CELL_MASK, BQ25792_CELL_1S);
	} else if (pdata->vbat_max < 10000000) {
		/* 2S batteries */
		reg = FIELD_PREP(BQ25792_REG0A_CELL_MASK, BQ25792_CELL_2S);
	} else if (pdata->vbat_max < 14000000) {
		/* 3S batteries */
		reg = FIELD_PREP(BQ25792_REG0A_CELL_MASK, BQ25792_CELL_3S);
	} else {
		/* 4S batteries */
		reg = FIELD_PREP(BQ25792_REG0A_CELL_MASK, BQ25792_CELL_4S);
	}

	/* Recharge voltage detection deglitch time (default 1024ms) */
	reg |= FIELD_PREP(BQ25792_REG0A_TRECHG_MASK, BQ25792_TRECHG_1024MS);

	reg |= FIELD_PREP(BQ25792_REG0A_VRECHG_MASK, bq25792_vrechg_field(pdata));

	ret = regmap_write(regmap, BQ25792_REG0A_RECHARGE_CONTROL, reg);
	if (ret)
		return ret;

	ret = bq257xx_apply_ichg(pdata);
	if (ret)
		return ret;

	ret = pdata->chip->bq257xx_set_vbatreg(pdata,
					       pdata->vbatreg_target ?: pdata->vbat_max);
	if (ret)
		return ret;

	ret = bq25792_set_min_vsys(pdata, pdata->vsys_min);
	if (ret)
		return ret;

	if (pdata->iterm) {
		ret = bq25792_set_iterm(pdata, pdata->iterm);
		if (ret)
			return ret;
	}

	ret = pdata->chip->bq257xx_set_iindpm(pdata, pdata->iindpm_max);
	if (ret)
		return ret;

	/* Enable the Input Current Optimizer (the rest is at POR value) */
	ret = regmap_write(regmap, BQ25792_REG0F_CHARGER_CONTROL_0,
			   BQ25792_REG0F_EN_AUTO_IBATDIS |
			   BQ25792_REG0F_EN_CHG |
			   BQ25792_REG0F_EN_ICO |
			   BQ25792_REG0F_EN_TERM);
	if (ret)
		return ret;

	/* Enable the ADC. */
	ret = regmap_write(regmap, BQ25792_REG2E_ADC_CONTROL, BQ25792_REG2E_ADC_EN);
	if (ret)
		return ret;

	/* Clear per-channel ADC disable bits - enable all channels */
	ret = regmap_write(regmap, BQ25792_REG2F_ADC_FUNCTION_DISABLE_0, 0);
	if (ret)
		return ret;

	ret = regmap_write(regmap, BQ25792_REG30_ADC_FUNCTION_DISABLE_1, 0);
	if (ret)
		return ret;

	return bq25792_set_jeita(pdata);
}

/**
 * bq25703_hw_shutdown() - Set registers for shutdown
 * @pdata: driver platform data
 *
 * Enable low power mode for the device while in shutdown.
 */
static void bq25703_hw_shutdown(struct bq257xx_chg *pdata)
{
	regmap_update_bits(pdata->bq->regmap, BQ25703_CHARGE_OPTION_0,
			   BQ25703_EN_LWPWR, BQ25703_EN_LWPWR);
}

/**
 * bq25792_hw_shutdown() - Shutdown BQ25792 hardware
 * @pdata: driver platform data
 *
 * Perform hardware shutdown for the BQ25792. Currently a no-op
 * as the device does not require special shutdown configuration.
 */
static void bq25792_hw_shutdown(struct bq257xx_chg *pdata)
{
	/* Nothing to do here */
}

/**
 * bq25792_wdt_kick() - Reset the watchdog timer
 * @pdata: driver platform data
 *
 * Return: Returns 1 if the watchdog had expired and reset the device, 0 if
 * the watchdog was reset, or error on failure to access the device.
 */
static int bq25792_wdt_kick(struct bq257xx_chg *pdata)
{
	struct regmap *regmap = pdata->bq->regmap;
	unsigned int reg;
	int ret;

	ret = regmap_read(regmap, BQ25792_REG1B_CHARGER_STATUS_0, &reg);
	if (ret)
		return ret;

	if (reg & BQ25792_REG1B_WD_STAT)
		return 1;

	return regmap_update_bits(regmap, BQ25792_REG10_CHARGER_CONTROL_1,
				  BQ25792_REG10_WD_RST, BQ25792_REG10_WD_RST);
}

/**
 * bq25792_wdt_stop() - Stop the watchdog timer
 * @pdata: driver platform data
 *
 * Return: Returns 0 on success or error on failure to write.
 */
static int bq25792_wdt_stop(struct bq257xx_chg *pdata)
{
	return regmap_update_bits(pdata->bq->regmap,
				  BQ25792_REG10_CHARGER_CONTROL_1,
				  BQ25792_REG10_WATCHDOG_MASK,
				  BQ25792_WATCHDOG_DISABLE);
}

/**
 * bq257xx_status() - Derive the power supply status from the device state
 * @pdata: driver platform data
 *
 * Return: Returns the POWER_SUPPLY_STATUS_* value for the last read state.
 */
static int bq257xx_status(struct bq257xx_chg *pdata)
{
	if (!pdata->online)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (pdata->charging)
		return POWER_SUPPLY_STATUS_CHARGING;
	if (pdata->full)
		return POWER_SUPPLY_STATUS_FULL;
	return POWER_SUPPLY_STATUS_NOT_CHARGING;
}

/**
 * bq257xx_health() - Derive the power supply health from the device state
 * @pdata: driver platform data
 *
 * Return: Returns the POWER_SUPPLY_HEALTH_* value for the last read state.
 */
static int bq257xx_health(struct bq257xx_chg *pdata)
{
	if (pdata->overvoltage)
		return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (pdata->oc_fault)
		return POWER_SUPPLY_HEALTH_OVERCURRENT;
	if (pdata->temp_health)
		return pdata->temp_health;
	return POWER_SUPPLY_HEALTH_GOOD;
}

/**
 * bq257xx_notify_changes() - Notify userspace if anything it sees changed
 * @pdata: driver platform data
 *
 * Many charger events, such as entering or leaving a regulation loop or a
 * temperature range, leave every reported property as it was. Only call
 * power_supply_changed() when one of them differs from what was reported
 * last, to spare userspace from re-reading all properties on each event.
 */
static void bq257xx_notify_changes(struct bq257xx_chg *pdata)
{
	int status, health;

	scoped_guard(mutex, &pdata->lock) {
		if (pdata->chip->bq257xx_get_state(pdata, BQ257XX_STATE_ALL))
			return;

		status = bq257xx_status(pdata);
		health = bq257xx_health(pdata);

		if (status == pdata->notified_status &&
		    health == pdata->notified_health &&
		    pdata->online == pdata->notified_online &&
		    pdata->usb_type == pdata->notified_usb_type)
			return;

		pdata->notified_status = status;
		pdata->notified_health = health;
		pdata->notified_online = pdata->online;
		pdata->notified_usb_type = pdata->usb_type;
	}

	power_supply_changed(pdata->charger);
}

/**
 * bq257xx_set_user_iindpm() - Set the input current limit for userspace
 * @pdata: driver platform data
 * @iindpm: input current limit in uA
 *
 * Program the limit and record it as both the user limit and the last
 * request, so that later events keep it instead of restoring the limit the
 * supplier allows.
 *
 * Return: Returns 0 on success or error if unable to set the limit.
 */
static int bq257xx_set_user_iindpm(struct bq257xx_chg *pdata, int iindpm)
{
	int ret;

	guard(mutex)(&pdata->lock);

	ret = pdata->chip->bq257xx_set_iindpm(pdata, iindpm);
	if (ret)
		return ret;

	pdata->iindpm_user = iindpm;
	pdata->iindpm_target = iindpm;
	return pdata->chip->bq257xx_get_iindpm(pdata, &pdata->iindpm_set);
}

/**
 * bq257xx_apply_vbatreg() - Program the charge voltage target
 * @pdata: driver platform data
 * @vbatreg: charge voltage target, 0 for the battery maximum (uV)
 *
 * Program the recharge threshold along, which the device holds relative to
 * the charge voltage.
 *
 * Return: Returns 0 on success or error code on failure.
 */
static int bq257xx_apply_vbatreg(struct bq257xx_chg *pdata, int vbatreg)
{
	int ret;

	ret = pdata->chip->bq257xx_set_vbatreg(pdata, vbatreg ?: pdata->vbat_max);
	if (ret)
		return ret;

	scoped_guard(mutex, &pdata->lock)
		pdata->vbatreg_target = vbatreg;

	if (!pdata->chip->bq257xx_set_vrechg)
		return 0;

	return pdata->chip->bq257xx_set_vrechg(pdata);
}

/**
 * bq257xx_set_charge_end() - Charge the battery up to a capacity
 * @pdata: driver platform data
 * @cap: capacity to charge up to (%)
 *
 * Charge to the OCV of @cap, or to the battery maximum at 100%. A battery
 * above that goes on supplying the system until it has come down to it.
 *
 * Return: Returns 0 on success or error code on failure.
 */
static int bq257xx_set_charge_end(struct bq257xx_chg *pdata, int cap)
{
	if (!pdata->ocv_table)
		return -ENODATA;
	if (cap < 0 || cap > 100)
		return -EINVAL;

	if (cap == 100)
		return bq257xx_apply_vbatreg(pdata, 0);

	return bq257xx_apply_vbatreg(pdata,
				     power_supply_cap2ocv_simple(pdata->ocv_table,
								 pdata->ocv_table_len,
								 cap));
}

/**
 * bq257xx_set_charge_start() - Start charging again below a capacity
 * @pdata: driver platform data
 * @cap: capacity below which to start charging again (%)
 *
 * Return: Returns 0 on success or error code on failure.
 */
static int bq257xx_set_charge_start(struct bq257xx_chg *pdata, int cap)
{
	if (!pdata->ocv_table)
		return -ENODATA;
	if (cap < 0 || cap > 100)
		return -EINVAL;

	scoped_guard(mutex, &pdata->lock)
		pdata->charge_start = cap;

	return pdata->chip->bq257xx_set_vrechg(pdata);
}

/**
 * bq257xx_charge_end() - Get the capacity the battery charges up to
 * @pdata: driver platform data
 *
 * Return: Returns the capacity for the charge voltage target (%).
 */
static int bq257xx_charge_end(struct bq257xx_chg *pdata)
{
	if (!pdata->vbatreg_target ||
	    pdata->vbatreg_target >= (int)pdata->vbat_max)
		return 100;

	return power_supply_ocv2cap_simple(pdata->ocv_table,
					   pdata->ocv_table_len,
					   pdata->vbatreg_target);
}

/**
 * bq257xx_set_charger_property() - Set a power supply property
 * @psy: power supply device
 * @prop: power supply property to set
 * @val: value to set for the property
 *
 * Handle requests to set power supply properties such as input current
 * limit, constant charge voltage, constant charge current and the charge
 * control thresholds. Routes the request to the chip-specific
 * implementation.
 *
 * Return: Returns 0 on success or -EINVAL if property is not supported.
 */
static int bq257xx_set_charger_property(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *val)
{
	struct bq257xx_chg *pdata = power_supply_get_drvdata(psy);
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return bq257xx_set_user_iindpm(pdata, val->intval);

	/* Keep the battery charge voltage and current to restore them */
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		return bq257xx_apply_vbatreg(pdata, val->intval);

	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		return bq257xx_set_charge_start(pdata, val->intval);

	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		return bq257xx_set_charge_end(pdata, val->intval);

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX: {
		int old;

		scoped_guard(mutex, &pdata->lock) {
			old = pdata->ichg_target;
			pdata->ichg_target = val->intval;
		}
		ret = bq257xx_apply_ichg(pdata);
		if (ret) {
			scoped_guard(mutex, &pdata->lock)
				pdata->ichg_target = old;
		}
		return ret;
	}

	default:
		break;
	}

	return -EINVAL;
}

/**
 * bq257xx_get_charger_property() - Get a power supply property
 * @psy: power supply device
 * @psp: power supply property to get
 * @val: pointer to store the property value
 *
 * Handle requests to get power supply properties, including status,
 * health, manufacturer, online state, and various voltage/current
 * measurements. Reads current device state and routes chip-specific
 * property requests to appropriate handlers.
 *
 * Return: Returns 0 on success or -EINVAL if property is not supported.
 */
static int bq257xx_get_charger_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct bq257xx_chg *pdata = power_supply_get_drvdata(psy);
	int ret = 0;

	guard(mutex)(&pdata->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		ret = pdata->chip->bq257xx_get_state(pdata, BQ257XX_STATE_ONLINE |
							    BQ257XX_STATE_CHARGE);
		if (ret)
			return ret;

		val->intval = bq257xx_status(pdata);
		break;

	case POWER_SUPPLY_PROP_HEALTH:
		ret = pdata->chip->bq257xx_get_state(pdata, BQ257XX_STATE_FAULTS);
		if (ret)
			return ret;

		val->intval = bq257xx_health(pdata);
		break;

	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Texas Instruments";
		break;

	case POWER_SUPPLY_PROP_ONLINE:
		ret = pdata->chip->bq257xx_get_state(pdata, BQ257XX_STATE_ONLINE);
		if (ret)
			return ret;

		val->intval = pdata->online;
		break;

	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		return pdata->chip->bq257xx_get_iindpm(pdata, &val->intval);

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		return pdata->chip->bq257xx_get_vbatreg(pdata, &val->intval);

	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		if (!pdata->ocv_table)
			return -ENODATA;
		val->intval = pdata->charge_start;
		break;

	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		if (!pdata->ocv_table)
			return -ENODATA;
		val->intval = bq257xx_charge_end(pdata);
		break;

	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return pdata->chip->bq257xx_get_cur(pdata, &val->intval);

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return pdata->chip->bq257xx_get_vbat(pdata, &val->intval);

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		return pdata->chip->bq257xx_get_ichg(pdata, &val->intval);

	case POWER_SUPPLY_PROP_VOLTAGE_MIN:
		return pdata->chip->bq257xx_get_min_vsys(pdata, &val->intval);

	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = pdata->usb_type;
		break;

	case POWER_SUPPLY_PROP_INPUT_CURRENT_REGULATION_ACTIVE:
		ret = pdata->chip->bq257xx_get_state(pdata,
						     BQ257XX_STATE_REGULATION);
		if (ret)
			return ret;

		val->intval = pdata->iindpm_active;
		break;

	case POWER_SUPPLY_PROP_INPUT_VOLTAGE_REGULATION_ACTIVE:
		ret = pdata->chip->bq257xx_get_state(pdata,
						     BQ257XX_STATE_REGULATION);
		if (ret)
			return ret;

		val->intval = pdata->vindpm_active;
		break;

	case POWER_SUPPLY_PROP_THERMAL_REGULATION_ACTIVE:
		ret = pdata->chip->bq257xx_get_state(pdata,
						     BQ257XX_STATE_REGULATION);
		if (ret)
			return ret;

		val->intval = pdata->treg_active;
		break;

	default:
		return -EINVAL;
	}

	return ret;
}

#define BQ257XX_COMMON_PROPS				\
	POWER_SUPPLY_PROP_MANUFACTURER,			\
	POWER_SUPPLY_PROP_STATUS,			\
	POWER_SUPPLY_PROP_ONLINE,			\
	POWER_SUPPLY_PROP_HEALTH,			\
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,		\
	POWER_SUPPLY_PROP_CURRENT_NOW,			\
	POWER_SUPPLY_PROP_VOLTAGE_NOW,			\
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,	\
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,	\
	POWER_SUPPLY_PROP_VOLTAGE_MIN,			\
	POWER_SUPPLY_PROP_USB_TYPE,			\
	POWER_SUPPLY_PROP_INPUT_CURRENT_REGULATION_ACTIVE, \
	POWER_SUPPLY_PROP_INPUT_VOLTAGE_REGULATION_ACTIVE

static const enum power_supply_property bq25703_power_supply_props[] = {
	BQ257XX_COMMON_PROPS,
};

/* The BQ25703A has no thermal regulation, only a thermal shutdown */
static const enum power_supply_property bq25792_power_supply_props[] = {
	BQ257XX_COMMON_PROPS,
	POWER_SUPPLY_PROP_THERMAL_REGULATION_ACTIVE,
};

/**
 * bq257xx_property_is_writeable() - Check if a property is writeable
 * @psy: power supply device
 * @prop: power supply property to check
 *
 * Determines which power supply properties can be written to. Only
 * charge current limit, charge voltage limit, input current limit and
 * the charge control thresholds are writeable.
 *
 * Return: Returns 1 if property is writeable, 0 otherwise.
 */
static int bq257xx_property_is_writeable(struct power_supply *psy,
					 enum power_supply_property prop)
{
	switch (prop) {
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		return true;
	default:
		return false;
	}
}

/**
 * bq257xx_apply_iindpm() - Program the input current limit if it is off
 * @pdata: driver platform data
 * @supply: input current limit the supplier allows in uA, 0 if unsupplied
 *
 * Program the limit set by userspace if there is one, else the limit the
 * supplier allows, or the USB default without a supplier. A limit set by
 * userspace stands until the supplier changes what it allows, as when the
 * source is unplugged, replaced or renegotiated.
 *
 * Input source detection at plug-in may replace the input current limit on
 * its own, so write the limit whenever it differs from the last request or
 * the device no longer holds the value it took for it.
 */
static void bq257xx_apply_iindpm(struct bq257xx_chg *pdata, int supply)
{
	int iindpm, cur;

	guard(mutex)(&pdata->lock);

	if (supply != pdata->iindpm_supply) {
		pdata->iindpm_supply = supply;
		pdata->iindpm_user = 0;
	}

	/* Chips that erase their limits get them programmed again on attach */
	if (!supply && pdata->chip->reapply_limits)
		return;

	iindpm = pdata->iindpm_user ?: supply ?: BQ257XX_USB_DEFAULT_UA;

	if (pdata->chip->bq257xx_get_iindpm(pdata, &cur))
		return;

	if (iindpm == pdata->iindpm_target && cur == pdata->iindpm_set)
		return;

	if (pdata->chip->bq257xx_set_iindpm(pdata, iindpm))
		return;

	pdata->iindpm_target = iindpm;
	pdata->chip->bq257xx_get_iindpm(pdata, &pdata->iindpm_set);
}

/**
 * bq257xx_apply_vindpm() - Follow the input voltage with the input voltage limit
 * @pdata: driver platform data
 * @vbus: input voltage the supplier reports in uV, 0 if unsupplied
 *
 * The device sets its input voltage limit only once, from the VBUS it measures
 * when a source plugs in. A USB PD source that has already gone to 20V by then
 * and later steps down leaves the limit above VBUS, and the charger draws no
 * input current. Set the limit for every voltage the supplier reports instead.
 */
static void bq257xx_apply_vindpm(struct bq257xx_chg *pdata, int vbus)
{
	guard(mutex)(&pdata->lock);

	if (vbus == pdata->vbus_supply)
		return;

	/* The device drops the limit on unplug and sets it again on plug-in */
	if (vbus > 0 && pdata->chip->bq257xx_set_vindpm(pdata, vbus))
		return;

	pdata->vbus_supply = vbus;
}

static bool bq257xx_usb_type_is_pd(int usb_type)
{
	switch (usb_type) {
	case POWER_SUPPLY_USB_TYPE_PD:
	case POWER_SUPPLY_USB_TYPE_PD_DRP:
	case POWER_SUPPLY_USB_TYPE_PD_PPS:
	case POWER_SUPPLY_USB_TYPE_PD_SPR_AVS:
	case POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS:
		return true;
	default:
		return false;
	}
}

/**
 * bq257xx_external_power_changed() - Handler for external power change
 * @psy: Power supply data
 *
 * When the external power into the charger is changed, check the USB
 * type so that it can be reported. Additionally, update the max input
 * current to the value the supplier reports, or to the USB default if it
 * reports none. Fall back to the USB default while the supplier is offline
 * too. A new source then starts from a limit it can deliver, until the
 * supplier reports what it offers. A limit set by userspace takes precedence
 * until the supplier changes what it allows. Chips that erase their limits
 * when the input changes get the max charge current and voltage programmed
 * again as well, or they would not charge. Input current optimization runs
 * only for sources without a USB PD contract, which states their current.
 */
static void bq257xx_external_power_changed(struct power_supply *psy)
{
	struct bq257xx_chg *pdata = power_supply_get_drvdata(psy);
	union power_supply_propval val;
	int ret;

	pdata->supplied = power_supply_am_i_supplied(psy);
	if (!pdata->supplied) {
		if (pdata->chip->bq257xx_set_ico)
			pdata->chip->bq257xx_set_ico(pdata, true);
		bq257xx_apply_iindpm(pdata, 0);
		if (pdata->chip->bq257xx_set_vindpm)
			bq257xx_apply_vindpm(pdata, 0);
	}
	if (pdata->supplied <= 0)
		goto out;

	ret = power_supply_get_property_from_supplier(psy,
						      POWER_SUPPLY_PROP_USB_TYPE,
						      &val);
	if (ret)
		goto out;

	pdata->usb_type = val.intval;

	/* Before the limits, which restart the optimizer when written */
	if (pdata->chip->bq257xx_set_ico)
		pdata->chip->bq257xx_set_ico(pdata,
					     !bq257xx_usb_type_is_pd(pdata->usb_type));

	ret = power_supply_get_property_from_supplier(psy,
						      POWER_SUPPLY_PROP_CURRENT_MAX,
						      &val);
	if (ret)
		goto out;

	if (pdata->chip->reapply_limits) {
		bq257xx_apply_ichg(pdata);
		pdata->chip->bq257xx_set_vbatreg(pdata, pdata->vbat_max);
	}

	bq257xx_apply_iindpm(pdata, val.intval ?: BQ257XX_USB_DEFAULT_UA);

	if (pdata->chip->bq257xx_set_vindpm &&
	    !power_supply_get_property_from_supplier(psy,
						     POWER_SUPPLY_PROP_VOLTAGE_NOW,
						     &val))
		bq257xx_apply_vindpm(pdata, val.intval);

out:
	bq257xx_notify_changes(pdata);
}

/**
 * bq257xx_restore() - Program the device again after it lost its settings
 * @pdata: driver platform data
 *
 * A watchdog expiry resets most registers to their defaults, and a glitch on
 * the bus during suspend could change them unnoticed. The register cache no
 * longer matches, so drop it, then program the device configuration and the
 * input limits for what the supplier reports. This leaves OTG alone: an
 * expiry has turned it off, and VBUS is up to the regulator consumer.
 */
static void bq257xx_restore(struct bq257xx_chg *pdata)
{
	struct regmap *regmap = pdata->bq->regmap;
	int ret;

	regcache_drop_region(regmap, 0, regmap_get_max_register(regmap));

	ret = pdata->chip->bq257xx_hw_init(pdata);
	if (ret)
		dev_err(pdata->dev, "Cannot restore the device: %d\n", ret);

	/*
	 * The input current limit is written again if the device lost it, but
	 * the input voltage limit only when the supplier voltage changes
	 */
	scoped_guard(mutex, &pdata->lock)
		pdata->vbus_supply = 0;
	bq257xx_external_power_changed(pdata->charger);
}

/**
 * bq257xx_wdt_work() - Kick the device watchdog
 * @work: wdt_work in the driver data
 *
 * Reset the watchdog that hw_init started, and restore the device if it has
 * expired since the last time.
 */
static void bq257xx_wdt_work(struct work_struct *work)
{
	struct bq257xx_chg *pdata = container_of(to_delayed_work(work),
						 struct bq257xx_chg, wdt_work);
	int ret;

	ret = pdata->chip->bq257xx_wdt_kick(pdata);
	if (ret < 0)
		dev_warn_ratelimited(pdata->dev, "Cannot kick watchdog: %d\n",
				     ret);
	if (ret > 0) {
		dev_warn(pdata->dev, "Watchdog expired, restoring the device\n");
		bq257xx_restore(pdata);
	}

	queue_delayed_work(system_highpri_wq, &pdata->wdt_work,
			   msecs_to_jiffies(BQ25792_WDT_KICK_MS));
}

/**
 * bq257xx_stop_wdt() - Stop kicking and stop the device watchdog
 * @data: driver platform data
 */
static void bq257xx_stop_wdt(void *data)
{
	struct bq257xx_chg *pdata = data;

	disable_delayed_work_sync(&pdata->wdt_work);
	pdata->chip->bq257xx_wdt_stop(pdata);
}

/**
 * bq257xx_irq_handler_thread() - Handle charger interrupt
 * @irq: interrupt number
 * @private: pointer to driver private data
 *
 * Thread handler for charger interrupts. Triggers re-evaluation of
 * external power status and updates power supply state in response
 * to charger events.
 *
 * Return: Returns IRQ_HANDLED if interrupt was processed.
 */
static irqreturn_t bq257xx_irq_handler_thread(int irq, void *private)
{
	struct bq257xx_chg *pdata = private;

	/* An expired watchdog interrupts too, so check it right away */
	if (pdata->chip->bq257xx_wdt_kick)
		mod_delayed_work(system_highpri_wq, &pdata->wdt_work, 0);

	bq257xx_external_power_changed(pdata->charger);
	return IRQ_HANDLED;
}

/**
 * bq257xx_charger_init() - Initialization for charger power supply device
 * @psy: power supply device
 *
 * Set device parameters during registration, before the power supply becomes
 * accessible to the broader system.
 *
 * Return: Returns 0 on success or error code on failure.
 */
static int bq257xx_charger_init(struct power_supply *psy)
{
	struct bq257xx_chg *pdata = power_supply_get_drvdata(psy);
	struct power_supply_battery_info *bat_info;
	struct device *dev = pdata->dev;
	int ret;

	ret = power_supply_get_battery_info(psy, &bat_info);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Unable to get battery info\n");

	if ((bat_info->voltage_min_design_uv <= 0) ||
	    (bat_info->constant_charge_voltage_max_uv <= 0) ||
	    (bat_info->constant_charge_current_max_ua <= 0)) {
		power_supply_put_battery_info(psy, bat_info);
		return dev_err_probe(dev, -EINVAL,
				     "Required bat info missing or invalid\n");
	}

	pdata->vsys_min = bat_info->voltage_min_design_uv;
	pdata->vbat_max = bat_info->constant_charge_voltage_max_uv;
	pdata->ichg_max = bat_info->constant_charge_current_max_ua;
	if (bat_info->charge_term_current_ua > 0)
		pdata->iterm = bat_info->charge_term_current_ua;

	pdata->temp_charge_min = bat_info->temp_charge_min;
	pdata->temp_charge_max = bat_info->temp_charge_max;
	pdata->temp_alert_min = bat_info->temp_alert_min;
	pdata->temp_alert_max = bat_info->temp_alert_max;

	/* The alert settings fall back to the constant charge ones */
	pdata->alert_low_ichg = pdata->ichg_max;
	pdata->alert_low_vbatreg = pdata->vbat_max;
	pdata->alert_high_ichg = pdata->ichg_max;
	pdata->alert_high_vbatreg = pdata->vbat_max;
	if (bat_info->alert_low_temp_charge_current_ua > 0)
		pdata->alert_low_ichg = bat_info->alert_low_temp_charge_current_ua;
	if (bat_info->alert_low_temp_charge_voltage_uv > 0)
		pdata->alert_low_vbatreg = bat_info->alert_low_temp_charge_voltage_uv;
	if (bat_info->alert_high_temp_charge_current_ua > 0)
		pdata->alert_high_ichg = bat_info->alert_high_temp_charge_current_ua;
	if (bat_info->alert_high_temp_charge_voltage_uv > 0)
		pdata->alert_high_vbatreg = bat_info->alert_high_temp_charge_voltage_uv;

	/*
	 * Keep a copy of the OCV table for the charge control thresholds, and
	 * start charging again about 5% below the maximum charge voltage, as
	 * the device does by default
	 */
	pdata->charge_start = -1;
	if (pdata->chip->bq257xx_set_vrechg) {
		const struct power_supply_battery_ocv_table *table;
		int len;

		table = power_supply_find_ocv2cap_table(bat_info,
							BQ257XX_OCV_TEMP_C, &len);
		if (table) {
			pdata->ocv_table = devm_kmemdup_array(dev, table, len,
							      sizeof(*table),
							      GFP_KERNEL);
			if (!pdata->ocv_table) {
				power_supply_put_battery_info(psy, bat_info);
				return -ENOMEM;
			}
			pdata->ocv_table_len = len;
			pdata->charge_start =
				power_supply_ocv2cap_simple(table, len,
							    pdata->vbat_max -
							    pdata->vbat_max / 20);
		}
	}

	power_supply_put_battery_info(psy, bat_info);

	ret = device_property_read_u32(dev,
				       "input-current-limit-microamp",
				       &pdata->iindpm_max);
	if (ret)
		pdata->iindpm_max = pdata->chip->default_iindpm_uA;

	ret = pdata->chip->bq257xx_hw_init(pdata);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot initialize the charger\n");

	return 0;
}

#define BQ257XX_ADC_CHAN(_index, _type)				\
	{							\
		.type = (_type),				\
		.indexed = 1,					\
		.channel = (_index),				\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |	\
				      BIT(IIO_CHAN_INFO_SCALE) | \
				      BIT(IIO_CHAN_INFO_OFFSET), \
	}

/* By the index in the binding, the BQ25703A having only the first three */
static const struct iio_chan_spec bq257xx_adc_channels[] = {
	BQ257XX_ADC_CHAN(0, IIO_VOLTAGE),
	BQ257XX_ADC_CHAN(1, IIO_CURRENT),
	BQ257XX_ADC_CHAN(2, IIO_VOLTAGE),
	BQ257XX_ADC_CHAN(3, IIO_VOLTAGE),
	BQ257XX_ADC_CHAN(4, IIO_TEMP),
};

static const struct bq257xx_adc bq25703_adc[] = {
	{
		.reg = BQ25703_ADCVBUSPSYS,
		.scale = { BQ25703_ADCVBUS_STEP_UV, 1000 },
		.offset = BQ25703_ADCVBUS_OFFSET_UV / BQ25703_ADCVBUS_STEP_UV,
		.label = "vbus",
	}, {
		.reg = BQ25703_ADCIINCMPIN,
		.scale = { BQ25703_ADCIINCMPIN_STEP, 1000 },
		.label = "ibus",
	}, {
		.reg = BQ25703_ADCVSYSVBAT,
		.scale = { BQ25703_ADCVSYSVBAT_STEP, 1000 },
		.offset = BQ25703_ADCVSYSVBAT_OFFSET_UV /
			  BQ25703_ADCVSYSVBAT_STEP,
		.label = "vsys",
	},
};

static const struct bq257xx_adc bq25792_adc[] = {
	{
		.reg = BQ25792_REG35_VBUS_ADC,
		.scale = { BQ25792_ADCVBUS_STEP_UV, 1000 },
		.label = "vbus",
	}, {
		.reg = BQ25792_REG31_IBUS_ADC,
		.is_signed = true,
		.scale = { BQ25792_ADCIBUS_STEP_UA, 1000 },
		.label = "ibus",
	}, {
		.reg = BQ25792_REG3D_VSYS_ADC,
		.scale = { BQ25792_ADCVSYSVBAT_STEP_UV, 1000 },
		.label = "vsys",
	}, {
		/* A fraction of REGN, reported as the voltage at a 5V REGN */
		.reg = BQ25792_REG3F_TS_ADC,
		.scale = { BQ25792_ADCTS_REGN_MV, BQ25792_ADCTS_FULL_SCALE },
		.label = "ts",
	}, {
		.reg = BQ25792_REG41_TDIE_ADC,
		.is_signed = true,
		.scale = { BQ25792_ADCTDIE_STEP_MILLICELSIUS, 1 },
		.label = "tdie",
	},
};

static int bq257xx_adc_read_raw(struct iio_dev *indio_dev,
				struct iio_chan_spec const *chan,
				int *val, int *val2, long mask)
{
	struct bq257xx_chg *pdata = iio_device_get_drvdata(indio_dev);
	const struct bq257xx_adc *adc = &pdata->chip->adc[chan->channel];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = pdata->chip->bq257xx_read_adc(pdata, adc, val);
		return ret ?: IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		*val = adc->scale[0];
		*val2 = adc->scale[1];
		return IIO_VAL_FRACTIONAL;

	case IIO_CHAN_INFO_OFFSET:
		*val = adc->offset;
		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static int bq257xx_adc_read_label(struct iio_dev *indio_dev,
				  struct iio_chan_spec const *chan, char *label)
{
	struct bq257xx_chg *pdata = iio_device_get_drvdata(indio_dev);

	return sysfs_emit(label, "%s\n", pdata->chip->adc[chan->channel].label);
}

static const struct iio_info bq257xx_adc_info = {
	.read_raw = bq257xx_adc_read_raw,
	.read_label = bq257xx_adc_read_label,
};

static int bq257xx_cooling_get_max_state(struct thermal_cooling_device *cdev,
					 unsigned long *state)
{
	*state = BQ257XX_COOLING_STATES;
	return 0;
}

static int bq257xx_cooling_get_cur_state(struct thermal_cooling_device *cdev,
					 unsigned long *state)
{
	struct bq257xx_chg *pdata = cdev->devdata;

	guard(mutex)(&pdata->lock);
	*state = pdata->cooling_state;
	return 0;
}

static int bq257xx_cooling_set_cur_state(struct thermal_cooling_device *cdev,
					 unsigned long state)
{
	struct bq257xx_chg *pdata = cdev->devdata;

	if (state > BQ257XX_COOLING_STATES)
		return -EINVAL;

	scoped_guard(mutex, &pdata->lock)
		pdata->cooling_state = state;

	return bq257xx_apply_ichg(pdata);
}

static const struct thermal_cooling_device_ops bq257xx_cooling_ops = {
	.get_max_state = bq257xx_cooling_get_max_state,
	.get_cur_state = bq257xx_cooling_get_cur_state,
	.set_cur_state = bq257xx_cooling_set_cur_state,
};

/* Template for the chips, which add their own properties at probe */
static const struct power_supply_desc bq257xx_power_supply_desc = {
	.name = "bq257xx-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_ACA) |
		     BIT(POWER_SUPPLY_USB_TYPE_C) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_DRP) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_SPR_AVS) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS),
	.get_property = bq257xx_get_charger_property,
	.set_property = bq257xx_set_charger_property,
	.property_is_writeable = bq257xx_property_is_writeable,
	.external_power_changed = bq257xx_external_power_changed,
	.init = bq257xx_charger_init,
};

static const struct bq257xx_chip_info bq25703_chip_info = {
		.properties = bq25703_power_supply_props,
		.num_properties = ARRAY_SIZE(bq25703_power_supply_props),
		.adc_channels = bq257xx_adc_channels,
		.adc = bq25703_adc,
		.num_adc_channels = ARRAY_SIZE(bq25703_adc),
		.default_iindpm_uA = BQ25703_IINDPM_DEFAULT_UA,
		/* CHRG_OK is a level that follows the input presence */
		.irq_flags = IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
		.reapply_limits = true,
		.bq257xx_hw_init = &bq25703_hw_init,
		.bq257xx_hw_shutdown = &bq25703_hw_shutdown,
		.bq257xx_get_state = &bq25703_get_state,
		.bq257xx_get_ichg = &bq25703_get_ichg_cur,
		.bq257xx_set_ichg = &bq25703_set_ichg_cur,
		.bq257xx_get_vbatreg = &bq25703_get_chrg_volt,
		.bq257xx_set_vbatreg = &bq25703_set_chrg_volt,
		.bq257xx_get_iindpm = &bq25703_get_iindpm,
		.bq257xx_set_iindpm = &bq25703_set_iindpm,
		.bq257xx_get_cur = &bq25703_get_cur,
		.bq257xx_get_vbat = &bq25703_get_vbat,
		.bq257xx_get_min_vsys = &bq25703_get_min_vsys,
		.bq257xx_read_adc = &bq25703_read_adc,
};

static const struct bq257xx_chip_info bq25792_chip_info = {
		.properties = bq25792_power_supply_props,
		.num_properties = ARRAY_SIZE(bq25792_power_supply_props),
		.adc_channels = bq257xx_adc_channels,
		.adc = bq25792_adc,
		.num_adc_channels = ARRAY_SIZE(bq25792_adc),
		.default_iindpm_uA = BQ25792_IINDPM_DEFAULT_UA,
		/* INT is an active low pulse per event */
		.irq_flags = IRQF_TRIGGER_FALLING,
		.bq257xx_hw_init = &bq25792_hw_init,
		.bq257xx_hw_shutdown = &bq25792_hw_shutdown,
		.bq257xx_get_state = &bq25792_get_state,
		.bq257xx_get_ichg = &bq25792_get_ichg_cur,
		.bq257xx_set_ichg = &bq25792_set_ichg_cur,
		.bq257xx_get_vbatreg = &bq25792_get_chrg_volt,
		.bq257xx_set_vbatreg = &bq25792_set_chrg_volt,
		.bq257xx_get_iindpm = &bq25792_get_iindpm,
		.bq257xx_set_iindpm = &bq25792_set_iindpm,
		.bq257xx_set_vindpm = &bq25792_set_vindpm,
		.bq257xx_set_ico = &bq25792_set_ico,
		.bq257xx_get_cur = &bq25792_get_cur,
		.bq257xx_get_vbat = &bq25792_get_vbat,
		.bq257xx_get_min_vsys = &bq25792_get_min_vsys,
		.bq257xx_read_adc = &bq25792_read_adc,
		.bq257xx_wdt_kick = &bq25792_wdt_kick,
		.bq257xx_wdt_stop = &bq25792_wdt_stop,
		.bq257xx_set_vrechg = &bq25792_set_vrechg,
};

/**
 * bq257xx_battery_has_ocv() - Check the battery for an OCV table
 * @dev: charger device
 *
 * The supply parses the battery only while it registers, after its
 * properties are set, so look for the table in the battery node directly.
 *
 * Return: Returns true if the monitored battery has an OCV table.
 */
static bool bq257xx_battery_has_ocv(struct device *dev)
{
	struct fwnode_handle *battery;
	bool ret;

	battery = fwnode_find_reference(dev_fwnode(dev), "monitored-battery", 0);
	if (IS_ERR(battery))
		return false;

	ret = fwnode_property_present(battery, "ocv-capacity-celsius");
	fwnode_handle_put(battery);

	return ret;
}

/**
 * bq257xx_charger_probe() - Probe routine for charger platform device
 * @pdev: platform device
 *
 * Probe the charger device, allocate driver data structure, select the
 * appropriate chip-specific function pointers, register the power supply,
 * and set up the interrupt handler if available.
 *
 * Return: Returns 0 on success or error code on failure.
 */
static int bq257xx_charger_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bq257xx_device *bq = dev_get_drvdata(pdev->dev.parent);
	struct bq257xx_chg *pdata;
	struct power_supply_config psy_cfg = { };
	struct power_supply_desc *desc;
	struct iio_dev *indio_dev;
	int ret;

	device_set_of_node_from_dev(dev, pdev->dev.parent);

	pdata = devm_kzalloc_obj(&pdev->dev, *pdata);
	if (!pdata)
		return -ENOMEM;

	pdata->bq = bq;
	pdata->dev = dev;

	ret = devm_mutex_init(dev, &pdata->lock);
	if (ret)
		return ret;

	switch (bq->type) {
	case BQ25703A:
		pdata->chip = &bq25703_chip_info;
		break;
	case BQ25792:
		pdata->chip = &bq25792_chip_info;
		break;
	default:
		return dev_err_probe(dev, -EINVAL, "Unknown chip type\n");
	}

	platform_set_drvdata(pdev, pdata);

	desc = devm_kmemdup(dev, &bq257xx_power_supply_desc, sizeof(*desc),
			    GFP_KERNEL);
	if (!desc)
		return -ENOMEM;

	desc->properties = pdata->chip->properties;
	desc->num_properties = pdata->chip->num_properties;

	/* Offer the charge control thresholds for a battery with an OCV table */
	if (pdata->chip->bq257xx_set_vrechg && bq257xx_battery_has_ocv(dev)) {
		enum power_supply_property *props;
		size_t num = pdata->chip->num_properties;

		props = devm_kcalloc(dev, num + 2, sizeof(*props), GFP_KERNEL);
		if (!props)
			return -ENOMEM;

		memcpy(props, pdata->chip->properties, num * sizeof(*props));
		props[num++] = POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD;
		props[num++] = POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD;

		desc->properties = props;
		desc->num_properties = num;
	}

	psy_cfg.drv_data = pdata;
	psy_cfg.fwnode = dev_fwnode(dev);

	pdata->charger = devm_power_supply_register(dev, desc, &psy_cfg);
	if (IS_ERR(pdata->charger))
		return dev_err_probe(dev, PTR_ERR(pdata->charger),
				     "Power supply register charger failed\n");

	/*
	 * hw_init has started the watchdog while registering the supply. The
	 * work must be quiet before stopping the watchdog, as a restore would
	 * start it again, so stop both from one action.
	 */
	if (pdata->chip->bq257xx_wdt_kick) {
		INIT_DELAYED_WORK(&pdata->wdt_work, bq257xx_wdt_work);
		ret = devm_add_action_or_reset(dev, bq257xx_stop_wdt, pdata);
		if (ret)
			return ret;
		queue_delayed_work(system_highpri_wq, &pdata->wdt_work, 0);
	}

	indio_dev = devm_iio_device_alloc(dev, 0);
	if (!indio_dev)
		return -ENOMEM;

	indio_dev->name = bq->client->name;
	indio_dev->info = &bq257xx_adc_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = pdata->chip->adc_channels;
	indio_dev->num_channels = pdata->chip->num_adc_channels;
	iio_device_set_drvdata(indio_dev, pdata);

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot register the ADC\n");

	/* Charging works without thermal throttling, so carry on without it */
	if (device_property_present(dev, "#cooling-cells")) {
		struct thermal_cooling_device *cdev;

		cdev = devm_thermal_of_cooling_device_register(dev, 0, "bq257xx-charger",
							       pdata, &bq257xx_cooling_ops);
		if (IS_ERR(cdev))
			dev_warn(dev, "Cannot register as a cooling device: %pe\n", cdev);
	}

	if (bq->client->irq) {
		return devm_request_threaded_irq(dev, bq->client->irq, NULL,
						 bq257xx_irq_handler_thread,
						 pdata->chip->irq_flags |
						 IRQF_ONESHOT,
						 dev_name(&bq->client->dev), pdata);
	}

	return 0;
}

/**
 * bq257xx_charger_shutdown() - Shutdown routine for charger platform device
 * @pdev: platform device
 *
 * Called during system shutdown to perform charger cleanup, including
 * disabling watchdog timers or other chip-specific shutdown procedures.
 */
static void bq257xx_charger_shutdown(struct platform_device *pdev)
{
	struct bq257xx_chg *pdata = platform_get_drvdata(pdev);

	/* Keep the settings for charging while the system is down */
	if (pdata->chip->bq257xx_wdt_kick)
		bq257xx_stop_wdt(pdata);

	pdata->chip->bq257xx_hw_shutdown(pdata);
}

static int bq257xx_charger_suspend(struct device *dev)
{
	struct bq257xx_chg *pdata = dev_get_drvdata(dev);

	/* Nothing kicks the watchdog while the system sleeps */
	if (pdata->chip->bq257xx_wdt_kick)
		bq257xx_stop_wdt(pdata);

	return 0;
}

static int bq257xx_charger_resume(struct device *dev)
{
	struct bq257xx_chg *pdata = dev_get_drvdata(dev);

	if (pdata->chip->bq257xx_wdt_kick) {
		/* This also starts the watchdog again */
		bq257xx_restore(pdata);
		enable_delayed_work(&pdata->wdt_work);
		queue_delayed_work(system_highpri_wq, &pdata->wdt_work, 0);
	}

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(bq257xx_charger_pm_ops, bq257xx_charger_suspend,
				bq257xx_charger_resume);

static struct platform_driver bq257xx_chg_driver = {
	.driver = {
		.name = "bq257xx-charger",
		.pm = pm_sleep_ptr(&bq257xx_charger_pm_ops),
	},
	.probe = bq257xx_charger_probe,
	.shutdown = bq257xx_charger_shutdown,
};
module_platform_driver(bq257xx_chg_driver);

MODULE_DESCRIPTION("bq257xx charger driver");
MODULE_AUTHOR("Chris Morgan <macromorgan@hotmail.com>");
MODULE_LICENSE("GPL");
