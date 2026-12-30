// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL8221B-VB-CG Giga-Lite (500Mbps 2-pair) & 2.5G-Lite helper module
 * for GL.iNet GL-MT6000 running OpenWrt 25.12.x (Linux 6.12).
 *
 * Because CONFIG_REALTEK_PHY=y is built into the OpenWrt mediatek/filogic
 * kernel, this module locates the already-bound RTL8221B C45 PHY device(s) on
 * the MDIO bus, configures Realtek's Giga-Lite / 2.5G-Lite vendor MMD bits,
 * and optionally wraps phydev->drv so non-standard PHYSR speed codes map cleanly
 * for phylink/ethtool reporting and SGMII fallback.
 */

#include <linux/device.h>
#include <linux/ethtool.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/phy.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define DRV_NAME "rtl8221b_gigalite"

/* Realtek RTL8221B family C45 device IDs (MMD1/PKGID) */
#define RTL_8221B_ID_BASE		0x001cc840
#define RTL_8221B_ID_MASK		0x001ffff0

/* MDIO_MMD_VEND1 (MMD 30) SerDes registers */
#define RTL_VND1_SERDES_OPTION		0x697a
#define RTL_VND1_SERDES_OPTION_MASK	GENMASK(5, 0)
#define RTL_VND1_SERDES_OPT_2500X_SGMII	0x00
#define RTL_VND1_SERDES_OPT_2500X	0x02
#define RTL_VND1_SERDES_CTRL3		0x7580
#define RTL_VND1_SERDES_CTRL3_MASK	GENMASK(5, 0)
#define RTL_VND1_SERDES_CTRL3_SGMII	0x02
#define RTL_VND1_SERDES_CTRL3_2500BASEX	0x16

/* MDIO_MMD_VEND2 (MMD 31) PHY OCP registers */
#define RTL_VND2_BMCR			0xa400
#define RTL_VND2_BMSR			0xa402
#define RTL_VND2_ANAR			0xa408
#define RTL_VND2_ANLPAR			0xa40a
#define RTL_VND2_GBCR			0xa412
#define RTL_VND2_GBCR_1000FULL		BIT(9)
#define RTL_VND2_GANLPAR		0xa414
#define RTL_VND2_GIGA_LITE_CTRL		0xa428
#define RTL_VND2_GIGA_LITE_EEE_BIT	BIT(7)
#define RTL_VND2_GIGA_LITE_EN		BIT(9)

/*
 * PHYCR1 (0xa430): BIT(13) is PHYAD_0 Enable on RTL8221B and must never be
 * enabled (set to 1) by ALDPS handling.
 */
#define RTL_VND2_PHYCR1			0xa430
#define RTL_VND2_PHYCR1_ALDPS_PLL_OFF	BIT(1)
#define RTL_VND2_PHYCR1_ALDPS_EN	BIT(2)
#define RTL_VND2_PHYCR1_ALDPS_XTAL_OFF	BIT(12)

#define RTL_VND2_EEE_CTRL		0xa432

#define RTL_VND2_PHYSR			0xa434
#define RTL_VND2_PHYSR_LINK		BIT(2)
#define RTL_VND2_PHYSR_DUPLEX		BIT(3)
#define RTL_VND2_PHYSR_SPEEDL		GENMASK(5, 4)
#define RTL_VND2_PHYSR_EEE_CAP		BIT(8)
#define RTL_VND2_PHYSR_SPEEDH		GENMASK(10, 9)
#define RTL_VND2_PHYSR_MASTER		BIT(11)
#define RTL_VND2_PHYSR_SPEED_MASK	(RTL_VND2_PHYSR_SPEEDL | RTL_VND2_PHYSR_SPEEDH)

#define RTL_VND2_PHY_CFG2		0xa442
#define RTL_VND2_AN_EEE_ADV		0xa5d0
#define RTL_VND2_AN_EEE_LPABLE		0xa5d2
#define RTL_VND2_AN_10GBT_CTRL		0xa5d4
#define RTL_VND2_AN_10GBT_STAT		0xa5d6
#define RTL_VND2_EXT_LITE_CTRL		0xa5ea
#define RTL_VND2_EXT_LITE_2G5_EN	BIT(0)
#define RTL_VND2_AN_EEE_ADV2		0xa6d4

#define RTL_MAX_SLOTS			2

struct rtl8221b_gl_slot {
	const char *bus_name;
	const char *ifname;
	const char *role;
	struct phy_device *phydev;
	const struct phy_driver *orig_drv;
	struct module *orig_owner;
	struct phy_driver patched_drv;
	bool drv_hooked;
	bool lite_decoded;
	bool orig_eee_saved;
	bool eee_touched;
	u16 orig_eee_adv;
	u16 orig_eee_adv2;
	u16 orig_gl_eee_bit;
	u16 last_physr;
	int orig_rate_matching;
};

static struct rtl8221b_gl_slot gl_slots[RTL_MAX_SLOTS] = {
	{
		.bus_name = "mdio-bus:01",
		.ifname = "eth1",
		.role = "wan",
	},
	{
		.bus_name = "mdio-bus:07",
		.ifname = "lan1",
		.role = "lan1",
	},
};

static unsigned int phy_mask = 0x1;
module_param(phy_mask, uint, 0444);
MODULE_PARM_DESC(phy_mask, "Bitmask of target PHYs: bit0=WAN(eth1), bit1=LAN1(lan1) (default: 0x1)");

static bool giga_lite = true;
static bool lite_2g5 = true;
/* EEE is disabled by default: MediaTek + RTL8221B on Linux 6.12 can suffer
 * TX bandwidth collapse / packet loss when 100TX/1000T EEE is negotiated.
 */
static int eee_mode = 0;
static int serdes_mode = 2;
static int lite_mac_speed = 1000;
static bool force_gbcr = false;
static bool disable_aldps = false;

static bool hook_driver = true;
module_param(hook_driver, bool, 0444);
MODULE_PARM_DESC(hook_driver, "Wrap phydev->drv callbacks for reset persistence and PHYSR fallback (default: true)");

static bool restart_aneg = true;
static bool force_physr_link = false;
static bool debug = true;

static void gl_reapply_work_fn(struct work_struct *work);

static struct proc_dir_entry *gl_proc_entry;
static DECLARE_DELAYED_WORK(gl_reapply_work, gl_reapply_work_fn);
static DEFINE_SPINLOCK(gl_work_lock);
static DEFINE_MUTEX(gl_slots_mutex);
static unsigned int gl_pending_mask;
static bool gl_notifier_registered;
static bool gl_initialized;

