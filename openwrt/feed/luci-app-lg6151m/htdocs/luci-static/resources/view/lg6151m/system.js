'use strict';
'require view';
'require ui';
'require lg6151m.rpc as lgRpc';

var callSlotStatus = lgRpc.slotStatus;
var callThermalFan = lgRpc.thermalFan;
var callUpgradeStatus = lgRpc.upgradeStatus;
var callUsbStatus = lgRpc.usbStatus;
var callOffloadStatus = (typeof lgRpc.offloadStatus === 'function')
	? lgRpc.offloadStatus
	: function() { return Promise.resolve({}); };
var callSlotCommit = lgRpc.slotCommit;
var callSlotRollback = lgRpc.slotRollback;
var callUsbModeSet = lgRpc.usbModeSet;
var callOffloadSet = lgRpc.offloadSet;
var callSystemReboot = (typeof lgRpc.systemReboot === 'function')
	? lgRpc.systemReboot
	: null;

function performReboot() {
	if (typeof callSystemReboot !== 'function') {
		ui.addNotification(null, E('p', _('Cached UI assets detected. Please hard-refresh the page and try again.')), 'error');
		return Promise.resolve();
	}
	return callSystemReboot().then(function(res) {
		if (res != 0) {
			ui.addNotification(null, E('p', _('Reboot command failed: ') + String(res)), 'error');
			return;
		}
		ui.showModal(_('Rebooting…'), [
			E('p', { 'class': 'spinning' }, _('Waiting for device...'))
		]);
		window.setTimeout(function() {
			ui.showModal(_('Rebooting…'), [
				E('p', { 'class': 'spinning alert-message warning' }, _('Device unreachable! Still waiting for device...'))
			]);
		}, 150000);
		ui.awaitReconnect();
	}).catch(function(err) {
		ui.addNotification(null, E('p', _('Reboot command failed: ') + (err && err.message ? err.message : String(err))), 'error');
	});
}

function showRebootPromptModal() {
	ui.showModal(_('Reboot Required'), [
		E('p', {}, _('Offload settings saved. Reboot now for the new WED1 mode to take effect?')),
		E('div', { 'class': 'right' }, [
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-neutral',
				'click': function() {
					ui.hideModal();
					window.location.reload();
				}
			}, _('Later')),
			' ',
			E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-action important',
				'click': function(ev) {
					ev.currentTarget.disabled = true;
					performReboot();
				}
			}, _('Reboot Now'))
		])
	]);
}

