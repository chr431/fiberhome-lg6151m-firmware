include $(TOPDIR)/rules.mk

PKG_NAME:=lg6151m-base-files
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT

include $(INCLUDE_DIR)/package.mk

# Always injected by openwrt/scripts/v6_build_fast.sh from the root VERSION file.
LG_V6_VERSION ?= 0.0.0-dev

LG_FEED_TARGET := $(realpath $(TOPDIR)/feeds/lg6151m)
LG_REPO_ROOT ?= $(if $(LG_FEED_TARGET),$(abspath $(LG_FEED_TARGET)/../..))
ifeq ($(strip $(LG_REPO_ROOT)),)
$(error cannot resolve the checkout root: $(TOPDIR)/feeds/lg6151m is not this feed and LG_REPO_ROOT is unset)
endif

LG_WP_CFLAGS := -std=c11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -fPIE -fstack-protector-strong
LG_WP_LDFLAGS := $(TARGET_LDFLAGS) -pie -Wl,--gc-sections -Wl,-z,relro,-z,now

define Package/lg6151m-base-files
  SECTION:=base
  CATEGORY:=Base system
  TITLE:=LG6151M OpenWrt base-files, security baseline, USB gadget, and WiFi EEPROM
  DEPENDS:=@(TARGET_mediatek_mt6990) +e2fsprogs +openssl-util +libopenssl
endef

define Package/lg6151m-base-files/description
  Board defaults, firewall zones, first-boot credential gate, opt-in forced
  HTTPS manager (HSTS max-age=600), bounded sysupgrade restore, USB gadget
  OOB/bridge management, and MT7992 factory EEPROM staging for FiberHome LG6151M.
endef

