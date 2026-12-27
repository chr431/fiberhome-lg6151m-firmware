include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-lg6151m
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT
PKG_BUILD_DEPENDS:=luci-base/host

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-lg6151m
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=LuCI status and hardware overview for FiberHome LG6151M
  DEPENDS:=+luci-base +rpcd +lg6151m-base-files +lg6151m-slot +lg6151m-hw +lg6151m-modem
  PKGARCH:=all
endef

define Build/Compile
	$(STAGING_DIR_HOSTPKG)/bin/po2lmo ./po/zh_Hans/lg6151m.po $(PKG_BUILD_DIR)/lg6151m.zh-cn.lmo
	(LC_ALL=C; find ./htdocs ./po -type f | sort | xargs sha256sum | sha256sum | cut -c1-12) > $(PKG_BUILD_DIR)/asset.rev
endef

define Package/luci-app-lg6151m/install
	$(INSTALL_DIR) $(1)/usr/libexec/rpcd
	$(INSTALL_BIN) ./root/usr/libexec/rpcd/luci.lg6151m $(1)/usr/libexec/rpcd/luci.lg6151m
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./root/usr/share/rpcd/acl.d/luci-app-lg6151m.json $(1)/usr/share/rpcd/acl.d/luci-app-lg6151m.json
	$(INSTALL_DIR) $(1)/usr/share/luci/menu.d
	$(INSTALL_DATA) ./root/usr/share/luci/menu.d/luci-app-lg6151m.json $(1)/usr/share/luci/menu.d/luci-app-lg6151m.json
	$(INSTALL_DATA) ./root/usr/share/luci/menu.d/zz-lg6151m-nav.json $(1)/usr/share/luci/menu.d/zz-lg6151m-nav.json
	$(INSTALL_DIR) $(1)/www/luci-static/resources/lg6151m
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/lg6151m.css $(1)/www/luci-static/resources/lg6151m/lg6151m.css
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/rpc.js $(1)/www/luci-static/resources/lg6151m/rpc.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/egress.js $(1)/www/luci-static/resources/lg6151m/egress.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/modem_ui.js $(1)/www/luci-static/resources/lg6151m/modem_ui.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/wifi_model.js $(1)/www/luci-static/resources/lg6151m/wifi_model.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/lg6151m/speedtest.js $(1)/www/luci-static/resources/lg6151m/speedtest.js
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view/lg6151m
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/overview.js $(1)/www/luci-static/resources/view/lg6151m/overview.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/uplink.js $(1)/www/luci-static/resources/view/lg6151m/uplink.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/wifi.js $(1)/www/luci-static/resources/view/lg6151m/wifi.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/modem.js $(1)/www/luci-static/resources/view/lg6151m/modem.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/sms.js $(1)/www/luci-static/resources/view/lg6151m/sms.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/system.js $(1)/www/luci-static/resources/view/lg6151m/system.js
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/lg6151m/diagnostics.js $(1)/www/luci-static/resources/view/lg6151m/diagnostics.js
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view/status/include
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/status/include/15_lg6151m.js $(1)/www/luci-static/resources/view/status/include/15_lg6151m.js
	$(INSTALL_DIR) $(1)/usr/lib/lua/luci/i18n
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/lg6151m.zh-cn.lmo $(1)/usr/lib/lua/luci/i18n/lg6151m.zh-cn.lmo
	rev="$$$$(cat $(PKG_BUILD_DIR)/asset.rev)"; \
	test -n "$$$$rev"; \
	for f in $(1)/www/luci-static/resources/lg6151m/*.js $(1)/www/luci-static/resources/view/lg6151m/*.js; do \
		awk -v rev="$$$$rev" '{gsub(/__LG_ASSET_REV__/, rev); print}' "$$$$f" > "$$$$f.tmp" && mv "$$$$f.tmp" "$$$$f"; \
	done
endef

define Package/luci-app-lg6151m/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || [ ! -x /usr/sbin/lg6151m-luci-cache-bust ] || /usr/sbin/lg6151m-luci-cache-bust --force >/dev/null 2>&1 || true
exit 0
endef

$(eval $(call BuildPackage,luci-app-lg6151m))
