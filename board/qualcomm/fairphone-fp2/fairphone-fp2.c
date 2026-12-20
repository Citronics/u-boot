// SPDX-License-Identifier: GPL-2.0+
/*
 * Fairphone 2
 */

#include <command.h>
#include <dm.h>
#include <env.h>
#include <malloc.h>
#include <version.h>
#include <dm/device-internal.h>
#include <dm/uclass-internal.h>
#include <fdt_support.h>
#include <init.h>
#include <log.h>
#include <asm/io.h>
#include <linux/bitops.h>
#include <linux/libfdt.h>
#include <power/pmic.h>
#include <usb.h>
#include <vsprintf.h>

/* MMCC: power domain and bus clock of the display subsystem */
#define MMCC_MDSS_GDSCR		0xfd8c2304
#define GDSC_PWR_ON		BIT(31)
#define MMCC_MDSS_AHB_CBCR	0xfd8c2308
#define CBCR_CLK_OFF		BIT(31)

/* CTL0 of the MDP in MDSS 1.2 */
#define MDP5_CTL0_TOP		0xfd900614
#define CTL_TOP_CMD_MODE	BIT(17)

/*
 * LK only powers and clocks the display subsystem when it drives a panel,
 * e.g. not on a bare mainboard. Reading its registers otherwise hangs the
 * bus and resets the phone.
 */
static bool fp2_display_on(void)
{
	return (readl(MMCC_MDSS_GDSCR) & GDSC_PWR_ON) &&
	       !(readl(MMCC_MDSS_AHB_CBCR) & CBCR_CLK_OFF);
}

void qcom_board_init(void)
{
	struct udevice *dev;

	if (fp2_display_on())
		return;

	log_info("Display: not set up by LK, console on serial only\n");
	if (!uclass_find_first_device(UCLASS_VIDEO, &dev) && dev)
		device_unbind(dev);
}

/* PM8941 MISC: real time state of the USB ID line, high while floating */
#define PM8941_MISC_INT_RT_STS	0x910
#define USB_ID_RT_STS		BIT(0)

/* An OTG adapter grounds the USB ID line: the phone is the USB host */
static bool fp2_usb_id_grounded(void)
{
	struct udevice *pmic;
	int val;

	if (uclass_get_device_by_name(UCLASS_PMIC, "pm8941@0", &pmic))
		return false;

	val = pmic_reg_read(pmic, PM8941_MISC_INT_RT_STS);

	return val >= 0 && !(val & USB_ID_RT_STS);
}

/* PM8941 SMBB charger: battery presence */
#define PM8941_SMBB_BAT_PRES_STATUS	0x1208
#define BAT_PRES_STATUS_PRESENT		BIT(7)

/*
 * Returns "1" for a battery, NULL for none, "unknown" when the charger cannot
 * be read: an unknown battery is treated as present (phone tree, phone
 * charger floor), as the phone is the setup where a wrong guess costs least.
 */
static const char *fp2_battery(void)
{
	struct udevice *pmic;
	int ret, val;

	ret = uclass_get_device_by_name(UCLASS_PMIC, "pm8941@0", &pmic);
	val = ret ?: pmic_reg_read(pmic, PM8941_SMBB_BAT_PRES_STATUS);
	if (val < 0) {
		log_err("Battery: presence unknown (%d)\n", val);
		return "unknown";
	}

	return val & BAT_PRES_STATUS_PRESENT ? "1" : NULL;
}

/*
 * The OS image holds a device tree for each setup, in the directory the
 * "fdtdir" of its extlinux.conf names: the phone one, and one for the
 * Limeboard carrier, which has no battery and no panel.
 */
#define FP2_FDT_PHONE	"qcom-msm8974pro-fairphone-fp2.dtb"
#define FP2_FDT_CARRIER	"qcom-msm8974pro-fairphone-fp2-rig.dtb"

