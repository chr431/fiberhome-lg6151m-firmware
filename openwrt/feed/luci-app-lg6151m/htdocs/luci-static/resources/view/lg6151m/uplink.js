'use strict';
'require view';
'require ui';
'require poll';
'require uci';
'require fs';
'require lg6151m.egress as egress';

function makeWeightSelect(val) {
	var sel = E('select', { 'class': 'cbi-input-select' });
	for (var i = 0; i <= 10; i++) {
		sel.appendChild(E('option', {
			'value': String(i),
			'selected': i === val ? 'selected' : null
		}, i === 0 ? _('0 (Exclude)') : String(i)));
	}
	return sel;
}

return view.extend({
	load: function() {
		egress.ensureCss();
		return Promise.all([
			L.resolveDefault(egress.callWanStatus(), {}),
			L.resolveDefault(egress.callWwanStatus(), {}),
			L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
			L.resolveDefault(egress.callWifiwanStatus(), {}),
			uci.load(['network', 'lg6151m'])
		]);
	},

	render: function(results) {
		var currentMode = egress.detectMode();
		var balCfg = egress.getBalanceConfig();
		var init = egress.buildStatus(results[0], results[1], results[2], results[3]);

		var badgeWrap = E('span', {}, [ init.badge ]);
		var statusWrap = E('div', {}, [ init.rows ]);
		var modeSel = egress.buildModeSelect(currentMode);

		var policySel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'flow', 'selected': balCfg.policy === 'flow' ? 'selected' : null }, _('Per-Connection Round-Robin (Best for Multi-Thread Downloads)')),
			E('option', { 'value': 'sticky', 'selected': balCfg.policy === 'sticky' ? 'selected' : null }, _('Host-Pair Sticky (Banking / Gaming)'))
		]);
		var wWanSel = makeWeightSelect(balCfg.weight_wan);
		var wWwanSel = makeWeightSelect(balCfg.weight_wwan);
		var wWifiSel = makeWeightSelect(balCfg.weight_wifiwan);

		var balancePanel = E('div', {
			'class': 'lg-balance-panel',
			'style': currentMode === 'balance' ? '' : 'display:none'
		}, [
			E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'margin-bottom:10px' },
				_('Distributes concurrent IPv4 connections across healthy uplinks using native nftables while preserving PPE/WED hardware offload. Set weight to 0 to exclude an uplink from aggregation.')),
			E('div', { 'class': 'lg-egress-controls', 'style': 'border-top:none;margin-top:0;padding-top:0' }, [
				E('label', { 'class': 'lg-egress-label' }, _('Distribution Policy')),
				policySel
			]),
			E('div', { 'class': 'lg-weight-grid' }, [
				E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('Wired WAN (eth1) Weight')), wWanSel ]),
				E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('5G Cellular (wwan0) Weight')), wWwanSel ]),
				E('div', { 'class': 'lg-radio-field' }, [ E('label', {}, _('WiFi Relay (wifiwan) Weight')), wWifiSel ])
			])
		]);

		modeSel.addEventListener('change', function() {
			balancePanel.style.display = (modeSel.value === 'balance') ? '' : 'none';
		});

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			'click': function() {
				var opts = {
					policy: policySel.value,
					weight_wan: parseInt(wWanSel.value, 10),
					weight_wwan: parseInt(wWwanSel.value, 10),
					weight_wifiwan: parseInt(wWifiSel.value, 10)
				};
				if (modeSel.value === 'balance' && (opts.weight_wan + opts.weight_wwan + opts.weight_wifiwan) === 0) {
					ui.addNotification(null, E('p', _('At least one uplink must have a weight greater than 0.')), 'error');
					return;
				}
				applyBtn.disabled = true;
				return egress.applyMode(modeSel.value, opts)
					.then(function() {
						ui.addNotification(null, E('p', _('Uplink egress policy applied.')));
						return refreshStatus();
					})
					.catch(function(err) {
						ui.addNotification(null, E('p', _('Failed to apply egress policy: ') + (err && err.message ? err.message : String(err))), 'error');
					})
					.finally(function() {
						applyBtn.disabled = false;
					});
			}
		}, _('Apply Egress Policy'));

		function refreshStatus() {
			return Promise.all([
				L.resolveDefault(egress.callWanStatus(), {}),
				L.resolveDefault(egress.callWwanStatus(), {}),
				L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
				L.resolveDefault(egress.callWifiwanStatus(), {})
			]).then(function(next) {
				var st = egress.buildStatus(next[0], next[1], next[2], next[3]);
				while (badgeWrap.firstChild)
					badgeWrap.removeChild(badgeWrap.firstChild);
				badgeWrap.appendChild(st.badge);

				while (statusWrap.firstChild)
					statusWrap.removeChild(statusWrap.firstChild);
				statusWrap.appendChild(st.rows);
			});
		}

		poll.add(refreshStatus, 5);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('Uplink & Egress Policy')),
			E('div', { 'class': 'lg-card lg-egress-card' }, [
				E('div', { 'class': 'lg-card-head' }, [
					E('h3', { 'class': 'lg-card-title' }, _('Multi-Uplink Routing & Aggregation (Wired / 5G / WiFi)')),
					badgeWrap
				]),
				statusWrap,
				E('div', { 'class': 'lg-egress-controls' }, [
					E('label', { 'class': 'lg-egress-label' }, _('Preferred Egress Mode')),
					E('div', { 'class': 'lg-egress-actions' }, [
						modeSel,
						applyBtn
					])
				]),
				balancePanel
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
