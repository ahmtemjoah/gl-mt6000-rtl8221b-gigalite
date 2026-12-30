# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=rtl8221b-gigalite
PKG_VERSION:=1.0
PKG_RELEASE:=1

PKG_BUILD_DIR:=$(KERNEL_BUILD_DIR)/$(PKG_NAME)

include $(INCLUDE_DIR)/package.mk

define KernelPackage/rtl8221b-gigalite
  SECTION:=kernel
  CATEGORY:=Kernel modules
  SUBMENU:=Network Devices
  TITLE:=Realtek RTL8221B Giga-Lite (500M 2-pair) helper module
  DEPENDS:=@TARGET_mediatek_filogic
  FILES:=$(PKG_BUILD_DIR)/rtl8221b_gigalite.ko
  AUTOLOAD:=$(call AutoLoad,45,rtl8221b_gigalite)
endef

define KernelPackage/rtl8221b-gigalite/description
  Out-of-tree kernel module for GL.iNet GL-MT6000 (RTL8221B-VB-CG PHY) on
  OpenWrt 25.12.x (Linux 6.12) that enables Realtek Giga-Lite (500Mbps over
  2-pair UTP) and decodes non-standard PHYSR speed codes for MediaTek MAC/PCS.
endef

define KernelPackage/rtl8221b-gigalite/conffiles
/etc/modules.d/45-rtl8221b-gigalite
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C "$(LINUX_DIR)" \
		$(KERNEL_MAKE_FLAGS) \
		M="$(PKG_BUILD_DIR)" \
		EXTRA_CFLAGS="-Wall -Werror" \
		modules
endef

$(eval $(call KernelPackage,rtl8221b-gigalite))
