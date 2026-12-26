'use strict';
'require view';
'require ui';
'require rpc';
'require uci';
'require poll';
'require fs';
'require lg6151m.egress as egress';
'require lg6151m.rpc as lgRpc';
'require lg6151m.wifi_model as wifiModel';

var callWirelessStatus = rpc.declare({
	object: 'luci-rpc',
	method: 'getWirelessDevices',
	expect: {}
});

var callIwinfoScan = rpc.declare({
	object: 'iwinfo',
	method: 'scan',
	params: [ 'device' ],
	expect: { results: [] }
});

var callFreqList = rpc.declare({
	object: 'iwinfo',
	method: 'freqlist',
	params: [ 'device' ],
	expect: { results: [] }
});

var callCountryList = rpc.declare({
	object: 'iwinfo',
	method: 'countrylist',
	params: [ 'device' ],
	expect: { results: [] }
});

var callTxPowerList = rpc.declare({
	object: 'iwinfo',
	method: 'txpowerlist',
	params: [ 'device' ],
	expect: { results: [] }
});

var callIwInfo = rpc.declare({
	object: 'iwinfo',
	method: 'info',
	params: [ 'device' ],
	expect: {}
});

var callAssocList = rpc.declare({
	object: 'iwinfo',
	method: 'assoclist',
	params: [ 'device' ],
	expect: { results: [] }
});

var callHostHints = rpc.declare({
	object: 'luci-rpc',
	method: 'getHostHints',
	expect: {}
});

function formatRate(r) {
	if (!r || !r.rate) return '-';
	var mbps = (r.rate / 1000).toFixed(r.rate % 1000 === 0 ? 0 : 1);
	var extra = [];
	if (r.mhz) extra.push(r.mhz + ' MHz');
	if (r.eht) extra.push('Wi-Fi 7');
	else if (r.he) extra.push('Wi-Fi 6');
	else if (r.vht) extra.push('Wi-Fi 5');
	else if (r.ht) extra.push('Wi-Fi 4');
	return mbps + ' Mbps' + (extra.length ? (' (' + extra.join(', ') + ')') : '');
}

function encLabel(enc) {
	switch (enc) {
	case 'sae-compat': return _('WPA2/WPA3 Compatibility');
	case 'sae':        return _('WPA3-SAE');
	case 'sae-mixed':  return _('WPA2/WPA3 Mixed');
	case 'psk2':       return _('WPA2-PSK');
	case 'owe':        return _('OWE (Enhanced Open)');
	case 'none':       return _('Open (No Encryption)');
	default:           return enc || '-';
	}
}

function bandModeBadge(mode) {
	switch (mode) {
	case '2g':   return egress.badge('2.4 GHz', 'info');
	case '5g':   return egress.badge('5 GHz', 'info');
	case 'dual': return egress.badge(_('2.4G & 5G Dual-Band'), 'ok');
	case 'mlo':  return egress.badge(_('2.4G & 5G MLO'), 'warn');
	default:     return egress.badge(_('Custom'), 'info');
	}
}

function bandModeLabel(mode) {
	switch (mode) {
	case '2g':   return _('2.4 GHz Only');
	case '5g':   return _('5 GHz Only');
	case 'dual': return _('2.4 GHz & 5 GHz Dual-Band');
	case 'mlo':  return _('2.4 GHz & 5 GHz MLO');
	default:     return _('Custom');
	}
}

function protoLabel(proto) {
	switch (proto) {
	case 'be': return 'Wi-Fi 7 (802.11be)';
	case 'ax': return 'Wi-Fi 6 (802.11ax)';
	case 'ac': return 'Wi-Fi 5 (802.11ac)';
	case 'n':  return 'Wi-Fi 4 (802.11n)';
	default:   return proto;
	}
}

function findActiveIfnames(wStatus, radioName) {
	var r = wStatus && wStatus[radioName];
	var out = [];
	if (!r || !Array.isArray(r.interfaces))
		return out;
	for (var i = 0; i < r.interfaces.length; i++) {
		var iface = r.interfaces[i];
		if (iface && iface.ifname) {
			out.push({
				ifname: iface.ifname,
				section: iface.section,
				mode: (iface.config && iface.config.mode) || 'ap',
				mlo: !!(iface.config && iface.config.mlo),
				ssid: (iface.config && iface.config.ssid) || '',
				iwinfo: (iface.iwinfo && typeof iface.iwinfo === 'object') ? iface.iwinfo : null
			});
		}
	}
	return out;
}

function findUniqueActiveIfnames(wStatus) {
	var seen = {};
	var out = [];
	var radios = wStatus || {};
	Object.keys(radios).forEach(function(rn) {
		var list = findActiveIfnames(wStatus, rn);
		list.forEach(function(item) {
			if (!seen[item.ifname]) {
				seen[item.ifname] = true;
				out.push(item);
			}
		});
	});
	return out;
}

function formatChannelLabel(item) {
	if (!item) return '';
	if (item.value === 'auto')
		return _('Auto');
	var tags = [];
	if (item.isDfs) tags.push('DFS');
	if (item.isIndoor) tags.push(_('Indoor'));
	return item.channel + (item.mhz ? (' (' + item.mhz + ' MHz)') : '') + (tags.length ? (' [' + tags.join(', ') + ']') : '');
}