static const char *gl_phy_state_str(enum phy_state state)
{
	switch (state) {
	case PHY_DOWN:
		return "DOWN";
	case PHY_READY:
		return "READY";
	case PHY_HALTED:
		return "HALTED";
	case PHY_ERROR:
		return "ERROR";
	case PHY_UP:
		return "UP";
	case PHY_RUNNING:
		return "RUNNING";
	case PHY_NOLINK:
		return "NOLINK";
	case PHY_CABLETEST:
		return "CABLETEST";
	default:
		return "UNKNOWN";
	}
}

static struct rtl8221b_gl_slot *find_slot_by_phy(const struct phy_device *phydev)
{
	int i;

	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		if (READ_ONCE(gl_slots[i].phydev) == phydev)
			return &gl_slots[i];
	}
	return NULL;
}

static bool is_rtl8221b_phy(const struct phy_device *phydev)
{
	u32 id;

	if (!phydev || !phydev->is_c45)
		return false;

	id = phydev->c45_ids.device_ids[1];
	return (id & RTL_8221B_ID_MASK) == RTL_8221B_ID_BASE;
}

static int gl_modify_mmd_track(struct phy_device *phydev, int devad, u32 regnum,
			       u16 mask, u16 set, bool *changed)
{
	int ret = phy_modify_mmd_changed(phydev, devad, regnum, mask, set);

	if (ret < 0)
		return ret;
	if (ret > 0 && changed)
		*changed = true;
	return 0;
}

/*
 * Configures IEEE EEE advertisement bits (0xa5d0, 0xa6d4) and Giga-Lite EEE
 * flag (0xa428 BIT(7)). Register 0xa432 BIT(4) is intentionally untouched
 * because its polarity inverts across Realtek 2.5G PHY silicon revisions.
 * Caller must hold phydev->lock.
 */
static int apply_eee_setting(struct rtl8221b_gl_slot *slot, bool *changed)
{
	struct phy_device *phydev = slot->phydev;
	int gl_eee_mode = READ_ONCE(eee_mode);
	int ret;

	if (gl_eee_mode < 0) {
		if (!slot->eee_touched || !slot->orig_eee_saved)
			return 0;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV,
					  MDIO_EEE_100TX | MDIO_EEE_1000T,
					  slot->orig_eee_adv, changed);
		if (ret < 0)
			return ret;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV2,
					  MDIO_EEE_2_5GT,
					  slot->orig_eee_adv2, changed);
		if (ret < 0)
			return ret;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_GIGA_LITE_CTRL,
					  RTL_VND2_GIGA_LITE_EEE_BIT,
					  slot->orig_gl_eee_bit, changed);
		if (ret < 0)
			return ret;

		slot->eee_touched = false;
		return 0;
	}

	if (!slot->orig_eee_saved) {
		int a5d0 = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_AN_EEE_ADV);
		int a6d4 = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_AN_EEE_ADV2);
		int a428 = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_GIGA_LITE_CTRL);

		if (a5d0 < 0)
			return a5d0;
		if (a6d4 < 0)
			return a6d4;
		if (a428 < 0)
			return a428;

		slot->orig_eee_adv = a5d0 & (MDIO_EEE_100TX | MDIO_EEE_1000T);
		slot->orig_eee_adv2 = a6d4 & MDIO_EEE_2_5GT;
		slot->orig_gl_eee_bit = a428 & RTL_VND2_GIGA_LITE_EEE_BIT;
		slot->orig_eee_saved = true;
	}

	if (gl_eee_mode == 0) {
		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV,
					  MDIO_EEE_100TX | MDIO_EEE_1000T,
					  0, changed);
		if (ret < 0)
			return ret;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV2,
					  MDIO_EEE_2_5GT, 0, changed);
		if (ret < 0)
			return ret;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_GIGA_LITE_CTRL,
					  RTL_VND2_GIGA_LITE_EEE_BIT,
					  0, changed);
		if (ret < 0)
			return ret;
	} else {
		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV,
					  MDIO_EEE_100TX | MDIO_EEE_1000T,
					  MDIO_EEE_100TX | MDIO_EEE_1000T,
					  changed);
		if (ret < 0)
			return ret;

		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_AN_EEE_ADV2,
					  MDIO_EEE_2_5GT,
					  MDIO_EEE_2_5GT, changed);
		if (ret < 0)
			return ret;
	}

	slot->eee_touched = true;
	return 0;
}

static int apply_serdes_setting(struct phy_device *phydev, bool only_if_changed,
				bool *changed, int *sds_before, int *sds_after)
{
	int gl_serdes_mode = READ_ONCE(serdes_mode);
	int cur, ret;
	u16 target;

	if (sds_before)
		*sds_before = -1;
	if (sds_after)
		*sds_after = -1;

	if (gl_serdes_mode < 0)
		return 0;

	target = (gl_serdes_mode == 2) ? RTL_VND1_SERDES_OPT_2500X :
					 RTL_VND1_SERDES_OPT_2500X_SGMII;

	cur = phy_read_mmd(phydev, MDIO_MMD_VEND1, RTL_VND1_SERDES_OPTION);
	if (cur < 0)
		return cur;
	if (sds_before)
		*sds_before = cur;

	phydev->rate_matching = (gl_serdes_mode == 2) ?
				RATE_MATCH_PAUSE : RATE_MATCH_NONE;

	if (only_if_changed && (cur & RTL_VND1_SERDES_OPTION_MASK) == target) {
		if (sds_after)
			*sds_after = cur;
		return 0;
	}

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x75f3, 0);
	if (ret < 0)
		return ret;

	ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND1,
				  RTL_VND1_SERDES_OPTION,
				  RTL_VND1_SERDES_OPTION_MASK,
				  target, changed);
	if (ret < 0)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6a04, 0x0503);
	if (ret < 0)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6f10, 0xd455);
	if (ret < 0)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6f11, 0x8020);
	if (ret < 0)
		return ret;

	if (sds_after)
		*sds_after = (cur & ~RTL_VND1_SERDES_OPTION_MASK) | target;

	return 0;
}

/*
 * Applies SerDes, Giga-Lite / 2.5G-Lite, GBCR, ALDPS, and EEE settings.
 * Caller must hold phydev->lock when reading phydev->advertising.
 * Sets *changed = true if any configuration bit was modified on the PHY.
 * When check_state is true, skips MDIO access if PHY is down/suspended.
 */
