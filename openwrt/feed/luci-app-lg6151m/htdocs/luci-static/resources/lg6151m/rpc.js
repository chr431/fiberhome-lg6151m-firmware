'use strict';
'require baseclass';
'require rpc';

return baseclass.extend({
	ASSET_REV: '__LG_ASSET_REV__',

	assertFresh: function(expectedRev, modules) {
		if (!expectedRev || expectedRev === '__' + 'LG_ASSET_REV__')
			return true;
		var list = Array.isArray(modules) ? modules : [];
		var ok = true;
		for (var i = 0; i < list.length; i++) {
			if (!list[i] || list[i].ASSET_REV !== expectedRev) {
				ok = false;
				break;
			}
		}
		if (ok) {
			try {
				if (window.sessionStorage)
					window.sessionStorage.removeItem('lg6151m_asset_reload');
			} catch (e) {}
			return true;
		}
		try {
			if (window.sessionStorage && window.sessionStorage.getItem('lg6151m_asset_reload') !== expectedRev) {
				window.sessionStorage.setItem('lg6151m_asset_reload', expectedRev);
				var sep = window.location.search ? '&' : '?';
				window.location.replace(window.location.pathname + window.location.search + sep + '_lgrev=' + encodeURIComponent(expectedRev) + window.location.hash);
				return false;
			}
		} catch (e) {}
		return false;
	},

	slotStatus: rpc.declare({
		object: 'luci.lg6151m',
		method: 'slot_status',
		expect: {}
	}),
	slotCommit: rpc.declare({
		object: 'luci.lg6151m',
		method: 'slot_commit',
		expect: {}
	}),
	slotRollback: rpc.declare({
		object: 'luci.lg6151m',
		method: 'slot_rollback',
		expect: {}
	}),
	thermalFan: rpc.declare({
		object: 'luci.lg6151m',
		method: 'thermal_fan',
		expect: {}
	}),
	upgradeStatus: rpc.declare({
		object: 'luci.lg6151m',
		method: 'upgrade_status',
		expect: {}
	}),
	usbStatus: rpc.declare({
		object: 'luci.lg6151m',
		method: 'usb_status',
		expect: {}
	}),
	usbModeSet: rpc.declare({
		object: 'luci.lg6151m',
		method: 'usb_mode_set',
		params: [ 'lan_bridge' ],
		expect: {}
	}),
	offloadStatus: rpc.declare({
		object: 'luci.lg6151m',
		method: 'offload_status',
		expect: {}
	}),
	offloadSet: rpc.declare({
		object: 'luci.lg6151m',
		method: 'offload_set',
		params: [ 'hw_flow', 'wed_mode' ],
		expect: {}
	}),
	speedtestStart: rpc.declare({
		object: 'luci.lg6151m',
		method: 'speedtest_start',
		params: [ 'prefer_https' ],
		expect: {}
	}),
	speedtestStop: rpc.declare({
		object: 'luci.lg6151m',
		method: 'speedtest_stop',
		expect: {}
	}),
	speedtestClientInfo: rpc.declare({
		object: 'luci.lg6151m',
		method: 'speedtest_client_info',
		params: [ 'ip' ],
		expect: {}
	}),
	modemStatus: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_status',
		expect: {}
	}),
	modemRedial: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_redial',
		expect: {}
	}),
	modemCells: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_cells',
		expect: {}
	}),
	modemConfigGet: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_config_get',
		expect: {}
	}),
	modemConfigSet: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_config_set',
		params: [ 'network_mode', 'nr_mode', 'band_lock', 'cell_lock' ],
		expect: {}
	}),
	modemReattach: rpc.declare({
		object: 'luci.lg6151m',
		method: 'modem_reattach',
		expect: {}
	}),
	smsList: rpc.declare({
		object: 'luci.lg6151m',
		method: 'sms_list',
		expect: {}
	}),
	smsSend: rpc.declare({
		object: 'luci.lg6151m',
		method: 'sms_send',
		params: [ 'number', 'text' ],
		expect: {}
	}),
	smsDelete: rpc.declare({
		object: 'luci.lg6151m',
		method: 'sms_delete',
		params: [ 'indices' ],
		expect: {}
	}),
	wanStatus: rpc.declare({
		object: 'network.interface.wan',
		method: 'status',
		expect: {}
	}),
	wwanStatus: rpc.declare({
		object: 'network.interface.wwan',
		method: 'status',
		expect: {}
	}),
	wifiwanStatus: rpc.declare({
		object: 'network.interface.wifiwan',
		method: 'status',
		expect: {}
	}),
	systemReboot: rpc.declare({
		object: 'system',
		method: 'reboot',
		expect: { result: 0 }
	})
});
