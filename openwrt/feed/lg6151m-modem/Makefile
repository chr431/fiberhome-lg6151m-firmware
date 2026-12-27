include $(TOPDIR)/rules.mk

PKG_NAME:=lg6151m-modem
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

define Package/lg6151m-modem
  SECTION:=net
  CATEGORY:=Network
  TITLE:=LG6151M MT6990 5G modem stack (lg6151m-modemd, mdboot, rpcd, mdfs, netifd proto)
  DEPENDS:=@(TARGET_mediatek_mt6990)
endef

LG_MODEM_INC := \
	-I$(LG_REPO_ROOT)/src/common \
	-I$(LG_REPO_ROOT)/src/libmipc \
	-I$(LG_REPO_ROOT)/src/lg6151m-modemd \
	-I$(LG_REPO_ROOT)/src/lg6151m-mdboot \
	-I$(LG_REPO_ROOT)/src/lg6151m-rpcd \
	-I$(LG_REPO_ROOT)/src/lg6151m-mdfs

LG_MODEM_CFLAGS := -std=c11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Werror -DLG_SINK_V6 $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -fPIE -fstack-protector-strong
LG_MODEM_LDFLAGS := $(TARGET_LDFLAGS) -pie -Wl,--gc-sections -Wl,-z,relro,-z,now

define Build/Compile
	mkdir -p $(PKG_BUILD_DIR)
	$(TARGET_CC) $(LG_MODEM_CFLAGS) $(LG_MODEM_INC) $(LG_MODEM_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-modemd \
		$(LG_REPO_ROOT)/src/common/lg_sink_v6.c $(LG_REPO_ROOT)/src/common/lg_util.c $(LG_REPO_ROOT)/src/common/lg_json.c \
		$(LG_REPO_ROOT)/src/libmipc/mipc_ccci.c $(LG_REPO_ROOT)/src/libmipc/mipc_chan.c \
		$(LG_REPO_ROOT)/src/libmipc/mipc_datacall.c $(LG_REPO_ROOT)/src/libmipc/mipc_frame.c \
		$(LG_REPO_ROOT)/src/libmipc/mipc_port.c \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/lg6151m-modemd.c $(LG_REPO_ROOT)/src/lg6151m-modemd/modemd_doc_cli.c \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/modemd_sms.c $(LG_REPO_ROOT)/src/lg6151m-modemd/modemd_query.c \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/modem_fsm.c $(LG_REPO_ROOT)/src/lg6151m-modemd/modemdoc.c \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/netagent.c $(LG_REPO_ROOT)/src/lg6151m-modemd/netagent_run.c \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/mdsvc.c $(LG_REPO_ROOT)/src/lg6151m-modemd/sms.c $(LG_REPO_ROOT)/src/lg6151m-modemd/sms_pdu.c
	$(TARGET_CC) $(LG_MODEM_CFLAGS) $(LG_MODEM_INC) $(LG_MODEM_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-modem-nvram \
		$(LG_REPO_ROOT)/src/lg6151m-modemd/nvram_ready.c $(LG_REPO_ROOT)/src/lg6151m-modemd/nvram_ready_main.c
	$(TARGET_CC) $(LG_MODEM_CFLAGS) $(LG_MODEM_INC) $(LG_MODEM_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-mdboot \
		$(LG_REPO_ROOT)/src/lg6151m-mdboot/mdboot.c $(LG_REPO_ROOT)/src/lg6151m-mdboot/ccb.c \
		$(LG_REPO_ROOT)/src/lg6151m-mdboot/monitor.c $(LG_REPO_ROOT)/src/lg6151m-mdboot/lg6151m-mdboot.c
	$(TARGET_CC) $(LG_MODEM_CFLAGS) -pthread $(LG_MODEM_INC) $(LG_MODEM_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-rpcd \
		$(LG_REPO_ROOT)/src/common/lg_ccci.c $(LG_REPO_ROOT)/src/common/port_write.c \
		$(LG_REPO_ROOT)/src/lg6151m-rpcd/rpc_msg.c $(LG_REPO_ROOT)/src/lg6151m-rpcd/drdi.c $(LG_REPO_ROOT)/src/lg6151m-rpcd/lg6151m-rpcd.c
	$(TARGET_CC) $(LG_MODEM_CFLAGS) -pthread $(LG_MODEM_INC) $(LG_MODEM_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/lg6151m-mdfs \
		$(LG_REPO_ROOT)/src/common/lg_ccci.c $(LG_REPO_ROOT)/src/lg6151m-mdfs/fs_msg.c \
		$(LG_REPO_ROOT)/src/lg6151m-mdfs/fs_serve.c $(LG_REPO_ROOT)/src/lg6151m-mdfs/fs_serve_dir.c \
		$(LG_REPO_ROOT)/src/lg6151m-mdfs/fs_serve_find.c $(LG_REPO_ROOT)/src/lg6151m-mdfs/fs_binregion.c \
		$(LG_REPO_ROOT)/src/common/port_write.c $(LG_REPO_ROOT)/src/lg6151m-mdfs/lg6151m-mdfs.c
endef

define Package/lg6151m-modem/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-modemd $(1)/usr/sbin/lg6151m-modemd
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-modem-nvram $(1)/usr/sbin/lg6151m-modem-nvram
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-mdboot $(1)/usr/sbin/lg6151m-mdboot
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-rpcd $(1)/usr/sbin/lg6151m-rpcd
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/lg6151m-mdfs $(1)/usr/sbin/lg6151m-mdfs
	$(INSTALL_BIN) ./files/lg6151m-modem-up $(1)/usr/sbin/lg6151m-modem-up
	$(INSTALL_BIN) ./files/lg6151m-modem-redial $(1)/usr/sbin/lg6151m-modem-redial
	$(INSTALL_BIN) ./files/lg6151m-md-crash-dump $(1)/usr/sbin/lg6151m-md-crash-dump
	$(INSTALL_BIN) ./files/lg6151m-md-recovered $(1)/usr/sbin/lg6151m-md-recovered
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/lg6151m_modem.init $(1)/etc/init.d/lg6151m_modem
	$(INSTALL_DIR) $(1)/lib/netifd/proto
	$(INSTALL_BIN) ./files/lg6151m_5g.sh $(1)/lib/netifd/proto/lg6151m_5g.sh
	$(INSTALL_DIR) $(1)/lib/upgrade/keep.d
	$(INSTALL_DATA) ./files/lg6151m-modem.keep $(1)/lib/upgrade/keep.d/lg6151m-modem
endef

$(eval $(call BuildPackage,lg6151m-modem))