static int apply_slot_regs(struct rtl8221b_gl_slot *slot, bool *changed,
			   bool check_state, bool force_serdes)
{
	struct phy_device *phydev = slot->phydev;
	bool want_gl, want_2g5, adv_1000, adv_2g5;
	bool gl_giga_lite = READ_ONCE(giga_lite);
	bool gl_lite_2g5 = READ_ONCE(lite_2g5);
	bool gl_force_gbcr = READ_ONCE(force_gbcr);
	bool gl_disable_aldps = READ_ONCE(disable_aldps);
	bool gl_debug = READ_ONCE(debug);
	bool any_changed = false;
	int a428_before = -1, a5ea_before = -1;
	int sds_before = -1, sds_after = -1;
	int ret;

	if (changed)
		*changed = false;

	if (!phydev)
		return -ENODEV;

	if (check_state && (phydev->suspended || phydev->state == PHY_DOWN ||
			    phydev->state == PHY_HALTED))
		return 0;

	if (gl_debug) {
		a428_before = phy_read_mmd(phydev, MDIO_MMD_VEND2,
					   RTL_VND2_GIGA_LITE_CTRL);
		a5ea_before = phy_read_mmd(phydev, MDIO_MMD_VEND2,
					   RTL_VND2_EXT_LITE_CTRL);
	}

	ret = apply_serdes_setting(phydev, !force_serdes, &any_changed,
				   gl_debug ? &sds_before : NULL,
				   gl_debug ? &sds_after : NULL);
	if (ret < 0)
		return ret;

	adv_1000 = (phydev->autoneg == AUTONEG_ENABLE) &&
		   linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT,
				     phydev->advertising);
	adv_2g5 = (phydev->autoneg == AUTONEG_ENABLE) &&
		  linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				    phydev->advertising);

	want_gl = gl_giga_lite && adv_1000;
	want_2g5 = gl_lite_2g5 && adv_2g5;

	ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
				  RTL_VND2_GIGA_LITE_CTRL,
				  RTL_VND2_GIGA_LITE_EN,
				  want_gl ? RTL_VND2_GIGA_LITE_EN : 0,
				  &any_changed);
	if (ret < 0)
		return ret;

	/* Only touch BIT(0) for 2.5G-Lite; modifying BIT(1) breaks training */
	ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
				  RTL_VND2_EXT_LITE_CTRL,
				  RTL_VND2_EXT_LITE_2G5_EN,
				  want_2g5 ? RTL_VND2_EXT_LITE_2G5_EN : 0,
				  &any_changed);
	if (ret < 0)
		return ret;

	if (gl_force_gbcr && adv_1000) {
		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_GBCR,
					  RTL_VND2_GBCR_1000FULL,
					  RTL_VND2_GBCR_1000FULL,
					  &any_changed);
		if (ret < 0)
			return ret;
	}

	if (gl_disable_aldps) {
		/*
		 * Only clear ALDPS enable/xtal-off bits; keep PHYAD_0 BIT(13)
		 * untouched as 0.
		 */
		ret = gl_modify_mmd_track(phydev, MDIO_MMD_VEND2,
					  RTL_VND2_PHYCR1,
					  RTL_VND2_PHYCR1_ALDPS_EN |
					  RTL_VND2_PHYCR1_ALDPS_XTAL_OFF,
					  0, &any_changed);
		if (ret < 0)
			return ret;
	}

	ret = apply_eee_setting(slot, &any_changed);
	if (ret < 0)
		return ret;

	if (changed)
		*changed = any_changed;

	if (gl_debug) {
		int a428_after = a428_before;
		int a5ea_after = a5ea_before;

		if (any_changed) {
			a428_after = phy_read_mmd(phydev, MDIO_MMD_VEND2,
						  RTL_VND2_GIGA_LITE_CTRL);
			a5ea_after = phy_read_mmd(phydev, MDIO_MMD_VEND2,
						  RTL_VND2_EXT_LITE_CTRL);
		}

		pr_info(DRV_NAME ": %s (%s): 0xa428 0x%04x->0x%04x, 0xa5ea 0x%04x->0x%04x, 0x697a 0x%04x->0x%04x (changed=%d)\n",
			slot->role, slot->bus_name,
			a428_before >= 0 ? (u16)a428_before : 0xffff,
			a428_after >= 0 ? (u16)a428_after : 0xffff,
			a5ea_before >= 0 ? (u16)a5ea_before : 0xffff,
			a5ea_after >= 0 ? (u16)a5ea_after : 0xffff,
			sds_before >= 0 ? (u16)sds_before : 0xffff,
			sds_after >= 0 ? (u16)sds_after : 0xffff,
			any_changed);
	}

	return 0;
}

static void sync_serdes_interface(struct phy_device *phydev)
{
	int sds_ctrl3;

	sds_ctrl3 = phy_read_mmd(phydev, MDIO_MMD_VEND1, RTL_VND1_SERDES_CTRL3);
	if (sds_ctrl3 < 0)
		return;

	switch (sds_ctrl3 & RTL_VND1_SERDES_CTRL3_MASK) {
	case RTL_VND1_SERDES_CTRL3_2500BASEX:
		phydev->interface = PHY_INTERFACE_MODE_2500BASEX;
		break;
	case RTL_VND1_SERDES_CTRL3_SGMII:
		phydev->interface = PHY_INTERFACE_MODE_SGMII;
		break;
	default:
		break;
	}
}

static int resolve_lite_speed(void)
{
	switch (READ_ONCE(lite_mac_speed)) {
	case 100:
		return SPEED_100;
	case 2500:
		return SPEED_2500;
	default:
		return SPEED_1000;
	}
}

/*
 * Decodes non-standard Realtek PHYSR speed encodings (e.g. 500M Giga-Lite /
 * 2.5G-Lite) that upstream rtlgen_decode_speed() leaves as SPEED_UNKNOWN.
 * In RATE_MATCH_PAUSE mode (serdes_mode=2), phylink_link_up() overrides MAC/PCS
 * speed to SPEED_2500 (phylink_interface_max_speed(2500base-x)); mapping
 * phydev->speed here prevents ethtool/phylink from reporting SPEED_UNKNOWN and
 * provides a valid fallback speed in SGMII mode (serdes_mode=0).
 */
