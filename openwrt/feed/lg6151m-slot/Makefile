include $(TOPDIR)/rules.mk

PKG_NAME:=lg6151m-slot
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT

include $(INCLUDE_DIR)/package.mk

define Package/lg6151m-slot
  SECTION:=utils
  CATEGORY:=Base system
  TITLE:=LG6151M A/B slot control, boot-done handshake, trial rollback, and per-slot overlay
  DEPENDS:=@(TARGET_mediatek_mt6990) +lg6151m-base-files +usign +e2fsprogs
endef

define Package/lg6151m-slot/description
  Symmetric A/B slot manager, signed sysupgrade verifier/orchestrator,
  late-init TRY-clear handshake, monotonic trial rollback daemon,
  and per-slot OverlayFS preinit hook for FiberHome LG6151M.
endef

define Build/Compile
	true
endef

define Package/lg6151m-slot/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-slot $(1)/usr/sbin/lg6151m-slot
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-reset $(1)/usr/sbin/lg6151m-reset
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-upgrade $(1)/usr/sbin/lg6151m-upgrade
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-boot-done $(1)/usr/sbin/lg6151m-boot-done
	$(INSTALL_BIN) ./files/usr/sbin/lg6151m-trial $(1)/usr/sbin/lg6151m-trial
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_boot_done $(1)/etc/init.d/lg6151m_boot_done
	$(INSTALL_BIN) ./files/etc/init.d/lg6151m_trial $(1)/etc/init.d/lg6151m_trial
	$(INSTALL_DIR) $(1)/etc/lg6151m/keys
	$(INSTALL_DATA) ./files/etc/lg6151m/keys/update.pub $(1)/etc/lg6151m/keys/update.pub
	$(INSTALL_DIR) $(1)/lib/preinit
	$(INSTALL_DATA) ./files/lib/preinit/81_lg6151m_overlay $(1)/lib/preinit/81_lg6151m_overlay
endef

$(eval $(call BuildPackage,lg6151m-slot))
