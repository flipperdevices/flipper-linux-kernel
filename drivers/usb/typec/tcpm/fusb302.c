// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2016-2017 Google, Inc
 *
 * Fairchild FUSB302 Type-C Chip Driver
 */

#include <drm/bridge/aux-bridge.h>
#include <linux/crc32.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/errno.h>
#include <linux/extcon.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeirq.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/sched/clock.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/string_choices.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/usb/typec.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/pd.h>
#include <linux/workqueue.h>

#include "fusb302_reg.h"

/*
 * When the device is SNK, BC_LVL interrupt is used to monitor cc pins
 * for the current capability offered by the SRC. As FUSB302 chip fires
 * the BC_LVL interrupt on PD signalings, cc lvl should be handled after
 * a delay to avoid measuring on PD activities. The delay is slightly
 * longer than PD_T_PD_DEBPUNCE (10-20ms).
 */
#define T_BC_LVL_DEBOUNCE_DELAY_MS 30

/*
 * Compared against VBUS, MDAC code n is a threshold of (n + 1) * 420mV, so
 * code 0 tells whether VBUS is within vSafe0V (0-0.8V).
 */
#define FUSB302_MDAC_VSAFE0V		0
#define FUSB302_MDAC_VBUS_STEP_MV	420
#define FUSB302_MDAC_MAX		0x3f

/* A source has VBUS within 5% of the voltage it set (vSrcNew) */
#define FUSB302_VBUS_TOLERANCE_PCT	5

/* A source settles at a new voltage within tSrcSettle */
#define T_SRC_SETTLE_MS			275
#define T_SRC_SETTLE_POLL_MS		5

/*
 * VBUSOK only tells VBUS is below 4V, so poll it down to vSafe0V. Give up a
 * while after tSafe0V (650ms) rather than hold a source attach forever.
 */
#define T_VSAFE0V_POLL_MS		10
#define T_VSAFE0V_TIMEOUT_MS		1000

enum toggling_mode {
	TOGGLING_MODE_OFF,
	TOGGLING_MODE_DRP,
	TOGGLING_MODE_SNK,
	TOGGLING_MODE_SRC,
};

enum src_current_status {
	SRC_CURRENT_DEFAULT,
	SRC_CURRENT_MEDIUM,
	SRC_CURRENT_HIGH,
};

static const u8 ra_mda_value[] = {
	[SRC_CURRENT_DEFAULT] = 4,	/* 210mV */
	[SRC_CURRENT_MEDIUM] = 9,	/* 420mV */
	[SRC_CURRENT_HIGH] = 18,	/* 798mV */
};

static const u8 rd_mda_value[] = {
	[SRC_CURRENT_DEFAULT] = 38,	/* 1638mV */
	[SRC_CURRENT_MEDIUM] = 38,	/* 1638mV */
	[SRC_CURRENT_HIGH] = 61,	/* 2604mV */
};

#define LOG_BUFFER_ENTRIES	1024
#define LOG_BUFFER_ENTRY_SIZE	128

/* An SOP* token, the header, up to seven data objects and the CRC */
#define FUSB302_RX_MSG_MAX	(1 + 2 + PD_MAX_PAYLOAD * 4 + 4)
/* The size of the RX FIFO */
#define FUSB302_RX_FIFO_LEN	80

struct fusb302_chip {
	struct device *dev;
	struct i2c_client *i2c_client;
	struct tcpm_port *tcpm_port;
	struct tcpc_dev tcpc_dev;

	struct regulator *vbus;
	/* The VBUS supply can change its voltage */
	bool vbus_adjustable;
	/* The VBUS supply has a current limit, last set to vbus_ma */
	bool vbus_ilim;
	u32 vbus_ma;

	/*
	 * A mutex, as disabling an IRQ behind an I2C GPIO expander, which
	 * fusb302_irq_intn() does under it, may sleep
	 */
	struct mutex irq_lock;
	bool irq_suspended;
	/* The IRQ came before resume, which handles it and enables it again */
	bool irq_while_suspended;
	int irq;
	struct extcon_dev *extcon;

	struct workqueue_struct *wq;
	struct delayed_work bc_lvl_handler;
	struct delayed_work rx_recheck;
	struct delayed_work vsafe0v_work;
	unsigned long vsafe0v_deadline;
	/* Suspend or teardown: don't queue vsafe0v_work */
	bool vsafe0v_hold;
	/* Rechecks since the FIFO was last seen empty or they last gave up */
	unsigned int rx_rechecks;

	/* lock for sharing chip states */
	struct mutex lock;

	/* chip status */
	enum toggling_mode toggling_mode;
	enum src_current_status src_current_status;
	bool intr_togdone;
	bool intr_bc_lvl;
	bool intr_comp_chng;
	/* interrupt flags read from the chip, but not handled yet */
	u8 pending_interrupt;
	u8 pending_interrupta;
	u8 pending_interruptb;

	/* port status */
	bool vconn_on;
	bool vbus_on;
	bool charge_on;
	bool pd_rx_on;
	/* TCPM waits for the outcome of a transmission, started at tx_start */
	bool tx_pending;
	ktime_t tx_start;
	/* The driver sent a GoodCRC, for fusb302_pd_check_ack() */
	bool ack_check;
	/*
	 * Bytes read from the RX FIFO but not handled yet: the start of a
	 * message to read on, or bytes to find the next message in
	 */
	u8 rx_buf[FUSB302_RX_MSG_MAX];
	u8 rx_len;
	/* The driver sent a GoodCRC to the message starting rx_buf */
	bool rx_acked;
	/* ...or it had to, but didn't, so drop that message */
	bool rx_unacked;
	/*
	 * The next message may not be at the start of the buffer.
	 * Look for its start first before processing.
	 */
	bool rx_resync;
	/* Only look in rx_buf, as the FIFO has nothing more of what it holds */
	bool rx_buf_only;
	/* Drop the messages read: no GoodCRC went out for them */
	bool rx_discard;
	/*
	 * rx_buf holds a token and valid header byte[0], while the header
	 * byte[1] got read as 0, which might be bogus. See fusb302_pd_rx_keep()
	 */
	bool rx_h1_unsure;
	/* MessageID of the partner's last SOP message, -1 if none since reset */
	s8 rx_last_msgid;
	/*
	 * TX FIFO contains a pre-staged GoodCRC to the partner's next message,
	 * with predicted MessageID = staged_msgid. See fusb302_pd_stage_ack()
	 */
	bool staged;
	u8 staged_msgid;
	/* A GoodCRC the driver sent may still be going out on CC */
	bool ack_on_cc;
	bool vbus_present;
	bool vbus_vsafe0v;
	enum typec_cc_polarity cc_polarity;
	enum typec_cc_status cc1;
	enum typec_cc_status cc2;
	/* for a GoodCRC sent by the driver, as the chip does for its own */
	enum typec_role pwr_role;
	enum typec_data_role data_role;
	u32 snk_pdo[PDO_MAX_OBJECTS];

#ifdef CONFIG_DEBUG_FS
	struct dentry *dentry;
	/* lock for log buffer access */
	struct mutex logbuffer_lock;
	int logbuffer_head;
	int logbuffer_tail;
	u8 *logbuffer[LOG_BUFFER_ENTRIES];
#endif
};

/*
 * Logging
 */

#ifdef CONFIG_DEBUG_FS
static bool fusb302_log_full(struct fusb302_chip *chip)
{
	return chip->logbuffer_tail ==
		(chip->logbuffer_head + 1) % LOG_BUFFER_ENTRIES;
}

__printf(2, 0)
static void _fusb302_log(struct fusb302_chip *chip, const char *fmt,
			 va_list args)
{
	char tmpbuffer[LOG_BUFFER_ENTRY_SIZE];
	u64 ts_nsec = local_clock();
	unsigned long rem_nsec;

	if (!chip->logbuffer[chip->logbuffer_head]) {
		chip->logbuffer[chip->logbuffer_head] =
				kzalloc(LOG_BUFFER_ENTRY_SIZE, GFP_KERNEL);
		if (!chip->logbuffer[chip->logbuffer_head])
			return;
	}

	vsnprintf(tmpbuffer, sizeof(tmpbuffer), fmt, args);

	dev_dbg(chip->dev, "%s\n", tmpbuffer);

	mutex_lock(&chip->logbuffer_lock);

	if (fusb302_log_full(chip)) {
		chip->logbuffer_head = max(chip->logbuffer_head - 1, 0);
		strscpy(tmpbuffer, "overflow", sizeof(tmpbuffer));
	}

	if (chip->logbuffer_head < 0 ||
	    chip->logbuffer_head >= LOG_BUFFER_ENTRIES) {
		dev_warn(chip->dev,
			 "Bad log buffer index %d\n", chip->logbuffer_head);
		goto abort;
	}

	if (!chip->logbuffer[chip->logbuffer_head]) {
		dev_warn(chip->dev,
			 "Log buffer index %d is NULL\n", chip->logbuffer_head);
		goto abort;
	}

	rem_nsec = do_div(ts_nsec, 1000000000);
	scnprintf(chip->logbuffer[chip->logbuffer_head],
		  LOG_BUFFER_ENTRY_SIZE, "[%5lu.%06lu] %s",
		  (unsigned long)ts_nsec, rem_nsec / 1000,
		  tmpbuffer);
	chip->logbuffer_head = (chip->logbuffer_head + 1) % LOG_BUFFER_ENTRIES;

abort:
	mutex_unlock(&chip->logbuffer_lock);
}

__printf(2, 3)
static void fusb302_log(struct fusb302_chip *chip, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	_fusb302_log(chip, fmt, args);
	va_end(args);
}

static int fusb302_debug_show(struct seq_file *s, void *v)
{
	struct fusb302_chip *chip = s->private;
	int tail;

	mutex_lock(&chip->logbuffer_lock);
	tail = chip->logbuffer_tail;
	while (tail != chip->logbuffer_head) {
		seq_printf(s, "%s\n", chip->logbuffer[tail]);
		tail = (tail + 1) % LOG_BUFFER_ENTRIES;
	}
	if (!seq_has_overflowed(s))
		chip->logbuffer_tail = tail;
	mutex_unlock(&chip->logbuffer_lock);

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(fusb302_debug);

static void fusb302_debugfs_exit(void *data)
{
	struct fusb302_chip *chip = data;

	debugfs_remove(chip->dentry);
}

static int fusb302_debugfs_init(struct fusb302_chip *chip)
{
	char name[NAME_MAX];
	int ret;

	ret = devm_mutex_init(chip->dev, &chip->logbuffer_lock);
	if (ret < 0)
		return ret;

	snprintf(name, NAME_MAX, "fusb302-%s", dev_name(chip->dev));
	chip->dentry = debugfs_create_dir(name, usb_debug_root);
	debugfs_create_file("log", S_IFREG | 0444, chip->dentry, chip,
			    &fusb302_debug_fops);

	return devm_add_action_or_reset(chip->dev, fusb302_debugfs_exit, chip);
}

#else

static void fusb302_log(const struct fusb302_chip *chip,
			const char *fmt, ...) { }
static void fusb302_debugfs_init(const struct fusb302_chip *chip) { }

#endif

static int fusb302_i2c_write(struct fusb302_chip *chip,
			     u8 address, u8 data)
{
	int ret = 0;

	ret = i2c_smbus_write_byte_data(chip->i2c_client, address, data);
	if (ret < 0)
		fusb302_log(chip, "cannot write 0x%02x to 0x%02x, ret=%d",
			    data, address, ret);

	return ret;
}

static int fusb302_i2c_block_write(struct fusb302_chip *chip, u8 address,
				   u8 length, const u8 *data)
{
	int ret = 0;

	if (length <= 0)
		return ret;

	ret = i2c_smbus_write_i2c_block_data(chip->i2c_client, address,
					     length, data);
	if (ret < 0)
		fusb302_log(chip, "cannot block write 0x%02x, len=%d, ret=%d",
			    address, length, ret);

	return ret;
}

static int fusb302_i2c_read(struct fusb302_chip *chip,
			    u8 address, u8 *data)
{
	int ret = 0;

	ret = i2c_smbus_read_byte_data(chip->i2c_client, address);
	*data = (u8)ret;
	if (ret < 0)
		fusb302_log(chip, "cannot read %02x, ret=%d", address, ret);

	return ret;
}

static int fusb302_i2c_block_read(struct fusb302_chip *chip, u8 address,
				  u8 length, u8 *data)
{
	int ret = 0;

	if (length <= 0)
		return ret;

	ret = i2c_smbus_read_i2c_block_data(chip->i2c_client, address,
					    length, data);
	if (ret < 0) {
		fusb302_log(chip, "cannot block read 0x%02x, len=%d, ret=%d",
			    address, length, ret);
		goto done;
	}
	if (ret != length) {
		fusb302_log(chip, "only read %d/%d bytes from 0x%02x",
			    ret, length, address);
		ret = -EIO;
	}

done:
	return ret;
}

static int fusb302_i2c_mask_write(struct fusb302_chip *chip, u8 address,
				  u8 mask, u8 value)
{
	int ret = 0;
	u8 data;

	ret = fusb302_i2c_read(chip, address, &data);
	if (ret < 0)
		return ret;
	data &= ~mask;
	data |= value;
	ret = fusb302_i2c_write(chip, address, data);
	if (ret < 0)
		return ret;

	return ret;
}

static int fusb302_i2c_set_bits(struct fusb302_chip *chip, u8 address,
				u8 set_bits)
{
	return fusb302_i2c_mask_write(chip, address, 0x00, set_bits);
}

static int fusb302_i2c_clear_bits(struct fusb302_chip *chip, u8 address,
				  u8 clear_bits)
{
	return fusb302_i2c_mask_write(chip, address, clear_bits, 0x00);
}

static int fusb302_sw_reset(struct fusb302_chip *chip)
{
	int ret = 0;

	ret = fusb302_i2c_write(chip, FUSB_REG_RESET,
				FUSB_REG_RESET_SW_RESET);
	if (ret < 0)
		fusb302_log(chip, "cannot sw reset the chip, ret=%d", ret);
	else
		fusb302_log(chip, "sw reset");

	return ret;
}

static int fusb302_enable_tx_auto_retries(struct fusb302_chip *chip, u8 retry_count)
{
	int ret = 0;

	ret = fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL3, retry_count |
				   FUSB_REG_CONTROL3_AUTO_RETRY);

	return ret;
}

/*
 * initialize interrupt on the chip
 * - unmasked interrupt: VBUS_OK
 */
