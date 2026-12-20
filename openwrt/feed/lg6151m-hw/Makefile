include $(TOPDIR)/rules.mk

PKG_NAME:=lg6151m-hw
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT

include $(INCLUDE_DIR)/package.mk

# The checkout root is resolved from the feed's own link, never spelled: with
# `src-link lg6151m <root>/openwrt/feed`, $(TOPDIR)/feeds/lg6151m is that
# link, so the root is two levels above its target (ADR-0062 decision 5).
# LG_REPO_ROOT in the environment still wins, for a caller that keeps the
# tree somewhere else.
LG_FEED_TARGET := $(realpath $(TOPDIR)/feeds/lg6151m)
LG_REPO_ROOT ?= $(if $(LG_FEED_TARGET),$(abspath $(LG_FEED_TARGET)/../..))
ifeq ($(strip $(LG_REPO_ROOT)),)
$(error cannot resolve the checkout root: $(TOPDIR)/feeds/lg6151m is not this feed and LG_REPO_ROOT is unset)
endif

define Package/lg6151m-hw
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=LG6151M hardware daemons (fan, hwmon, keyd, signal LEDs)
  DEPENDS:=@(TARGET_mediatek_mt6990)
endef

LG_HW_COMMON_SRCS := \
	$(LG_REPO_ROOT)/src/common/lg_util.c \
	$(LG_REPO_ROOT)/src/common/lg_json.c \
	$(LG_REPO_ROOT)/src/common/lg_sink_v6.c

LG_HW_INC := \
	-I$(LG_REPO_ROOT)/src/common \
	-I$(LG_REPO_ROOT)/src/lg6151m-fan \
	-I$(LG_REPO_ROOT)/src/lg6151m-hwmon \
	-I$(LG_REPO_ROOT)/src/lg6151m-keyd \
	-I$(LG_REPO_ROOT)/src/lg6151m-pmic

LG_HW_CFLAGS := -std=c11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror -DLG_SINK_V6 $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -fPIE -fstack-protector-strong
LG_HW_LDFLAGS := $(TARGET_LDFLAGS) -pie -Wl,--gc-sections -Wl,-z,relro,-z,now

define Build/Compile
	mkdir -p $(PKG_BUILD_DIR)
	$(TARGET_CC) $(LG_HW_CFLAGS) $(LG_HW_INC) $(LG_HW_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-fan $(LG_HW_COMMON_SRCS) \
		$(LG_REPO_ROOT)/src/lg6151m-fan/fan_core.c $(LG_REPO_ROOT)/src/lg6151m-fan/lg6151m-fan.c
	$(TARGET_CC) $(LG_HW_CFLAGS) $(LG_HW_INC) $(LG_HW_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-hwmon $(LG_HW_COMMON_SRCS) \
		$(LG_REPO_ROOT)/src/lg6151m-hwmon/hwmon_core.c $(LG_REPO_ROOT)/src/lg6151m-hwmon/lg6151m-hwmon.c
	$(TARGET_CC) $(LG_HW_CFLAGS) $(LG_HW_INC) $(LG_HW_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-keyd $(LG_HW_COMMON_SRCS) \
		$(LG_REPO_ROOT)/src/lg6151m-keyd/key_core.c $(LG_REPO_ROOT)/src/lg6151m-keyd/lg6151m-keyd.c
endef

define Package/lg6151m-hw/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-fan $(1)/usr/sbin/lg6151m-fan
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-hwmon $(1)/usr/sbin/lg6151m-hwmon
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-keyd $(1)/usr/sbin/lg6151m-keyd
	$(INSTALL_BIN) ./files/lg6151m-led $(1)/usr/sbin/lg6151m-led
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/lg6151m_fan.init $(1)/etc/init.d/lg6151m_fan
	$(INSTALL_BIN) ./files/lg6151m_hwmon.init $(1)/etc/init.d/lg6151m_hwmon
	$(INSTALL_BIN) ./files/lg6151m_keyd.init $(1)/etc/init.d/lg6151m_keyd
	$(INSTALL_BIN) ./files/lg6151m_led.init $(1)/etc/init.d/lg6151m_led
endef

$(eval $(call BuildPackage,lg6151m-hw))
