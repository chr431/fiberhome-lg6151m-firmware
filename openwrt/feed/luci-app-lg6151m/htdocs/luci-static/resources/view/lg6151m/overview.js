'use strict';
'require view';
'require ui';
'require poll';
'require uci';
'require fs';
'require lg6151m.egress as egress';
'require lg6151m.rpc as lgRpc';

var callSlotStatus = lgRpc.slotStatus;
var callThermalFan = lgRpc.thermalFan;
var callModemStatus = lgRpc.modemStatus;
var callUpgradeStatus = lgRpc.upgradeStatus;
var callUsbStatus = lgRpc.usbStatus;
var callModemRedial = lgRpc.modemRedial;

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
		var _rev = '__LG_ASSET_REV__';
		if (_rev !== '__' + 'LG_ASSET_REV__') {
			if (!lgRpc || typeof lgRpc.assertFresh !== 'function') {
				try {
					if (window.sessionStorage && window.sessionStorage.getItem('lg6151m_asset_reload') !== _rev) {
						window.sessionStorage.setItem('lg6151m_asset_reload', _rev);
						var _sep = window.location.search ? '&' : '?';
						window.location.replace(window.location.pathname + window.location.search + _sep + '_lgrev=' + encodeURIComponent(_rev) + window.location.hash);
						return new Promise(function() {});
					}
				} catch (e) {}
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
			}
			if (!lgRpc.assertFresh(_rev, [ lgRpc, egress ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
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
			L.resolveDefault(egress.callWifiwanStatus(), {}),
			uci.load(['network', 'lg6151m'])
		]);
	},

	buildCards: function(results) {
		var self = this;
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
		var isFlightMode = (String(modem.cfun) === '0');
		var simMap = {
			ready: _('Ready'),
			busy: _('SIM Busy (Initializing / Flight Mode)'),
			absent: _('Not Inserted'),
			locked: _('PIN / PUK Locked'),
			unknown: _('Unknown')
		};
		var simLabel = modem.sim ? (simMap[modem.sim] || modem.sim) : '-';
		var md1Label = modem.md1_state
			? ('md1:' + modem.md1_state + (isFlightMode ? (' (' + _('Flight Mode (RF Off)') + ')') : ''))
			: '-';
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
						isFlightMode
							? egress.badge(_('Flight Mode (RF Off)'), 'warn')
							: (wwanUp ? egress.badge(_('Connected'), 'ok') : egress.badge(_('Disconnected'), 'err'))
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('MD1 Modem State'), md1Label),
						egress.kvRow(_('SIM Status'), simLabel),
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
						'disabled': self._redialInFlight ? true : null,
						'click': function(ev) {
							var btn = ev.currentTarget;
							self._redialInFlight = true;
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
								self._redialInFlight = false;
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
		self._redialInFlight = false;
		var policySummary = egress.summarizePolicy(egress.getPolicyConfig());
		var egressInit = egress.buildStatus(results[5], results[6], results[7], results[8]);

		var egressBadgeWrap = E('span', {}, [ egressInit.badge ]);
		var egressStatusWrap = E('div', {}, [ egressInit.rows ]);
		var cardsWrap = E('div', {}, [ this.buildCards(results) ]);

		function refreshAll() {
			return Promise.all([
				L.resolveDefault(callSlotStatus(), {}),
				L.resolveDefault(callThermalFan(), {}),
				L.resolveDefault(callModemStatus(), {}),
				L.resolveDefault(callUpgradeStatus(), {}),
				L.resolveDefault(callUsbStatus(), {}),
				L.resolveDefault(egress.callWanStatus(), {}),
				L.resolveDefault(egress.callWwanStatus(), {}),
				L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
				L.resolveDefault(egress.callWifiwanStatus(), {})
			]).then(function(next) {
				var eg = egress.buildStatus(next[5], next[6], next[7], next[8]);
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
					E('h3', { 'class': 'lg-card-title' }, _('Multi-Uplink Routing & Aggregation (Wired / 5G / WiFi)')),
					egressBadgeWrap
				]),
				egressStatusWrap,
				E('div', { 'class': 'lg-egress-controls' }, [
					E('div', {}, [
						E('div', { 'class': 'lg-egress-label' }, _('Current Policy')),
						E('div', { 'class': 'lg-egress-muted' }, policySummary || '-')
					]),
					E('div', { 'class': 'lg-egress-actions' }, [
						E('a', { 'class': 'cbi-button cbi-button-apply', 'href': L.url('admin/network/uplink') }, _('Configure Uplink & Egress'))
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