static int fusb302_init_interrupt(struct fusb302_chip *chip)
{
	int ret = 0;

	ret = fusb302_i2c_write(chip, FUSB_REG_MASK,
				0xFF & ~FUSB_REG_MASK_VBUSOK);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_write(chip, FUSB_REG_MASKA, 0xFF);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_write(chip, FUSB_REG_MASKB, 0xFF);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_clear_bits(chip, FUSB_REG_CONTROL0,
				     FUSB_REG_CONTROL0_INT_MASK);
	if (ret < 0)
		return ret;

	return ret;
}

static int fusb302_set_power_mode(struct fusb302_chip *chip, u8 power_mode)
{
	int ret = 0;

	ret = fusb302_i2c_write(chip, FUSB_REG_POWER, power_mode);

	return ret;
}

static int tcpm_init(struct tcpc_dev *dev)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;
	u8 data;

	ret = fusb302_sw_reset(chip);
	if (ret < 0)
		return ret;
	ret = fusb302_enable_tx_auto_retries(chip, FUSB_REG_CONTROL3_N_RETRIES_3);
	if (ret < 0)
		return ret;
	ret = fusb302_init_interrupt(chip);
	if (ret < 0)
		return ret;
	ret = fusb302_set_power_mode(chip, FUSB_REG_POWER_PWR_ALL);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &data);
	if (ret < 0)
		return ret;
	chip->vbus_present = !!(data & FUSB_REG_STATUS0_VBUSOK);
	/* Nothing polls VBUS until probe ends, assume it is discharged */
	chip->vbus_vsafe0v = !chip->vbus_present;
	ret = fusb302_i2c_read(chip, FUSB_REG_DEVICE_ID, &data);
	if (ret < 0)
		return ret;
	fusb302_log(chip, "fusb302 device ID: 0x%02x", data);

	return ret;
}

static int tcpm_get_vbus(struct tcpc_dev *dev)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;

	mutex_lock(&chip->lock);
	ret = chip->vbus_present ? 1 : 0;
	mutex_unlock(&chip->lock);

	return ret;
}

/*
 * Compare VBUS against an MDAC threshold. As a source, the port detects
 * detach on the same comparator, so hold chip->lock from switching it to VBUS
 * until it follows CC again, or the IRQ handler mistakes VBUS for an open CC.
 */
static int fusb302_vbus_above(struct fusb302_chip *chip, u8 mdac, bool *above)
{
	u8 switches0, measure, status0;
	int ret, err;

	/*
	 * Autonomous toggling drives the MEAS_CC bits itself, and a sink
	 * watches BC_LVL on them, which every switch to VBUS would trip
	 */
	if (chip->toggling_mode != TOGGLING_MODE_OFF || chip->intr_bc_lvl)
		return -EBUSY;

	ret = fusb302_i2c_read(chip, FUSB_REG_SWITCHES0, &switches0);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_read(chip, FUSB_REG_MEASURE, &measure);
	if (ret < 0)
		return ret;

	/* MEAS_VBUS needs both MEAS_CC bits clear */
	ret = fusb302_i2c_write(chip, FUSB_REG_SWITCHES0,
				switches0 & ~(FUSB_REG_SWITCHES0_MEAS_CC1 |
					      FUSB_REG_SWITCHES0_MEAS_CC2));
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_write(chip, FUSB_REG_MEASURE,
				FUSB_REG_MEASURE_VBUS | mdac);
	if (!ret) {
		usleep_range(50, 100);
		ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &status0);
	}

	err = fusb302_i2c_write(chip, FUSB_REG_MEASURE, measure);
	if (!err)
		err = fusb302_i2c_write(chip, FUSB_REG_SWITCHES0, switches0);
	usleep_range(50, 100);
	if (ret < 0)
		return ret;
	if (err < 0)
		return err;

	*above = !!(status0 & FUSB_REG_STATUS0_COMP);
	return 0;
}

static void fusb302_vsafe0v_work(struct work_struct *work)
{
	struct fusb302_chip *chip = container_of(work, struct fusb302_chip,
						 vsafe0v_work.work);
	bool above = true;
	int ret;

	guard(mutex)(&chip->lock);
	if (chip->vsafe0v_hold || chip->vbus_present || chip->vbus_vsafe0v)
		return;

	ret = fusb302_vbus_above(chip, FUSB302_MDAC_VSAFE0V, &above);
	/*
	 * Only a source turns VBUS on, after vSafe0V. A detached port toggles
	 * and a sink watches CC, and both stop toggling to become a source,
	 * so pick the poll up then (see fusb302_set_toggling()) and keep
	 * reporting VBUS above vSafe0V meanwhile.
	 */
	if (ret == -EBUSY)
		return;
	if (!ret && !above) {
		fusb302_log(chip, "vbus at vSafe0V");
	} else if (time_after(jiffies, chip->vsafe0v_deadline)) {
		/* TCPM only asks again on a VBUS change, which may never come */
		fusb302_log(chip, "vbus still above vSafe0V, ret=%d, giving up",
			    ret);
	} else {
		mod_delayed_work(chip->wq, &chip->vsafe0v_work,
				 msecs_to_jiffies(T_VSAFE0V_POLL_MS));
		return;
	}

	chip->vbus_vsafe0v = true;
	tcpm_vbus_change(chip->tcpm_port);
}

/* Called with chip->lock held */
static void fusb302_track_vsafe0v(struct fusb302_chip *chip)
{
	if (chip->vbus_present) {
		chip->vbus_vsafe0v = false;
		cancel_delayed_work(&chip->vsafe0v_work);
	} else if (!chip->vbus_vsafe0v && !chip->vsafe0v_hold) {
		chip->vsafe0v_deadline = jiffies +
					 msecs_to_jiffies(T_VSAFE0V_TIMEOUT_MS);
		mod_delayed_work(chip->wq, &chip->vsafe0v_work, 0);
	}
}

static bool tcpm_is_vbus_vsafe0v(struct tcpc_dev *dev)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	bool ret;

	mutex_lock(&chip->lock);
	ret = chip->vbus_vsafe0v;
	mutex_unlock(&chip->lock);

	return ret;
}

static int tcpm_get_current_limit(struct tcpc_dev *dev)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int current_limit = 0;
	unsigned long timeout;

	if (!chip->extcon)
		return 0;

	/*
	 * USB2 Charger detection may still be in progress when we get here,
	 * this can take upto 600ms, wait 800ms max.
	 */
	timeout = jiffies + msecs_to_jiffies(800);
	do {
		if (extcon_get_state(chip->extcon, EXTCON_CHG_USB_SDP) == 1)
			current_limit = 500;

		if (extcon_get_state(chip->extcon, EXTCON_CHG_USB_CDP) == 1 ||
		    extcon_get_state(chip->extcon, EXTCON_CHG_USB_ACA) == 1)
			current_limit = 1500;

		if (extcon_get_state(chip->extcon, EXTCON_CHG_USB_DCP) == 1)
			current_limit = 2000;

		msleep(50);
	} while (current_limit == 0 && time_before(jiffies, timeout));

	return current_limit;
}

static int fusb302_set_src_current(struct fusb302_chip *chip,
				   enum src_current_status status)
{
	int ret = 0;

	chip->src_current_status = status;
	switch (status) {
	case SRC_CURRENT_DEFAULT:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL0,
					     FUSB_REG_CONTROL0_HOST_CUR_MASK,
					     FUSB_REG_CONTROL0_HOST_CUR_DEF);
		break;
	case SRC_CURRENT_MEDIUM:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL0,
					     FUSB_REG_CONTROL0_HOST_CUR_MASK,
					     FUSB_REG_CONTROL0_HOST_CUR_MED);
		break;
	case SRC_CURRENT_HIGH:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL0,
					     FUSB_REG_CONTROL0_HOST_CUR_MASK,
					     FUSB_REG_CONTROL0_HOST_CUR_HIGH);
		break;
	default:
		break;
	}

	return ret;
}

static int fusb302_set_toggling(struct fusb302_chip *chip,
				enum toggling_mode mode)
{
	int ret = 0;

	/* first disable toggling */
	ret = fusb302_i2c_clear_bits(chip, FUSB_REG_CONTROL2,
				     FUSB_REG_CONTROL2_TOGGLE);
	if (ret < 0)
		return ret;
	/* mask interrupts for SRC or SNK */
	ret = fusb302_i2c_set_bits(chip, FUSB_REG_MASK,
				   FUSB_REG_MASK_BC_LVL |
				   FUSB_REG_MASK_COMP_CHNG);
	if (ret < 0)
		return ret;
	chip->intr_bc_lvl = false;
	chip->intr_comp_chng = false;
	/* configure toggling mode: none/snk/src/drp */
	switch (mode) {
	case TOGGLING_MODE_OFF:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL2,
					     FUSB_REG_CONTROL2_MODE_MASK,
					     FUSB_REG_CONTROL2_MODE_NONE);
		if (ret < 0)
			return ret;
		break;
	case TOGGLING_MODE_SNK:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL2,
					     FUSB_REG_CONTROL2_MODE_MASK,
					     FUSB_REG_CONTROL2_MODE_UFP);
		if (ret < 0)
			return ret;
		break;
	case TOGGLING_MODE_SRC:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL2,
					     FUSB_REG_CONTROL2_MODE_MASK,
					     FUSB_REG_CONTROL2_MODE_DFP);
		if (ret < 0)
			return ret;
		break;
	case TOGGLING_MODE_DRP:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_CONTROL2,
					     FUSB_REG_CONTROL2_MODE_MASK,
					     FUSB_REG_CONTROL2_MODE_DRP);
		if (ret < 0)
			return ret;
		break;
	default:
		break;
	}

	if (mode == TOGGLING_MODE_OFF) {
		/* mask TOGDONE interrupt */
		ret = fusb302_i2c_set_bits(chip, FUSB_REG_MASKA,
					   FUSB_REG_MASKA_TOGDONE);
		if (ret < 0)
			return ret;
		chip->intr_togdone = false;
	} else {
		/* Datasheet says vconn MUST be off when toggling */
		WARN(chip->vconn_on, "Vconn is on during toggle start");
		/* unmask TOGDONE interrupt */
		ret = fusb302_i2c_clear_bits(chip, FUSB_REG_MASKA,
					     FUSB_REG_MASKA_TOGDONE);
		if (ret < 0)
			return ret;
		chip->intr_togdone = true;
		/* start toggling */
		ret = fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL2,
					   FUSB_REG_CONTROL2_TOGGLE);
		if (ret < 0)
			return ret;
		/* during toggling, consider cc as Open */
		chip->cc1 = TYPEC_CC_OPEN;
		chip->cc2 = TYPEC_CC_OPEN;
	}
	chip->toggling_mode = mode;

	/* VBUS can be measured again, so see whether it got to vSafe0V */
	if (mode == TOGGLING_MODE_OFF)
		fusb302_track_vsafe0v(chip);

	return ret;
}

static const char * const typec_cc_status_name[] = {
	[TYPEC_CC_OPEN]		= "Open",
	[TYPEC_CC_RA]		= "Ra",
	[TYPEC_CC_RD]		= "Rd",
	[TYPEC_CC_RP_DEF]	= "Rp-def",
	[TYPEC_CC_RP_1_5]	= "Rp-1.5",
	[TYPEC_CC_RP_3_0]	= "Rp-3.0",
};

static const enum src_current_status cc_src_current[] = {
	[TYPEC_CC_OPEN]		= SRC_CURRENT_DEFAULT,
	[TYPEC_CC_RA]		= SRC_CURRENT_DEFAULT,
	[TYPEC_CC_RD]		= SRC_CURRENT_DEFAULT,
	[TYPEC_CC_RP_DEF]	= SRC_CURRENT_DEFAULT,
	[TYPEC_CC_RP_1_5]	= SRC_CURRENT_MEDIUM,
	[TYPEC_CC_RP_3_0]	= SRC_CURRENT_HIGH,
};

static int tcpm_set_cc(struct tcpc_dev *dev, enum typec_cc_status cc)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	u8 switches0_mask = FUSB_REG_SWITCHES0_CC1_PU_EN |
			    FUSB_REG_SWITCHES0_CC2_PU_EN |
			    FUSB_REG_SWITCHES0_CC1_PD_EN |
			    FUSB_REG_SWITCHES0_CC2_PD_EN;
	u8 rd_mda, switches0_data = 0x00;
	int ret = 0;

	mutex_lock(&chip->lock);
	switch (cc) {
	case TYPEC_CC_OPEN:
		break;
	case TYPEC_CC_RD:
		switches0_data |= FUSB_REG_SWITCHES0_CC1_PD_EN |
				  FUSB_REG_SWITCHES0_CC2_PD_EN;
		break;
	case TYPEC_CC_RP_DEF:
	case TYPEC_CC_RP_1_5:
	case TYPEC_CC_RP_3_0:
		switches0_data |= (chip->cc_polarity == TYPEC_POLARITY_CC1) ?
				  FUSB_REG_SWITCHES0_CC1_PU_EN :
				  FUSB_REG_SWITCHES0_CC2_PU_EN;
		break;
	default:
		fusb302_log(chip, "unsupported cc value %s",
			    typec_cc_status_name[cc]);
		ret = -EINVAL;
		goto done;
	}

	fusb302_log(chip, "cc := %s", typec_cc_status_name[cc]);

	ret = fusb302_set_toggling(chip, TOGGLING_MODE_OFF);
	if (ret < 0) {
		fusb302_log(chip, "cannot set toggling mode, ret=%d", ret);
		goto done;
	}

	ret = fusb302_i2c_mask_write(chip, FUSB_REG_SWITCHES0,
				     switches0_mask, switches0_data);
	if (ret < 0) {
		fusb302_log(chip, "cannot set pull-up/-down, ret = %d", ret);
		goto done;
	}
	/* reset the cc status */
	chip->cc1 = TYPEC_CC_OPEN;
	chip->cc2 = TYPEC_CC_OPEN;

	/* adjust current for SRC */
	ret = fusb302_set_src_current(chip, cc_src_current[cc]);
	if (ret < 0) {
		fusb302_log(chip, "cannot set src current %s, ret=%d",
			    typec_cc_status_name[cc], ret);
		goto done;
	}

	/* enable/disable interrupts, BC_LVL for SNK and COMP_CHNG for SRC */
	switch (cc) {
	case TYPEC_CC_RP_DEF:
	case TYPEC_CC_RP_1_5:
	case TYPEC_CC_RP_3_0:
		rd_mda = rd_mda_value[cc_src_current[cc]];
		ret = fusb302_i2c_write(chip, FUSB_REG_MEASURE, rd_mda);
		if (ret < 0) {
			fusb302_log(chip,
				    "cannot set SRC measure value, ret=%d",
				    ret);
			goto done;
		}
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_MASK,
					     FUSB_REG_MASK_BC_LVL |
					     FUSB_REG_MASK_COMP_CHNG,
					     FUSB_REG_MASK_BC_LVL);
		if (ret < 0) {
			fusb302_log(chip, "cannot set SRC interrupt, ret=%d",
				    ret);
			goto done;
		}
		chip->intr_comp_chng = true;
		chip->intr_bc_lvl = false;
		break;
	case TYPEC_CC_RD:
		ret = fusb302_i2c_mask_write(chip, FUSB_REG_MASK,
					     FUSB_REG_MASK_BC_LVL |
					     FUSB_REG_MASK_COMP_CHNG,
					     FUSB_REG_MASK_COMP_CHNG);
		if (ret < 0) {
			fusb302_log(chip, "cannot set SRC interrupt, ret=%d",
				    ret);
			goto done;
		}
		chip->intr_bc_lvl = true;
		chip->intr_comp_chng = false;
		break;
	default:
		break;
	}
