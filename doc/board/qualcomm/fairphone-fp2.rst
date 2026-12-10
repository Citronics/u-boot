.. SPDX-License-Identifier: GPL-2.0+
.. sectionauthor:: Marc Lainez <marc.lainez@gmail.com>

Fairphone 2
===========

The Fairphone 2 is a smartphone based on the 32-bit Qualcomm MSM8974AB
(Snapdragon 801) SoC, with 2 GiB of RAM and 32 GiB of eMMC.

U-Boot runs as a second stage bootloader, in the place lk2nd usually has on
this phone: the stock LK bootloader loads it from the ``boot`` partition as an
Android boot image, like a 32-bit Linux kernel.

U-Boot reuses what LK leaves running: the display, the eMMC and the PMICs.
It drives the eMMC, the PM8941 keys, the display console (through the MDP
pipe LK scans out, including command mode panels) and USB in device and
host mode.

Building
--------

::

  $ export CROSS_COMPILE=<armv7 toolchain prefix>
  $ make O=.output fairphone-fp2_defconfig
  $ make O=.output -j$(nproc)

``u-boot.bin`` starts with a zImage header whose end address field points
right after the code, where the device tree is appended. LK finds the device
tree there, as it does for a zImage with an appended device tree. Pack it
into an Android boot image loaded at ``0x8000``, with the device tree copied
to ``0x01e00000``::

  $ printf '\0' > .output/ramdisk.img
  $ mkbootimg --kernel .output/u-boot.bin --ramdisk .output/ramdisk.img \
        --base 0x00000000 --kernel_offset 0x00008000 \
        --ramdisk_offset 0x02000000 --tags_offset 0x01e00000 \
        --pagesize 2048 --output u-boot-fp2.img

The device tree carries the ``qcom,msm-id`` and ``qcom,board-id`` values the
stock LK uses to select it.

Most units have no reachable UART. ``board/qualcomm/debug-msm8974.config``
keeps the console in a RAM buffer instead, which the previous bootloader can
read back after a warm reset (``fastboot oem debug readl`` in lk2nd).

Installation
------------

The bootloader has to be unlocked. Try U-Boot from RAM first, from the
fastboot mode of LK::

  $ fastboot boot u-boot-fp2.img

Then install it to the boot partition::

  $ fastboot flash boot u-boot-fp2.img

Usage
-----

The console is on the display, cleared when U-Boot starts, and on the debug
UART pads (BLSP1 UART2, 115200 8N1, set up by LK). Pressing a key on the UART
during the three second boot delay stops autoboot at the U-Boot prompt. In
menus, Volume Up and Volume Down move and Power selects.

USB host mode works with a powered hub (the phone does not supply VBUS): a
USB Ethernet dongle (ASIX AX88772/AX88179, Realtek RTL8152/8153, SMSC95xx,
MCS7830) is found by ``usb start``, then ``dhcp`` and ``tftpboot`` can be
used, e.g. ``tftpboot ${kernel_addr_r} zImage``.

``saveenv`` stores the environment, in two copies, at the end of the
``boot`` partition, after the U-Boot image. Flashing U-Boot keeps it,
erasing ``boot`` clears it. An environment saved by another build of U-Boot,
or never saved, is reset to the built-in one at boot and saved, keeping only
``bootcount``, ``upgrade_available``, ``pxe_label_override``, ``usb_mode``
and ``bootdelay``: a U-Boot update never boots with the commands of the
previous one. ``citronics_env`` names the build that saved it. Linux reads
and writes it with ``fw_printenv`` and ``fw_setenv`` (libubootenv), at the
offsets of the two copies in the ``boot`` partition: its size minus
``0x20000`` and minus ``0x40000``, ``0x20000`` bytes each.