static void decode_lite_physr(struct rtl8221b_gl_slot *slot, int physr)
{
	struct phy_device *phydev = slot->phydev;
	u16 speed_bits = physr & RTL_VND2_PHYSR_SPEED_MASK;
	int mapped_speed;

	if (!phydev->link) {
		slot->lite_decoded = false;
		return;
	}

	switch (speed_bits) {
	case 0x0030:
		/* Confirmed 500M Giga-Lite (2-pair) */
		mapped_speed = resolve_lite_speed();
		break;
	case 0x0230:
		/* Confirmed 2.5G-Lite (1Gbps over 2-pair) */
		mapped_speed = SPEED_1000;
		break;
	case 0x0600:
	case 0x0610:
		/*
		 * Experimental vendor Lite PHYSR codes (treated as
		 * SPEED_UNKNOWN by known upstream rtl8261x patches).
		 */
		mapped_speed = resolve_lite_speed();
		break;
	default:
		if (phydev->speed == SPEED_UNKNOWN && READ_ONCE(debug) &&
		    (u16)physr != slot->last_physr)
			pr_warn(DRV_NAME ": %s: unrecognized PHYSR=0x%04x (mask=0x%04x) with SPEED_UNKNOWN\n",
				slot->role, (u16)physr, speed_bits);
		slot->lite_decoded = false;
		return;
	}

	phydev->speed = mapped_speed;
	phydev->duplex = (physr & RTL_VND2_PHYSR_DUPLEX) ?
			 DUPLEX_FULL : DUPLEX_HALF;
	phydev->master_slave_state = (physr & RTL_VND2_PHYSR_MASTER) ?
				     MASTER_SLAVE_STATE_MASTER :
				     MASTER_SLAVE_STATE_SLAVE;
	sync_serdes_interface(phydev);
	slot->lite_decoded = true;

	if (READ_ONCE(debug))
		pr_info(DRV_NAME ": %s: decoded Lite PHYSR=0x%04x (mask=0x%04x) -> speed=%dMb/s iface=%s rm=%d\n",
			slot->role, (u16)physr, speed_bits,
			phydev->speed, phy_modes(phydev->interface),
			phydev->rate_matching);
}

static int rtl8221b_gl_config_init(struct phy_device *phydev)
{
	struct rtl8221b_gl_slot *slot = find_slot_by_phy(phydev);
	int ret = 0;

	if (slot && slot->orig_drv && slot->orig_drv->config_init)
		ret = slot->orig_drv->config_init(phydev);
	if (ret < 0)
		return ret;

	if (slot)
		ret = apply_slot_regs(slot, NULL, false, true);

	return ret;
}

static int rtl8221b_gl_get_rate_matching(struct phy_device *phydev,
					 phy_interface_t iface)
{
	struct rtl8221b_gl_slot *slot = find_slot_by_phy(phydev);
	int gl_serdes_mode = READ_ONCE(serdes_mode);

	if (gl_serdes_mode == 2 &&
	    (iface == PHY_INTERFACE_MODE_2500BASEX ||
	     iface == PHY_INTERFACE_MODE_NA))
		return RATE_MATCH_PAUSE;
	if (gl_serdes_mode == 0)
		return RATE_MATCH_NONE;
	if (slot && slot->orig_drv && slot->orig_drv->get_rate_matching)
		return slot->orig_drv->get_rate_matching(phydev, iface);
	return RATE_MATCH_NONE;
}

static int rtl8221b_gl_config_aneg(struct phy_device *phydev)
{
	struct rtl8221b_gl_slot *slot = find_slot_by_phy(phydev);
	bool gl_changed = false;
	int ret;

	/*
	 * Run orig_drv->config_aneg() first so its C45 AN/EEE/GBCR writes do
	 * not overwrite force_gbcr or eee_mode overrides applied afterward.
	 */
	if (slot && slot->orig_drv && slot->orig_drv->config_aneg)
		ret = slot->orig_drv->config_aneg(phydev);
	else
		ret = genphy_c45_config_aneg(phydev);
	if (ret < 0)
		return ret;

	if (!slot)
		return 0;

	ret = apply_slot_regs(slot, &gl_changed, false, false);
	if (ret < 0)
		return ret;

	/* Caller (phylib) holds phydev->lock, so restart C45 aneg directly */
	if (gl_changed && phydev->autoneg == AUTONEG_ENABLE)
		return genphy_c45_restart_aneg(phydev);

	return 0;
}

static int rtl8221b_gl_read_status(struct phy_device *phydev)
{
	struct rtl8221b_gl_slot *slot = find_slot_by_phy(phydev);
	int ret = 0;
	int physr;

	if (slot && slot->orig_drv && slot->orig_drv->read_status)
		ret = slot->orig_drv->read_status(phydev);
	else
		ret = genphy_c45_read_status(phydev);

	if (ret < 0 || !slot)
		return ret;

	physr = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_PHYSR);
	if (physr < 0)
		return 0;

	if (!phydev->link && READ_ONCE(force_physr_link) &&
	    (physr & RTL_VND2_PHYSR_LINK)) {
		phydev->link = 1;
		if (READ_ONCE(debug))
			pr_info(DRV_NAME ": %s: C45 link=0 but PHYSR=0x%04x link=1 (forced)\n",
				slot->role, (u16)physr);
	}

	if (phydev->link)
		decode_lite_physr(slot, physr);
	else
		slot->lite_decoded = false;

	if (READ_ONCE(debug) && (u16)physr != slot->last_physr) {
		pr_info(DRV_NAME ": %s: PHYSR 0x%04x -> 0x%04x (link=%u speed=%d duplex=%d)\n",
			slot->role, slot->last_physr, (u16)physr,
			phydev->link, phydev->speed, phydev->duplex);
	}
	slot->last_physr = (u16)physr;

	return 0;
}

static void reapply_slots(unsigned int slot_mask, bool allow_restart)
{
	int i;

	mutex_lock(&gl_slots_mutex);
	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		struct rtl8221b_gl_slot *slot = &gl_slots[i];
		struct phy_device *phydev = slot->phydev;
		bool changed = false;
		bool can_restart;
		int ret;

		if (!(slot_mask & BIT(i)) || !phydev)
			continue;

		mutex_lock(&phydev->lock);
		ret = apply_slot_regs(slot, &changed, true, false);
		can_restart = allow_restart && READ_ONCE(restart_aneg) &&
			      changed && READ_ONCE(phydev->attached_dev) != NULL &&
			      !phydev->suspended && phydev->state != PHY_DOWN &&
			      phydev->state != PHY_READY &&
			      phydev->state != PHY_HALTED;
		mutex_unlock(&phydev->lock);

		if (ret < 0) {
			pr_warn(DRV_NAME ": %s: failed to apply regs: %d\n",
				slot->role, ret);
			continue;
		}

		if (can_restart) {
			/* phy_restart_aneg() acquires phydev->lock internally */
			ret = phy_restart_aneg(phydev);
			if (ret < 0)
				pr_warn(DRV_NAME ": %s: phy_restart_aneg failed: %d\n",
					slot->role, ret);
			else if (READ_ONCE(debug))
				pr_info(DRV_NAME ": %s: auto-negotiation restarted\n",
					slot->role);
		}
	}
	mutex_unlock(&gl_slots_mutex);
}