function getNetworkChoices(currentNet) {
	var seen = {};
	var choices = [];
	var nets = uci.sections('network', 'interface') || [];
	nets.forEach(function(n) {
		var name = n['.name'];
		if (!name || name === 'loopback' || name === 'wan' || name === 'wan6' || name === 'wwan')
			return;
		seen[name] = true;
		choices.push(name);
	});
	[ 'lan', 'guest' ].forEach(function(defName) {
		if (!seen[defName]) {
			seen[defName] = true;
			choices.push(defName);
		}
	});
	if (currentNet && !seen[currentNet])
		choices.push(currentNet);
	return choices;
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
			if (!lgRpc.assertFresh(_rev, [ lgRpc, egress, wifiModel ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
		egress.ensureCss();
		return Promise.all([
			uci.load([ 'wireless', 'network', 'lg6151m' ]),
			L.resolveDefault(callWirelessStatus(), {}),
			L.resolveDefault(callHostHints(), {}),
			L.resolveDefault(fs.read('/run/lg6151m/wifi-relay.state'), ''),
			L.resolveDefault(egress.callWifiwanStatus(), {})
		]).then(function(base) {
			var wStatus = base[1] || {};
			var radios = wifiModel.findRadios(uci);
			var freqRadio = radios.r2g || radios.r5g || 'radio0';

			var r2gIfs = findActiveIfnames(wStatus, radios.r2g);
			var r5gIfs = findActiveIfnames(wStatus, radios.r5g);
			var r2gNonMlo = r2gIfs.filter(function(x) { return !x.mlo; })[0];
			var r5gNonMlo = r5gIfs.filter(function(x) { return !x.mlo; })[0];
			var infoEntry2g = r2gNonMlo || r2gIfs[0] || null;
			var infoEntry5g = r5gNonMlo || r5gIfs[0] || null;
			var infoDev2g = infoEntry2g && infoEntry2g.ifname || null;
			var infoDev5g = infoEntry5g && infoEntry5g.ifname || null;
			var infoFb2g = infoEntry2g && infoEntry2g.iwinfo || {};
			var infoFb5g = infoEntry5g && infoEntry5g.iwinfo || {};
			var txpDev2g = infoDev2g || radios.r2g;
			var txpDev5g = infoDev5g || radios.r5g;

			var uniqueIfs = findUniqueActiveIfnames(wStatus).filter(function(item) { return item.mode === 'ap'; });

			return Promise.all([
				L.resolveDefault(callFreqList(freqRadio), []),
				L.resolveDefault(callCountryList(freqRadio), []),
				txpDev2g ? L.resolveDefault(callTxPowerList(txpDev2g), []) : Promise.resolve([]),
				txpDev5g ? L.resolveDefault(callTxPowerList(txpDev5g), []) : Promise.resolve([]),
				infoDev2g ? L.resolveDefault(callIwInfo(infoDev2g), {}) : Promise.resolve({}),
				infoDev5g ? L.resolveDefault(callIwInfo(infoDev5g), {}) : Promise.resolve({}),
				Promise.all(uniqueIfs.map(function(item) {
					return L.resolveDefault(callAssocList(item.ifname), []).then(function(list) {
						return { meta: item, clients: Array.isArray(list) ? list : [] };
					});
				}))
			]).then(function(extra) {
				var live2g = (extra[4] && Object.keys(extra[4]).length) ? extra[4] : infoFb2g;
				var live5g = (extra[5] && Object.keys(extra[5]).length) ? extra[5] : infoFb5g;
				return {
					wStatus: wStatus,
					hostHints: base[2] || {},
					relayRaw: base[3] || '',
					wifiwanStatus: base[4] || {},
					radios: radios,
					freqRaw: extra[0] || [],
					countries: extra[1] || [],
					txp2g: extra[2] || [],
					txp5g: extra[3] || [],
					info2g: live2g || {},
					info5g: live5g || {},
					assocGroups: extra[6] || []
				};
			});
		});
	},

	buildRadioCards: function(state) {
		var r2g = state.radios.r2g;
		var r5g = state.radios.r5g;
		var cards = [];

		[
			{ name: r2g, band: '2g', title: _('2.4 GHz Radio'), info: state.info2g },
			{ name: r5g, band: '5g', title: _('5 GHz Radio'),   info: state.info5g }
		].forEach(function(entry) {
			if (!entry.name) return;
			var sec = uci.get('wireless', entry.name) || {};
			var st = (state.wStatus && state.wStatus[entry.name]) || {};
			var cfg = st.config || {};
			var ifs = findActiveIfnames(state.wStatus, entry.name);
			var isUp = !!st.up && !wifiModel.isTrueFlag(sec.disabled) && ifs.length > 0;
			var liveInfo = entry.info || {};

			var chDisplay = (liveInfo.channel != null && liveInfo.channel > 0)
				? String(liveInfo.channel) + (liveInfo.frequency ? (' (' + liveInfo.frequency + ' MHz)') : '')
				: (cfg.channel || sec.channel || 'auto');
			var htDisplay = (liveInfo.htmode && liveInfo.htmode !== 'NOHT')
				? liveInfo.htmode
				: (cfg.htmode || sec.htmode || wifiModel.defaultHtmode(entry.band));
			var txpDisplay = (liveInfo.txpower != null && liveInfo.txpower > 0)
				? (liveInfo.txpower + ' dBm')
				: (sec.txpower ? (sec.txpower + ' dBm') : _('Auto'));
			var ccDisplay = liveInfo.country || cfg.country || sec.country || '-';
			var clientCount = 0;
			var ifSet = {};
			ifs.forEach(function(x) { ifSet[x.ifname] = true; });
			state.assocGroups.forEach(function(g) {
				if (ifSet[g.meta.ifname])
					clientCount += g.clients.length;
			});

			cards.push(E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, entry.title + ' (' + entry.name + ')'),
						isUp ? egress.badge(_('Active'), 'ok') : egress.badge(_('Inactive'), 'warn')
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('Channel'), chDisplay),
						egress.kvRow(_('Mode & Width'), htDisplay + ' (' + wifiModel.formatHtmodeLabel(htDisplay) + ')'),
						egress.kvRow(_('Transmit Power'), txpDisplay),
						egress.kvRow(_('Country Code'), ccDisplay),
						egress.kvRow(_('Active Interfaces / Clients'), ifs.length + ' / ' + clientCount)
					])
				])
			]));
		});

		return E('div', { 'class': 'lg-grid' }, cards);
	},

	buildSsidCards: function(state, self) {
		var r2g = state.radios.r2g;
		var r5g = state.radios.r5g;
		var ifaces = (uci.sections('wireless', 'wifi-iface') || []).filter(function(sec) {
			return sec['.name'] !== 'wifi_relay_sta';
		});
		var sec2g = r2g ? (uci.get('wireless', r2g) || {}) : {};
		var sec5g = r5g ? (uci.get('wireless', r5g) || {}) : {};

		if (!ifaces.length) {
			return E('div', { 'class': 'lg-card' }, [
				E('p', { 'style': 'margin:0;opacity:0.75' }, _('No wireless networks configured. Click "Add Wireless Network" to create one.'))
			]);
		}

		var cards = ifaces.map(function(sec) {
			var sid = sec['.name'];
			var isNonAp = !!(sec.mode && sec.mode !== 'ap');
			var bandMode = wifiModel.detectBandMode(sec, r2g, r5g);
			var devDisabled = wifiModel.isTrueFlag(sec.disabled);
			var chParts = [];
			if (bandMode === '2g' || bandMode === 'dual' || bandMode === 'mlo') {
				var c2 = sec2g.channel || 'auto';
				var h2 = sec2g.htmode || wifiModel.defaultHtmode('2g');
				chParts.push('2.4G: ' + _('Ch ') + c2 + ' / ' + wifiModel.formatHtmodeLabel(h2));
			}
			if (bandMode === '5g' || bandMode === 'dual' || bandMode === 'mlo') {
				var c5 = sec5g.channel || 'auto';
				var h5 = sec5g.htmode || wifiModel.defaultHtmode('5g');
				chParts.push('5G: ' + _('Ch ') + c5 + ' / ' + wifiModel.formatHtmodeLabel(h5));
			}

			var roamTag = (bandMode === 'dual' && wifiModel.isTrueFlag(sec.ieee80211k) && wifiModel.isTrueFlag(sec.bss_transition))
				? _('802.11k/v Enabled') : null;

			return E('div', { 'class': 'lg-card' }, [
				E('div', {}, [
					E('div', { 'class': 'lg-card-head' }, [
						E('h3', { 'class': 'lg-card-title' }, sec.ssid || sid),
						E('div', { 'style': 'display:flex;gap:6px;flex-wrap:wrap;align-items:center' }, [
							isNonAp ? egress.badge(String(sec.mode).toUpperCase(), 'info') : null,
							bandModeBadge(bandMode),
							devDisabled ? egress.badge(_('Disabled'), 'err') : egress.badge(_('Enabled'), 'ok')
						].filter(Boolean))
					]),
					E('div', { 'class': 'lg-kv-list' }, [
						egress.kvRow(_('Band & Channels'), chParts.length ? chParts.join('  |  ') : wifiModel.toArray(sec.device).join(', ')),
						egress.kvRow(_('Security'), encLabel(sec.encryption)),
						egress.kvRow(_('Network'), wifiModel.toArray(sec.network).join(', ') || '-'),
						roamTag ? egress.kvRow(_('Smart Roaming'), roamTag) : null
					].filter(Boolean))
				]),
				E('div', { 'class': 'lg-card-foot' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button ' + (devDisabled ? 'cbi-button-apply' : 'cbi-button-neutral'),
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							if (devDisabled) {
								uci.set('wireless', sid, 'disabled', '0');
								wifiModel.toArray(sec.device).forEach(function(dn) {
									if (uci.get('wireless', dn))
										uci.set('wireless', dn, 'disabled', '0');
								});
							} else {
								uci.set('wireless', sid, 'disabled', '1');
							}
							return uci.save().then(function() {
								return uci.apply();
							}).then(function() {
								ui.addNotification(null, E('p', devDisabled ? _('Wireless network enabled.') : _('Wireless network disabled.')));
								return self.refreshState();
							}).catch(function(err) {
								uci.unload('wireless');
								uci.load('wireless');
								ui.addNotification(null, E('p', _('Failed to update wireless state: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, devDisabled ? _('Enable') : _('Disable')),
					isNonAp
						? E('a', {
							'class': 'cbi-button cbi-button-neutral',
							'href': L.url('admin/network/wireless-advanced')
						}, _('Advanced LuCI Wireless'))
						: E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-action',
							'click': function() {
								self.openSsidModal(sid, state);
							}
						}, _('Edit')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-remove',
						'click': function() {
							if (!window.confirm(_('Delete wireless network "%s"?').format(sec.ssid || sid)))
								return;
							uci.remove('wireless', sid);
							return uci.save().then(function() {
								return uci.apply();
							}).then(function() {
								ui.addNotification(null, E('p', _('Wireless network deleted.')));
								return self.refreshState();
							}).catch(function(err) {
								uci.unload('wireless');
								uci.load('wireless');
								ui.addNotification(null, E('p', _('Failed to delete wireless network: ') + (err && err.message ? err.message : String(err))), 'error');
							});
						}
					}, _('Delete'))
				])
			]);
		});

		return E('div', { 'class': 'lg-grid' }, cards);
	},

	buildAssocTable: function(state) {
		var rows = [];
		var hints = state.hostHints || {};

		state.assocGroups.forEach(function(g) {
			var label = g.meta.ssid ? (g.meta.ssid + ' (' + g.meta.ifname + ')') : g.meta.ifname;
			g.clients.forEach(function(c) {
				var mac = String(c.mac || '').toUpperCase();
				var hint = hints[mac] || hints[mac.toLowerCase()] || {};
				var name = hint.name || (Array.isArray(hint.ipaddrs) && hint.ipaddrs[0]) || '-';
				if (hint.name && Array.isArray(hint.ipaddrs) && hint.ipaddrs[0])
					name = hint.name + ' (' + hint.ipaddrs[0] + ')';
				var sig = (c.signal != null) ? (c.signal + ' dBm') : '-';
				rows.push(E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td' }, label),
					E('td', { 'class': 'td' }, mac),
					E('td', { 'class': 'td' }, name),
					E('td', { 'class': 'td' }, sig),
					E('td', { 'class': 'td' }, formatRate(c.rx) + ' / ' + formatRate(c.tx))
				]));
			});
		});

		if (!rows.length) {
			rows.push(E('tr', { 'class': 'tr placeholder' }, [
				E('td', { 'class': 'td', 'colspan': '5' }, E('em', {}, _('No wireless clients connected.')))
			]));
		}

		return E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, _('Network')),
				E('th', { 'class': 'th' }, _('MAC Address')),
				E('th', { 'class': 'th' }, _('Host / IP')),
				E('th', { 'class': 'th' }, _('Signal')),
				E('th', { 'class': 'th' }, _('RX / TX Rate'))
			])
		].concat(rows));
	},

	openSsidModal: function(sid, state) {
		var self = this;
		var isNew = !sid;
		var r2g = state.radios.r2g;
		var r5g = state.radios.r5g;
		var sec = isNew ? {} : (uci.get('wireless', sid) || {});
		var sec2g = r2g ? (uci.get('wireless', r2g) || {}) : {};
		var sec5g = r5g ? (uci.get('wireless', r5g) || {}) : {};

		var freqItems2g = wifiModel.parseFreqList(state.freqRaw, '2g');
		var freqItems5g = wifiModel.parseFreqList(state.freqRaw, '5g');
		var freqMap2g = wifiModel.buildFreqMap(freqItems2g);
		var freqMap5g = wifiModel.buildFreqMap(freqItems5g);

		var initMode = isNew ? 'dual' : wifiModel.detectBandMode(sec, r2g, r5g);
		if (initMode === 'custom') initMode = 'dual';

		var draft = {
			sid: isNew ? null : sid,
			ssid: isNew ? 'LG6151M-WiFi' : (sec.ssid || ''),
			encryption: isNew ? 'sae-mixed' : (sec.encryption || 'sae-mixed'),
			key: isNew ? '' : (sec.key || ''),
			network: isNew ? 'lan' : (wifiModel.toArray(sec.network)[0] || 'lan'),
			disabled: isNew ? false : wifiModel.isTrueFlag(sec.disabled),
			hidden: wifiModel.isTrueFlag(sec.hidden),
			isolate: wifiModel.isTrueFlag(sec.isolate),
			bandMode: initMode,
			roamAssist: isNew ? true : (wifiModel.isTrueFlag(sec.ieee80211k) || wifiModel.isTrueFlag(sec.bss_transition)),
			channel2g: String(sec2g.channel || 'auto'),
			htmode2g: String(sec2g.htmode || wifiModel.defaultHtmode('2g')),
			channel5g: String(sec5g.channel || 'auto'),
			htmode5g: String(sec5g.htmode || wifiModel.defaultHtmode('5g')),
			acsExcludeDfs: wifiModel.isTrueFlag(sec5g.acs_exclude_dfs),
			disablePeers: []
		};

		var errBox = E('div', { 'class': 'lg-notice lg-notice-warn', 'style': 'display:none;margin-bottom:12px' });
		var mloEncHint = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-top:6px' });

		var enabledChk = E('input', { 'type': 'checkbox', 'checked': !draft.disabled ? 'checked' : null });
		var ssidInput = E('input', { 'type': 'text', 'class': 'cbi-input-text', 'maxlength': '32', 'value': draft.ssid, 'placeholder': 'My-WiFi' });
		var encSel = E('select', { 'class': 'cbi-input-select' });
		var keyInput = E('input', { 'type': 'password', 'class': 'cbi-input-text', 'value': draft.key, 'autocomplete': 'new-password' });
		var keyRow = E('div', { 'class': 'cbi-value' });
		var pwdToggleBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-neutral',
			'click': function() {
				var show = keyInput.type === 'password';
				keyInput.type = show ? 'text' : 'password';
				pwdToggleBtn.textContent = show ? _('Hide') : _('Show');
			}
		}, _('Show'));

		var netChoices = getNetworkChoices(draft.network);
		var netSel = E('select', { 'class': 'cbi-input-select' }, netChoices.map(function(n) {
			return E('option', { 'value': n, 'selected': n === draft.network ? 'selected' : null }, n);
		}));

		var hiddenChk = E('input', { 'type': 'checkbox', 'checked': draft.hidden ? 'checked' : null });
		var isolateChk = E('input', { 'type': 'checkbox', 'checked': draft.isolate ? 'checked' : null });
		var roamChk = E('input', { 'type': 'checkbox', 'checked': draft.roamAssist ? 'checked' : null });
		var roamWrap = E('div', { 'class': 'lg-radio-extra', 'style': 'display:none' }, [
			E('label', { 'class': 'lg-check-label' }, [
				roamChk,
				' ',
				_('Enable 802.11k/v Roaming Assist (Recommended)')
			])
		]);

		// Radio 2.4G controls
		var proto2gSel = E('select', { 'class': 'cbi-input-select' });
		var ch2gSel = E('select', { 'class': 'cbi-input-select' }, freqItems2g.map(function(it) {
			return E('option', { 'value': it.value, 'selected': it.value === draft.channel2g ? 'selected' : null }, formatChannelLabel(it));
		}));
		if (draft.channel2g && !freqMap2g[draft.channel2g]) {
			ch2gSel.appendChild(E('option', { 'value': draft.channel2g, 'selected': 'selected' }, draft.channel2g + ' (' + _('Custom') + ')'));
		}
		var width2gSel = E('select', { 'class': 'cbi-input-select' });
		var shared2gNote = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-top:8px' });
		var panel2g = E('div', { 'class': 'lg-radio-panel' }, [
			E('h4', { 'class': 'lg-radio-panel-title' }, _('2.4 GHz Radio Settings') + ' (' + (r2g || 'radio0') + ')'),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Protocol')), proto2gSel ]),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Channel')), ch2gSel ]),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Channel Width')), width2gSel ]),
			shared2gNote
		]);

		// Radio 5G controls
		var proto5gSel = E('select', { 'class': 'cbi-input-select' });
		var ch5gSel = E('select', { 'class': 'cbi-input-select' }, freqItems5g.map(function(it) {
			return E('option', { 'value': it.value, 'selected': it.value === draft.channel5g ? 'selected' : null }, formatChannelLabel(it));
		}));
		if (draft.channel5g && !freqMap5g[draft.channel5g]) {
			ch5gSel.appendChild(E('option', { 'value': draft.channel5g, 'selected': 'selected' }, draft.channel5g + ' (' + _('Custom') + ')'));
		}
		var width5gSel = E('select', { 'class': 'cbi-input-select' });
		var acsNoDfsChk = E('input', { 'type': 'checkbox', 'checked': draft.acsExcludeDfs ? 'checked' : null });
		var acsNoDfsWrap = E('div', { 'style': 'margin-top:8px;display:none' }, [
			E('label', { 'class': 'lg-check-label' }, [
				acsNoDfsChk,
				' ',
				_('Exclude DFS channels from Auto selection')
			])
		]);
		var dfsWarnNote = E('div', { 'class': 'lg-notice lg-notice-warn', 'style': 'display:none;margin-top:8px' },
			_('This 5 GHz setting uses DFS channels and requires ~60 seconds of radar detection (CAC) before 5 GHz comes online. MLO clients will connect on 2.4 GHz first and aggregate 5 GHz automatically once ready.'));
		var shared5gNote = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-top:8px' });
		var panel5g = E('div', { 'class': 'lg-radio-panel' }, [
			E('h4', { 'class': 'lg-radio-panel-title' }, _('5 GHz Radio Settings') + ' (' + (r5g || 'radio1') + ')'),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Protocol')), proto5gSel ]),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Channel')), ch5gSel ]),
			E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Channel Width')), width5gSel ]),
			acsNoDfsWrap,
			dfsWarnNote,
			shared5gNote
		]);

		var dualGrid = E('div', { 'class': 'lg-radio-dual-grid' }, [ panel2g, panel5g ]);
		var mloBanner = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-bottom:10px' },
			_('Wi-Fi 7 MLO creates a single shared MLD interface aggregating 2.4 GHz and 5 GHz links. Protocol is locked to 802.11be (EHT) on both radios.'));
		var peerWrap = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-top:10px' });
		var peerCheckMap = {};

		// Band mode segmented selector
		var bandOpts = [
			{ value: '2g',   label: _('2.4 GHz') },
			{ value: '5g',   label: _('5 GHz') },
			{ value: 'dual', label: _('2.4G & 5G Dual-Band') },
			{ value: 'mlo',  label: _('2.4G & 5G MLO') }
		];
		var bandBtns = {};
		var bandSelector = E('div', { 'class': 'lg-band-selector' }, bandOpts.map(function(opt) {
			var b = E('button', {
				'type': 'button',
				'class': 'lg-band-btn' + (draft.bandMode === opt.value ? ' is-active' : ''),
				'click': function() {
					draft.bandMode = opt.value;
					refreshModalUi(true);
				}
			}, opt.label);
			bandBtns[opt.value] = b;
			return b;
		}));

		function fillProtoSelect(sel, band, curProto, isMlo) {
			var protos = band === '5g' ? [ 'be', 'ax', 'ac' ] : [ 'be', 'ax', 'n' ];
			while (sel.firstChild) sel.removeChild(sel.firstChild);
			protos.forEach(function(p) {
				sel.appendChild(E('option', {
					'value': p,
					'selected': (isMlo ? p === 'be' : p === curProto) ? 'selected' : null
				}, protoLabel(p)));
			});
			sel.disabled = !!isMlo;
		}

		function fillWidthSelect(sel, band, proto, curHtmode, isMlo) {
			var list = wifiModel.htmodesForBand(band, proto, null, isMlo);
			var target = list.indexOf(curHtmode) >= 0 ? curHtmode : wifiModel.normalizeHtmodeForMode(band, curHtmode, isMlo);
			if (list.indexOf(target) < 0)
				target = list[list.length - 1];
			while (sel.firstChild) sel.removeChild(sel.firstChild);
			list.forEach(function(h) {
				sel.appendChild(E('option', {
					'value': h,
					'selected': h === target ? 'selected' : null
				}, wifiModel.formatHtmodeLabel(h) + ' (' + h + ')'));
			});
			return target;
		}

		function refreshEncryptionSelect(autoAdjust) {
			var isMlo = (draft.bandMode === 'mlo');
			var allowed = wifiModel.allowedEncryptions(isMlo);
			var prev = draft.encryption;
			var adjusted = false;
			if (!wifiModel.isEncryptionAllowed(prev, isMlo)) {
				draft.encryption = isMlo ? 'sae-compat' : 'sae-mixed';
				adjusted = autoAdjust;
			}
			while (encSel.firstChild) encSel.removeChild(encSel.firstChild);
			allowed.forEach(function(opt) {
				encSel.appendChild(E('option', {
					'value': opt.value,
					'selected': opt.value === draft.encryption ? 'selected' : null
				}, _(opt.label)));
			});
			if (isMlo && adjusted) {
				mloEncHint.style.display = '';
				mloEncHint.textContent = _('Encryption was switched to WPA2/WPA3 Compatibility because MLO requires WPA3/RSNO2-capable security.');
			} else if (isMlo) {
				mloEncHint.style.display = '';
				mloEncHint.textContent = _('WPA2/WPA3 Compatibility is recommended: Wi-Fi 7 clients aggregate both bands via SAE-EXT-KEY while legacy WPA2 clients can still connect.');
			} else {
				mloEncHint.style.display = 'none';
			}
			keyRow.style.display = wifiModel.needsPassphrase(draft.encryption) ? '' : 'none';
		}

		function refreshSharedNotes() {
			var allIfs = uci.sections('wireless', 'wifi-iface') || [];
			var others2g = [];
			var others5g = [];
			allIfs.forEach(function(item) {
				if (!item || item['.name'] === draft.sid) return;
				var devs = wifiModel.toArray(item.device);
				if (r2g && devs.indexOf(r2g) >= 0) others2g.push(item.ssid || item['.name']);
				if (r5g && devs.indexOf(r5g) >= 0) others5g.push(item.ssid || item['.name']);
			});
			if (others2g.length) {
				shared2gNote.style.display = '';
				shared2gNote.textContent = _('Shared radio setting: channel and width also apply to %s.').format(others2g.join(', '));
			} else {
				shared2gNote.style.display = 'none';
			}
			if (others5g.length) {
				shared5gNote.style.display = '';
				shared5gNote.textContent = _('Shared radio setting: channel and width also apply to %s.').format(others5g.join(', '));
			} else {
				shared5gNote.style.display = 'none';
			}
		}

		function refreshDfsUi() {
			var ch5 = ch5gSel.value || 'auto';
			var ht5 = width5gSel.value || draft.htmode5g;
			acsNoDfsWrap.style.display = (ch5 === 'auto') ? '' : 'none';
			dfsWarnNote.style.display = wifiModel.isDfsWarning(ch5, ht5, acsNoDfsChk.checked, freqMap5g) ? '' : 'none';
		}

		function refreshPeerOptions() {
			var allIfs = uci.sections('wireless', 'wifi-iface') || [];
			var peers = wifiModel.findPeerRedundantIfaces(allIfs, draft.sid, draft.bandMode, netSel.value, r2g, r5g);
			peerCheckMap = {};
			if (!peers.length) {
				peerWrap.style.display = 'none';
				return;
			}
			while (peerWrap.firstChild) peerWrap.removeChild(peerWrap.firstChild);
			peerWrap.style.display = '';
			peerWrap.appendChild(E('div', { 'style': 'font-weight:600;margin-bottom:6px' },
				_('Existing single-band SSIDs on "%s" detected:').format(netSel.value)));
			peers.forEach(function(p) {
				var chk = E('input', { 'type': 'checkbox', 'checked': 'checked' });
				peerCheckMap[p.sid] = chk;
				peerWrap.appendChild(E('label', { 'class': 'lg-check-label', 'style': 'display:block;margin-top:4px' }, [
					chk,
					' ',
					_('Disable "%s" (%s) to avoid duplicate SSIDs').format(p.ssid, bandModeLabel(p.bandMode))
				]));
			});
		}

		function refreshModalUi(fromModeChange) {
			var mode = draft.bandMode;
			var isMlo = (mode === 'mlo');
			var use2g = (mode === '2g' || mode === 'dual' || mode === 'mlo');
			var use5g = (mode === '5g' || mode === 'dual' || mode === 'mlo');

			Object.keys(bandBtns).forEach(function(k) {
				bandBtns[k].classList.toggle('is-active', k === mode);
			});

			panel2g.style.display = use2g ? '' : 'none';
			panel5g.style.display = use5g ? '' : 'none';
			dualGrid.classList.toggle('is-dual', use2g && use5g);
			roamWrap.style.display = (mode === 'dual') ? '' : 'none';
			mloBanner.style.display = isMlo ? '' : 'none';

			var proto2 = isMlo ? 'be' : wifiModel.protoFromHtmode(draft.htmode2g);
			var proto5 = isMlo ? 'be' : wifiModel.protoFromHtmode(draft.htmode5g);
			fillProtoSelect(proto2gSel, '2g', proto2, isMlo);
			fillProtoSelect(proto5gSel, '5g', proto5, isMlo);
			draft.htmode2g = fillWidthSelect(width2gSel, '2g', proto2, draft.htmode2g, isMlo);
			draft.htmode5g = fillWidthSelect(width5gSel, '5g', proto5, draft.htmode5g, isMlo);

			refreshEncryptionSelect(!!fromModeChange);
			refreshSharedNotes();
			refreshDfsUi();
			refreshPeerOptions();
		}

		encSel.addEventListener('change', function() {
			draft.encryption = encSel.value;
			keyRow.style.display = wifiModel.needsPassphrase(draft.encryption) ? '' : 'none';
		});
		netSel.addEventListener('change', refreshPeerOptions);
		proto2gSel.addEventListener('change', function() {
			draft.htmode2g = fillWidthSelect(width2gSel, '2g', proto2gSel.value, draft.htmode2g, draft.bandMode === 'mlo');
		});
		proto5gSel.addEventListener('change', function() {
			draft.htmode5g = fillWidthSelect(width5gSel, '5g', proto5gSel.value, draft.htmode5g, draft.bandMode === 'mlo');
			refreshDfsUi();
		});
		ch5gSel.addEventListener('change', refreshDfsUi);
		width5gSel.addEventListener('change', function() {
			draft.htmode5g = width5gSel.value;
			refreshDfsUi();
		});
		width2gSel.addEventListener('change', function() {
			draft.htmode2g = width2gSel.value;
		});
		acsNoDfsChk.addEventListener('change', refreshDfsUi);

		keyRow.appendChild(E('label', { 'class': 'cbi-value-title' }, _('Password')));
		keyRow.appendChild(E('div', { 'class': 'cbi-value-field' }, [
			E('div', { 'class': 'lg-pwd-wrap' }, [ keyInput, pwdToggleBtn ])
		]));

		refreshModalUi(false);

		var body = E('div', { 'class': 'cbi-map lg-wifi-modal' }, [
			errBox,
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Enabled')),
				E('div', { 'class': 'cbi-value-field' }, [ enabledChk ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('SSID')),
				E('div', { 'class': 'cbi-value-field' }, [ ssidInput ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Band Mode')),
				E('div', { 'class': 'cbi-value-field' }, [ bandSelector ])
			]),
			mloBanner,
			dualGrid,
			roamWrap,
			peerWrap,
			E('div', { 'class': 'cbi-value', 'style': 'margin-top:12px' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Security')),
				E('div', { 'class': 'cbi-value-field' }, [ encSel, mloEncHint ])
			]),
			keyRow,
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Network')),
				E('div', { 'class': 'cbi-value-field' }, [ netSel ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Options')),
				E('div', { 'class': 'cbi-value-field', 'style': 'display:flex;gap:16px;flex-wrap:wrap;align-items:center' }, [
					E('label', { 'class': 'lg-check-label' }, [ hiddenChk, ' ', _('Hide SSID') ]),
					E('label', { 'class': 'lg-check-label' }, [ isolateChk, ' ', _('Client Isolation') ])
				])
			]),
			E('div', { 'class': 'right', 'style': 'margin-top:16px;display:flex;justify-content:flex-end;gap:8px' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-neutral',
					'click': function() {
						ui.hideModal();
						uci.unload('wireless');
						return uci.load('wireless');
					}
				}, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-save',
					'click': function(ev) {
						var saveBtn = ev.currentTarget;
						var submitDraft = {
							sid: draft.sid,
							ssid: ssidInput.value,
							encryption: encSel.value,
							key: keyInput.value,
							network: netSel.value,
							disabled: !enabledChk.checked,
							hidden: hiddenChk.checked,
							isolate: isolateChk.checked,
							bandMode: draft.bandMode,
							roamAssist: roamChk.checked,
							channel2g: ch2gSel.value,
							htmode2g: width2gSel.value,
							channel5g: ch5gSel.value,
							htmode5g: width5gSel.value,
							acsExcludeDfs: acsNoDfsChk.checked,
							disablePeers: Object.keys(peerCheckMap).filter(function(ps) {
								return peerCheckMap[ps].checked;
							})
						};

						var errs = wifiModel.validateDraft(submitDraft, freqMap2g, freqMap5g);
						if (errs.length) {
							errBox.style.display = '';
							errBox.textContent = errs.map(function(e) {
								if (e && typeof e === 'object' && e.msg) {
									var t = _(e.msg);
									return (typeof t.format === 'function') ? t.format.apply(t, e.args || []) : t;
								}
								return _(e);
							}).join(' ');
							return;
						}
						errBox.style.display = 'none';
						saveBtn.disabled = true;

						wifiModel.applyDraft(uci, submitDraft, state.radios);
						return uci.save().then(function() {
							return uci.apply();
						}).then(function() {
							ui.hideModal();
							ui.addNotification(null, E('p', _('Wireless settings saved and applied.')));
							return self.refreshState();
						}).catch(function(err) {
							uci.unload('wireless');
							uci.load('wireless');
							errBox.style.display = '';
							errBox.textContent = _('Failed to save wireless settings: ') + (err && err.message ? err.message : String(err));
							saveBtn.disabled = false;
						});
					}
				}, _('Save & Apply'))
			])
		]);

		ui.showModal(isNew ? _('Add Wireless Network') : (_('Edit Wireless Network') + ': ' + (sec.ssid || sid)), [ body ]);
	},

	openHardwareModal: function(state) {
		var self = this;
		var r2g = state.radios.r2g;
		var r5g = state.radios.r5g;
		var sec2g = r2g ? (uci.get('wireless', r2g) || {}) : {};
		var sec5g = r5g ? (uci.get('wireless', r5g) || {}) : {};
		var curCountry = sec2g.country || sec5g.country || 'CN';

		var countrySel = E('select', { 'class': 'cbi-input-select' });
		countrySel.appendChild(E('option', { 'value': '', 'selected': !curCountry ? 'selected' : null }, _('Driver Default')));
		var countrySeen = false;
		(state.countries || []).forEach(function(c) {
			if (c.iso3166 === curCountry)
				countrySeen = true;
			countrySel.appendChild(E('option', {
				'value': c.iso3166,
				'selected': c.iso3166 === curCountry ? 'selected' : null
			}, c.iso3166 + ' - ' + c.country));
		});
		if (curCountry && !countrySeen) {
			countrySel.appendChild(E('option', { 'value': curCountry, 'selected': 'selected' }, curCountry));
		}

		function makeTxpSelect(list, curVal) {
			var sel = E('select', { 'class': 'cbi-input-select' });
			var curStr = (curVal !== undefined && curVal !== null) ? String(curVal) : '';
			var txpSeen = false;
			sel.appendChild(E('option', { 'value': '', 'selected': !curStr ? 'selected' : null }, _('Auto (Maximum Allowed)')));
			(list || []).forEach(function(item) {
				var v = String(item.dbm);
				if (v === curStr)
					txpSeen = true;
				sel.appendChild(E('option', {
					'value': v,
					'selected': v === curStr ? 'selected' : null
				}, item.dbm + ' dBm (' + item.mw + ' mW)'));
			});
			if (curStr && !txpSeen) {
				sel.appendChild(E('option', { 'value': curStr, 'selected': 'selected' }, curStr + ' dBm'));
			}
			return sel;
		}

		var txp2gSel = makeTxpSelect(state.txp2g, sec2g.txpower);
		var txp5gSel = makeTxpSelect(state.txp5g, sec5g.txpower);
		var legacyChk = E('input', { 'type': 'checkbox', 'checked': wifiModel.isTrueFlag(sec2g.legacy_rates) ? 'checked' : null });
		var curDensity = String(sec2g.cell_density || '0');
		var densitySel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': '0', 'selected': curDensity === '0' ? 'selected' : null }, _('Disabled')),
			E('option', { 'value': '1', 'selected': curDensity === '1' ? 'selected' : null }, _('Normal')),
			E('option', { 'value': '2', 'selected': curDensity === '2' ? 'selected' : null }, _('High')),
			E('option', { 'value': '3', 'selected': curDensity === '3' ? 'selected' : null }, _('Very High'))
		]);

		var body = E('div', { 'class': 'cbi-map lg-wifi-modal' }, [
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Country Code')),
				E('div', { 'class': 'cbi-value-field' }, [
					countrySel,
					E('div', { 'class': 'cbi-value-description' }, _('Applied to both 2.4 GHz and 5 GHz radios simultaneously.'))
				])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('2.4 GHz Transmit Power')),
				E('div', { 'class': 'cbi-value-field' }, [ txp2gSel ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('5 GHz Transmit Power')),
				E('div', { 'class': 'cbi-value-field' }, [ txp5gSel ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Coverage Cell Density')),
				E('div', { 'class': 'cbi-value-field' }, [ densitySel ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Legacy 802.11b Rates (2.4 GHz)')),
				E('div', { 'class': 'cbi-value-field' }, [
					E('label', { 'class': 'lg-check-label' }, [ legacyChk, ' ', _('Allow legacy 802.11b rates') ])
				])
			]),
			E('div', { 'class': 'right', 'style': 'margin-top:16px;display:flex;justify-content:flex-end;gap:8px' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-neutral',
					'click': function() {
						ui.hideModal();
						uci.unload('wireless');
						return uci.load('wireless');
					}
				}, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-save',
					'click': function(ev) {
						var btn = ev.currentTarget;
						btn.disabled = true;
						[ r2g, r5g ].forEach(function(rn) {
							if (!rn) return;
							if (countrySel.value)
								uci.set('wireless', rn, 'country', countrySel.value);
							else
								uci.unset('wireless', rn, 'country');
							uci.set('wireless', rn, 'cell_density', densitySel.value);
						});
						if (r2g) {
							if (txp2gSel.value) uci.set('wireless', r2g, 'txpower', txp2gSel.value);
							else uci.unset('wireless', r2g, 'txpower');
							if (legacyChk.checked) uci.set('wireless', r2g, 'legacy_rates', '1');
							else uci.unset('wireless', r2g, 'legacy_rates');
						}
						if (r5g) {
							if (txp5gSel.value) uci.set('wireless', r5g, 'txpower', txp5gSel.value);
							else uci.unset('wireless', r5g, 'txpower');
						}
						return uci.save().then(function() {
							return uci.apply();
						}).then(function() {
							ui.hideModal();
							ui.addNotification(null, E('p', _('Radio hardware settings applied.')));
							return self.refreshState();
						}).catch(function(err) {
							uci.unload('wireless');
							uci.load('wireless');
							ui.addNotification(null, E('p', _('Failed to apply radio hardware settings: ') + (err && err.message ? err.message : String(err))), 'error');
							btn.disabled = false;
						});
					}
				}, _('Save & Apply'))
			])
		]);

		ui.showModal(_('Radio Hardware Settings'), [ body ]);
	},

	buildRelayCard: function(state, self) {
		var kv = egress.parseKvText(state.relayRaw);
		var sec = uci.get('lg6151m', 'wifi_relay') || {};
		var enabled = wifiModel.isTrueFlag(sec.enabled);
		var st = kv.state || (enabled ? 'connecting' : 'disabled');
		var wifiwan = state.wifiwanStatus || {};
		var addrs = Array.isArray(wifiwan['ipv4-address']) ? wifiwan['ipv4-address'] : [];
		var ipStr = (wifiwan.up && addrs.length) ? (addrs[0].address + '/' + addrs[0].mask) : '-';

		var badgeKind = 'warn';
		var badgeText = _('Disabled');
		if (!enabled) {
			badgeKind = 'info';
			badgeText = _('Disabled');
		} else if (st === 'connected') {
			badgeKind = 'ok';
			badgeText = _('Connected');
		} else if (st === 'yielding') {
			badgeKind = 'warn';
			badgeText = _('Yielding to AP');
		} else if (st === 'error') {
			badgeKind = 'err';
			badgeText = _('Error');
		} else {
			badgeKind = 'warn';
			badgeText = _('Connecting');
		}

		var rows = [
			egress.kvRow(_('Upstream SSID'), sec.ssid || '-'),
			egress.kvRow(_('Radio'), sec.device === 'radio0' ? '2.4 GHz (radio0)' : '5 GHz (radio1)'),
			egress.kvRow(_('wifiwan IPv4'), ipStr),
			egress.kvRow(_('Signal'), kv.signal ? (kv.signal + ' dBm') : '-')
		];
		if (enabled && kv.mlo_shared === '1')
			rows.push(egress.kvRow(_('Radio Sharing'), _('MLO Shared (auto-follow channel)')));
		else if (enabled && kv.shared_ap === '1')
			rows.push(egress.kvRow(_('Radio Sharing'), _('Shared with Local AP')));
		if (kv.error)
			rows.push(egress.kvRow(_('Status Detail'), kv.error));

		return E('div', { 'class': 'lg-card' }, [
			E('div', {}, [
				E('div', { 'class': 'lg-card-head' }, [
					E('h3', { 'class': 'lg-card-title' }, _('WiFi Uplink Relay (WISP Client)')),
					egress.badge(badgeText, badgeKind)
				]),
				E('div', { 'class': 'lg-kv-list' }, rows)
			]),
			E('div', { 'class': 'lg-card-foot' }, [
				enabled ? E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-neutral',
					'click': function(ev) {
						var btn = ev.currentTarget;
						btn.disabled = true;
						wifiModel.applyRelayDraft(uci, {
							enabled: false,
							device: sec.device || 'radio1',
							ssid: sec.ssid || '',
							bssid: sec.bssid || '',
							encryption: sec.encryption || 'psk2',
							key: sec.key || '',
							watchdog: sec.watchdog !== '0'
						}, uci.sections('wireless', 'wifi-iface') || []);
						return uci.save().then(function() {
							return uci.apply();
						}).then(function() {
							ui.addNotification(null, E('p', _('WiFi relay disabled.')));
							return self.refreshState();
						}).catch(function(err) {
							ui.addNotification(null, E('p', _('Failed to update WiFi relay: ') + (err && err.message ? err.message : String(err))), 'error');
						}).finally(function() {
							btn.disabled = false;
						});
					}
				}, _('Disable')) : null,
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-action',
					'click': function() { self.openRelayModal(state); }
				}, _('Scan & Configure Relay'))
			].filter(Boolean))
		]);
	},

	openRelayModal: function(state) {
		var self = this;
		var allIfs = uci.sections('wireless', 'wifi-iface') || [];
		var sec = uci.get('lg6151m', 'wifi_relay') || {};
		var errBox = E('div', { 'class': 'lg-notice lg-notice-warn', 'style': 'display:none;margin-bottom:10px' });
		var conflictBox = E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'display:none;margin-bottom:10px' });

		var enChk = E('input', { 'type': 'checkbox', 'checked': wifiModel.isTrueFlag(sec.enabled) ? 'checked' : null });
		var radioSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'radio1', 'selected': (sec.device || 'radio1') === 'radio1' ? 'selected' : null }, _('5 GHz (radio1)')),
			E('option', { 'value': 'radio0', 'selected': sec.device === 'radio0' ? 'selected' : null }, _('2.4 GHz (radio0)'))
		]);
		var ssidInput = E('input', { 'type': 'text', 'class': 'cbi-input-text', 'maxlength': '32', 'value': sec.ssid || '', 'placeholder': 'Hotspot-SSID' });
		var bssidInput = E('input', { 'type': 'text', 'class': 'cbi-input-text', 'value': sec.bssid || '', 'placeholder': _('Optional (auto)') });
		var encSel = E('select', { 'class': 'cbi-input-select' }, wifiModel.RELAY_ENCRYPTIONS.map(function(opt) {
			return E('option', { 'value': opt.value, 'selected': opt.value === (sec.encryption || 'psk2') ? 'selected' : null }, _(opt.label));
		}));
		var keyInput = E('input', { 'type': 'password', 'class': 'cbi-input-text', 'value': sec.key || '', 'autocomplete': 'new-password' });
		var pwdToggle = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-neutral',
			'click': function() {
				var show = keyInput.type === 'password';
				keyInput.type = show ? 'text' : 'password';
				pwdToggle.textContent = show ? _('Hide') : _('Show');
			}
		}, _('Show'));
		var keyRow = E('div', { 'class': 'cbi-value' }, [
			E('label', { 'class': 'cbi-value-title' }, _('Password')),
			E('div', { 'class': 'cbi-value-field' }, [ E('div', { 'class': 'lg-pwd-wrap' }, [ keyInput, pwdToggle ]) ])
		]);
		var wdChk = E('input', { 'type': 'checkbox', 'checked': sec.watchdog !== '0' ? 'checked' : null });
		var scanBox = E('div', { 'class': 'lg-scan-list', 'style': 'display:none' });

		function updateKeyRow() {
			keyRow.style.display = wifiModel.needsPassphrase(encSel.value) ? '' : 'none';
		}

		function updateConflictHint() {
			var rn = radioSel.value;
			if (wifiModel.hasMloOnRadio(allIfs, rn)) {
				conflictBox.style.display = '';
				conflictBox.className = 'lg-notice lg-notice-info';
				conflictBox.textContent = _('Wi-Fi 7 MLO is active on this radio. The shared MLO band follows the upstream channel automatically; if the upstream disappears, the other MLO band stays online while the AP watchdog restores this band.');
			} else if (wifiModel.hasApOnRadio(allIfs, rn)) {
				conflictBox.style.display = '';
				conflictBox.className = 'lg-notice lg-notice-info';
				conflictBox.textContent = _('An AP shares this radio. Channel will follow the upstream hotspot automatically, and the watchdog protects your local AP if the hotspot disappears.');
			} else {
				conflictBox.style.display = 'none';
			}
		}

		radioSel.addEventListener('change', updateConflictHint);
		encSel.addEventListener('change', updateKeyRow);
		updateKeyRow();
		updateConflictHint();

		var scanBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-neutral',
			'click': function() {
				scanBtn.disabled = true;
				scanBtn.textContent = _('Scanning...');
				return L.resolveDefault(callIwinfoScan(radioSel.value), []).then(function(list) {
					while (scanBox.firstChild) scanBox.removeChild(scanBox.firstChild);
					var rows = wifiModel.filterScanByRadio(list, radioSel.value).filter(function(it) { return it && it.ssid; });
					rows.sort(function(a, b) { return (b.signal || -100) - (a.signal || -100); });
					scanBox.style.display = '';
					if (!rows.length) {
						scanBox.appendChild(E('div', { 'style': 'padding:8px;opacity:0.75' }, _('No networks found.')));
						return;
					}
					var tbl = E('table', { 'class': 'table' }, [
						E('tr', { 'class': 'tr table-titles' }, [
							E('th', { 'class': 'th' }, _('SSID')),
							E('th', { 'class': 'th' }, _('Channel')),
							E('th', { 'class': 'th' }, _('Signal')),
							E('th', { 'class': 'th' }, '')
						])
					].concat(rows.map(function(item) {
						return E('tr', { 'class': 'tr' }, [
							E('td', { 'class': 'td' }, item.ssid),
							E('td', { 'class': 'td' }, String(item.channel || '-')),
							E('td', { 'class': 'td' }, (item.signal != null ? (item.signal + ' dBm') : '-')),
							E('td', { 'class': 'td' }, [
								E('button', {
									'type': 'button',
									'class': 'cbi-button cbi-button-action',
									'click': function() {
										enChk.checked = true;
										ssidInput.value = item.ssid;
										bssidInput.value = '';
										encSel.value = wifiModel.detectScanEncryption(item.encryption);
										updateKeyRow();
										keyInput.focus();
									}
								}, _('Select'))
							])
						]);
					})));
					scanBox.appendChild(tbl);
				}).finally(function() {
					scanBtn.disabled = false;
					scanBtn.textContent = _('Scan Nearby Wi-Fi');
				});
			}
		}, _('Scan Nearby Wi-Fi'));

		var body = E('div', { 'class': 'cbi-map lg-wifi-modal' }, [
			errBox,
			conflictBox,
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Enable WiFi Relay')),
				E('div', { 'class': 'cbi-value-field' }, [ enChk ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Radio')),
				E('div', { 'class': 'cbi-value-field' }, [
					E('div', { 'style': 'display:flex;gap:8px;flex-wrap:wrap;align-items:center' }, [ radioSel, scanBtn ]),
					scanBox
				])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Upstream SSID')),
				E('div', { 'class': 'cbi-value-field' }, [ ssidInput ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Security')),
				E('div', { 'class': 'cbi-value-field' }, [ encSel ])
			]),
			keyRow,
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('BSSID')),
				E('div', { 'class': 'cbi-value-field' }, [ bssidInput ])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('AP Watchdog')),
				E('div', { 'class': 'cbi-value-field' }, [
					E('label', { 'class': 'lg-check-label' }, [ wdChk, ' ', _('Protect local AP if upstream Wi-Fi disconnects') ])
				])
			]),
			E('div', { 'class': 'right', 'style': 'margin-top:16px;display:flex;justify-content:flex-end;gap:8px' }, [
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-neutral',
					'click': function() { ui.hideModal(); }
				}, _('Cancel')),
				E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-save',
					'click': function(ev) {
						var saveBtn = ev.currentTarget;
						var draft = {
							enabled: enChk.checked,
							device: radioSel.value,
							ssid: ssidInput.value,
							bssid: bssidInput.value.trim(),
							encryption: encSel.value,
							key: keyInput.value,
							watchdog: wdChk.checked
						};
						var errs = wifiModel.validateRelayDraft(draft, allIfs);
						if (errs.length) {
							errBox.style.display = '';
							errBox.textContent = errs.map(function(e) { return _(e); }).join(' ');
							return;
						}
						errBox.style.display = 'none';
						saveBtn.disabled = true;
						wifiModel.applyRelayDraft(uci, draft, allIfs);
						return uci.save().then(function() {
							return uci.apply();
						}).then(function() {
							ui.hideModal();
							ui.addNotification(null, E('p', _('WiFi relay settings saved and applied.')));
							return self.refreshState();
						}).catch(function(err) {
							errBox.style.display = '';
							errBox.textContent = _('Failed to update WiFi relay: ') + (err && err.message ? err.message : String(err));
							saveBtn.disabled = false;
						});
					}
				}, _('Save & Apply'))
			])
		]);

		ui.showModal(_('WiFi Uplink Relay (WISP Client)'), [ body ]);
	},

	refreshState: function() {
		var self = this;
		return this.load().then(function(next) {
			self._state = next;
			if (self._radioWrap) {
				while (self._radioWrap.firstChild) self._radioWrap.removeChild(self._radioWrap.firstChild);
				self._radioWrap.appendChild(self.buildRadioCards(next));
			}
			if (self._relayWrap) {
				while (self._relayWrap.firstChild) self._relayWrap.removeChild(self._relayWrap.firstChild);
				self._relayWrap.appendChild(self.buildRelayCard(next, self));
			}
			if (self._ssidWrap) {
				while (self._ssidWrap.firstChild) self._ssidWrap.removeChild(self._ssidWrap.firstChild);
				self._ssidWrap.appendChild(self.buildSsidCards(next, self));
			}
			if (self._assocWrap) {
				while (self._assocWrap.firstChild) self._assocWrap.removeChild(self._assocWrap.firstChild);
				self._assocWrap.appendChild(self.buildAssocTable(next));
			}
		});
	},

	render: function(state) {
		var self = this;
		self._state = state;
		self._radioWrap = E('div', {}, [ this.buildRadioCards(state) ]);
		self._relayWrap = E('div', {}, [ this.buildRelayCard(state, self) ]);
		self._ssidWrap = E('div', {}, [ this.buildSsidCards(state, self) ]);
		self._assocWrap = E('div', {}, [ this.buildAssocTable(state) ]);

		poll.add(function() {
			return L.resolveDefault(callWirelessStatus(), {}).then(function(wStatus) {
				var uniqueIfs = findUniqueActiveIfnames(wStatus).filter(function(item) { return item.mode === 'ap'; });
				var r2gIfs = findActiveIfnames(wStatus, self._state.radios.r2g);
				var r5gIfs = findActiveIfnames(wStatus, self._state.radios.r5g);
				var r2gNonMlo = r2gIfs.filter(function(x) { return !x.mlo; })[0];
				var r5gNonMlo = r5gIfs.filter(function(x) { return !x.mlo; })[0];
				var infoEntry2g = r2gNonMlo || r2gIfs[0] || null;
				var infoEntry5g = r5gNonMlo || r5gIfs[0] || null;
				var infoDev2g = infoEntry2g && infoEntry2g.ifname || null;
				var infoDev5g = infoEntry5g && infoEntry5g.ifname || null;
				var infoFb2g = infoEntry2g && infoEntry2g.iwinfo || {};
				var infoFb5g = infoEntry5g && infoEntry5g.iwinfo || {};
				return Promise.all([
					L.resolveDefault(callHostHints(), {}),
					infoDev2g ? L.resolveDefault(callIwInfo(infoDev2g), {}) : Promise.resolve({}),
					infoDev5g ? L.resolveDefault(callIwInfo(infoDev5g), {}) : Promise.resolve({}),
					L.resolveDefault(fs.read('/run/lg6151m/wifi-relay.state'), ''),
					L.resolveDefault(egress.callWifiwanStatus(), {}),
					Promise.all(uniqueIfs.map(function(item) {
						return L.resolveDefault(callAssocList(item.ifname), []).then(function(list) {
							return { meta: item, clients: Array.isArray(list) ? list : [] };
						});
					}))
				]).then(function(res) {
					self._state.wStatus = wStatus;
					self._state.hostHints = res[0] || {};
					self._state.info2g = (res[1] && Object.keys(res[1]).length) ? res[1] : infoFb2g;
					self._state.info5g = (res[2] && Object.keys(res[2]).length) ? res[2] : infoFb5g;
					self._state.relayRaw = res[3] || '';
					self._state.wifiwanStatus = res[4] || {};
					self._state.assocGroups = res[5] || [];
					if (self._radioWrap) {
						while (self._radioWrap.firstChild) self._radioWrap.removeChild(self._radioWrap.firstChild);
						self._radioWrap.appendChild(self.buildRadioCards(self._state));
					}
					if (self._relayWrap) {
						while (self._relayWrap.firstChild) self._relayWrap.removeChild(self._relayWrap.firstChild);
						self._relayWrap.appendChild(self.buildRelayCard(self._state, self));
					}
					if (self._assocWrap) {
						while (self._assocWrap.firstChild) self._assocWrap.removeChild(self._assocWrap.firstChild);
						self._assocWrap.appendChild(self.buildAssocTable(self._state));
					}
				});
			});
		}, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('div', { 'class': 'lg-wifi-head' }, [
				E('h2', { 'style': 'margin:0' }, _('Wi-Fi & Radio Settings')),
				E('div', { 'class': 'lg-wifi-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-add',
						'click': function() { self.openSsidModal(null, self._state); }
					}, _('Add Wireless Network')),
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function() { self.openHardwareModal(self._state); }
					}, _('Radio Hardware Settings')),
					E('a', {
						'class': 'cbi-button cbi-button-neutral',
						'href': L.url('admin/network/wireless-advanced')
					}, _('Advanced LuCI Wireless'))
				])
			]),

			E('div', { 'class': 'lg-section-title' }, _('Radio Status')),
			this._radioWrap,

			E('div', { 'class': 'lg-section-title' }, _('WiFi Uplink Relay (WISP Client)')),
			this._relayWrap,

			E('div', { 'class': 'lg-section-title' }, _('Wireless Networks (SSID)')),
			this._ssidWrap,

			E('div', { 'class': 'lg-section-title' }, _('Associated Clients')),
			E('div', { 'class': 'lg-card' }, [ this._assocWrap ])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
