# V6 `luci.lg6151m` RPCD Handler Validation Audit

> **Scope.** Covers every method exposed by [`openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m`](../../openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m) and declared in [`openwrt/feed/luci-app-lg6151m/root/usr/share/rpcd/acl.d/luci-app-lg6151m.json`](../../openwrt/feed/luci-app-lg6151m/root/usr/share/rpcd/acl.d/luci-app-lg6151m.json) under ADR-0064 decisions 4, 6, 8, and 10.

Every `call` invocation first verifies `lg6151m-firstboot-auth check-rpc`; until the operator sets a root password hash on first boot, all 16 RPC handlers refuse execution. No `unauthenticated` ACL section exists, and no shipped LuCI JS view calls a secure-context-only browser Web API.

## Per-handler validation table

| Method | ACL class | Inputs accepted | Validation & sanitization check | Command / resource reached |
|---|---|---|---|---|
| `slot_status` | read | none | Rejects raw `/dev/mmcblk0`; escapes stdout fields with `json_escape` | `lg6151m-slot status`, `/proc/cmdline`, `/dev/mmcblk0p1` |
| `thermal_fan` | read | none | Casts sysfs readings via integer pattern `^[0-9-]+$` before JSON `%d` | `/sys/class/thermal/thermal_zone*/temp`, `/sys/class/hwmon/hwmon*/{pwm1,fan1_input}` |
| `modem_status` | read | none | Validates netdev flags hex; escapes all string fields via `json_escape` | `/sys/kernel/ccci/boot`, `/sys/class/net/wwan0`, `/data/v6/logs/modem-up.log` |
| `upgrade_status` | read | none | Escapes extracted `running`, `floor`, `active_slot`, `trial`, `pending`, and `pkg_restore_*` fields; casts restore counters via `^[0-9]+$` | `lg6151m-upgrade status`, `/data/v6/update/{pending,trial,pkg-restore.status}`, `/run/lg6151m/pkg-restore.status` |
| `modem_cells` | read | none | Filters non-alphanumeric `band`/`bw` and non-digit `plmn`; numeric casts | `lg6151m-modemd --state-dir /run/lg6151m --query {cells,band}` |
| `modem_config_get` | read | none | Verifies JSON `{...}` object wrapper before splicing `live`/`saved` | `lg6151m-modemd doc show`, `/etc/lg6151m/modem.json` |
| `sms_list` | read | none | Verifies `{...}` JSON output; fallback returns `lg6151m.sms.list.v1` | `lg6151m-modemd sms list` |
| `usb_status` | read | none | Reads kernel sysfs / `uci` config only; escapes strings via `json_escape` | `/sys/class/udc`, `/sys/class/net/usb0`, `uci get lg6151m.usb.lan_bridge` |
| `slot_commit` | write | none | Delegates directly to `lg6151m-upgrade commit`; escapes message | `lg6151m-upgrade commit` |
| `slot_rollback` | write | none | Requires active `pending`/`trial`; validates `peer` in `{a,b}`; gated switch | `lg6151m-upgrade rollback` |
| `modem_redial` | write | none | Fixed interface name `wwan`; no user arguments | `ifup wwan` |
| `modem_config_set` | write | JSON document on stdin | Bounded stdin `<= 65536` B; `{...}` object check; `0600` temp file; `lg6151m-modemd doc check` gate before atomic write and apply | `lg6151m-modemd doc check`, `lg6151m-modemd doc apply /etc/lg6151m/modem.json` |
| `modem_reattach` | write | none | Fixed verb; no user arguments | `lg6151m-modemd reattach` |
| `sms_send` | write | `number`, `text` | Bounded stdin `<= 4096` B; `number` matches `^\+?[0-9]{3,20}$`; `text` 1..160 chars, no leading `-`, no control chars except `\n` | `lg6151m-modemd sms send <number> <text>` |
| `sms_delete` | write | `indices` (int array) | Bounded stdin `<= 4096` B; non-empty array of 1..64 integers each in `1..255` | `lg6151m-modemd sms delete <idx...>` |
| `usb_mode_set` | write | `lan_bridge` (bool) | Bounded stdin `<= 1024` B; maps strictly `{1,true,True}` -> `1`, `{0,false,False}` -> `0` | `lg6151m-usb-apply <0\|1>` |

Enforced mechanically by [`tests/unit/test_v6_modem_rpcd.py`](../../tests/unit/test_v6_modem_rpcd.py) (`test_v6_modem_rpcd`) and [`tools/check/v6_security_check.py`](../../tools/check/v6_security_check.py).