static void fp2_set_phone(void)
{
	env_set("carrier", NULL);
	env_set("carrier_rev", NULL);
	env_set("fdtfile", FP2_FDT_PHONE);
}

/*
 * A saved environment holds all the variables of the U-Boot that saved it,
 * its boot commands included: kept across an update, it would boot the way
 * the older U-Boot did. An environment saved by another U-Boot, or never
 * saved, is reset to the defaults of this one and saved, keeping only what
 * the OS and the user set: the boot counting state Linux writes with
 * fw_setenv, the label to boot and the USB role.
 */
static const char *const fp2_env_keep[] = {
	"bootcount", "upgrade_available", "pxe_label_override", "usb_mode",
	"bootdelay",
};

int misc_init_r(void)
{
	char *keep[ARRAY_SIZE(fp2_env_keep)];
	const char *saved_by = env_get("citronics_env");
	int i;

	if (saved_by && !strcmp(saved_by, PLAIN_VERSION))
		return 0;

	for (i = 0; i < ARRAY_SIZE(fp2_env_keep); i++) {
		const char *val = env_get(fp2_env_keep[i]);

		keep[i] = val ? strdup(val) : NULL;
	}

	env_set_default(NULL, 0);

	for (i = 0; i < ARRAY_SIZE(fp2_env_keep); i++) {
		if (keep[i])
			env_set(fp2_env_keep[i], keep[i]);
		free(keep[i]);
	}
	env_set("citronics_env", PLAIN_VERSION);

	log_info("Environment: not saved by this U-Boot, reset to its defaults\n");
	if (env_save())
		log_err("Environment: could not be saved\n");

	return 0;
}

/*
 * In its Default mode, the Limeboard carrier grounds the USB ID line and
 * puts its hub, a LAN9514, on the micro-USB port; its I/O microcontroller
 * sits behind the hub. The hub alone identifies the carrier, unless a
 * battery is fitted: then the phone only borrows the carrier's hub.
 */
#define LAN9514_VID	0x0424
#define LAN9514_PID	0x9514

struct fp2_carrier_scan {
	bool hub;
	struct usb_device *io;
};

static void fp2_carrier_walk(struct udevice *hub, bool root,
			     struct fp2_carrier_scan *scan)
{
	struct udevice *dev;

	device_foreach_child(dev, hub) {
		struct usb_device *udev;

		if (!device_active(dev))
			continue;

		switch (device_get_uclass_id(dev)) {
		case UCLASS_BLK:
		case UCLASS_BOOTDEV:
		case UCLASS_USB_EMUL:
			continue;
		default:
			break;
		}

		udev = dev_get_parent_priv(dev);
		if (!udev)
			continue;

		if (root && udev->descriptor.idVendor == LAN9514_VID &&
		    udev->descriptor.idProduct == LAN9514_PID)
			scan->hub = true;

		if (!strcmp(udev->mf, "Citronics") &&
		    !strcmp(udev->prod, "Limeboard I/O"))
			scan->io = udev;

		if (device_get_uclass_id(dev) == UCLASS_USB_HUB)
			fp2_carrier_walk(dev, false, scan);
	}
}