done:
	mutex_unlock(&chip->lock);

	return ret;
}

static int tcpm_get_cc(struct tcpc_dev *dev, enum typec_cc_status *cc1,
		       enum typec_cc_status *cc2)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);

	mutex_lock(&chip->lock);
	*cc1 = chip->cc1;
	*cc2 = chip->cc2;
	fusb302_log(chip, "cc1=%s, cc2=%s", typec_cc_status_name[*cc1],
		    typec_cc_status_name[*cc2]);
	mutex_unlock(&chip->lock);

	return 0;
}

static int tcpm_set_polarity(struct tcpc_dev *dev,
			     enum typec_cc_polarity polarity)
{
	return 0;
}

/*
 * Without VCONN from us, SOP' traffic is between the partner and the cable
 * plug, and our GoodCRC would collide with theirs. So stop receiving SOP'
 * before VCONN or PD reception goes off, and start only once both are on.
 * Neither is worth failing the VCONN or PD reception switch over.
 */
static void fusb302_pd_set_sop_prime(struct fusb302_chip *chip, bool on)
{
	int ret;

	if (on)
		ret = fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL1,
					   FUSB_REG_CONTROL1_ENSOP1);
	else
		ret = fusb302_i2c_clear_bits(chip, FUSB_REG_CONTROL1,
					     FUSB_REG_CONTROL1_ENSOP1);
	if (ret < 0)
		fusb302_log(chip, "cannot turn SOP' rx %s, ret=%d",
			    str_on_off(on), ret);
}

static int tcpm_set_vconn(struct tcpc_dev *dev, bool on)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;
	u8 switches0_data = 0x00;
	u8 switches0_mask = FUSB_REG_SWITCHES0_VCONN_CC1 |
			    FUSB_REG_SWITCHES0_VCONN_CC2;

	mutex_lock(&chip->lock);
	if (chip->vconn_on == on) {
		fusb302_log(chip, "vconn is already %s", str_on_off(on));
		goto done;
	}
	if (on) {
		switches0_data = (chip->cc_polarity == TYPEC_POLARITY_CC1) ?
				 FUSB_REG_SWITCHES0_VCONN_CC2 :
				 FUSB_REG_SWITCHES0_VCONN_CC1;
	} else {
		fusb302_pd_set_sop_prime(chip, false);
	}
	ret = fusb302_i2c_mask_write(chip, FUSB_REG_SWITCHES0,
				     switches0_mask, switches0_data);
	if (ret < 0)
		goto done;
	chip->vconn_on = on;
	fusb302_log(chip, "vconn := %s", str_on_off(on));

	if (on && chip->pd_rx_on)
		fusb302_pd_set_sop_prime(chip, true);
done:
	mutex_unlock(&chip->lock);

	return ret;
}

static int tcpm_set_vbus(struct tcpc_dev *dev, bool on, bool charge)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;

	mutex_lock(&chip->lock);
	if (chip->vbus_on == on) {
		fusb302_log(chip, "vbus is already %s", str_on_off(on));
	} else {
		if (on)
			ret = regulator_enable(chip->vbus);
		else
			ret = regulator_disable(chip->vbus);
		if (ret < 0) {
			fusb302_log(chip, "cannot %s vbus regulator, ret=%d",
				    str_enable_disable(on), ret);
			goto done;
		}
		chip->vbus_on = on;
		fusb302_log(chip, "vbus := %s", str_on_off(on));
	}
	if (chip->charge_on == charge)
		fusb302_log(chip, "charge is already %s", str_on_off(charge));
	else
		chip->charge_on = charge;

done:
	mutex_unlock(&chip->lock);

	return ret;
}

/* Called with chip->lock held */
static int fusb302_set_vbus_current(struct fusb302_chip *chip, u32 ma)
{
	int ret;

	if (!chip->vbus_ilim || ma == chip->vbus_ma)
		return 0;

	/* Leave the limiter room above the current to supply for its tolerance */
	ret = regulator_set_current_limit(chip->vbus, ma * 1000,
					  (ma + max(ma / 10, 100)) * 1000);
	if (ret < 0) {
		fusb302_log(chip, "cannot set vbus current %u mA, ret=%d",
			    ma, ret);
		return ret;
	}
	chip->vbus_ma = ma;

	return 0;
}

/* Highest MDAC threshold for VBUS at or below mv */
static u8 fusb302_vbus_mdac_floor(u32 mv)
{
	return clamp_t(u32, mv / FUSB302_MDAC_VBUS_STEP_MV, 1,
		       FUSB302_MDAC_MAX + 1) - 1;
}

/* Lowest MDAC threshold for VBUS at or above mv */
static u8 fusb302_vbus_mdac_ceil(u32 mv)
{
	return clamp_t(u32, DIV_ROUND_UP(mv, FUSB302_MDAC_VBUS_STEP_MV), 1,
		       FUSB302_MDAC_MAX + 1) - 1;
}

/*
 * Wait for VBUS to come within tolerance of a new voltage from the side it
 * moves away from. At 420mV per MDAC step the check is coarse, but it still
 * catches a supply that does not move, or a step-down without a load that
 * stays high.
 */
static int fusb302_wait_vbus(struct fusb302_chip *chip, u32 old_mv, u32 new_mv)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(T_SRC_SETTLE_MS);
	bool rising = new_mv > old_mv;
	ktime_t start = ktime_get();
	bool above;
	u8 mdac;
	int ret;

	if (rising)
		mdac = fusb302_vbus_mdac_floor(new_mv *
					       (100 - FUSB302_VBUS_TOLERANCE_PCT) / 100);
	else
		mdac = fusb302_vbus_mdac_ceil(new_mv *
					      (100 + FUSB302_VBUS_TOLERANCE_PCT) / 100);

	for (;;) {
		mutex_lock(&chip->lock);
		ret = fusb302_vbus_above(chip, mdac, &above);
		mutex_unlock(&chip->lock);
		if (ret < 0)
			return ret;
		if (above == rising)
			break;
		if (time_after(jiffies, timeout)) {
			fusb302_log(chip, "vbus did not settle at %u mV", new_mv);
			return -ETIMEDOUT;
		}
		usleep_range(T_SRC_SETTLE_POLL_MS * 1000,
			     (T_SRC_SETTLE_POLL_MS + 1) * 1000);
	}

	fusb302_log(chip, "vbus settled at %u mV in %lld ms", new_mv,
		    ktime_ms_delta(ktime_get(), start));

	return 0;
}

static int tcpm_set_vbus_output(struct tcpc_dev *dev, u32 min_mv, u32 max_mv,
				u32 max_ma)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int old_uv, new_uv, ret;
	bool vbus_on;

	mutex_lock(&chip->lock);
	vbus_on = chip->vbus_on;

	/*
	 * A fixed supply, or the dummy one, is assumed to be at vSafe5V
	 * of what it reports, as before the port could set the voltage
	 */
	if (!chip->vbus_adjustable) {
		if (min_mv > VSAFE5V || max_mv < VSAFE5V) {
			ret = -EOPNOTSUPP;
			goto unlock;
		}
		ret = fusb302_set_vbus_current(chip, max_ma);
		goto unlock;
	}

	old_uv = regulator_get_voltage(chip->vbus);
	if (old_uv < 0) {
		ret = old_uv;
		fusb302_log(chip, "cannot get vbus voltage, ret=%d", ret);
		goto unlock;
	}

	/*
	 * Lower the current before the voltage changes and raise it after, so
	 * neither voltage gets the larger of the two limits.
	 */
	if (max_ma < chip->vbus_ma) {
		ret = fusb302_set_vbus_current(chip, max_ma);
		if (ret < 0)
			goto unlock;
	}

	ret = regulator_set_voltage(chip->vbus, min_mv * 1000, max_mv * 1000);
	if (ret < 0) {
		fusb302_log(chip, "cannot set vbus %u-%u mV, ret=%d",
			    min_mv, max_mv, ret);
		goto unlock;
	}

	ret = fusb302_set_vbus_current(chip, max_ma);
	if (ret < 0)
		goto unlock;

	new_uv = regulator_get_voltage(chip->vbus);
	fusb302_log(chip, "vbus output := %d mV, %u mA", new_uv / 1000, max_ma);
	mutex_unlock(&chip->lock);

	if (!vbus_on || new_uv < 0 || new_uv == old_uv)
		return 0;

	return fusb302_wait_vbus(chip, old_uv / 1000, new_uv / 1000);

unlock:
	mutex_unlock(&chip->lock);

	return ret;
}

static int fusb302_pd_tx_flush(struct fusb302_chip *chip)
{
	return fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL0,
				    FUSB_REG_CONTROL0_TX_FLUSH);
}

/*
 * For staged_msgid: the TX FIFO may hold some of a GoodCRC, or one gone stale,
 * which is never to be sent, only flushed
 */
#define FUSB302_STAGED_STALE	0xff

/*
 * Unstage a previously staged GoodCRC from the TX FIFO, as our circumstances
 * have changed and we no longer want to send it. Should the flush fail, it is
 * still there, to be flushed before anything else goes into the TX FIFO, but
 * never sent.
 */
static int fusb302_pd_unstage_ack(struct fusb302_chip *chip)
{
	int ret;

	if (!chip->staged)
		return 0;
	ret = fusb302_pd_tx_flush(chip);
	if (ret < 0) {
		chip->staged_msgid = FUSB302_STAGED_STALE;
		fusb302_log(chip, "cannot flush staged GoodCRC, ret=%d", ret);
		return ret;
	}
	chip->staged = false;

	return 0;
}

static int fusb302_pd_rx_flush(struct fusb302_chip *chip)
{
	return fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL1,
				    FUSB_REG_CONTROL1_RX_FLUSH);
}

/*
 * Forget whatever was read from the RX FIFO but not handled yet. After a flush
 * or a reset, the FIFO may go on with the rest of a packet cut short, so look
 * for the next message then, rather than read on from the first byte.
 */
static void fusb302_pd_rx_reset(struct fusb302_chip *chip, bool cut_short)
{
	chip->rx_len = 0;
	chip->rx_resync = cut_short;
	chip->rx_acked = false;
	chip->rx_unacked = false;
	chip->rx_h1_unsure = false;
}

static int fusb302_pd_set_auto_goodcrc(struct fusb302_chip *chip, bool on)
{
	if (on)
		return fusb302_i2c_set_bits(chip, FUSB_REG_SWITCHES1,
					    FUSB_REG_SWITCHES1_AUTO_GCRC);
	return fusb302_i2c_clear_bits(chip, FUSB_REG_SWITCHES1,
					    FUSB_REG_SWITCHES1_AUTO_GCRC);
}

static int fusb302_pd_set_interrupts(struct fusb302_chip *chip, bool on)
{
	int ret = 0;
	/* See fusb302_pd_rx_ack() for CRC_CHK */
	u8 mask_interrupts = FUSB_REG_MASK_COLLISION | FUSB_REG_MASK_CRC_CHK;
	u8 maska_interrupts = FUSB_REG_MASKA_RETRYFAIL |
			      FUSB_REG_MASKA_HARDSENT |
			      FUSB_REG_MASKA_TX_SUCCESS |
			      FUSB_REG_MASKA_HARDRESET;
	u8 maskb_interrupts = FUSB_REG_MASKB_GCRCSENT;

	ret = on ?
		fusb302_i2c_clear_bits(chip, FUSB_REG_MASK, mask_interrupts) :
		fusb302_i2c_set_bits(chip, FUSB_REG_MASK, mask_interrupts);
	if (ret < 0)
		return ret;
	ret = on ?
		fusb302_i2c_clear_bits(chip, FUSB_REG_MASKA, maska_interrupts) :
		fusb302_i2c_set_bits(chip, FUSB_REG_MASKA, maska_interrupts);
	if (ret < 0)
		return ret;
	ret = on ?
		fusb302_i2c_clear_bits(chip, FUSB_REG_MASKB, maskb_interrupts) :
		fusb302_i2c_set_bits(chip, FUSB_REG_MASKB, maskb_interrupts);
	return ret;
}

/*
 * See whether a GoodCRC the driver sent collided before releasing chip->lock:
 * by the next interrupt, TCPM may have started a transmission, and the
 * COLLISION would then be reported against it. The chip sets COLLISION when
 * TXON finds CC busy, so it is there to see by now. Reading the register
 * clears its other bits too: keep those fusb302_irq_handle() acts on pending
 * for it, but not ACTIVITY, which the GoodCRC itself sets, nor the others the
 * chip sets with their interrupts masked.
 */
static int fusb302_pd_check_ack(struct fusb302_chip *chip)
{
	u8 handled = FUSB_REG_INTERRUPT_VBUSOK | FUSB_REG_INTERRUPT_CRC_CHK;
	u8 interrupt;
	int ret;

	/* Left set on an error, for fusb302_irq_handle() to tell COLLISION */
	ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPT, &interrupt);
	if (ret < 0)
		return ret;
	chip->ack_check = false;
	if (interrupt & FUSB_REG_INTERRUPT_COLLISION)
		fusb302_log(chip, "GoodCRC sent by the driver collided");
	if (chip->intr_bc_lvl)
		handled |= FUSB_REG_INTERRUPT_BC_LVL;
	if (chip->intr_comp_chng)
		handled |= FUSB_REG_INTERRUPT_COMP_CHNG;
	chip->pending_interrupt |= interrupt & handled;

	return 0;
}

/*
 * As fusb302_pd_check_ack(), outside the IRQ handler. Reading INTERRUPT clears
 * the flags that raise the IRQ, so have the RX FIFO recheck hand what it read
 * to fusb302_irq_handle(): waking the IRQ thread would do nothing for an IRQ
 * nested in that of an I2C GPIO expander.
 */