static void gl_reapply_work_fn(struct work_struct *work)
{
	unsigned long flags;
	unsigned int mask;

	spin_lock_irqsave(&gl_work_lock, flags);
	if (!gl_initialized) {
		gl_pending_mask = 0;
		spin_unlock_irqrestore(&gl_work_lock, flags);
		return;
	}
	mask = gl_pending_mask;
	gl_pending_mask = 0;
	spin_unlock_irqrestore(&gl_work_lock, flags);

	if (mask)
		reapply_slots(mask, true);
}

static void schedule_reapply_if_ready(unsigned int slot_mask,
				      unsigned long delay_ms)
{
	unsigned long flags;

	spin_lock_irqsave(&gl_work_lock, flags);
	if (gl_initialized) {
		gl_pending_mask |= slot_mask;
		schedule_delayed_work(&gl_reapply_work,
				      msecs_to_jiffies(delay_ms));
	}
	spin_unlock_irqrestore(&gl_work_lock, flags);
}

static int gl_param_get_bool(char *buffer, const struct kernel_param *kp)
{
	bool val = READ_ONCE(*(bool *)kp->arg);
	struct kernel_param tmp = *kp;

	tmp.arg = &val;
	return param_get_bool(buffer, &tmp);
}

static int gl_param_get_int(char *buffer, const struct kernel_param *kp)
{
	int val = READ_ONCE(*(int *)kp->arg);
	struct kernel_param tmp = *kp;

	tmp.arg = &val;
	return param_get_int(buffer, &tmp);
}

static int param_set_bool_plain(const char *val, const struct kernel_param *kp)
{
	bool tmp;
	int ret;

	ret = kstrtobool(val, &tmp);
	if (ret)
		return ret;

	WRITE_ONCE(*(bool *)kp->arg, tmp);
	return 0;
}

static int param_set_bool_reapply(const char *val, const struct kernel_param *kp)
{
	bool tmp;
	int ret;

	ret = kstrtobool(val, &tmp);
	if (ret)
		return ret;

	WRITE_ONCE(*(bool *)kp->arg, tmp);
	schedule_reapply_if_ready(phy_mask, 50);
	return 0;
}

static const struct kernel_param_ops gl_bool_plain_ops = {
	.set = param_set_bool_plain,
	.get = gl_param_get_bool,
};

static const struct kernel_param_ops gl_bool_ops = {
	.set = param_set_bool_reapply,
	.get = gl_param_get_bool,
};

module_param_cb(giga_lite, &gl_bool_ops, &giga_lite, 0644);
MODULE_PARM_DESC(giga_lite, "Enable Realtek Giga-Lite (500M 2-pair, 0xa428 BIT9) (default: true)");

module_param_cb(lite_2g5, &gl_bool_ops, &lite_2g5, 0644);
MODULE_PARM_DESC(lite_2g5, "Enable Realtek 2.5G-Lite (1G 2-pair, 0xa5ea BIT0) (default: true)");

module_param_cb(disable_aldps, &gl_bool_ops, &disable_aldps, 0644);
MODULE_PARM_DESC(disable_aldps, "Clear ALDPS power saving bits in 0xa430 (default: false)");

module_param_cb(force_gbcr, &gl_bool_ops, &force_gbcr, 0644);
MODULE_PARM_DESC(force_gbcr, "Force 1000FULL bit in VND2 GBCR 0xa412 (default: false)");

module_param_cb(restart_aneg, &gl_bool_plain_ops, &restart_aneg, 0644);
MODULE_PARM_DESC(restart_aneg, "Restart auto-negotiation when Giga-Lite registers change (default: true)");

module_param_cb(force_physr_link, &gl_bool_plain_ops, &force_physr_link, 0644);
MODULE_PARM_DESC(force_physr_link, "Trust VND2 PHYSR link bit if C45 status reports link down (default: false)");

module_param_cb(debug, &gl_bool_plain_ops, &debug, 0644);
MODULE_PARM_DESC(debug, "Enable debug logging (default: true)");

static int param_set_int_validated(const char *val, const struct kernel_param *kp,
				   bool (*valid)(int v))
{
	int tmp, ret;

	ret = kstrtoint(val, 0, &tmp);
	if (ret)
		return ret;
	if (!valid(tmp))
		return -EINVAL;

	WRITE_ONCE(*(int *)kp->arg, tmp);
	schedule_reapply_if_ready(phy_mask, 50);
	return 0;
}

static bool valid_eee_mode(int v)
{
	return v == -1 || v == 0 || v == 1;
}

static bool valid_serdes_mode(int v)
{
	return v == -1 || v == 0 || v == 2;
}

static bool valid_lite_mac_speed(int v)
{
	return v == 100 || v == 1000 || v == 2500;
}

static int param_set_eee_mode(const char *val, const struct kernel_param *kp)
{
	return param_set_int_validated(val, kp, valid_eee_mode);
}

static int param_set_serdes_mode(const char *val, const struct kernel_param *kp)
{
	return param_set_int_validated(val, kp, valid_serdes_mode);
}

static int param_set_lite_mac_speed(const char *val,
				    const struct kernel_param *kp)
{
	return param_set_int_validated(val, kp, valid_lite_mac_speed);
}

static const struct kernel_param_ops gl_eee_ops = {
	.set = param_set_eee_mode,
	.get = gl_param_get_int,
};

static const struct kernel_param_ops gl_serdes_ops = {
	.set = param_set_serdes_mode,
	.get = gl_param_get_int,
};

static const struct kernel_param_ops gl_speed_ops = {
	.set = param_set_lite_mac_speed,
	.get = gl_param_get_int,
};

module_param_cb(eee_mode, &gl_eee_ops, &eee_mode, 0644);
MODULE_PARM_DESC(eee_mode, "EEE mode override: -1=untouched, 0=disable (default), 1=enable");

module_param_cb(serdes_mode, &gl_serdes_ops, &serdes_mode, 0644);
MODULE_PARM_DESC(serdes_mode, "SerDes option 0x697a: -1=untouched, 0=2500x/SGMII, 2=2500x RateAdapter (default: 2)");

module_param_cb(lite_mac_speed, &gl_speed_ops, &lite_mac_speed, 0644);
MODULE_PARM_DESC(lite_mac_speed, "MAC speed reported for 500M Lite PHYSR code: 100, 1000 (default), 2500");

