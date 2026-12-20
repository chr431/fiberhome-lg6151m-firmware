'use strict';
'require view';
'require rpc';
'require ui';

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

var callSlotCommit = rpc.declare({
	object: 'luci.lg6151m',
	method: 'slot_commit',
	expect: {}
});

var callSlotRollback = rpc.declare({
	object: 'luci.lg6151m',
	method: 'slot_rollback',
	expect: {}
});

var callUsbModeSet = rpc.declare({
	object: 'luci.lg6151m',
	method: 'usb_mode_set',
	params: [ 'lan_bridge' ],
	expect: {}
});

return view.extend({
	load: function() {
		return Promise.all([
			L.resolveDefault(callSlotStatus(), {}),
			L.resolveDefault(callThermalFan(), {}),
			L.resolveDefault(callUpgradeStatus(), {}),
			L.resolveDefault(callUsbStatus(), {})
		]);
	},

	render: function(results) {
		var slot = results[0] || {};
		var thermal = results[1] || {};
		var upg = results[2] || {};
		var usb = results[3] || {};

		var tempC = thermal.max_temp_mc ? (thermal.max_temp_mc / 1000).toFixed(1) + ' °C' : '-';
		var pwmStr = (thermal.pwm !== undefined && thermal.pwm !== null) ? String(thermal.pwm) : '-';
		var rpmStr = (thermal.rpm !== undefined && thermal.rpm !== null) ? String(thermal.rpm) : '-';
		var wdtStr = thermal.wdt_identity
			? (thermal.wdt_identity + ' (' + (thermal.wdt_state || 'unknown') +
				(thermal.wdt_timeout ? (', ' + thermal.wdt_timeout + 's') : '') + ')')
			: '-';
		var trialStr = (upg.trial && upg.trial !== 'none')
			? (_('TRIAL on slot ') + String(upg.trial).toUpperCase() + (upg.pending_version ? (' (' + upg.pending_version + ')') : ''))
			: _('Committed (no active trial)');
		var usbStr = (usb.mode === 'lan_bridge' ? _('LAN Bridge (Internet + LAN)') :
			(usb.mode === 'oob' ? (_('OOB SSH') + ' (' + (usb.ip4 || '169.254.9.1/16') + ')') :
			_('Absent (cable unplugged or no UDC)'))) +
			(usb.udc ? (' [UDC: ' + usb.udc + ']') : '');

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('Slot & Hardware Management')),

			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Firmware & A/B Boot Slots')),
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'width': '33%' }, _('Firmware Version')),
						E('td', { 'class': 'td left' }, upg.running_version || '-')
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Anti-Rollback Floor')),
						E('td', { 'class': 'td left' }, upg.floor || '-')
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Pending Upgrade / Trial')),
						E('td', { 'class': 'td left' }, trialStr)
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Active Boot Slot')),
						E('td', { 'class': 'td left' }, String(slot.active_slot || 'unknown').toUpperCase())
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Bootctrl (p1@2060)')),
						E('td', { 'class': 'td left' }, (slot.bootctrl || '-') + (slot.slot_a ? (' (A: ' + slot.slot_a + ', B: ' + slot.slot_b + ')') : ''))
					])
				]),
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-apply',
						'disabled': upg.can_commit ? null : true,
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							return callSlotCommit().then(function(res) {
								if (res && res.ok) {
									ui.addNotification(null, E('p', _('Active slot committed: ') + (res.message || 'OK')));
									window.location.reload();
								} else {
									ui.addNotification(null, E('p', _('Commit refused: ') + ((res && res.message) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Commit request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Commit Active Slot')),
					' ',
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-negative',
						'disabled': upg.can_rollback ? null : true,
						'click': function(ev) {
							var btn = ev.currentTarget;
							if (!confirm(_('Roll back to the previous slot now?')))
								return;
							btn.disabled = true;
							return callSlotRollback().then(function(res) {
								if (res && res.ok) {
									ui.addNotification(null, E('p', _('Rollback triggered: ') + (res.message || 'OK')));
								} else {
									ui.addNotification(null, E('p', _('Rollback failed: ') + ((res && res.message) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Rollback request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Rollback Upgrade'))
				])
			]),

			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('USB-C Network & Thermal Telemetry')),
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'width': '33%' }, _('USB-C Network')),
						E('td', { 'class': 'td left' }, usbStr)
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Max SoC Temperature')),
						E('td', { 'class': 'td left' }, tempC)
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Fan PWM / RPM')),
						E('td', { 'class': 'td left' }, pwmStr + ' / ' + rpmStr)
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Hardware Watchdog')),
						E('td', { 'class': 'td left' }, wdtStr)
					])
				]),
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function(ev) {
							var btn = ev.currentTarget;
							var nextBridge = !usb.lan_bridge;
							btn.disabled = true;
							return callUsbModeSet(nextBridge).then(function(res) {
								if (res && res.ok) {
									ui.addNotification(null, E('p', _('USB-C mode updated: ') + (res.mode || 'OK')));
									window.location.reload();
								} else {
									ui.addNotification(null, E('p', _('USB-C mode change failed: ') + ((res && res.error) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('USB-C mode request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, usb.lan_bridge ? _('Switch USB-C to OOB Only (169.254.9.1)') : _('Switch USB-C to LAN Bridge (Internet)'))
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