static void fusb302_pd_check_ack_async(struct fusb302_chip *chip)
{
	if (!chip->ack_check || fusb302_pd_check_ack(chip) < 0)
		return;
	if (chip->pending_interrupt)
		mod_delayed_work(chip->wq, &chip->rx_recheck, 0);
}

static int fusb302_pd_rx_start(struct fusb302_chip *chip);

static int tcpm_set_pd_rx(struct tcpc_dev *dev, bool on)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;

	mutex_lock(&chip->lock);
	if (chip->pd_rx_on == on) {
		fusb302_log(chip, "pd is already %s", str_on_off(on));
		goto done;
	}

	if (!on) {
		fusb302_pd_set_sop_prime(chip, false);
		/* What this cuts short is read out and dropped on the way on */
		ret = fusb302_pd_rx_flush(chip);
		if (ret < 0) {
			fusb302_log(chip, "cannot flush pd rx buffer, ret=%d",
				    ret);
			goto done;
		}
		fusb302_pd_rx_reset(chip, true);
	}
	ret = fusb302_pd_tx_flush(chip);
	if (ret < 0) {
		fusb302_log(chip, "cannot flush pd tx buffer, ret=%d", ret);
		goto done;
	}
	/* Nothing flushed reports its outcome */
	chip->tx_pending = false;
	chip->staged = false;
	chip->ack_on_cc = false;
	chip->rx_last_msgid = -1;
	ret = on ? fusb302_pd_rx_start(chip) :
		   fusb302_pd_set_auto_goodcrc(chip, false);
	if (ret < 0) {
		fusb302_log(chip, "cannot turn pd rx %s, ret=%d",
			    str_on_off(on), ret);
		goto done;
	}
	ret = fusb302_pd_set_interrupts(chip, on);
	if (ret < 0) {
		fusb302_log(chip, "cannot turn %s pd interrupts, ret=%d",
			    str_on_off(on), ret);
		goto done;
	}

	chip->pd_rx_on = on;
	fusb302_log(chip, "pd := %s", str_on_off(on));

	if (on && chip->vconn_on)
		fusb302_pd_set_sop_prime(chip, true);
	/* Have the GoodCRC to the first message staged */
	if (on)
		mod_delayed_work(chip->wq, &chip->rx_recheck, 0);
done:
	mutex_unlock(&chip->lock);

	return ret;
}

static const char * const typec_role_name[] = {
	[TYPEC_SINK]		= "Sink",
	[TYPEC_SOURCE]		= "Source",
};

static const char * const typec_data_role_name[] = {
	[TYPEC_DEVICE]		= "Device",
	[TYPEC_HOST]		= "Host",
};

static int tcpm_set_roles(struct tcpc_dev *dev, bool attached,
			  enum typec_role pwr, enum typec_data_role data)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;
	u8 switches1_mask = FUSB_REG_SWITCHES1_POWERROLE |
			    FUSB_REG_SWITCHES1_DATAROLE;
	u8 switches1_data = 0x00;

	mutex_lock(&chip->lock);
	if (pwr == TYPEC_SOURCE)
		switches1_data |= FUSB_REG_SWITCHES1_POWERROLE;
	if (data == TYPEC_HOST)
		switches1_data |= FUSB_REG_SWITCHES1_DATAROLE;
	ret = fusb302_i2c_mask_write(chip, FUSB_REG_SWITCHES1,
				     switches1_mask, switches1_data);
	if (ret < 0) {
		fusb302_log(chip, "unable to set pd header %s, %s, ret=%d",
			    typec_role_name[pwr], typec_data_role_name[data],
			    ret);
		goto done;
	}
	chip->pwr_role = pwr;
	chip->data_role = data;
	/*
	 * A GoodCRC staged before carries the old roles: never send it, but
	 * have one with the new roles staged
	 */
	fusb302_pd_unstage_ack(chip);
	if (chip->pd_rx_on)
		mod_delayed_work(chip->wq, &chip->rx_recheck, 0);
	fusb302_log(chip, "pd header := %s, %s", typec_role_name[pwr],
		    typec_data_role_name[data]);
done:
	mutex_unlock(&chip->lock);

	return ret;
}

static int tcpm_start_toggling(struct tcpc_dev *dev,
			       enum typec_port_type port_type,
			       enum typec_cc_status cc)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	enum toggling_mode mode = TOGGLING_MODE_OFF;
	int ret = 0;

	switch (port_type) {
	case TYPEC_PORT_SRC:
		mode = TOGGLING_MODE_SRC;
		break;
	case TYPEC_PORT_SNK:
		mode = TOGGLING_MODE_SNK;
		break;
	case TYPEC_PORT_DRP:
		mode = TOGGLING_MODE_DRP;
		break;
	}

	mutex_lock(&chip->lock);
	ret = fusb302_set_src_current(chip, cc_src_current[cc]);
	if (ret < 0) {
		fusb302_log(chip, "unable to set src current %s, ret=%d",
			    typec_cc_status_name[cc], ret);
		goto done;
	}
	ret = fusb302_set_toggling(chip, mode);
	if (ret < 0) {
		fusb302_log(chip,
			    "unable to start drp toggling, ret=%d", ret);
		goto done;
	}
	fusb302_log(chip, "start drp toggling");
done:
	mutex_unlock(&chip->lock);

	return ret;
}

/* K-codes of the ordered set that starts each kind of packet */
static const u8 fusb302_sop_tokens[][4] = {
	[TCPC_TX_SOP] = {
		FUSB302_TKN_SYNC1, FUSB302_TKN_SYNC1,
		FUSB302_TKN_SYNC1, FUSB302_TKN_SYNC2,
	},
	[TCPC_TX_SOP_PRIME] = {
		FUSB302_TKN_SYNC1, FUSB302_TKN_SYNC1,
		FUSB302_TKN_SYNC3, FUSB302_TKN_SYNC3,
	},
};

/*
 * Fill buf with the TX FIFO bytes for msg, all but the TXON that sends them,
 * and return how many
 */
static int fusb302_pd_pack_message(struct fusb302_chip *chip,
				   enum tcpm_transmit_type type,
				   const struct pd_message *msg, u8 *buf)
{
	u8 pos = 0;
	int len;

	memcpy(&buf[pos], fusb302_sop_tokens[type],
	       sizeof(fusb302_sop_tokens[type]));
	pos += sizeof(fusb302_sop_tokens[type]);

	len = pd_header_cnt_le(msg->header) * 4;
	/* plug 2 for header */
	len += 2;
	if (len > 0x1F) {
		fusb302_log(chip,
			    "PD message too long %d (incl. header)", len);
		return -EINVAL;
	}
	/* packsym tells the FUSB302 chip that the next X bytes are payload */
	buf[pos++] = FUSB302_TKN_PACKSYM | (len & 0x1F);
	memcpy(&buf[pos], &msg->header, sizeof(msg->header));
	pos += sizeof(msg->header);

	len -= 2;
	memcpy(&buf[pos], msg->payload, len);
	pos += len;

	/* CRC */
	buf[pos++] = FUSB302_TKN_JAMCRC;
	/* EOP */
	buf[pos++] = FUSB302_TKN_EOP;
	/* turn tx off after sending message */
	buf[pos++] = FUSB302_TKN_TXOFF;

	return pos;
}

static int fusb302_pd_send_message(struct fusb302_chip *chip,
				   enum tcpm_transmit_type type,
				   const struct pd_message *msg)
{
	int ret = 0;
	u8 buf[40];
	int pos;
	u8 i;

	pos = fusb302_pd_pack_message(chip, type, msg, buf);
	if (pos < 0)
		return pos;
	/* start transmission */
	buf[pos++] = FUSB302_TKN_TXON;

	/*
	 * An SMBus block write carries at most I2C_SMBUS_BLOCK_MAX bytes, and
	 * a message with more than five data objects needs more. The FIFO
	 * register queues every byte written to it except TXON, which starts
	 * the transmitter instead. TXON comes last, so the message can go out
	 * in several writes.
	 */
	for (i = 0; i < pos; i += I2C_SMBUS_BLOCK_MAX) {
		ret = fusb302_i2c_block_write(chip, FUSB_REG_FIFOS,
					      min_t(u8, pos - i, I2C_SMBUS_BLOCK_MAX),
					      &buf[i]);
		if (ret < 0) {
			/* don't leave a partial message ahead of the next one */
			fusb302_pd_tx_flush(chip);
			return ret;
		}
	}
	fusb302_log(chip, "sending PD message header: %x", msg->header);
	fusb302_log(chip, "sending PD message len: %d",
		    pd_header_cnt_le(msg->header) * 4);

	return ret;
}

static int fusb302_pd_send_hardreset(struct fusb302_chip *chip)
{
	return fusb302_i2c_set_bits(chip, FUSB_REG_CONTROL3,
				    FUSB_REG_CONTROL3_SEND_HARDRESET);
}

static const char * const transmit_type_name[] = {
	[TCPC_TX_SOP]			= "SOP",
	[TCPC_TX_SOP_PRIME]		= "SOP'",
	[TCPC_TX_SOP_PRIME_PRIME]	= "SOP''",
	[TCPC_TX_SOP_DEBUG_PRIME]	= "DEBUG'",
	[TCPC_TX_SOP_DEBUG_PRIME_PRIME]	= "DEBUG''",
	[TCPC_TX_HARD_RESET]		= "HARD_RESET",
	[TCPC_TX_CABLE_RESET]		= "CABLE_RESET",
	[TCPC_TX_BIST_MODE_2]		= "BIST_MODE_2",
};

static int tcpm_pd_transmit(struct tcpc_dev *dev, enum tcpm_transmit_type type,
			    const struct pd_message *msg, unsigned int negotiated_rev)
{
	struct fusb302_chip *chip = container_of(dev, struct fusb302_chip,
						 tcpc_dev);
	int ret = 0;

	mutex_lock(&chip->lock);
	/*
	 * See whether a GoodCRC from the driver collided before this goes out:
	 * a COLLISION from now on is this transmission's, even should the
	 * check fail
	 */
	fusb302_pd_check_ack_async(chip);
	chip->ack_check = false;
	/* Didn't need that GoodCRC we pre-staged in the FIFO - get rid of it */
	ret = fusb302_pd_unstage_ack(chip);
	if (ret < 0)
		goto done;
	switch (type) {
	case TCPC_TX_SOP:
	case TCPC_TX_SOP_PRIME:
		/* nRetryCount 3 in P2.0 spec, whereas 2 in PD3.0 spec */
		ret = fusb302_enable_tx_auto_retries(chip, negotiated_rev > PD_REV20 ?
						     FUSB_REG_CONTROL3_N_RETRIES_2 :
						     FUSB_REG_CONTROL3_N_RETRIES_3);
		if (ret < 0)
			fusb302_log(chip, "Cannot update retry count ret=%d", ret);

		ret = fusb302_pd_send_message(chip, type, msg);
		if (ret < 0)
			fusb302_log(chip,
				    "cannot send PD message, ret=%d", ret);
		break;
	case TCPC_TX_HARD_RESET:
		ret = fusb302_pd_send_hardreset(chip);
		if (ret < 0)
			fusb302_log(chip,
				    "cannot send hardreset, ret=%d", ret);
		break;
	default:
		fusb302_log(chip, "type %s not supported",
			    transmit_type_name[type]);
		ret = -EINVAL;
	}
	if (ret >= 0) {
		chip->tx_pending = true;
		chip->tx_start = ktime_get();
	}
done:
	mutex_unlock(&chip->lock);

	return ret;
}

static enum typec_cc_status fusb302_bc_lvl_to_cc(u8 bc_lvl)
{
	if (bc_lvl == FUSB_REG_STATUS0_BC_LVL_1230_MAX)
		return TYPEC_CC_RP_3_0;
	if (bc_lvl == FUSB_REG_STATUS0_BC_LVL_600_1230)
		return TYPEC_CC_RP_1_5;
	if (bc_lvl == FUSB_REG_STATUS0_BC_LVL_200_600)
		return TYPEC_CC_RP_DEF;
	return TYPEC_CC_OPEN;
}

static void fusb302_bc_lvl_handler_work(struct work_struct *work)
{
	struct fusb302_chip *chip = container_of(work, struct fusb302_chip,
						 bc_lvl_handler.work);
	int ret = 0;
	u8 status0;
	u8 bc_lvl;
	enum typec_cc_status cc_status;

	mutex_lock(&chip->lock);
	if (!chip->intr_bc_lvl) {
		fusb302_log(chip, "BC_LVL interrupt is turned off, abort");
		goto done;
	}
	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &status0);
	if (ret < 0)
		goto done;
	fusb302_log(chip, "BC_LVL handler, status0=0x%02x", status0);
	if (status0 & FUSB_REG_STATUS0_ACTIVITY) {
		fusb302_log(chip, "CC activities detected, delay handling");
		mod_delayed_work(chip->wq, &chip->bc_lvl_handler,
				 msecs_to_jiffies(T_BC_LVL_DEBOUNCE_DELAY_MS));
		goto done;
	}
	bc_lvl = status0 & FUSB_REG_STATUS0_BC_LVL_MASK;
	cc_status = fusb302_bc_lvl_to_cc(bc_lvl);
	if (chip->cc_polarity == TYPEC_POLARITY_CC1) {
		if (chip->cc1 != cc_status) {
			fusb302_log(chip, "cc1: %s -> %s",
				    typec_cc_status_name[chip->cc1],
				    typec_cc_status_name[cc_status]);
			chip->cc1 = cc_status;
			tcpm_cc_change(chip->tcpm_port);
		}
	} else {
		if (chip->cc2 != cc_status) {
			fusb302_log(chip, "cc2: %s -> %s",
				    typec_cc_status_name[chip->cc2],
				    typec_cc_status_name[cc_status]);
			chip->cc2 = cc_status;
			tcpm_cc_change(chip->tcpm_port);
		}
	}

done:
	mutex_unlock(&chip->lock);
}

static bool tcpm_cable_comm_capable(struct tcpc_dev *dev)
{
	return true;
}

