'use strict';
'require view';
'require ui';
'require poll';
'require uci';
'require fs';
'require lg6151m.egress as egress';

return view.extend({
	load: function() {
		egress.ensureCss();
		return Promise.all([
			L.resolveDefault(egress.callWanStatus(), {}),
			L.resolveDefault(egress.callWwanStatus(), {}),
			L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), ''),
			uci.load(['network', 'lg6151m'])
		]);
	},

	render: function(results) {
		var currentMode = egress.detectMode();
		var init = egress.buildStatus(results[0], results[1], results[2]);

		var badgeWrap = E('span', {}, [ init.badge ]);
		var statusWrap = E('div', {}, [ init.rows ]);
		var modeSel = egress.buildModeSelect(currentMode);

		var applyBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-apply',
			'click': function() {
				applyBtn.disabled = true;
				return egress.applyMode(modeSel.value)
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
				L.resolveDefault(fs.read('/run/lg6151m/wanprobe.state'), '')
			]).then(function(next) {
				var st = egress.buildStatus(next[0], next[1], next[2]);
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
					E('h3', { 'class': 'lg-card-title' }, _('Internet Traffic Routing (Wired vs 5G)')),
					badgeWrap
				]),
				statusWrap,
				E('div', { 'class': 'lg-egress-controls' }, [
					E('label', { 'class': 'lg-egress-label' }, _('Preferred Egress Mode')),
					E('div', { 'class': 'lg-egress-actions' }, [
						modeSel,
						applyBtn
					])
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