static int gl_netdev_event(struct notifier_block *nb, unsigned long event,
			   void *ptr)
{
	struct net_device *ndev = netdev_notifier_info_to_dev(ptr);
	int i;

	if (hook_driver)
		return NOTIFY_DONE;

	if (event != NETDEV_UP && event != NETDEV_CHANGE)
		return NOTIFY_DONE;

	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		struct phy_device *phydev;
		struct net_device *attached_dev;

		if (!(phy_mask & BIT(i)))
			continue;

		phydev = READ_ONCE(gl_slots[i].phydev);
		if (!phydev)
			continue;

		attached_dev = READ_ONCE(phydev->attached_dev);
		if (attached_dev ? (attached_dev == ndev) :
				   !strcmp(ndev->name, gl_slots[i].ifname)) {
			schedule_reapply_if_ready(BIT(i), 150);
			break;
		}
	}

	return NOTIFY_DONE;
}

static struct notifier_block gl_netdev_nb = {
	.notifier_call = gl_netdev_event,
};

static void fmt_mmd_reg(char *buf, size_t len, int val)
{
	if (val < 0)
		snprintf(buf, len, "ERR(%d)", val);
	else
		snprintf(buf, len, "0x%04x", (u16)val);
}

static bool probe_phy_mdio_alive(struct phy_device *phydev, int *a428_out)
{
	int a428;

	a428 = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_GIGA_LITE_CTRL);
	if (a428_out)
		*a428_out = a428;
	if (a428 >= 0 && a428 != 0xffff)
		return true;

	/*
	 * Software power-down (LPOWER on lan1) might gate VND2 reads on some
	 * revisions while IEEE PMA DEVID1 still answers cleanly; GPIO reset
	 * returns 0xffff on all MMDs.
	 */
	if (phydev->suspended) {
		int id1 = phy_read_mmd(phydev, MDIO_MMD_PMAPMD, MDIO_DEVID1);

		if (id1 == 0x001c)
			return true;
	}

	return false;
}

static int gl_proc_show(struct seq_file *m, void *v)
{
	int i;

	seq_printf(m, "phy_mask=0x%x giga_lite=%d lite_2g5=%d eee_mode=%d serdes_mode=%d lite_mac_speed=%d force_gbcr=%d disable_aldps=%d hook_driver=%d\n",
		   phy_mask,
		   READ_ONCE(giga_lite),
		   READ_ONCE(lite_2g5),
		   READ_ONCE(eee_mode),
		   READ_ONCE(serdes_mode),
		   READ_ONCE(lite_mac_speed),
		   READ_ONCE(force_gbcr),
		   READ_ONCE(disable_aldps),
		   hook_driver);

	mutex_lock(&gl_slots_mutex);
	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		struct rtl8221b_gl_slot *slot = &gl_slots[i];
		struct phy_device *phydev = slot->phydev;
		char s_a400[12], s_a402[12], s_a408[12], s_a40a[12];
		char s_a412[12], s_a414[12], s_a428[12], s_a430[12];
		char s_a432[12], s_a434[12], s_a442[12];
		char s_a5d0[12], s_a5d2[12], s_a5ea[12], s_a6d4[12];
		char s_sds_opt[12], s_sds_c3[12];
		char s_pma_s1[12], s_pcs_s1[12], s_an_s1[12];
		char s_an_20[12], s_an_21[12];
		bool hooked, lite_decoded, suspended, mdio_alive;
		enum phy_state state;
		unsigned int link;
		int speed, duplex, rm, probe_a428 = -ENODEV;
		phy_interface_t iface;
		u32 phy_id;

		if (!phydev) {
			seq_printf(m, "[%s] %s: not attached\n",
				   slot->role, slot->bus_name);
			continue;
		}

		mutex_lock(&phydev->lock);
		phy_id = phydev->c45_ids.device_ids[1];
		hooked = slot->drv_hooked;
		state = phydev->state;
		suspended = phydev->suspended;
		link = phydev->link;
		speed = phydev->speed;
		duplex = phydev->duplex;
		iface = phydev->interface;
		rm = phydev->rate_matching;
		lite_decoded = slot->lite_decoded;

		if (suspended || state == PHY_DOWN || state == PHY_HALTED)
			mdio_alive = probe_phy_mdio_alive(phydev, &probe_a428);
		else
			mdio_alive = true;

		if (mdio_alive) {
			fmt_mmd_reg(s_a400, sizeof(s_a400), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_BMCR));
			fmt_mmd_reg(s_a402, sizeof(s_a402), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_BMSR));
			fmt_mmd_reg(s_a408, sizeof(s_a408), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_ANAR));
			fmt_mmd_reg(s_a40a, sizeof(s_a40a), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_ANLPAR));
			fmt_mmd_reg(s_a412, sizeof(s_a412), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_GBCR));
			fmt_mmd_reg(s_a414, sizeof(s_a414), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_GANLPAR));
			fmt_mmd_reg(s_a428, sizeof(s_a428), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_GIGA_LITE_CTRL));
			fmt_mmd_reg(s_a430, sizeof(s_a430), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_PHYCR1));
			fmt_mmd_reg(s_a432, sizeof(s_a432), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_EEE_CTRL));
			fmt_mmd_reg(s_a434, sizeof(s_a434), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_PHYSR));
			fmt_mmd_reg(s_a442, sizeof(s_a442), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_PHY_CFG2));
			fmt_mmd_reg(s_a5d0, sizeof(s_a5d0), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_AN_EEE_ADV));
			fmt_mmd_reg(s_a5d2, sizeof(s_a5d2), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_AN_EEE_LPABLE));
			fmt_mmd_reg(s_a5ea, sizeof(s_a5ea), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_EXT_LITE_CTRL));
			fmt_mmd_reg(s_a6d4, sizeof(s_a6d4), phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL_VND2_AN_EEE_ADV2));
			fmt_mmd_reg(s_sds_opt, sizeof(s_sds_opt), phy_read_mmd(phydev, MDIO_MMD_VEND1, RTL_VND1_SERDES_OPTION));
			fmt_mmd_reg(s_sds_c3, sizeof(s_sds_c3), phy_read_mmd(phydev, MDIO_MMD_VEND1, RTL_VND1_SERDES_CTRL3));
			fmt_mmd_reg(s_pma_s1, sizeof(s_pma_s1), phy_read_mmd(phydev, MDIO_MMD_PMAPMD, 0x0001));
			fmt_mmd_reg(s_pcs_s1, sizeof(s_pcs_s1), phy_read_mmd(phydev, MDIO_MMD_PCS, 0x0001));
			fmt_mmd_reg(s_an_s1, sizeof(s_an_s1), phy_read_mmd(phydev, MDIO_MMD_AN, 0x0001));
			fmt_mmd_reg(s_an_20, sizeof(s_an_20), phy_read_mmd(phydev, MDIO_MMD_AN, 0x0020));
			fmt_mmd_reg(s_an_21, sizeof(s_an_21), phy_read_mmd(phydev, MDIO_MMD_AN, 0x0021));
		} else {
			fmt_mmd_reg(s_a428, sizeof(s_a428), probe_a428);
		}
		mutex_unlock(&phydev->lock);

		seq_printf(m,
			   "[%s] %s (%s) id=0x%08x state=%s suspended=%d hooked=%d link=%u speed=%d duplex=%d iface=%s rm=%d lite_decoded=%d\n",
			   slot->role, slot->bus_name, slot->ifname,
			   phy_id, gl_phy_state_str(state), suspended, hooked,
			   link, speed, duplex, phy_modes(iface), rm,
			   lite_decoded);

		if (!mdio_alive) {
			seq_printf(m, "    MDIO: ERR (PHY down/in-reset, 0xa428=%s)\n",
				   s_a428);
			continue;
		}

		seq_printf(m,
			   "    VND2: 0xa428=%s 0xa5ea=%s 0xa434=%s 0xa442=%s 0xa430=%s 0xa432=%s\n"
			   "          0xa400=%s 0xa402=%s 0xa408=%s 0xa40a=%s 0xa412=%s 0xa414=%s\n"
			   "          0xa5d0=%s 0xa5d2=%s 0xa6d4=%s | VND1: 0x697a=%s 0x7580=%s\n"
			   "    C45 : PMA_STAT1=%s PCS_STAT1=%s AN_STAT1=%s AN_20=%s AN_21=%s\n",
			   s_a428, s_a5ea, s_a434, s_a442, s_a430, s_a432,
			   s_a400, s_a402, s_a408, s_a40a, s_a412, s_a414,
			   s_a5d0, s_a5d2, s_a6d4, s_sds_opt, s_sds_c3,
			   s_pma_s1, s_pcs_s1, s_an_s1, s_an_20, s_an_21);
	}
	mutex_unlock(&gl_slots_mutex);

	return 0;
}