static void init_tcpc_dev(struct tcpc_dev *fusb302_tcpc_dev)
{
	fusb302_tcpc_dev->init = tcpm_init;
	fusb302_tcpc_dev->get_vbus = tcpm_get_vbus;
	fusb302_tcpc_dev->get_current_limit = tcpm_get_current_limit;
	fusb302_tcpc_dev->set_cc = tcpm_set_cc;
	fusb302_tcpc_dev->get_cc = tcpm_get_cc;
	fusb302_tcpc_dev->set_polarity = tcpm_set_polarity;
	fusb302_tcpc_dev->set_vconn = tcpm_set_vconn;
	fusb302_tcpc_dev->set_vbus = tcpm_set_vbus;
	fusb302_tcpc_dev->set_vbus_output = tcpm_set_vbus_output;
	fusb302_tcpc_dev->set_pd_rx = tcpm_set_pd_rx;
	fusb302_tcpc_dev->set_roles = tcpm_set_roles;
	fusb302_tcpc_dev->start_toggling = tcpm_start_toggling;
	fusb302_tcpc_dev->pd_transmit = tcpm_pd_transmit;
	fusb302_tcpc_dev->is_vbus_vsafe0v = tcpm_is_vbus_vsafe0v;
	fusb302_tcpc_dev->cable_comm_capable = tcpm_cable_comm_capable;
}

static const char * const cc_polarity_name[] = {
	[TYPEC_POLARITY_CC1]	= "Polarity_CC1",
	[TYPEC_POLARITY_CC2]	= "Polarity_CC2",
};

static int fusb302_set_cc_polarity_and_pull(struct fusb302_chip *chip,
					    enum typec_cc_polarity cc_polarity,
					    bool pull_up, bool pull_down)
{
	int ret = 0;
	u8 switches0_data = 0x00;
	u8 switches1_mask = FUSB_REG_SWITCHES1_TXCC1_EN |
			    FUSB_REG_SWITCHES1_TXCC2_EN;
	u8 switches1_data = 0x00;

	if (pull_down)
		switches0_data |= FUSB_REG_SWITCHES0_CC1_PD_EN |
				  FUSB_REG_SWITCHES0_CC2_PD_EN;

	if (cc_polarity == TYPEC_POLARITY_CC1) {
		switches0_data |= FUSB_REG_SWITCHES0_MEAS_CC1;
		if (chip->vconn_on)
			switches0_data |= FUSB_REG_SWITCHES0_VCONN_CC2;
		if (pull_up)
			switches0_data |= FUSB_REG_SWITCHES0_CC1_PU_EN;
		switches1_data = FUSB_REG_SWITCHES1_TXCC1_EN;
	} else {
		switches0_data |= FUSB_REG_SWITCHES0_MEAS_CC2;
		if (chip->vconn_on)
			switches0_data |= FUSB_REG_SWITCHES0_VCONN_CC1;
		if (pull_up)
			switches0_data |= FUSB_REG_SWITCHES0_CC2_PU_EN;
		switches1_data = FUSB_REG_SWITCHES1_TXCC2_EN;
	}
	ret = fusb302_i2c_write(chip, FUSB_REG_SWITCHES0, switches0_data);
	if (ret < 0)
		return ret;
	ret = fusb302_i2c_mask_write(chip, FUSB_REG_SWITCHES1,
				     switches1_mask, switches1_data);
	if (ret < 0)
		return ret;
	chip->cc_polarity = cc_polarity;

	return ret;
}

static int fusb302_handle_togdone_snk(struct fusb302_chip *chip,
				      u8 togdone_result)
{
	int ret = 0;
	u8 status0;
	u8 bc_lvl;
	enum typec_cc_polarity cc_polarity;
	enum typec_cc_status cc_status_active, cc1, cc2;

	/* set polarity and pull_up, pull_down */
	cc_polarity = (togdone_result == FUSB_REG_STATUS1A_TOGSS_SNK1) ?
		      TYPEC_POLARITY_CC1 : TYPEC_POLARITY_CC2;
	ret = fusb302_set_cc_polarity_and_pull(chip, cc_polarity, false, true);
	if (ret < 0) {
		fusb302_log(chip, "cannot set cc polarity %s, ret=%d",
			    cc_polarity_name[cc_polarity], ret);
		return ret;
	}
	/* fusb302_set_cc_polarity() has set the correct measure block */
	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &status0);
	if (ret < 0)
		return ret;
	bc_lvl = status0 & FUSB_REG_STATUS0_BC_LVL_MASK;
	cc_status_active = fusb302_bc_lvl_to_cc(bc_lvl);
	/* restart toggling if the cc status on the active line is OPEN */
	if (cc_status_active == TYPEC_CC_OPEN) {
		fusb302_log(chip, "restart toggling as CC_OPEN detected");
		ret = fusb302_set_toggling(chip, chip->toggling_mode);
		return ret;
	}
	/* update tcpm with the new cc value */
	cc1 = (cc_polarity == TYPEC_POLARITY_CC1) ?
	      cc_status_active : TYPEC_CC_OPEN;
	cc2 = (cc_polarity == TYPEC_POLARITY_CC2) ?
	      cc_status_active : TYPEC_CC_OPEN;
	if ((chip->cc1 != cc1) || (chip->cc2 != cc2)) {
		chip->cc1 = cc1;
		chip->cc2 = cc2;
		tcpm_cc_change(chip->tcpm_port);
	}
	/* turn off toggling */
	ret = fusb302_set_toggling(chip, TOGGLING_MODE_OFF);
	if (ret < 0) {
		fusb302_log(chip,
			    "cannot set toggling mode off, ret=%d", ret);
		return ret;
	}
	/* unmask bc_lvl interrupt */
	ret = fusb302_i2c_clear_bits(chip, FUSB_REG_MASK, FUSB_REG_MASK_BC_LVL);
	if (ret < 0) {
		fusb302_log(chip,
			    "cannot unmask bc_lcl interrupt, ret=%d", ret);
		return ret;
	}
	chip->intr_bc_lvl = true;
	fusb302_log(chip, "detected cc1=%s, cc2=%s",
		    typec_cc_status_name[cc1],
		    typec_cc_status_name[cc2]);

	return ret;
}

/* On error returns < 0, otherwise a typec_cc_status value */
static int fusb302_get_src_cc_status(struct fusb302_chip *chip,
				     enum typec_cc_polarity cc_polarity,
				     enum typec_cc_status *cc)
{
	u8 ra_mda = ra_mda_value[chip->src_current_status];
	u8 rd_mda = rd_mda_value[chip->src_current_status];
	u8 switches0_data, status0;
	int ret;

	/* Step 1: Set switches so that we measure the right CC pin */
	switches0_data = (cc_polarity == TYPEC_POLARITY_CC1) ?
		FUSB_REG_SWITCHES0_CC1_PU_EN | FUSB_REG_SWITCHES0_MEAS_CC1 :
		FUSB_REG_SWITCHES0_CC2_PU_EN | FUSB_REG_SWITCHES0_MEAS_CC2;
	ret = fusb302_i2c_write(chip, FUSB_REG_SWITCHES0, switches0_data);
	if (ret < 0)
		return ret;

	fusb302_i2c_read(chip, FUSB_REG_SWITCHES0, &status0);
	fusb302_log(chip, "get_src_cc_status switches: 0x%0x", status0);

	/* Step 2: Set compararator volt to differentiate between Open and Rd */
	ret = fusb302_i2c_write(chip, FUSB_REG_MEASURE, rd_mda);
	if (ret < 0)
		return ret;

	usleep_range(50, 100);
	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &status0);
	if (ret < 0)
		return ret;

	fusb302_log(chip, "get_src_cc_status rd_mda status0: 0x%0x", status0);
	if (status0 & FUSB_REG_STATUS0_COMP) {
		*cc = TYPEC_CC_OPEN;
		return 0;
	}

	/* Step 3: Set compararator input to differentiate between Rd and Ra. */
	ret = fusb302_i2c_write(chip, FUSB_REG_MEASURE, ra_mda);
	if (ret < 0)
		return ret;

	usleep_range(50, 100);
	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, &status0);
	if (ret < 0)
		return ret;

	fusb302_log(chip, "get_src_cc_status ra_mda status0: 0x%0x", status0);
	if (status0 & FUSB_REG_STATUS0_COMP)
		*cc = TYPEC_CC_RD;
	else
		*cc = TYPEC_CC_RA;

	return 0;
}

static int fusb302_handle_togdone_src(struct fusb302_chip *chip,
				      u8 togdone_result)
{
	/*
	 * - set polarity (measure cc, vconn, tx)
	 * - set pull_up, pull_down
	 * - set cc1, cc2, and update to tcpm_port
	 * - set I_COMP interrupt on
	 */
	int ret = 0;
	u8 rd_mda = rd_mda_value[chip->src_current_status];
	enum toggling_mode toggling_mode = chip->toggling_mode;
	enum typec_cc_polarity cc_polarity;
	enum typec_cc_status cc1, cc2;

	/*
	 * The toggle-engine will stop in a src state if it sees either Ra or
	 * Rd. Determine the status for both CC pins, starting with the one
	 * where toggling stopped, as that is where the switches point now.
	 */
	if (togdone_result == FUSB_REG_STATUS1A_TOGSS_SRC1)
		ret = fusb302_get_src_cc_status(chip, TYPEC_POLARITY_CC1, &cc1);
	else
		ret = fusb302_get_src_cc_status(chip, TYPEC_POLARITY_CC2, &cc2);
	if (ret < 0)
		return ret;
	/* we must turn off toggling before we can measure the other pin */
	ret = fusb302_set_toggling(chip, TOGGLING_MODE_OFF);
	if (ret < 0) {
		fusb302_log(chip, "cannot set toggling mode off, ret=%d", ret);
		return ret;
	}
	/* get the status of the other pin */
	if (togdone_result == FUSB_REG_STATUS1A_TOGSS_SRC1)
		ret = fusb302_get_src_cc_status(chip, TYPEC_POLARITY_CC2, &cc2);
	else
		ret = fusb302_get_src_cc_status(chip, TYPEC_POLARITY_CC1, &cc1);
	if (ret < 0)
		return ret;

	/* determine polarity based on the status of both pins */
	if (cc1 == TYPEC_CC_RD &&
			(cc2 == TYPEC_CC_OPEN || cc2 == TYPEC_CC_RA)) {
		cc_polarity = TYPEC_POLARITY_CC1;
	} else if (cc2 == TYPEC_CC_RD &&
		    (cc1 == TYPEC_CC_OPEN || cc1 == TYPEC_CC_RA)) {
		cc_polarity = TYPEC_POLARITY_CC2;
	} else {
		fusb302_log(chip, "unexpected CC status cc1=%s, cc2=%s, restarting toggling",
			    typec_cc_status_name[cc1],
			    typec_cc_status_name[cc2]);
		return fusb302_set_toggling(chip, toggling_mode);
	}
	/* set polarity and pull_up, pull_down */
	ret = fusb302_set_cc_polarity_and_pull(chip, cc_polarity, true, false);
	if (ret < 0) {
		fusb302_log(chip, "cannot set cc polarity %s, ret=%d",
			    cc_polarity_name[cc_polarity], ret);
		return ret;
	}
	/* update tcpm with the new cc value */
	if ((chip->cc1 != cc1) || (chip->cc2 != cc2)) {
		chip->cc1 = cc1;
		chip->cc2 = cc2;
		tcpm_cc_change(chip->tcpm_port);
	}
	/* set MDAC to Rd threshold, and unmask I_COMP for unplug detection */
	ret = fusb302_i2c_write(chip, FUSB_REG_MEASURE, rd_mda);
	if (ret < 0)
		return ret;
	/* unmask comp_chng interrupt */
	ret = fusb302_i2c_clear_bits(chip, FUSB_REG_MASK,
				     FUSB_REG_MASK_COMP_CHNG);
	if (ret < 0) {
		fusb302_log(chip,
			    "cannot unmask comp_chng interrupt, ret=%d", ret);
		return ret;
	}
	chip->intr_comp_chng = true;
	fusb302_log(chip, "detected cc1=%s, cc2=%s",
		    typec_cc_status_name[cc1],
		    typec_cc_status_name[cc2]);

	return ret;
}

static int fusb302_handle_togdone(struct fusb302_chip *chip)
{
	int ret = 0;
	u8 status1a;
	u8 togdone_result;

	ret = fusb302_i2c_read(chip, FUSB_REG_STATUS1A, &status1a);
	if (ret < 0)
		return ret;
	togdone_result = (status1a >> FUSB_REG_STATUS1A_TOGSS_POS) &
			 FUSB_REG_STATUS1A_TOGSS_MASK;
	switch (togdone_result) {
	case FUSB_REG_STATUS1A_TOGSS_SNK1:
	case FUSB_REG_STATUS1A_TOGSS_SNK2:
		return fusb302_handle_togdone_snk(chip, togdone_result);
	case FUSB_REG_STATUS1A_TOGSS_SRC1:
	case FUSB_REG_STATUS1A_TOGSS_SRC2:
		return fusb302_handle_togdone_src(chip, togdone_result);
	case FUSB_REG_STATUS1A_TOGSS_AA:
		/* doesn't support */
		fusb302_log(chip, "AudioAccessory not supported");
		fusb302_set_toggling(chip, chip->toggling_mode);
		break;
	default:
		fusb302_log(chip, "TOGDONE with an invalid state: %d",
			    togdone_result);
		fusb302_set_toggling(chip, chip->toggling_mode);
		break;
	}
	return ret;
}

static int fusb302_pd_reset(struct fusb302_chip *chip)
{
	/* What was read of a message before the reset is of no use after it */
	fusb302_pd_rx_reset(chip, true);
	/*
	 * MessageIDs start over, so the staged GoodCRC is gone or stale. Should
	 * the flush fail, it is never sent at least: see fusb302_pd_unstage_ack()
	 */
	chip->rx_last_msgid = -1;
	fusb302_pd_unstage_ack(chip);

	return fusb302_i2c_set_bits(chip, FUSB_REG_RESET,
				    FUSB_REG_RESET_PD_RESET);
}

static void fusb302_pd_tx_complete(struct fusb302_chip *chip,
				   enum tcpm_transmit_status status)
{
	chip->tx_pending = false;
	tcpm_pd_transmit_complete(chip->tcpm_port, status);
}

/*
 * TCPM waits for the outcome of its last transmission, unless it gave up after
 * PD_T_TCPC_TX_TIMEOUT, which it does without telling the driver
 */
static bool fusb302_pd_tx_waiting(struct fusb302_chip *chip)
{
	return chip->tx_pending &&
	       ktime_ms_delta(ktime_get(), chip->tx_start) <
	       PD_T_TCPC_TX_TIMEOUT;
}

/*
 * The chip only decodes the low four bits of the message type, so it mistakes
 * Get_Source_Cap_Extended (0x11) for a GoodCRC (0x1): it neither acknowledges
 * it nor raises GCRCSENT, only CRC_CHK, yet still queues it in the RX FIFO.
 * Send the GoodCRC from here: from fusb302_pd_rx_fast_ack() as soon as the
 * header is in, or else once the whole message checks out.
 */