static int do_fp2_carrier(struct cmd_tbl *cmdtp, int flag, int argc,
			  char *const argv[])
{
	struct fp2_carrier_scan scan = {};
	struct udevice *bus, *root;

	fp2_set_phone();

	for (uclass_find_first_device(UCLASS_USB, &bus);
	     bus;
	     uclass_find_next_device(&bus)) {
		if (!device_active(bus))
			continue;

		device_find_first_child(bus, &root);
		if (root && device_active(root))
			fp2_carrier_walk(root, true, &scan);
	}

	if (scan.hub && env_get("battery")) {
		log_info("Carrier: hub %04x:%04x, but a battery is fitted or unknown: phone\n",
			 LAN9514_VID, LAN9514_PID);
	} else if (scan.hub) {
		env_set("carrier", "limeboard");
		env_set("fdtfile", FP2_FDT_CARRIER);
		log_info("Carrier: Limeboard (hub %04x:%04x)\n",
			 LAN9514_VID, LAN9514_PID);
	}

	if (scan.io) {
		char rev[5];

		snprintf(rev, sizeof(rev), "%04x",
			 scan.io->descriptor.bcdDevice);
		env_set("carrier_rev", rev);
		log_info("Carrier: %s %s, revision %s, serial %s\n",
			 scan.io->mf, scan.io->prod, rev, scan.io->serial);
	}

	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(fp2_carrier, 1, 0, do_fp2_carrier,
	   "detect the carrier board on USB and choose the device tree",
	   "\n"
	   "  sets fdtfile, carrier and carrier_rev from the USB devices found\n"
	   "  by \"usb start\"");

/*
 * Variables describing this boot only, which a saved environment must not
 * carry over: without a display, the environment skips the key menu meant
 * for the screen; the USB role decides the boot order; the userdata block
 * map is created again; the setup (battery, carrier) chooses the device
 * tree, the phone one until a carrier is found.
 */
void qcom_late_init(void)
{
	const char *battery = fp2_battery();

	env_set("headless", fp2_display_on() ? NULL : "1");
	env_set("usb_id_host", fp2_usb_id_grounded() ? "1" : NULL);
	env_set("ud_dev", NULL);
	env_set("battery", battery);
	fp2_set_phone();

	if (!battery || !strcmp(battery, "1"))
		log_info("Battery: %s\n", battery ? "present" : "absent");
}

/*
 * The Fairphone 2 has either an OTM1902B command mode panel or an S6D6FA1
 * video mode one, both described by the generic "fairphone,fp2-panel" node
 * of the Linux device tree. Like lk2nd, give the OS the compatible of the
 * panel LK set up, which the mode of the display controller tells apart.
 */
static int fp2_fixup_panel(void *blob)
{
	const char *panel;
	u32 top;
	int node;

	node = fdt_node_offset_by_compatible(blob, -1, "fairphone,fp2-panel");
	if (node < 0 || !fp2_display_on())
		return 0;

	top = readl(MDP5_CTL0_TOP);
	if (!top)
		return 0;

	if (top & CTL_TOP_CMD_MODE)
		panel = "fairphone,fp2-panel-otm1902b";
	else
		panel = "fairphone,fp2-panel-s6d6fa1";

	log_info("Panel: %s\n", panel);

	return fdt_setprop_string(blob, node, "compatible", panel);
}

/*
 * The WCNSS has no address of its own: the bootloader gives the WLAN and
 * Bluetooth nodes one, without which Linux cannot bring wlan0 up. Like
 * lk2nd, derive stable, locally administered addresses from the serial
 * number (02:00:<serial> for WLAN, 02:01:<serial> for Bluetooth, whose
 * property is least significant byte first).
 */
static int fp2_fixup_wcnss(void *blob)
{
	const char *serial = env_get("serial#");
	u8 mac[6], bd[6];
	u32 sn;
	int node, ret, i;

	if (!serial)
		return 0;

	sn = hextoul(serial, NULL);
	mac[0] = 0x02;
	mac[1] = 0x00;
	mac[2] = sn >> 24;
	mac[3] = sn >> 16;
	mac[4] = sn >> 8;
	mac[5] = sn;

	node = fdt_node_offset_by_compatible(blob, -1, "qcom,wcnss-wlan");
	if (node >= 0) {
		ret = fdt_setprop(blob, node, "local-mac-address", mac, sizeof(mac));
		if (ret)
			return ret;
	}

	mac[1] = 0x01;
	for (i = 0; i < sizeof(bd); i++)
		bd[i] = mac[sizeof(mac) - 1 - i];

	node = fdt_node_offset_by_compatible(blob, -1, "qcom,wcnss-bt");
	if (node >= 0)
		return fdt_setprop(blob, node, "local-bd-address", bd, sizeof(bd));

	return 0;
}

/*
 * Both device trees of the OS image describe the panel on DSI0. Enable the
 * display subsystem, DSI0 and its PHY when LK set up a panel, and disable
 * them otherwise, whichever tree was loaded.
 */
static int fp2_fixup_display(void *blob)
{
	enum fdt_status status;
	const fdt32_t *phys;
	int mdss, dsi, phy, ret;

	status = fp2_display_on() ? FDT_STATUS_OKAY : FDT_STATUS_DISABLED;

	mdss = fdt_node_offset_by_compatible(blob, -1, "qcom,mdss");
	if (mdss < 0)
		return 0;

	/*
	 * Writing a status can resize it ("okay" <-> "disabled") and move
	 * every later node: look DSI0 up only after the MDSS write.
	 */
	ret = fdt_set_node_status(blob, mdss, status);
	if (ret)
		return ret;

	/* DSI0 comes first among the DSI controllers of the MDSS */
	fdt_for_each_subnode(dsi, blob, mdss) {
		if (!fdt_node_check_compatible(blob, dsi, "qcom,mdss-dsi-ctrl"))
			break;
	}
	if (dsi < 0)
		return 0;

	ret = fdt_set_node_status(blob, dsi, status);
	if (ret)
		return ret;

	phys = fdt_getprop(blob, dsi, "phys", NULL);
	if (!phys)
		return 0;

	phy = fdt_node_offset_by_phandle(blob, fdt32_to_cpu(*phys));
	if (phy < 0)
		return 0;

	return fdt_set_node_status(blob, phy, status);
}

/*
 * The charger folds the USB input back when it falls to its minimum input
 * voltage, 4.45 V in the phone device tree. Without a battery to cover the
 * deficit, the supply of the whole phone collapses: lower the floor to the
 * 4.3 V of the carrier device tree.
 */
#define FP2_MIN_INPUT_UV_NO_BATTERY	4300000

static int fp2_fixup_charger(void *blob)
{
	int node;

	if (env_get("battery") || env_get("carrier"))
		return 0;

	node = fdt_node_offset_by_compatible(blob, -1, "qcom,pm8941-charger");
	if (node < 0)
		return 0;

	return fdt_setprop_u32(blob, node, "qcom,minimum-input-voltage",
			       FP2_MIN_INPUT_UV_NO_BATTERY);
}

/*
 * Tell the OS the setup U-Boot detected; "citronics.carrier=" also marks
 * a device tree chosen by U-Boot.
 */
static int fp2_fixup_bootargs(void *blob)
{
	const char *carrier = env_get("carrier");
	const char *args;
	char *buf;
	int node, len, ret;

	node = fdt_find_or_add_subnode(blob, 0, "chosen");
	if (node < 0)
		return node;

	args = fdt_getprop(blob, node, "bootargs", NULL);
	if (!args)
		args = "";
	if (strstr(args, "citronics.carrier="))
		return 0;

	len = strlen(args) + 128;
	buf = malloc(len);
	if (!buf)
		return -FDT_ERR_NOSPACE;

	snprintf(buf, len,
		 "%s%scitronics.carrier=%s citronics.battery=%s citronics.display=%d",
		 args, *args ? " " : "", carrier ?: "none",
		 env_get("battery") ?: "0", fp2_display_on());
	ret = fdt_setprop_string(blob, node, "bootargs", buf);
	free(buf);

	return ret;
}

int ft_board_setup(void *blob, struct bd_info *bd)
{
	int ret;

	ret = fp2_fixup_wcnss(blob);
	if (ret)
		return ret;

	ret = fp2_fixup_panel(blob);
	if (ret)
		return ret;

	ret = fp2_fixup_display(blob);
	if (ret)
		return ret;

	ret = fp2_fixup_charger(blob);
	if (ret)
		return ret;

	return fp2_fixup_bootargs(blob);
}
