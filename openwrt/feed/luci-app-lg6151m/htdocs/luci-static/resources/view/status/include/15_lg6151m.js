'use strict';
'require baseclass';
'require rpc';

var callSlotStatus = rpc.declare({
	object: 'luci.lg6151m',
	method: 'slot_status',
	expect: {}
});

var callThermalFan = rpc.declare({
	object: 'luci.lg6151m',
	method: 'thermal_fan',
	expect: {}
});

var callModemStatus = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_status',
	expect: {}
});

var callUpgradeStatus = rpc.declare({
	object: 'luci.lg6151m',
	method: 'upgrade_status',
	expect: {}
});

var callUsbStatus = rpc.declare({
	object: 'luci.lg6151m',
	method: 'usb_status',
	expect: {}
});

return baseclass.extend({
	title: _('LG6151M 5G Gateway'),

	load: function() {
		return Promise.all([
			L.resolveDefault(callSlotStatus(), {}),
			L.resolveDefault(callThermalFan(), {}),
			L.resolveDefault(callModemStatus(), {}),
			L.resolveDefault(callUpgradeStatus(), {}),
			L.resolveDefault(callUsbStatus(), {})
		]);
	},

	render: function(data) {
		var slot = data[0] || {};
		var thermal = data[1] || {};
		var modem = data[2] || {};
		var upg = data[3] || {};
		var usb = data[4] || {};

		var tempC = thermal.max_temp_mc ? (thermal.max_temp_mc / 1000).toFixed(1) + ' °C' : '-';
		var pwmStr = (thermal.pwm !== undefined && thermal.pwm !== null) ? String(thermal.pwm) : '-';
		var rpmStr = (thermal.rpm !== undefined && thermal.rpm !== null) ? String(thermal.rpm) : '-';
		var bearer = (modem.wwan0_up ? _('Connected') : _('Disconnected')) +
			(modem.wwan0_ip4 ? (' · ' + modem.wwan0_ip4) : '') +
			(modem.csq ? (' · CSQ ' + modem.csq) : '');
		var slotText = String(slot.active_slot || 'unknown').toUpperCase() +
			((upg.trial && upg.trial !== 'none') ? (' (' + _('Trial') + ')') : (' (' + _('Committed') + ')'));
		var usbText = usb.mode === 'lan_bridge' ? _('LAN Bridge') :
			(usb.mode === 'oob' ? _('OOB SSH') : _('Offline'));

		return E('div', {}, [
			E('table', { 'class': 'table' }, [
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left', 'width': '33%' }, _('5G Cellular')),
					E('td', { 'class': 'td left' }, bearer)
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, _('Thermal & Fan')),
					E('td', { 'class': 'td left' }, tempC + ' · PWM ' + pwmStr + ' / ' + rpmStr + ' RPM')
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, _('Boot Slot & Firmware')),
					E('td', { 'class': 'td left' }, slotText + (upg.running_version ? (' · ' + upg.running_version) : ''))
				]),
				E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td left' }, _('USB-C Network')),
					E('td', { 'class': 'td left' }, usbText)
				])
			]),
			E('div', { 'style': 'margin-top:8px;display:flex;gap:8px;flex-wrap:wrap' }, [
				E('a', { 'class': 'cbi-button cbi-button-action', 'href': L.url('admin/status/device') }, _('Open 5G Gateway Dashboard'))
			])
		]);
	}
});