static int attach_slot(struct rtl8221b_gl_slot *slot)
{
	struct device *dev;
	struct phy_device *phydev;
	struct module *owner;
	const char *drv_name;
	u32 phy_id;
	bool hooked = false;

	dev = bus_find_device_by_name(&mdio_bus_type, NULL, slot->bus_name);
	if (!dev) {
		pr_warn(DRV_NAME ": %s: MDIO device %s not found\n",
			slot->role, slot->bus_name);
		return -ENODEV;
	}

	/*
	 * Linux 6.12 uses MDIO_DEVICE_FLAG_PHY (1) on struct mdio_device for
	 * PHYs; MDIO_DEVICE_IS_PHY (0x80000000) is the corresponding flag on
	 * struct phy_driver.  Checking the driver flag here rejects every PHY.
	 */
	if (!(to_mdio_device(dev)->flags & MDIO_DEVICE_FLAG_PHY)) {
		pr_warn(DRV_NAME ": %s: %s is not an MDIO PHY device (flags=0x%x)\n",
			slot->role, slot->bus_name, to_mdio_device(dev)->flags);
		put_device(dev);
		return -ENODEV;
	}

	phydev = to_phy_device(dev);
	if (!is_rtl8221b_phy(phydev)) {
		pr_warn(DRV_NAME ": %s: %s is not RTL8221B C45 (is_c45=%d id=0x%08x)\n",
			slot->role, slot->bus_name, phydev->is_c45,
			phydev->c45_ids.device_ids[1]);
		put_device(dev);
		return -ENODEV;
	}

	mutex_lock(&phydev->lock);
	if (!phydev->drv) {
		mutex_unlock(&phydev->lock);
		pr_warn(DRV_NAME ": %s: %s has no bound phy_driver\n",
			slot->role, slot->bus_name);
		put_device(dev);
		return -ENODEV;
	}

	owner = phydev->mdio.dev.driver ? phydev->mdio.dev.driver->owner : NULL;
	if (owner && !try_module_get(owner)) {
		mutex_unlock(&phydev->lock);
		pr_warn(DRV_NAME ": %s: %s underlying driver module is unloading\n",
			slot->role, slot->bus_name);
		put_device(dev);
		return -ENODEV;
	}

	WRITE_ONCE(slot->phydev, phydev);
	slot->orig_drv = phydev->drv;
	slot->orig_owner = owner;
	slot->orig_rate_matching = phydev->rate_matching;
	slot->orig_eee_saved = false;
	slot->eee_touched = false;

	phy_id = phydev->c45_ids.device_ids[1];
	drv_name = phydev->drv->name;
	if (hook_driver) {
		/* struct phy_driver has a const pointer member, so copy via memcpy */
		memcpy(&slot->patched_drv, slot->orig_drv,
		       sizeof(slot->patched_drv));
		slot->patched_drv.config_init = rtl8221b_gl_config_init;
		slot->patched_drv.config_aneg = rtl8221b_gl_config_aneg;
		slot->patched_drv.read_status = rtl8221b_gl_read_status;
		slot->patched_drv.get_rate_matching = rtl8221b_gl_get_rate_matching;
		WRITE_ONCE(phydev->drv, &slot->patched_drv);
		slot->drv_hooked = true;
		hooked = true;
	}
	mutex_unlock(&phydev->lock);

	pr_info(DRV_NAME ": attached %s (%s, id=0x%08x, drv=%s, hooked=%d)\n",
		slot->role, slot->bus_name, phy_id, drv_name, hooked);

	return 0;
}