static void fusb302_pd_rx_ack(struct fusb302_chip *chip)
{
	u16 header = get_unaligned_le16(chip->rx_buf + 1);
	struct pd_message ack = {};
	int ret;

	if (chip->rx_discard || chip->rx_acked || pd_header_cnt(header) ||
	    pd_header_type(header) != PD_CTRL_GET_SOURCE_CAP_EXT ||
	    (chip->rx_buf[0] & FUSB302_RX_TKN_MASK) == FUSB302_RX_TKN_SOP1)
		return;
	chip->rx_acked = true;

	/*
	 * The outcome of a GoodCRC sent now would pass for that of the
	 * transmission TCPM waits for, so leave the partner to retry then
	 */
	if (fusb302_pd_tx_waiting(chip)) {
		fusb302_log(chip, "not acknowledging PD message, TX pending");
		chip->rx_unacked = true;
		return;
	}

	/*
	 * The chip's own GoodCRCs go out as revision 2.0. As it decodes only
	 * the low four bits of the message type, it treats any GoodCRC it
	 * sends as one that needs no GoodCRC in return, so it sends this one
	 * once, without retries or RETRYFAIL, whatever the retry count is.
	 */
	if (chip->staged && chip->staged_msgid == pd_header_msgid(header)) {
		ret = fusb302_i2c_write(chip, FUSB_REG_FIFOS,
					FUSB302_TKN_TXON);
		if (ret >= 0) {
			chip->staged = false;
			fusb302_log(chip, "sending staged GoodCRC, id %u",
				    pd_header_msgid(header));
		}
	} else {
		ret = fusb302_pd_unstage_ack(chip);
		if (ret >= 0) {
			ack.header = PD_HEADER_LE(PD_CTRL_GOOD_CRC,
						  chip->pwr_role,
						  chip->data_role, PD_REV20,
						  pd_header_msgid(header), 0);
			ret = fusb302_pd_send_message(chip, TCPC_TX_SOP, &ack);
		}
	}
	if (ret >= 0) {
		chip->ack_check = true;
		chip->ack_on_cc = true;
	} else {
		fusb302_log(chip, "cannot acknowledge PD message, ret=%d", ret);
		chip->rx_unacked = true;
	}
}

static void fusb302_pd_rx_drop(struct fusb302_chip *chip, int n)
{
	chip->rx_len -= n;
	memmove(chip->rx_buf, chip->rx_buf + n, chip->rx_len);
	chip->rx_acked = false;
	chip->rx_unacked = false;
	chip->rx_h1_unsure = false;
}

static bool fusb302_pd_rx_is_token(u8 byte)
{
	byte &= FUSB302_RX_TKN_MASK;

	return byte == FUSB302_RX_TKN_SOP || byte == FUSB302_RX_TKN_SOP1;
}

/* FIFO bytes taken by the message whose token is at rx_buf[off] */
static int fusb302_pd_rx_msg_len(struct fusb302_chip *chip, int off)
{
	u16 header = get_unaligned_le16(chip->rx_buf + off + 1);

	return 1 + 2 + pd_header_cnt(header) * 4 + 4;
}

/* The chip keeps the CRC it received after the header and data objects */
static bool fusb302_pd_rx_crc_ok(struct fusb302_chip *chip, int off, int len)
{
	return ~crc32_le(~0U, chip->rx_buf + off + 1, len - 5) ==
	       get_unaligned_le32(chip->rx_buf + off + len - 4);
}

/*
 * Return the offset of the first message past the start of rx_buf that it
 * holds in full, with its CRC checking out, or 0 if there is none
 */
static int fusb302_pd_rx_find(struct fusb302_chip *chip)
{
	int off, len;

	for (off = 1; off + 3 <= chip->rx_len; off++) {
		if (!fusb302_pd_rx_is_token(chip->rx_buf[off]))
			continue;
		len = fusb302_pd_rx_msg_len(chip, off);
		if (off + len <= chip->rx_len &&
		    fusb302_pd_rx_crc_ok(chip, off, len))
			return off;
	}

	return 0;
}

/*
 * Append n header bytes that fusb302_pd_rx_fast_ack() read from the FIFO while
 * a packet may have been landing to rx_buf. Reading an empty FIFO returns 0
 * and takes nothing, so real bytes may come interleaved with such zeros. As
 * neither the token nor header byte[0], which holds the message type, is ever
 * 0, the real bytes are the non-zero ones. The only exception is header
 * byte[1], which holds the power role or cable plug bit and is non-zero from
 * a source or a cable plug, but may be 0 from a sink: leave that case to the
 * CRC, see fusb302_pd_rx_resolve_h1(). Whatever pwr_role says, as a partner
 * turning sink in a power role swap changes its role in its headers first.
 */
static void fusb302_pd_rx_keep(struct fusb302_chip *chip, const u8 *fifo,
			       int n)
{
	int i;

	for (i = 0; i < n; i++) {
		if (fifo[i])
			chip->rx_buf[chip->rx_len++] = fifo[i];
		else if (chip->rx_len == 2 &&
			 (chip->rx_buf[0] & FUSB302_RX_TKN_MASK) ==
			 FUSB302_RX_TKN_SOP)
			chip->rx_h1_unsure = true;
	}
}

/*
 * rx_buf holds the token, header byte[0] and the 4 bytes that followed it in
 * the FIFO. If header byte[1] was a real 0, those are the CRC of a message
 * with no data objects. Otherwise we need to look for the real header byte[1]
 * in the first of the bytes that followed the bogus 0.
 */
static void fusb302_pd_rx_resolve_h1(struct fusb302_chip *chip)
{
	u8 header[2] = { chip->rx_buf[1], 0 };

	chip->rx_h1_unsure = false;
	if (~crc32_le(~0U, header, sizeof(header)) !=
	    get_unaligned_le32(chip->rx_buf + 2))
		return;
	memmove(chip->rx_buf + 3, chip->rx_buf + 2, chip->rx_len - 2);
	chip->rx_buf[2] = 0;
	chip->rx_len++;
}

/*
 * Read up to n more bytes into rx_buf and return how many. When the FIFO is in
 * step, rx_buf starts with a message the chip has received in full, so read the
 * rest in one go. Otherwise read one byte at a time while the FIFO holds data,
 * as a dried out FIFO starts returning zeros instead of received data, and real
 * bytes will be returned to the next read instead once the device receives them
 */
static int fusb302_pd_rx_read(struct fusb302_chip *chip, int n)
{
	u8 status1;
	int ret;

	if (chip->rx_buf_only)
		return 0;
	if (chip->rx_resync) {
		ret = fusb302_i2c_read(chip, FUSB_REG_STATUS1, &status1);
		if (ret < 0)
			return ret;
		if (status1 & FUSB_REG_STATUS1_RX_EMPTY)
			return 0;
		n = 1;
	}
	ret = fusb302_i2c_block_read(chip, FUSB_REG_FIFOS, n,
				     chip->rx_buf + chip->rx_len);
	if (ret < 0) {
		/* Some of it may have left the FIFO all the same */
		chip->rx_resync = true;
		return ret;
	}
	chip->rx_len += n;

	return n;
}

/*
 * Read in and handle the next message in the RX FIFO. Return 1 if there was
 * one, 0 if the FIFO ran out first, or a negative error code.
 */
static int fusb302_pd_read_message(struct fusb302_chip *chip)
{
	struct pd_message msg = {};
	int dropped = 0;
	int len, off, ret;
	bool unacked;
	u8 token;

	for (;;) {
		/*
		 * Already discarded a full FIFO's worth of junk - leave
		 * whatever remains to another pass
		 */
		if (dropped >= FUSB302_RX_FIFO_LEN) {
			ret = 0;
			goto out;
		}
		/*
		 * The chip writes each byte into the FIFO as it comes off CC,
		 * so a flush in the middle of a packet leaves the rest of it
		 * there with no token in front. Following bytes may look like a
		 * valid token without being one, so only trust them if the CRC
		 * of the resulting message checks out, too. If not, look on
		 * from the next byte: there may be a next message that the chip
		 * has already acknowledged, and we must not miss it.
		 */
		while (chip->rx_len &&
		       !fusb302_pd_rx_is_token(chip->rx_buf[0])) {
			chip->rx_resync = true;
			fusb302_pd_rx_drop(chip, 1);
			dropped++;
		}
		/* See fusb302_pd_rx_keep() */
		if (chip->rx_h1_unsure) {
			if (chip->rx_len < 6) {
				ret = fusb302_pd_rx_read(chip, 6 - chip->rx_len);
				if (ret < 0)
					goto out;
				if (ret)
					continue;
				goto out;
			}
			fusb302_pd_rx_resolve_h1(chip);
		}
		if (chip->rx_len < 3)
			len = 3;
		else
			len = fusb302_pd_rx_msg_len(chip, 0);
		if (chip->rx_len < len) {
			ret = fusb302_pd_rx_read(chip, len - chip->rx_len);
			if (ret < 0)
				goto out;
			if (ret)
				continue;
			/*
			 * The FIFO ran dry, which may be due to a bogus token
			 * claiming more bytes than will ever come. See if the
			 * following bytes contain a complete valid message.
			 */
			off = fusb302_pd_rx_find(chip);
			if (!off)
				goto out;
			fusb302_pd_rx_drop(chip, off);
			dropped += off;
			continue;
		}
		if (fusb302_pd_rx_crc_ok(chip, 0, len))
			break;
		if (!chip->rx_resync)
			fusb302_log(chip, "PD message failed CRC check, header: %x",
				    get_unaligned_le16(chip->rx_buf + 1));
		chip->rx_resync = true;
		fusb302_pd_rx_drop(chip, 1);
		dropped++;
	}

	/* The CRC checks out: acknowledge it, should the chip not have */
	fusb302_pd_rx_ack(chip);
	/*
	 * The partner retries a message it got no GoodCRC to with the same
	 * MessageID, which TCPM would drop should it have taken this one in
	 */
	unacked = chip->rx_unacked;
	chip->rx_resync = false;
	token = chip->rx_buf[0];
	memcpy(&msg, chip->rx_buf + 1, len - 5);
	fusb302_pd_rx_drop(chip, len);
	len -= 7;
	ret = 1;

	fusb302_log(chip, "PD message header: %x", msg.header);
	fusb302_log(chip, "PD message len: %d", len);
	if (chip->rx_discard || unacked) {
		fusb302_log(chip, "PD message not acknowledged, dropped");
		goto out;
	}

	/*
	 * Check if we've read off a GoodCRC message. If so then indicate to
	 * TCPM that the previous transmission has completed. Otherwise we pass
	 * the received message over to TCPM for processing.
	 *
	 * We make this check here instead of basing the reporting decision on
	 * the IRQ event type, as it's possible for the chip to report the
	 * TX_SUCCESS and GCRCSENT events out of order on occasion, so we need
	 * to check the message type to ensure correct reporting to TCPM.
	 */
	if (!len && pd_header_type_le(msg.header) == PD_CTRL_GOOD_CRC) {
		fusb302_pd_tx_complete(chip, TCPC_TX_SUCCESS);
	} else if ((token & FUSB302_RX_TKN_MASK) == FUSB302_RX_TKN_SOP1) {
		tcpm_pd_receive(chip->tcpm_port, &msg, TCPC_TX_SOP_PRIME);
	} else {
		chip->rx_last_msgid = pd_header_msgid_le(msg.header);
		tcpm_pd_receive(chip->tcpm_port, &msg, TCPC_TX_SOP);
	}
out:
	if (dropped)
		fusb302_log(chip, "dropped %d bytes from the RX FIFO", dropped);
	return ret;
}

/* The 80-byte RX FIFO holds at most 11 messages without data objects */
#define FUSB302_RX_FIFO_MAX_MSGS	11

/* The longest packet with the GoodCRC to it, and then some */
#define FUSB302_CC_BUSY_MAX_US		2000

/*
 * Wait for CC to go quiet, reading STATUS1 along with STATUS0. Return 0 once
 * it has, 1 if it stays busy, or a negative error code.
 */
static int fusb302_wait_cc_idle(struct fusb302_chip *chip, u8 *status1)
{
	ktime_t start = ktime_get();
	u8 status[2];
	int ret;

	for (;;) {
		ret = fusb302_i2c_block_read(chip, FUSB_REG_STATUS0, 2, status);
		if (ret < 0)
			return ret;
		if (!(status[0] & FUSB_REG_STATUS0_ACTIVITY))
			break;
		if (ktime_us_delta(ktime_get(), start) > FUSB302_CC_BUSY_MAX_US)
			return 1;
		/* Leave the I2C bus to others meanwhile */
		usleep_range(100, 200);
	}
	*status1 = status[1];

	return 0;
}

/*
 * Read in and handle every message in the RX FIFO. Return 0 once it is empty,
 * 1 if it may not be, as CC stayed busy or more messages came in meanwhile than
 * the FIFO holds, or a negative error code.
 */
static int fusb302_pd_read_messages(struct fusb302_chip *chip)
{
	u8 status1;
	int ret;
	int i;

	/*
	 * Drain the whole RX FIFO rather than one message per interrupt:
	 * messages the chip does not acknowledge raise no GCRCSENT, and
	 * reading one message per event would then leave every later read
	 * returning the message queued before the one that raised it.
	 */
	for (i = 0; i < FUSB302_RX_FIFO_MAX_MSGS; i++) {
		/*
		 * Wait for CC to go idle to ensure the FIFO only holds packets
		 * received in full. Otherwise we may eat up the token opening
		 * the next packet, which is still on the wire now.
		 */
		ret = fusb302_wait_cc_idle(chip, &status1);
		if (ret) {
			if (ret > 0)
				fusb302_log(chip, "CC busy, RX FIFO left for later");
			return ret;
		}
		if (status1 & FUSB_REG_STATUS1_RX_EMPTY) {
			/*
			 * Nothing more will come: pass on any message still
			 * held in full, then drop what is left of another.
			 * Read no further, as what lands in the FIFO from now
			 * on starts a packet that is still on CC.
			 */
			chip->rx_buf_only = true;
			while (chip->rx_len) {
				chip->rx_resync = true;
				ret = fusb302_pd_read_message(chip);
				if (ret <= 0)
					break;
			}
			chip->rx_buf_only = false;
			if (ret < 0)
				return ret;
			if (chip->rx_len)
				fusb302_log(chip, "dropped %d bytes from the RX FIFO",
					    chip->rx_len);
			fusb302_pd_rx_reset(chip, false);
			return 0;
		}
		ret = fusb302_pd_read_message(chip);
		if (ret < 0)
			return ret;
	}

	return 1;
}