Boot counting lets the operating system try an update. With
``upgrade_available=1``, each boot increments ``bootcount``, saved, and
starts the watchdog (30 s, then fed by Linux's ``qcom_wdt``). The watchdog
barely counts while the CPUs idle: it resets a kernel that hangs with a CPU
running. For the other hangs, an ``extlinux.conf`` label can arm Linux's
softdog with ``softdog.soft_active_on_boot=${upgrade_available}``, which
U-Boot expands. Past
``bootlimit`` (2) attempts, ``altbootcmd`` boots the ``extlinux.conf`` label
``previous`` instead of the default one. The operating system sets
``upgrade_available=1 bootcount=0`` with an update and
``upgrade_available=0`` once it has booted. Without ``upgrade_available``,
nothing is counted and the watchdog stays off.

On a board without a panel LK leaves the display subsystem off: U-Boot then
leaves it alone, sets ``headless=1`` and skips the screen and key menu, only
the boot delay remains on the UART.

Without a key pressed, U-Boot boots the first operating system it finds:

* standard boot (a ``boot.scr``, else an ``extlinux.conf``) on the microSD
  card, then on the first partition of the eMMC, the only one it scans as
  none is marked bootable. When the phone is the USB host, standard boot
  first tries USB storage, then the network (a ``boot.scr`` over TFTP, or a
  PXE ``extlinux`` configuration). A USB disk behind a hub can be missing
  from the first scan after a reboot from Linux, so U-Boot rescans USB up
  to three times while it finds no disk. The USB ID line, grounded by an OTG
  adapter, gives the role; ``usb_mode=host`` or ``usb_mode=device`` forces
  it, e.g. on a carrier board that does not ground ID,
* an image with its own partition table written to the ``userdata``
  partition, booted with the ``boot.scr`` or the ``extlinux.conf`` of its
  first partition. A ``boot.scr`` can choose between A/B slots of that
  image, for instance for RAUC,
* a bare filesystem written to the ``userdata`` partition, booted with its
  ``/boot/boot.scr`` (with the variables standard boot sets: ``devtype``,
  ``devnum``, ``distro_bootpart``, ``prefix``) or, as lk2nd does, its
  ``extlinux.conf``.

If nothing can be booted, the boot menu opens.

During the first five seconds of U-Boot:

* press Volume Up for the boot menu,
* press Volume Down for U-Boot fastboot.

The boot menu offers:

* Boot,
* USB disk (userdata): a USB mass storage device that exposes only the
  ``userdata`` partition, never the whole eMMC with the bootloaders,
* USB fastboot,
* USB serial console (``minicom -D /dev/ttyACM0`` on the host),
* Reboot to bootloader fastboot (LK), Reboot and Power off.

Any key, Power included, leaves the USB disk and fastboot modes and returns
to the menu. Ejecting the disk on the host also ends the USB disk mode.

From the USB serial console, ``run ums_userdata`` and ``run fastboot_usb``
switch USB to the USB disk and fastboot modes, and ``run lk_fastboot``
reboots into the fastboot mode of LK.

Setup detection
---------------

One operating system image boots the phone, with or without a battery or a
panel, and the Limeboard carrier board, which has neither. Its
``extlinux.conf`` names a directory of device trees with ``fdtdir``, and
U-Boot chooses the file in it at every boot, in ``fdtfile``:

* ``qcom-msm8974pro-fairphone-fp2.dtb``, the phone, by default,
* ``qcom-msm8974pro-fairphone-fp2-rig.dtb``, the carrier, when the
  ``fp2_carrier`` command, run after the USB scan of a boot as USB host,
  finds the carrier's hub (a LAN9514, ``0424:9514``) on the micro-USB port
  and no battery is fitted. A battery, or a charger that cannot be read,
  keeps the phone tree.

These variables describe the boot and are set again at every boot, never
kept from a saved environment:

* ``battery``: ``1`` when the PM8941 charger detects a battery, ``unknown``
  when it cannot be read,
* ``carrier``: ``limeboard`` on the carrier, unset otherwise,
* ``carrier_rev``: the ``bcdDevice``, in hexadecimal, of the carrier's I/O
  microcontroller (manufacturer "Citronics", product "Limeboard I/O") when
  present, which never changes the device tree,
* ``fdtfile``.

The boot log shows, e.g.::

  Battery: absent
  Carrier: Limeboard (hub 0424:9514)
  Carrier: Citronics Limeboard I/O, revision 0100, serial <serial>

In the device tree it boots, U-Boot enables the display subsystem, DSI0 and
its PHY when LK set up a panel and disables them otherwise. Without a
battery or a carrier, it lowers the charger's
``qcom,minimum-input-voltage`` to 4.3 V, as on the carrier. It appends the
setup to the kernel command line, which also tells the operating system
that U-Boot chose the device tree::

  citronics.carrier=limeboard|none citronics.battery=0|1|unknown citronics.display=0|1