define Build/Compile
	mkdir -p $(PKG_BUILD_DIR)
	$(TARGET_CC) $(LG_WP_CFLAGS) -I$(LG_REPO_ROOT)/src/lg6151m-wanprobe $(LG_WP_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-wanprobed \
		$(LG_REPO_ROOT)/src/lg6151m-wanprobe/wanprobe_core.c \
		$(LG_REPO_ROOT)/src/lg6151m-wanprobe/lg6151m-wanprobed.c
	$(TARGET_CC) $(LG_WP_CFLAGS) -pthread -I$(LG_REPO_ROOT)/src/lg6151m-speedtestd $(LG_WP_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-speedtestd \
		$(LG_REPO_ROOT)/src/lg6151m-speedtestd/speedtest_core.c \
		$(LG_REPO_ROOT)/src/lg6151m-speedtestd/lg6151m-speedtestd.c \
		-lssl -lcrypto
endef

define Package/lg6151m-base-files/install
	$(INSTALL_DIR) $(1)/data
	$(INSTALL_DIR) $(1)/vendor/etc/md
	$(INSTALL_DIR) $(1)/etc/board.d
	$(INSTALL_BIN) ./files/etc/board.d/03_lg6151m_network $(1)/etc/board.d/03_lg6151m_network
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/lg6151m $(1)/etc/config/lg6151m
	$(INSTALL_DIR) $(1)/lib/lg6151m
	$(INSTALL_DATA) ./files/lib/lg6151m/common.sh $(1)/lib/lg6151m/common.sh
	$(INSTALL_DIR) $(1)/lib/preinit
	$(INSTALL_DATA) ./files/lib/preinit/82_lg6151m_wifi_eeprom $(1)/lib/preinit/82_lg6151m_wifi_eeprom
	$(INSTALL_DATA) ./files/lib/preinit/83_lg6151m_offload $(1)/lib/preinit/83_lg6151m_offload
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/00-lg6151m-restore $(1)/etc/uci-defaults/00-lg6151m-restore
	$(INSTALL_BIN) ./files/etc/uci-defaults/10-lg6151m-defaults $(1)/etc/uci-defaults/10-lg6151m-defaults
	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./files/lib/upgrade/keep.d/lg6151m-base-files $(1)/lib/upgrade/keep.d/lg6151m-base-files
	$(INSTALL_DIR) $(1)/etc/sysctl.d
	$(INSTALL_DATA) ./files/etc/sysctl.d/99-lg6151m-perf.conf $(1)/etc/sysctl.d/99-lg6151m-perf.conf
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_wifi_eeprom $(1)/etc/init.d/lg6151m_wifi_eeprom
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_usb $(1)/etc/init.d/lg6151m_usb
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_firstboot $(1)/etc/init.d/lg6151m_firstboot
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_https $(1)/etc/init.d/lg6151m_https
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_watchdog $(1)/etc/init.d/lg6151m_watchdog
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_time $(1)/etc/init.d/lg6151m_time
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_wanprobe $(1)/etc/init.d/lg6151m_wanprobe
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_wifi_relay $(1)/etc/init.d/lg6151m_wifi_relay
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_irq $(1)/etc/init.d/lg6151m_irq
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_luci_cache $(1)/etc/init.d/lg6151m_luci_cache
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_pkg_online $(1)/etc/init.d/lg6151m_pkg_online
	$(INSTALL_DIR) $(1)/etc/hotplug.d/ntp
	$(INSTALL_DATA) ./files/etc/hotplug.d/ntp/30-lg6151m-time $(1)/etc/hotplug.d/ntp/30-lg6151m-time
	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/90-lg6151m-wanprobe-dns $(1)/etc/hotplug.d/iface/90-lg6151m-wanprobe-dns
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/95-lg6151m-pkg-online $(1)/etc/hotplug.d/iface/95-lg6151m-pkg-online
	$(INSTALL_DIR) $(1)/etc/hotplug.d/net
	$(INSTALL_DATA) ./files/etc/hotplug.d/net/20-lg6151m-usb $(1)/etc/hotplug.d/net/20-lg6151m-usb
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-wifi-eeprom $(1)/usr/sbin/lg6151m-wifi-eeprom
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-usb-setup $(1)/usr/sbin/lg6151m-usb-setup
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-usb-apply $(1)/usr/sbin/lg6151m-usb-apply
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-offload-apply $(1)/usr/sbin/lg6151m-offload-apply
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-backup-stage $(1)/usr/sbin/lg6151m-backup-stage
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-restore $(1)/usr/sbin/lg6151m-restore
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-pkg $(1)/usr/sbin/lg6151m-pkg
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-pkg-snapshot $(1)/usr/sbin/lg6151m-pkg-snapshot
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-pkg-restore $(1)/usr/sbin/lg6151m-pkg-restore
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-https $(1)/usr/sbin/lg6151m-https
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-firstboot-auth $(1)/usr/sbin/lg6151m-firstboot-auth
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-watchdog $(1)/usr/sbin/lg6151m-watchdog
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-time $(1)/usr/sbin/lg6151m-time
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-wanprobe $(1)/usr/sbin/lg6151m-wanprobe
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-wanprobed $(1)/usr/sbin/lg6151m-wanprobed
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-speedtestd $(1)/usr/sbin/lg6151m-speedtestd
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-speedtest-ctl $(1)/usr/sbin/lg6151m-speedtest-ctl
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-egress $(1)/usr/sbin/lg6151m-egress
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-wifi-relay $(1)/usr/sbin/lg6151m-wifi-relay
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-irq $(1)/usr/sbin/lg6151m-irq
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-luci-cache-bust $(1)/usr/sbin/lg6151m-luci-cache-bust
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-health $(1)/usr/sbin/lg6151m-health
	$(INSTALL_DIR) $(1)/usr/libexec/platform
	$(INSTALL_BIN) ./files/usr/libexec/platform/packet-steering.sh $(1)/usr/libexec/platform/packet-steering.sh
	$(INSTALL_DIR) $(1)/www/cgi-bin
	$(INSTALL_BIN) ./files/www/cgi-bin/lg6151m-firstboot $(1)/www/cgi-bin/lg6151m-firstboot
	$(INSTALL_DIR) $(1)/usr/share/ucode/luci/plugins/auth/login
	$(INSTALL_DATA) ./files/usr/share/ucode/luci/plugins/auth/login/00000000000000000000000000006151.uc $(1)/usr/share/ucode/luci/plugins/auth/login/00000000000000000000000000006151.uc
	$(INSTALL_DIR) $(1)/usr/share/ucode/lg6151m
	$(INSTALL_DATA) ./files/usr/share/ucode/lg6151m/redirect308.uc $(1)/usr/share/ucode/lg6151m/redirect308.uc
	printf '{"version": "%s", "board": "fiberhome,lg6151m"}\n' "$(LG_V6_VERSION)" > $(1)/etc/lg6151m-release
endef

$(eval $(call BuildPackage,lg6151m-base-files))