/* About 200ms of CC staying busy, longer than any PD traffic but noise */
#define FUSB302_CC_BUSY_RECHECKS	50

/*
 * Drain the RX FIFO, and if it may not be empty, look again shortly after: a
 * packet the chip does not acknowledge raises no interrupt for it to be read
 * on. Leave CC that stays busy for longer to the next interrupt, rather than
 * keep the I2C bus and chip->lock busy with it.
 */
static int fusb302_pd_rx_drain(struct fusb302_chip *chip)
{
	int ret;

	ret = fusb302_pd_read_messages(chip);
	if (ret <= 0) {
		chip->rx_rechecks = 0;
		return ret;
	}
	if (chip->rx_rechecks++ < FUSB302_CC_BUSY_RECHECKS) {
		mod_delayed_work(chip->wq, &chip->rx_recheck,
				 usecs_to_jiffies(FUSB302_CC_BUSY_MAX_US));
	} else {
		fusb302_log(chip, "CC stays busy, RX FIFO left for the next interrupt");
		chip->rx_rechecks = 0;
	}

	return 0;
}

/*
 * Prepare a GoodCRC to be sent for the next message from the partner, so that
 * it can be sent with only a TXON byte on the timing critical path. If it's not
 * needed, it means we are in a less time constrained path and can afford to
 * flush the TX FIFO and re-stage the correct message normally.
 * See fusb302_pd_rx_fast_ack() for why that matters.
 */
static void fusb302_pd_stage_ack(struct fusb302_chip *chip)
{
	/* From 0 after a reset, as rx_last_msgid is -1 then */
	u8 msgid = (chip->rx_last_msgid + 1) & 7;
	struct pd_message ack = {};
	u8 buf[40];
	u8 status1;
	int ret;
	int pos;

	/* While TCPM waits for its own message, that may still be in there */
	if (!chip->pd_rx_on || fusb302_pd_tx_waiting(chip) ||
	    (chip->staged && chip->staged_msgid == msgid))
		return;

	/*
	 * Flushing the TX FIFO would cut short a GoodCRC from the driver still
	 * going out: CC is busy until it is done. Leave staging for later if
	 * CC stays busy.
	 */
	if (chip->ack_on_cc) {
		ret = fusb302_wait_cc_idle(chip, &status1);
		if (ret > 0)
			return;
		if (ret < 0)
			goto err;
		chip->ack_on_cc = false;
	}

	/*
	 * Whatever is left in the TX FIFO would go out first, and should the
	 * flush or the write fail, it holds what is never to be sent
	 */
	chip->staged = true;
	chip->staged_msgid = FUSB302_STAGED_STALE;
	ret = fusb302_pd_tx_flush(chip);
	if (ret < 0)
		goto err;

	ack.header = PD_HEADER_LE(PD_CTRL_GOOD_CRC, chip->pwr_role,
				  chip->data_role, PD_REV20, msgid, 0);
	pos = fusb302_pd_pack_message(chip, TCPC_TX_SOP, &ack, buf);
	ret = fusb302_i2c_block_write(chip, FUSB_REG_FIFOS, pos, buf);
	if (ret < 0)
		goto err;
	chip->staged_msgid = msgid;

	return;
err:
	fusb302_log(chip, "cannot stage GoodCRC, ret=%d", ret);
}

/* Tries at reading out the RX FIFO, before turning PD RX on */
#define FUSB302_RX_DISCARD_TRIES	4

/*
 * Turn automatic GoodCRCs on, and keep messages that came in before from TCPM:
 * the partner, failing to deliver one, keeps its MessageID for the next, which
 * TCPM would then drop as a retry. Read them out rather than flush the FIFO,
 * which would cut short a packet coming in, so that the chip may acknowledge
 * it and leave the rest of it behind. A packet on CC as GoodCRCs come on goes
 * to TCPM only if it gets one.
 */
static int fusb302_pd_rx_start(struct fusb302_chip *chip)
{
	bool gcrc_on = false;
	u8 status1, interruptb;
	int ret, i;

	chip->rx_discard = true;
	for (i = 0; i < FUSB302_RX_DISCARD_TRIES; i++) {
		ret = fusb302_pd_read_messages(chip);
		if (ret < 0)
			goto out;
		ret = fusb302_wait_cc_idle(chip, &status1);
		if (ret < 0)
			goto out;
		if (!ret && (status1 & FUSB_REG_STATUS1_RX_EMPTY) &&
		    !chip->rx_len)
			break;
	}
	if (i == FUSB302_RX_DISCARD_TRIES) {
		fusb302_log(chip, "RX FIFO keeps filling, flushing it");
		ret = fusb302_pd_rx_flush(chip);
		if (ret < 0)
			goto out;
		fusb302_pd_rx_reset(chip, true);
	}

	/* Clear GCRCSENT: nothing sends GoodCRCs yet */
	ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPTB, &interruptb);
	if (ret < 0)
		goto out;

	ret = fusb302_pd_set_auto_goodcrc(chip, true);
	if (ret < 0)
		goto out;
	gcrc_on = true;

	ret = fusb302_wait_cc_idle(chip, &status1);
	if (ret)
		goto out;
	if (status1 & FUSB_REG_STATUS1_RX_EMPTY)
		goto out;

	/*
	 * ACTIVITY drops between the end of a packet and the GoodCRC to it,
	 * which goes out within 195us (tTransmit): see that none follows
	 */
	usleep_range(300, 400);
	ret = fusb302_wait_cc_idle(chip, &status1);
	if (ret)
		goto out;
	ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPTB, &interruptb);
	if (ret < 0)
		goto out;
	/*
	 * Only the packet that was on CC as GoodCRCs came on can have gone
	 * without one, if it is in the FIFO by now: whatever lands after it
	 * got a GoodCRC from the chip
	 */
	chip->rx_discard = !(status1 & FUSB_REG_STATUS1_RX_EMPTY) &&
			   !(interruptb & FUSB_REG_INTERRUPTB_GCRCSENT);
	if (chip->rx_discard) {
		ret = fusb302_pd_read_message(chip);
		chip->rx_discard = false;
		if (ret < 0)
			goto out;
	}
	/* What else is in the FIFO got a GoodCRC: read it as any other */
	ret = fusb302_pd_rx_drain(chip);
out:
	if (ret > 0) {
		/*
		 * CC stayed busy with GoodCRCs on, so which packets in the FIFO
		 * the chip acknowledged is unknown: flush them all
		 */
		fusb302_log(chip, "CC busy as PD RX went on, flushing RX FIFO");
		ret = fusb302_pd_rx_flush(chip);
		fusb302_pd_rx_reset(chip, true);
	}
	/* TCPM then treats PD RX as off */
	if (ret < 0 && gcrc_on)
		fusb302_pd_set_auto_goodcrc(chip, false);
	chip->rx_discard = false;
	/*
	 * A GoodCRC sent while reading the FIFO out: see whether it collided
	 * before TCPM may start a transmission the collision would pass for
	 */
	fusb302_pd_check_ack_async(chip);

	return ret;
}

/*
 * Reading an interrupt register clears its flags in the chip, so keep them
 * pending until handled: a bus error on a later read would otherwise lose
 * them. Such errors pass, so retry a few times.
 */
static int fusb302_read_interrupts(struct fusb302_chip *chip, u8 *status0)
{
	int ret, tries;
	u8 flags;

	for (tries = 0; tries < 3; tries++) {
		if (tries)
			usleep_range(1000, 2000);

		ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPT, &flags);
		if (ret < 0)
			continue;
		chip->pending_interrupt |= flags;

		ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPTA, &flags);
		if (ret < 0)
			continue;
		chip->pending_interrupta |= flags;

		ret = fusb302_i2c_read(chip, FUSB_REG_INTERRUPTB, &flags);
		if (ret < 0)
			continue;
		chip->pending_interruptb |= flags;

		ret = fusb302_i2c_read(chip, FUSB_REG_STATUS0, status0);
		if (ret >= 0)
			return 0;
	}

	return ret;
}

/*
 * A GoodCRC is due within 195us (tTransmit) of the message, and the partner
 * retries once 0.9-1.1ms (tReceive) pass without one. Reading the interrupt
 * and status registers, waiting for CC to go idle and only then reading the
 * RX FIFO takes far longer over I2C, so start by reading STATUS0, STATUS1,
 * INTERRUPT and the head of the RX FIFO in a single transfer, as the address
 * increments up to the FIFO and stays there, and acknowledge a
 * Get_Source_Cap_Extended at once if the FIFO starts with one. Together with
 * the GoodCRC staged in the TX FIFO, that makes it in time. This reads the
 * FIFO without waiting for CC to go idle: see fusb302_pd_rx_keep() for the
 * bytes still landing.
 *
 * The GoodCRC then goes out before the CRC of the message is in, as waiting
 * for it would take past 195us (tTransmit). Should the CRC fail, the message is
 * dropped as if the GoodCRC had not gone out, and the partner, which
 * considers it delivered, soft resets when no answer comes, as it does when
 * the message goes unacknowledged.
 *
 * A Get_Source_Cap_Extended from a sink with MessageID 0, every 8th from it,
 * has a second header byte of 0, which a read that finds CC busy again can't
 * tell from a byte still to come: that one is acknowledged once its CRC is in.
 */
static void fusb302_pd_rx_fast_ack(struct fusb302_chip *chip)
{
	u8 regs[6];
	int ret, n, tries;

	/* Where the next message starts is unknown then */
	if (!chip->pd_rx_on || chip->rx_resync)
		return;

	if (!chip->rx_len) {
		ret = fusb302_i2c_block_read(chip, FUSB_REG_STATUS0,
					     sizeof(regs), regs);
		if (ret < 0) {
			/* Some of the FIFO may have been read all the same */
			chip->rx_resync = true;
			return;
		}
		chip->pending_interrupt |= regs[2];
		/*
		 * With ACTIVITY clear, the token is over 250us away, so a FIFO
		 * that holds anything holds packets in full. One found empty
		 * may have taken a token since, though.
		 */
		if (!(regs[0] & FUSB_REG_STATUS0_ACTIVITY) &&
		    !(regs[1] & FUSB_REG_STATUS1_RX_EMPTY)) {
			memcpy(chip->rx_buf, regs + 3, 3);
			chip->rx_len = 3;
		} else {
			fusb302_pd_rx_keep(chip, regs + 3, 3);
		}
		if (chip->rx_len && !fusb302_pd_rx_is_token(chip->rx_buf[0]))
			chip->rx_resync = true;
	}

	/*
	 * A read that catches the header as it lands gets only part of it,
	 * and the rest comes in within tens of microseconds: read the rest,
	 * but no further, as fusb302_pd_rx_keep() can only tell what zeros
	 * in the header mean. The packet is still landing then, so skip the
	 * status registers. Read on past a 0 where header byte[1] goes only
	 * as a sink: a sink is sent that 0 only by a partner turning sink in a
	 * power role swap, which sends no Get_Source_Cap_Extended before
	 * pwr_role changes too, so the next byte is header byte[1] for the
	 * decision whether to acknowledge.
	 */
	for (tries = 0; tries < 2; tries++) {
		n = 3 - chip->rx_len;
		if (!chip->rx_len || n <= 0 || chip->rx_resync ||
		    (chip->rx_h1_unsure && chip->pwr_role != TYPEC_SINK))
			break;
		ret = fusb302_i2c_block_read(chip, FUSB_REG_FIFOS, n, regs);
		if (ret < 0) {
			chip->rx_resync = true;
			return;
		}
		fusb302_pd_rx_keep(chip, regs, n);
	}

	if (chip->rx_len >= 3 && !chip->rx_resync)
		fusb302_pd_rx_ack(chip);
}

