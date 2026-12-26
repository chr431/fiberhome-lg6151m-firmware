'use strict';
'require view';
'require ui';
'require poll';
'require uci';
'require fs';
'require lg6151m.egress as egress';
'require lg6151m.rpc as lgRpc';

function makeWeightSelect(val) {
	var sel = E('select', { 'class': 'cbi-input-select' });
	for (var i = 1; i <= 10; i++) {
		sel.appendChild(E('option', {
			'value': String(i),
			'selected': i === val ? 'selected' : null
		}, String(i)));
	}
	return sel;
}

function makePrioritySelect(val) {
	var labels = [
		_('Priority 1 (First)'),
		_('Priority 2'),
		_('Priority 3')
	];
	var sel = E('select', { 'class': 'cbi-input-select' });
	for (var i = 1; i <= 3; i++) {
		sel.appendChild(E('option', {
			'value': String(i),
			'selected': i === val ? 'selected' : null
		}, labels[i - 1]));
	}
	return sel;
}

function makeRoleSelect(val) {
	return E('select', { 'class': 'cbi-input-select' }, [
		E('option', { 'value': 'active', 'selected': val === 'active' ? 'selected' : null }, _('Active / Aggregate')),
		E('option', { 'value': 'standby', 'selected': val === 'standby' ? 'selected' : null }, _('Standby (Failover)')),
		E('option', { 'value': 'disabled', 'selected': val === 'disabled' ? 'selected' : null }, _('Disabled'))
	]);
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
			L.resolveDefault(egress.callWanStatus(), {}),
			L.resolveDefault(egress.callWwanStatus(), {}),
			L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
			L.resolveDefault(egress.callWifiwanStatus(), {}),
			uci.load(['network', 'lg6151m'])
		]);
	},

	render: function(results) {
		var cfg = egress.getPolicyConfig();
		var init = egress.buildStatus(results[0], results[1], results[2], results[3]);

		var badgeWrap = E('span', {}, [ init.badge ]);
		var statusWrap = E('div', {}, [ init.rows ]);

		var policySel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'flow', 'selected': cfg.policy === 'flow' ? 'selected' : null }, _('Per-Connection Round-Robin (Best for Multi-Thread Downloads)')),
			E('option', { 'value': 'sticky', 'selected': cfg.policy === 'sticky' ? 'selected' : null }, _('Host-Pair Sticky (Banking / Gaming)'))
		]);
		var policyRow = E('div', { 'class': 'lg-egress-controls lg-egress-policy-row' }, [
			E('label', { 'class': 'lg-egress-label' }, _('Distribution Policy')),
			policySel
		]);

		var roleSels = {};
		var weightSels = {};
		var prioSels = {};
		var disabledNotes = {};
		var tableRows = [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, _('Uplink')),
				E('th', { 'class': 'th' }, _('Role')),
				E('th', { 'class': 'th' }, _('Weight / Priority'))
			])
		];

		function syncControls() {
			var activeCnt = 0;
			egress.MEMBERS.forEach(function(iface) {
				var r = roleSels[iface].value;
				if (r === 'active') activeCnt++;
				weightSels[iface].style.display = (r === 'active') ? '' : 'none';
				prioSels[iface].style.display = (r === 'standby') ? '' : 'none';
				disabledNotes[iface].style.display = (r === 'disabled') ? '' : 'none';
			});
			policyRow.style.display = (activeCnt >= 2) ? '' : 'none';
		}

		egress.MEMBERS.forEach(function(iface) {
			var rSel = makeRoleSelect(cfg.roles[iface]);
			var wSel = makeWeightSelect(cfg.weights[iface]);
			var pSel = makePrioritySelect(cfg.priorities[iface]);
			var dNote = E('span', { 'class': 'lg-egress-muted' }, _('Excluded (no default route)'));

			rSel.addEventListener('change', syncControls);
			roleSels[iface] = rSel;
			weightSels[iface] = wSel;
			prioSels[iface] = pSel;
			disabledNotes[iface] = dNote;

			tableRows.push(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td' }, egress.uplinkLabel(iface)),
				E('td', { 'class': 'td' }, [ rSel ]),
				E('td', { 'class': 'td' }, [ wSel, pSel, dNote ])
			]));
		});

		syncControls();

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			'click': function() {
				var draft = {
					policy: policySel.value,
					roles: {},
					weights: {},
					priorities: {}
				};
				var activeCnt = 0;
				egress.MEMBERS.forEach(function(iface) {
					draft.roles[iface] = roleSels[iface].value;
					draft.weights[iface] = parseInt(weightSels[iface].value, 10);
					draft.priorities[iface] = parseInt(prioSels[iface].value, 10);
					if (draft.roles[iface] === 'active') activeCnt++;
				});
				if (activeCnt < 1) {
					ui.addNotification(null, E('p', _('At least one uplink must be set to Active / Aggregate.')), 'error');
					return;
				}
				applyBtn.disabled = true;
				return egress.applyPolicy(draft)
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
				E('div', { 'class': 'lg-balance-panel' }, [
					E('div', { 'class': 'lg-section-title', 'style': 'margin-top:0' }, _('Uplink Role & Weight')),
					E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'margin-bottom:10px' },
						_('Configure each uplink as Active (participates in routing/aggregation with weight 1-10), Standby (zero traffic until all Active uplinks fail, ordered by priority), or Disabled (excluded from default routes and DNS).')),
					E('table', { 'class': 'table lg-egress-table' }, tableRows),
					policyRow,
					E('div', { 'class': 'lg-notice lg-notice-info', 'style': 'margin-top:10px' },
						_('When two or more uplinks are set to Active, concurrent IPv4 connections are distributed via native nftables while preserving PPE/WED hardware offload. A single active uplink uses the main routing table with zero mangle overhead.')),
					E('div', { 'class': 'lg-card-foot' }, [ applyBtn ])
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