function formatWedMode(mode) {
	if (mode === 'full')
		return _('Bidirectional (TX + RX AP-RRO)');
	if (mode === 'tx')
		return _('Downlink Only (TX, Recommended)');
	if (mode === 'off')
		return _('Disabled (Standard mt76)');
	if (mode === 'wo')
		return _('External WO (debug)');
	if (mode === 'bypass')
		return _('RROQM Bypass (debug)');
	return String(mode || '-');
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
			if (!lgRpc.assertFresh(_rev, [ lgRpc ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
		return Promise.all([
			L.resolveDefault(callSlotStatus(), {}),
			L.resolveDefault(callThermalFan(), {}),
			L.resolveDefault(callUpgradeStatus(), {}),
			L.resolveDefault(callUsbStatus(), {}),
			L.resolveDefault(callOffloadStatus(), {})
		]);
	},

	render: function(results) {
		var slot = results[0] || {};
		var thermal = results[1] || {};
		var upg = results[2] || {};
		var usb = results[3] || {};
		var offload = results[4] || {};

		var offloadOk = (offload.ok === true);
		var hwFlowCfg = offload.hw_flow_configured !== false && !!offload.hw_flow_configured;
		var wedModeCfg = offload.wed_mode_configured || 'tx';
		var wedModeAct = offload.wed_mode_active || 'off';
		var hwFlowSelect = E('select', { 'class': 'cbi-input-select', 'id': 'lg-hw-flow' }, [
			E('option', { 'value': '1', 'selected': hwFlowCfg ? '' : null }, _('Enabled (Recommended)')),
			E('option', { 'value': '0', 'selected': !hwFlowCfg ? '' : null }, _('Disabled'))
		]);
		var wedModeSelect = E('select', { 'class': 'cbi-input-select', 'id': 'lg-wed-mode' }, [
			E('option', { 'value': 'off', 'selected': wedModeCfg === 'off' ? '' : null }, _('Disabled (Standard mt76)')),
			E('option', { 'value': 'tx', 'selected': wedModeCfg === 'tx' ? '' : null }, _('Downlink Only (TX, Recommended)')),
			E('option', { 'value': 'full', 'selected': wedModeCfg === 'full' ? '' : null }, _('Bidirectional (TX + RX AP-RRO)'))
		]);
		var ppeStatusStr = (offload.hw_flow_active ? _('Active') : _('Inactive')) +
			' (PPE0: ' + (offload.ppe0_bound || 0) + ', PPE1: ' + (offload.ppe1_bound || 0) + ')';
		var wedStatusStr = formatWedMode(wedModeAct);
		if (wedModeAct === 'full') {
			wedStatusStr += ' [rx_pkts=' + (offload.ap_rro_rx_pkts || 0) +
				', free_mpdu=' + (offload.ap_rro_free_mpdu || 0) +
				', coh_wait=' + (offload.ap_rro_coh_wait || 0) +
				', fdbk_full=' + (offload.ap_rro_fdbk_full || 0) + ']';
		}
		var offloadRows = [];
		if (!offloadOk) {
			offloadRows.push(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'colspan': '2' }, [
					E('div', { 'class': 'alert-message warning' }, _('Failed to query offload status: ') + (offload.error || _('unknown error')))
				])
			]));
		}
		offloadRows.push(
			E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '33%' }, _('Hardware Flow Offload (Wired + 5G PPE)')),
				E('td', { 'class': 'td left' }, [
					hwFlowSelect,
					E('div', { 'class': 'cbi-value-description' }, _('Applies immediately via firewall reload. Disable if using software SQM/CAKE on 5G wwan0.'))
				])
			]),
			E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left' }, _('Wi-Fi 7 Wireless Offload (WED1)')),
				E('td', { 'class': 'td left' }, [
					wedModeSelect,
					E('div', { 'class': 'cbi-value-description' }, _('Reboot required to take effect. Full mode enables zero-blob AP-driven RROQM uplink offload.'))
				])
			]),
			E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left' }, _('PPE Hardware Offload')),
				E('td', { 'class': 'td left' }, ppeStatusStr)
			]),
			E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left' }, _('WED1 Active Mode')),
				E('td', { 'class': 'td left' }, wedStatusStr)
			])
		);
		if (offload.reboot_required) {
			offloadRows.push(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left' }, _('Pending Change')),
				E('td', { 'class': 'td left' }, [
					E('span', {}, _('WED1 configuration saved. Reboot required to activate the selected mode.')),
					' ',
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action',
						'click': function(ev) {
							if (!confirm(_('Reboot the router now?')))
								return;
							ev.currentTarget.disabled = true;
							performReboot();
						}
					}, _('Reboot Now'))
				])
			]));
		}
		if (!hwFlowCfg && wedModeCfg !== 'off') {
			offloadRows.push(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left' }, _('Note')),
				E('td', { 'class': 'td left' }, _('WED1 wireless offload requires Hardware Flow Offload (PPE) to be enabled for full acceleration.'))
			]));
		}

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
		var pkgState = upg.pkg_restore_state || 'none';
		var pkgRestored = upg.pkg_restore_restored || 0;
		var pkgPending = upg.pkg_restore_pending || 0;
		var pkgSkipped = upg.pkg_restore_skipped || 0;
		var pkgFailed = upg.pkg_restore_failed || 0;
		var pkgDetail = upg.pkg_restore_detail ? (' — ' + upg.pkg_restore_detail) : '';
		var pkgStr;
		if (pkgState === 'ok') {
			pkgStr = _('Completed') + ' (' + pkgRestored + ' ' + _('restored') +
				(pkgSkipped ? (', ' + pkgSkipped + ' ' + _('skipped')) : '') + ')';
		} else if (pkgState === 'pending_online') {
			pkgStr = _('Pending online install') + ' (' + pkgRestored + ' ' + _('restored') +
				', ' + pkgPending + ' ' + _('pending') + ')';
		} else if (pkgState === 'partial') {
			pkgStr = _('Partial') + ' (' + pkgRestored + ' ' + _('restored') +
				', ' + pkgPending + ' ' + _('pending') + ', ' + pkgFailed + ' ' + _('failed') + ')' + pkgDetail;
		} else if (pkgState === 'failed' || pkgState === 'refused') {
			pkgStr = (pkgState === 'refused' ? _('Refused') : _('Failed')) +
				' (' + pkgFailed + ' ' + _('failed') + ')' + pkgDetail;
		} else {
			pkgStr = _('No package restore recorded');
		}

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
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Last Update Package Restore')),
						E('td', { 'class': 'td left' }, pkgStr)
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
									if (res.rebooting) {
										ui.showModal(_('Rebooting…'), [
											E('p', { 'class': 'spinning' }, _('Waiting for device...'))
										]);
										window.setTimeout(function() {
											ui.showModal(_('Rebooting…'), [
												E('p', { 'class': 'spinning alert-message warning' }, _('Device unreachable! Still waiting for device...'))
											]);
										}, 150000);
										ui.awaitReconnect();
									} else {
										ui.addNotification(null, E('p', _('Rollback triggered: ') + (res.message || 'OK')));
										window.location.reload();
									}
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
				E('h3', {}, _('Hardware Offload')),
				E('table', { 'class': 'table' }, offloadRows),
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-apply',
						'disabled': offloadOk ? null : true,
						'click': function(ev) {
							var btn = ev.currentTarget;
							var nextHw = hwFlowSelect.value === '1';
							var nextWed = wedModeSelect.value;
							if (typeof callOffloadSet !== 'function') {
								ui.addNotification(null, E('p', _('Cached UI assets detected. Please hard-refresh the page and try again.')), 'error');
								return;
							}
							btn.disabled = true;
							return callOffloadSet(nextHw, nextWed).then(function(res) {
								if (res && res.ok) {
									if (res.reboot_required) {
										showRebootPromptModal();
									} else {
										ui.addNotification(null, E('p', _('Offload settings applied.')));
										window.location.reload();
									}
								} else {
									ui.addNotification(null, E('p', _('Failed to apply offload settings: ') + ((res && res.error) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Offload request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Apply Offload Settings'))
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
