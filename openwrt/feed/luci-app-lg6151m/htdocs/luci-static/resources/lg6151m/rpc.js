'use strict';
'require baseclass';
'require rpc';

return baseclass.extend({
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