static void detach_all_slots(unsigned int *restored_cnt,
			     unsigned int *skipped_cnt)
{
	unsigned int restored = 0, skipped = 0;
	int i;

	mutex_lock(&gl_slots_mutex);
	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		struct rtl8221b_gl_slot *slot = &gl_slots[i];
		struct phy_device *phydev = slot->phydev;
		const struct phy_driver *orig_drv;
		struct module *orig_owner;
		bool need_restart = false;
		bool was_active, was_suspended, valid_irq;
		int irq;

		if (!phydev)
			continue;

		mutex_lock(&phydev->lock);
		orig_drv = slot->orig_drv;
		orig_owner = slot->orig_owner;

		if (slot->drv_hooked) {
			if (phydev->drv == &slot->patched_drv)
				WRITE_ONCE(phydev->drv, orig_drv);
			slot->drv_hooked = false;
		}
		phydev->rate_matching = slot->orig_rate_matching;

		valid_irq = phy_interrupt_is_valid(phydev);
		irq = phydev->irq;
		was_suspended = phydev->suspended;
		was_active = !was_suspended && phydev->state != PHY_DOWN &&
			     phydev->state != PHY_HALTED;

		if (was_active)
			pr_warn(DRV_NAME ": %s: unloading while PHY is active (state=%s); prefer 'ip link set %s down' before rmmod\n",
				slot->role, gl_phy_state_str(phydev->state),
				slot->ifname);

		if (probe_phy_mdio_alive(phydev, NULL)) {
			if (was_suspended && orig_drv && orig_drv->resume)
				orig_drv->resume(phydev);

			phy_modify_mmd(phydev, MDIO_MMD_VEND2,
				       RTL_VND2_GIGA_LITE_CTRL,
				       RTL_VND2_GIGA_LITE_EN, 0);
			phy_modify_mmd(phydev, MDIO_MMD_VEND2,
				       RTL_VND2_EXT_LITE_CTRL,
				       RTL_VND2_EXT_LITE_2G5_EN, 0);

			if (slot->eee_touched && slot->orig_eee_saved) {
				phy_modify_mmd(phydev, MDIO_MMD_VEND2,
					       RTL_VND2_AN_EEE_ADV,
					       MDIO_EEE_100TX | MDIO_EEE_1000T,
					       slot->orig_eee_adv);
				phy_modify_mmd(phydev, MDIO_MMD_VEND2,
					       RTL_VND2_AN_EEE_ADV2,
					       MDIO_EEE_2_5GT,
					       slot->orig_eee_adv2);
				phy_modify_mmd(phydev, MDIO_MMD_VEND2,
					       RTL_VND2_GIGA_LITE_CTRL,
					       RTL_VND2_GIGA_LITE_EEE_BIT,
					       slot->orig_gl_eee_bit);
				slot->eee_touched = false;
			}

			if (READ_ONCE(serdes_mode) >= 0) {
				if (orig_drv && orig_drv->config_init)
					orig_drv->config_init(phydev);
				else
					phy_modify_mmd(phydev, MDIO_MMD_VEND1,
						       RTL_VND1_SERDES_OPTION,
						       RTL_VND1_SERDES_OPTION_MASK,
						       RTL_VND1_SERDES_OPT_2500X_SGMII);
			}

			phydev->rate_matching = slot->orig_rate_matching;

			if (was_suspended && orig_drv && orig_drv->suspend) {
				orig_drv->suspend(phydev);
				need_restart = false;
			} else if (was_active) {
				need_restart = true;
			}

			restored++;
		} else {
			skipped++;
		}
		mutex_unlock(&phydev->lock);

		if (need_restart)
			phy_restart_aneg(phydev);

		/* Ensure lockless phylib IRQ/RCU readers see orig_drv before free */
		if (valid_irq && irq > 0)
			synchronize_irq(irq);
		synchronize_rcu();

		slot->orig_drv = NULL;
		slot->orig_owner = NULL;
		WRITE_ONCE(slot->phydev, NULL);

		if (orig_owner)
			module_put(orig_owner);
		put_device(&phydev->mdio.dev);
	}
	mutex_unlock(&gl_slots_mutex);

	if (restored_cnt)
		*restored_cnt = restored;
	if (skipped_cnt)
		*skipped_cnt = skipped;
}

static int __init rtl8221b_gl_init(void)
{
	unsigned long flags;
	int attached = 0;
	int i, ret;

	mutex_lock(&gl_slots_mutex);
	for (i = 0; i < RTL_MAX_SLOTS; i++) {
		if (!(phy_mask & BIT(i)))
			continue;
		if (attach_slot(&gl_slots[i]) == 0)
			attached++;
	}
	mutex_unlock(&gl_slots_mutex);

	if (attached == 0) {
		pr_err(DRV_NAME ": no RTL8221B PHY devices attached (phy_mask=0x%x)\n",
		       phy_mask);
		return -ENODEV;
	}

	reapply_slots(phy_mask, true);

	if (!hook_driver) {
		ret = register_netdevice_notifier(&gl_netdev_nb);
		if (ret)
			pr_warn(DRV_NAME ": register_netdevice_notifier failed: %d\n",
				ret);
		else
			gl_notifier_registered = true;
	}

	gl_proc_entry = proc_create_single(DRV_NAME, 0444, NULL, gl_proc_show);
	if (!gl_proc_entry)
		pr_warn(DRV_NAME ": failed to create /proc/%s\n", DRV_NAME);

	spin_lock_irqsave(&gl_work_lock, flags);
	gl_initialized = true;
	spin_unlock_irqrestore(&gl_work_lock, flags);

	pr_info(DRV_NAME ": initialized (%d PHY(s), giga_lite=%d, lite_2g5=%d, eee_mode=%d, serdes_mode=%d, lite_mac_speed=%d, hook_driver=%d)\n",
		attached, READ_ONCE(giga_lite), READ_ONCE(lite_2g5),
		READ_ONCE(eee_mode), READ_ONCE(serdes_mode),
		READ_ONCE(lite_mac_speed), hook_driver);
	return 0;
}

static void __exit rtl8221b_gl_exit(void)
{
	unsigned int restored = 0, skipped = 0;
	unsigned long flags;

	/* Block new sysfs/notifier work scheduling before cancelling pending work */
	spin_lock_irqsave(&gl_work_lock, flags);
	gl_initialized = false;
	gl_pending_mask = 0;
	spin_unlock_irqrestore(&gl_work_lock, flags);

	if (gl_proc_entry) {
		proc_remove(gl_proc_entry);
		gl_proc_entry = NULL;
	}

	if (gl_notifier_registered) {
		unregister_netdevice_notifier(&gl_netdev_nb);
		gl_notifier_registered = false;
	}

	cancel_delayed_work_sync(&gl_reapply_work);

	detach_all_slots(&restored, &skipped);
	pr_info(DRV_NAME ": unloaded (restored=%u, skipped_reset=%u)\n",
		restored, skipped);
}

module_init(rtl8221b_gl_init);
module_exit(rtl8221b_gl_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("gigalite-mt6000");
MODULE_DESCRIPTION("Realtek RTL8221B-VB-CG Giga-Lite (500M 2-pair) support module for GL-MT6000");
MODULE_VERSION("1.0");