static void fusb302_irq_handle(struct fusb302_chip *chip)
{
	int ret = 0;
	u8 interrupt;
	u8 interrupta;
	u8 interruptb;
	u8 status0;
	bool vbus_present;
	bool comp_result;
	bool intr_togdone;
	bool intr_bc_lvl;
	bool intr_comp_chng;

	mutex_lock(&chip->lock);
	fusb302_pd_rx_fast_ack(chip);
again:
	/* grab a snapshot of intr flags */
	intr_togdone = chip->intr_togdone;
	intr_bc_lvl = chip->intr_bc_lvl;
	intr_comp_chng = chip->intr_comp_chng;

	ret = fusb302_read_interrupts(chip, &status0);
	if (ret < 0) {
		fusb302_log(chip, "interrupts left pending, ret=%d", ret);
		goto done;
	}
	interrupt = chip->pending_interrupt;
	interrupta = chip->pending_interrupta;
	interruptb = chip->pending_interruptb;
	chip->pending_interrupt = 0;
	chip->pending_interrupta = 0;
	chip->pending_interruptb = 0;
	fusb302_log(chip,
		    "IRQ: 0x%02x, a: 0x%02x, b: 0x%02x, status0: 0x%02x",
		    interrupt, interrupta, interruptb, status0);

	if (interrupt & FUSB_REG_INTERRUPT_VBUSOK) {
		vbus_present = !!(status0 & FUSB_REG_STATUS0_VBUSOK);
		fusb302_log(chip, "IRQ: VBUS_OK, vbus=%s",
			    str_on_off(vbus_present));
		if (vbus_present != chip->vbus_present) {
			chip->vbus_present = vbus_present;
			fusb302_track_vsafe0v(chip);
			tcpm_vbus_change(chip->tcpm_port);
		}
	}

	if ((interrupta & FUSB_REG_INTERRUPTA_TOGDONE) && intr_togdone) {
		fusb302_log(chip, "IRQ: TOGDONE");
		ret = fusb302_handle_togdone(chip);
		if (ret < 0) {
			fusb302_log(chip,
				    "handle togdone error, ret=%d", ret);
			goto done;
		}
	}

	if ((interrupt & FUSB_REG_INTERRUPT_BC_LVL) && intr_bc_lvl) {
		fusb302_log(chip, "IRQ: BC_LVL, handler pending");
		/*
		 * as BC_LVL interrupt can be affected by PD activity,
		 * apply delay to for the handler to wait for the PD
		 * signaling to finish.
		 */
		mod_delayed_work(chip->wq, &chip->bc_lvl_handler,
				 msecs_to_jiffies(T_BC_LVL_DEBOUNCE_DELAY_MS));
	}

	if ((interrupt & FUSB_REG_INTERRUPT_COMP_CHNG) && intr_comp_chng) {
		comp_result = !!(status0 & FUSB_REG_STATUS0_COMP);
		fusb302_log(chip, "IRQ: COMP_CHNG, comp=%s",
			    str_true_false(comp_result));
		if (comp_result) {
			/* cc level > Rd_threshold, detach */
			chip->cc1 = TYPEC_CC_OPEN;
			chip->cc2 = TYPEC_CC_OPEN;
			tcpm_cc_change(chip->tcpm_port);
		}
	}

	/* Not for TCPM if it came from a GoodCRC the driver sent */
	if (interrupt & FUSB_REG_INTERRUPT_COLLISION) {
		fusb302_log(chip, "IRQ: PD collision");
		if (chip->ack_check) {
			chip->ack_check = false;
			/* Sent ahead of the CRC, send it again once that is in */
			chip->rx_acked = false;
		} else if (chip->tx_pending) {
			fusb302_pd_tx_complete(chip, TCPC_TX_FAILED);
		}
	}

	if (interrupta & FUSB_REG_INTERRUPTA_RETRYFAIL) {
		fusb302_log(chip, "IRQ: PD retry failed");
		if (chip->tx_pending)
			fusb302_pd_tx_complete(chip, TCPC_TX_FAILED);
	}

	/*
	 * A message the chip didn't acknowledge raises CRC_CHK alone: read it
	 * out as soon as TCPM has the outcome of a transmission that failed,
	 * as the GoodCRC is past due already, but no sooner, as a GoodCRC sent
	 * meanwhile would get mixed up with it. Those that came before PD was
	 * on, which nothing acknowledged, were dropped then.
	 */
	if (chip->pd_rx_on && (interrupt & FUSB_REG_INTERRUPT_CRC_CHK) &&
	    !(interrupta & FUSB_REG_INTERRUPTA_TX_SUCCESS) &&
	    !(interruptb & FUSB_REG_INTERRUPTB_GCRCSENT)) {
		/* Still handle the other events then */
		ret = fusb302_pd_rx_drain(chip);
		if (ret < 0)
			fusb302_log(chip,
				    "cannot read in PD message, ret=%d", ret);
	}

	if (interrupta & FUSB_REG_INTERRUPTA_HARDSENT) {
		fusb302_log(chip, "IRQ: PD hardreset sent");
		ret = fusb302_pd_reset(chip);
		if (ret < 0) {
			fusb302_log(chip, "cannot PD reset, ret=%d", ret);
			goto done;
		}
		fusb302_pd_tx_complete(chip, TCPC_TX_SUCCESS);
	}

	if (interrupta & FUSB_REG_INTERRUPTA_TX_SUCCESS) {
		fusb302_log(chip, "IRQ: PD tx success");
		ret = fusb302_pd_rx_drain(chip);
		if (ret < 0) {
			fusb302_log(chip,
				    "cannot read in PD message, ret=%d", ret);
			goto done;
		}
	}

	if (interrupta & FUSB_REG_INTERRUPTA_HARDRESET) {
		fusb302_log(chip, "IRQ: PD received hardreset");
		ret = fusb302_pd_reset(chip);
		if (ret < 0) {
			fusb302_log(chip, "cannot PD reset, ret=%d", ret);
			goto done;
		}
		tcpm_pd_hard_reset(chip->tcpm_port);
	}

	if (interruptb & FUSB_REG_INTERRUPTB_GCRCSENT) {
		fusb302_log(chip, "IRQ: PD sent good CRC");
		ret = fusb302_pd_rx_drain(chip);
		if (ret < 0) {
			fusb302_log(chip,
				    "cannot read in PD message, ret=%d", ret);
			goto done;
		}
	}
done:
	/*
	 * Not right after the GoodCRC, which would hold up the next one to a
	 * retry queued meanwhile. Then handle what the check read.
	 */
	if (chip->ack_check && fusb302_pd_check_ack(chip) >= 0 &&
	    chip->pending_interrupt)
		goto again;
	/* Get the GoodCRC to the next message ready */
	fusb302_pd_stage_ack(chip);
	mutex_unlock(&chip->lock);
}

static irqreturn_t fusb302_irq_intn(int irq, void *dev_id)
{
	struct fusb302_chip *chip = dev_id;

	mutex_lock(&chip->irq_lock);
	if (chip->irq_suspended) {
		/* Only once, as resume enables it once */
		if (!chip->irq_while_suspended)
			disable_irq_nosync(chip->irq);
		chip->irq_while_suspended = true;
		mutex_unlock(&chip->irq_lock);
		return IRQ_HANDLED;
	}
	mutex_unlock(&chip->irq_lock);

	fusb302_irq_handle(chip);

	return IRQ_HANDLED;
}

static void fusb302_pd_rx_recheck_work(struct work_struct *work)
{
	struct fusb302_chip *chip = container_of(work, struct fusb302_chip,
						 rx_recheck.work);
	bool pending;
	int ret;

	mutex_lock(&chip->lock);
	if (chip->pd_rx_on) {
		ret = fusb302_pd_rx_drain(chip);
		if (ret < 0)
			fusb302_log(chip, "cannot read in PD message, ret=%d",
				    ret);
	}
	if (chip->ack_check)
		fusb302_pd_check_ack(chip);
	pending = chip->pending_interrupt;
	/*
	 * A message read here moves the next MessageID on, and a role change
	 * or PD RX going on leaves nothing staged. fusb302_irq_handle() stages
	 * a GoodCRC itself.
	 */
	if (!pending)
		fusb302_pd_stage_ack(chip);
	mutex_unlock(&chip->lock);

	/* What fusb302_pd_check_ack() read no longer raises the IRQ */
	if (pending)
		fusb302_irq_handle(chip);
}

#define PDO_FIXED_FLAGS \
	(PDO_FIXED_DUAL_ROLE | PDO_FIXED_DATA_SWAP | PDO_FIXED_USB_COMM)

static const u32 src_pdo[] = {
	PDO_FIXED(5000, 400, PDO_FIXED_FLAGS)
};

static const u32 snk_pdo[] = {
	PDO_FIXED(5000, 400, PDO_FIXED_FLAGS)
};

static const struct property_entry port_props[] = {
	PROPERTY_ENTRY_STRING("data-role", "dual"),
	PROPERTY_ENTRY_STRING("power-role", "dual"),
	PROPERTY_ENTRY_STRING("try-power-role", "sink"),
	PROPERTY_ENTRY_U32_ARRAY("source-pdos", src_pdo),
	PROPERTY_ENTRY_U32_ARRAY("sink-pdos", snk_pdo),
	PROPERTY_ENTRY_U32("op-sink-microwatt", 2500000),
	{ }
};

static struct fwnode_handle *fusb302_fwnode_get(struct device *dev)
{
	struct fwnode_handle *fwnode;

	fwnode = device_get_named_child_node(dev, "connector");
	if (!fwnode)
		fwnode = fwnode_create_software_node(port_props, NULL);

	return fwnode;
}

static void fusb302_fwnode_put(void *data)
{
	struct fusb302_chip *chip = data;

	fwnode_handle_put(chip->tcpc_dev.fwnode);
}

/* Called with chip->lock not held */
static void fusb302_hold_vsafe0v(struct fusb302_chip *chip)
{
	scoped_guard(mutex, &chip->lock)
		chip->vsafe0v_hold = true;
	cancel_delayed_work_sync(&chip->vsafe0v_work);
}

static void fusb302_stop_vsafe0v(void *data)
{
	fusb302_hold_vsafe0v(data);
}

static int fusb302_probe(struct i2c_client *client)
{
	struct fusb302_chip *chip;
	struct i2c_adapter *adapter = client->adapter;
	struct auxiliary_device *bridge_dev;
	struct device *dev = &client->dev;
	const char *name;
	int ret = 0;

	if (!i2c_check_functionality(adapter, I2C_FUNC_SMBUS_I2C_BLOCK)) {
		dev_err(&client->dev,
			"I2C/SMBus block functionality not supported!\n");
		return -ENODEV;
	}
	chip = devm_kzalloc_obj(&client->dev, *chip);
	if (!chip)
		return -ENOMEM;

	chip->i2c_client = client;
	chip->dev = &client->dev;

	ret = devm_mutex_init(dev, &chip->lock);
	if (ret < 0)
		return ret;

	/* Toggling looks at it already while the TCPM port registers */
	INIT_DELAYED_WORK(&chip->vsafe0v_work, fusb302_vsafe0v_work);

	/*
	 * Devicetree platforms should get extcon via phandle (not yet
	 * supported). On ACPI platforms, we get the name from a device prop.
	 * This device prop is for kernel internal use only and is expected
	 * to be set by the platform code which also registers the i2c client
	 * for the fusb302.
	 */
	if (device_property_read_string(dev, "linux,extcon-name", &name) == 0) {
		chip->extcon = extcon_get_extcon_dev(name);
		if (IS_ERR(chip->extcon))
			return PTR_ERR(chip->extcon);
	}

	chip->vbus = devm_regulator_get(chip->dev, "vbus");
	if (IS_ERR(chip->vbus))
		return PTR_ERR(chip->vbus);

	/* Plain switched supplies have neither a voltage nor a limit to set */
	chip->vbus_adjustable = regulator_count_voltages(chip->vbus) > 1;
	ret = regulator_get_current_limit(chip->vbus);
	chip->vbus_ilim = ret > 0 &&
			  !regulator_set_current_limit(chip->vbus, ret, ret);
	/* Unknown until set, so the first contract always sets it */
	chip->vbus_ma = U32_MAX;

	chip->wq = devm_alloc_ordered_workqueue(dev, dev_name(dev), 0);
	if (!chip->wq)
		return -ENOMEM;

	mutex_init(&chip->irq_lock);
	init_tcpc_dev(&chip->tcpc_dev);

	ret = fusb302_debugfs_init(chip);
	if (ret < 0)
		return ret;

	chip->irq = client->irq;
	if (!chip->irq)
		return dev_err_probe(chip->dev, -ENXIO,
				     "missing interrupt\n");

	chip->tcpc_dev.fwnode = fusb302_fwnode_get(dev);
	if (IS_ERR(chip->tcpc_dev.fwnode)) {
		ret = PTR_ERR(chip->tcpc_dev.fwnode);
		return ret;
	}

	ret = devm_add_action_or_reset(dev, fusb302_fwnode_put, chip);
	if (ret < 0)
		return ret;

	bridge_dev = devm_drm_dp_hpd_bridge_alloc(chip->dev, to_of_node(chip->tcpc_dev.fwnode));
	if (IS_ERR(bridge_dev))
		return dev_err_probe(chip->dev, PTR_ERR(bridge_dev),
				     "failed to alloc bridge\n");

	chip->tcpm_port = devm_tcpm_register_port(&client->dev, &chip->tcpc_dev);
	if (IS_ERR(chip->tcpm_port))
		return dev_err_probe(dev, PTR_ERR(chip->tcpm_port),
				    "cannot register tcpm port\n");

	ret = devm_delayed_work_autocancel(dev, &chip->bc_lvl_handler,
					   fusb302_bc_lvl_handler_work);
	if (ret < 0)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &chip->rx_recheck,
					   fusb302_pd_rx_recheck_work);
	if (ret < 0)
		return ret;

	/* Nothing queues it before the IRQ, but stop it before the port goes */
	ret = devm_add_action_or_reset(dev, fusb302_stop_vsafe0v, chip);
	if (ret < 0)
		return ret;

	ret = devm_request_threaded_irq(dev, chip->irq, NULL,
					fusb302_irq_intn,
					IRQF_ONESHOT | IRQF_TRIGGER_LOW,
					"fsc_interrupt_int_n", chip);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to request IRQ");

	i2c_set_clientdata(client, chip);

	ret = devm_drm_dp_hpd_bridge_add(chip->dev, bridge_dev);
	if (ret)
		return ret;

	ret = devm_device_init_wakeup(chip->dev);
	if (ret)
		return ret;

	return devm_pm_set_wake_irq(chip->dev, chip->irq);
}

static int fusb302_pm_suspend(struct device *dev)
{
	struct fusb302_chip *chip = dev->driver_data;

	mutex_lock(&chip->irq_lock);
	chip->irq_suspended = true;
	mutex_unlock(&chip->irq_lock);

	/* Let an IRQ being handled finish before the bus suspends */
	synchronize_irq(chip->irq);
	/* No RX FIFO recheck may run until the bus is back either */
	cancel_delayed_work_sync(&chip->rx_recheck);
	fusb302_hold_vsafe0v(chip);
	return 0;
}

static int fusb302_pm_resume(struct device *dev)
{
	struct fusb302_chip *chip = dev->driver_data;
	bool pending;

	mutex_lock(&chip->irq_lock);
	pending = chip->irq_while_suspended;
	chip->irq_while_suspended = false;
	chip->irq_suspended = false;
	mutex_unlock(&chip->irq_lock);

	/* The IRQ stays disabled until then, so nothing else handles it */
	if (pending) {
		fusb302_irq_handle(chip);
		enable_irq(chip->irq);
	}

	/* Pick the vSafe0V poll back up if suspend cut it short */
	scoped_guard(mutex, &chip->lock) {
		chip->vsafe0v_hold = false;
		fusb302_track_vsafe0v(chip);
	}

	/*
	 * Look at the RX FIFO again, in case suspend cut a recheck short, and
	 * at the interrupts a check of a GoodCRC left pending
	 */
	mutex_lock(&chip->lock);
	if (chip->pd_rx_on || chip->pending_interrupt)
		mod_delayed_work(chip->wq, &chip->rx_recheck, 0);
	mutex_unlock(&chip->lock);

	return 0;
}

static const struct of_device_id fusb302_dt_match[] __maybe_unused = {
	{.compatible = "fcs,fusb302"},
	{},
};
MODULE_DEVICE_TABLE(of, fusb302_dt_match);

static const struct i2c_device_id fusb302_i2c_device_id[] = {
	{ .name = "typec_fusb302" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fusb302_i2c_device_id);

static const struct dev_pm_ops fusb302_pm_ops = {
	.suspend = fusb302_pm_suspend,
	.resume = fusb302_pm_resume,
};

static struct i2c_driver fusb302_driver = {
	.driver = {
		   .name = "typec_fusb302",
		   .pm = &fusb302_pm_ops,
		   .of_match_table = of_match_ptr(fusb302_dt_match),
		   },
	.probe = fusb302_probe,
	.id_table = fusb302_i2c_device_id,
};
module_i2c_driver(fusb302_driver);

MODULE_AUTHOR("Yueyao Zhu <yueyao.zhu@gmail.com>");
MODULE_DESCRIPTION("Fairchild FUSB302 Type-C Chip Driver");
MODULE_LICENSE("GPL");
