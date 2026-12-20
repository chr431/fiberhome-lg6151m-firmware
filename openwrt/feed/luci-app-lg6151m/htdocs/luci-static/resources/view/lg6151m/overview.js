'use strict';
'require view';
'require rpc';
'require ui';
'require poll';
'require uci';
'require fs';
'require lg6151m.egress as egress';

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

var callModemRedial = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_redial',
	expect: {}
});

function parseCsqPct(csq) {
	if (!csq || csq === '-') return 0;
	var m = String(csq).match(/(\d+)/);
	if (!m) return 0;
	var rssi = parseInt(m[1], 10);
	if (isNaN(rssi) || rssi === 99) return 0;
	return Math.max(0, Math.min(100, Math.round((rssi / 31) * 100)));
}

return view.extend({
	load: function() {
		egress.ensureCss();
		return Promise.all([
			L.resolveDefault(callSlotStatus(), {}),
			L.resolveDefault(callThermalFan(), {}),
			L.resolveDefault(callModemStatus(), {}),
			L.resolveDefault(callUpgradeStatus(), {}),
			L.resolveDefault(callUsbStatus(), {}),
			L.resolveDefault(egress.callWanStatus(), {}),
			L.resolveDefault(egress.callWwanStatus(), {}),
			L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
			uci.load(['network', 'lg6151m'])
		]);
	},

	buildCards: function(results) {
		var slot = results[0] || {};
		var thermal = results[1] || {};
		var modem = results[2] || {};
		var upg = results[3] || {};
		var usb = results[4] || {};

		var tempMc = thermal.max_temp_mc || 0;
		var tempC = tempMc ? (tempMc / 1000).toFixed(1) + ' °C' : '-';
		var tempKind = !tempMc ? 'info' : (tempMc < 65000 ? 'ok' : (tempMc < 80000 ? 'warn' : 'err'));
		var pwmStr = (thermal.pwm !== undefined && thermal.pwm !== null) ? String(thermal.pwm) : '-';
		var rpmStr = (thermal.rpm !== undefined && thermal.rpm !== null) ? String(thermal.rpm) : '-';

		var csqPct = parseCsqPct(modem.csq);
		var wwanUp = !!modem.wwan0_up;
		var slotName = String(slot.active_slot || 'unknown').toUpperCase();
		var isTrial = (upg.trial && upg.trial !== 'none');
		var trialStr = isTrial
			? (_('Trial on slot ') + String(upg.trial).toUpperCase() + (upg.pending_version ? (' (' + upg.pending_version + ')') : ''))
			: _('Committed');

		var usbLabel = usb.mode === 'lan_bridge'
			? _('LAN Bridge (Internet + LAN)')
			: (usb.mode === 'oob'
				? (_('OOB SSH') + ' (' + (usb.ip4 || '169.254.9.1/16') + ')')
				: _('Absent (unplugged)'));
		var usbBadge = usb.mode === 'lan_bridge'
			? egress.badge(_('LAN Bridge'), 'ok')
			: (usb.mode === 'oob' ? egress.badge(_('OOB'), 'info') : egress.badge(_('Offline'), 'warn'));

		return E('div', { 'class': 'lg-grid' }, [
			E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, _('5G Cellular')),
						wwanUp ? egress.badge(_('Connected'), 'ok') : egress.badge(_('Disconnected'), 'err')
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('MD1 Modem State'), modem.md1_state ? ('md1:' + modem.md1_state) : '-'),
						egress.kvRow(_('5G IPv4'), modem.wwan0_ip4 || '-'),
						egress.kvRow(_('Gateway'), modem.wwan0_gw || '-'),
						egress.kvRow(_('5G Signal (CSQ)'), (modem.csq || '-') + (csqPct ? (' (' + csqPct + '%)') : ''))
					]),
					E('div', { 'class': 'lg-bar' }, [
						E('div', { 'class': 'lg-bar-fill', 'style': 'width:' + csqPct + '%' })
					])
				]),
				E('div', { 'class': 'lg-card-foot' }, [
					E('a', { 'class': 'cbi-button cbi-button-neutral', 'href': L.url('admin/lg6151m/modem') }, _('5G RF & Lock')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							return callModemRedial().then(function(res) {
								if (res && res.ok === false) {
									ui.addNotification(null, E('p', _('5G redial failed: ') + (res.error || _('unknown error'))), 'error');
								} else {
									ui.addNotification(null, E('p', _('5G redial triggered.')));
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('5G redial request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Redial 5G'))
				])
			]),

			E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, _('Thermal & Fan')),
						egress.badge(tempC, tempKind)
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('Max SoC Temperature'), tempC),
						egress.kvRow(_('Fan PWM'), pwmStr),
						egress.kvRow(_('Fan RPM'), rpmStr)
					])
				]),
				E('div', { 'class': 'lg-card-foot' }, [
					E('a', { 'class': 'cbi-button cbi-button-neutral', 'href': L.url('admin/system/hardware') }, _('Hardware Details'))
				])
			]),

			E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, _('Firmware & Boot Slot')),
						egress.badge(_('Slot ') + slotName, isTrial ? 'warn' : 'ok')
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('Firmware Version'), upg.running_version || '-'),
						egress.kvRow(_('Active Boot Slot'), slotName),
						egress.kvRow(_('Upgrade State'), trialStr),
						egress.kvRow(_('Anti-Rollback Floor'), upg.floor || '-')
					])
				]),
				E('div', { 'class': 'lg-card-foot' }, [
					E('a', { 'class': 'cbi-button cbi-button-neutral', 'href': L.url('admin/system/hardware') }, _('Manage Slots'))
				])
			]),

			E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, _('USB-C Network')),
						usbBadge
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('Current Mode'), usbLabel),
						egress.kvRow(_('UDC Controller'), usb.udc || '-')
					])
				]),
				E('div', { 'class': 'lg-card-foot' }, [
					E('a', { 'class': 'cbi-button cbi-button-neutral', 'href': L.url('admin/system/hardware') }, _('Switch USB Mode'))
				])
			])
		]);
	},

	render: function(results) {
		var self = this;
		var currentMode = egress.detectMode();
		var egressInit = egress.buildStatus(results[5], results[6], results[7]);

		var egressBadgeWrap = E('span', {}, [ egressInit.badge ]);
		var egressStatusWrap = E('div', {}, [ egressInit.rows ]);
		var cardsWrap = E('div', {}, [ this.buildCards(results) ]);
		var modeSel = egress.buildModeSelect(currentMode);

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			'click': function() {
				applyBtn.disabled = true;
				return egress.applyMode(modeSel.value)
					.then(function() {
						ui.addNotification(null, E('p', _('Uplink egress policy applied.')));
						return refreshAll();
					})
					.catch(function(err) {
						ui.addNotification(null, E('p', _('Failed to apply egress policy: ') + (err && err.message ? err.message : String(err))), 'error');
					})
					.finally(function() {
						applyBtn.disabled = false;
					});
			}
		}, _('Apply Egress Policy'));

		function refreshAll() {
			return Promise.all([
				L.resolveDefault(callSlotStatus(), {}),
				L.resolveDefault(callThermalFan(), {}),
				L.resolveDefault(callModemStatus(), {}),
				L.resolveDefault(callUpgradeStatus(), {}),
				L.resolveDefault(callUsbStatus(), {}),
				L.resolveDefault(egress.callWanStatus(), {}),
				L.resolveDefault(egress.callWwanStatus(), {}),
				L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), '')
			]).then(function(next) {
				var eg = egress.buildStatus(next[5], next[6], next[7]);
				while (egressBadgeWrap.firstChild)
					egressBadgeWrap.removeChild(egressBadgeWrap.firstChild);
				egressBadgeWrap.appendChild(eg.badge);

				while (egressStatusWrap.firstChild)
					egressStatusWrap.removeChild(egressStatusWrap.firstChild);
				egressStatusWrap.appendChild(eg.rows);

				while (cardsWrap.firstChild)
					cardsWrap.removeChild(cardsWrap.firstChild);
				cardsWrap.appendChild(self.buildCards(next));
			});
		}

		poll.add(refreshAll, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('LG6151M 5G Gateway')),

			E('div', { 'class': 'lg-section-title' }, _('Uplink & Egress Policy')),
			E('div', { 'class': 'lg-card lg-egress-card' }, [
				E('div', { 'class': 'lg-card-head' }, [
					E('h3', { 'class': 'lg-card-title' }, _('Internet Traffic Routing (Wired vs 5G)')),
					egressBadgeWrap
				]),
				egressStatusWrap,
				E('div', { 'class': 'lg-egress-controls' }, [
					E('label', { 'class': 'lg-egress-label' }, _('Preferred Egress Mode')),
					E('div', { 'class': 'lg-egress-actions' }, [
						modeSel,
						applyBtn,
						E('a', { 'class': 'cbi-button cbi-button-neutral', 'href': L.url('admin/network/uplink') }, _('Uplink & Egress'))
					])
				])
			]),

			E('div', { 'class': 'lg-section-title' }, _('Live Status')),
			cardsWrap
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
