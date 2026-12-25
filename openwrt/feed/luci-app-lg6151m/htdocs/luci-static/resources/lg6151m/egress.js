'use strict';
'require baseclass';
'require uci';
'require lg6151m.rpc as lgRpc';

var callWanStatus = lgRpc.wanStatus;
var callWwanStatus = lgRpc.wwanStatus;
var callWifiwanStatus = lgRpc.wifiwanStatus;

function parseKvText(raw) {
	var map = {};
	if (!raw) return map;
	String(raw).split(/\r?\n/).forEach(function(line) {
		var idx = line.indexOf('=');
		if (idx > 0)
			map[line.slice(0, idx).trim()] = line.slice(idx + 1).trim();
	});
	return map;
}

function hasDefaultV4Route(ifaceStatus) {
	var routes = ifaceStatus && Array.isArray(ifaceStatus.route) ? ifaceStatus.route : [];
	for (var i = 0; i < routes.length; i++) {
		if (routes[i].target === '0.0.0.0' && routes[i].mask === 0)
			return routes[i];
	}
	return null;
}

function getUciDefaultRoute(sec) {
	var v = uci.get('network', sec, 'defaultroute');
	return (v === '0' || v === 0 || v === false) ? false : true;
}

function getUciMetric(sec, fallback) {
	var v = parseInt(uci.get('network', sec, 'metric'), 10);
	return isNaN(v) ? fallback : v;
}

function clampWeight(v, fallback) {
	var n = parseInt(v, 10);
	if (isNaN(n)) return fallback;
	if (n < 0) return 0;
	if (n > 10) return 10;
	return n;
}

function uplinkLabel(iface) {
	if (iface === 'wan') return _('Wired WAN (eth1)');
	if (iface === 'wwan') return _('5G Cellular (wwan0)');
	if (iface === 'wifiwan') return _('WiFi Relay (wifiwan)');
	return String(iface || _('Offline'));
}

function formatIfaceSummary(ifaceStatus, probeKv, ifaceName) {
	if (!ifaceStatus || !ifaceStatus.up)
		return _('Disconnected');
	var addrs = Array.isArray(ifaceStatus['ipv4-address']) ? ifaceStatus['ipv4-address'] : [];
	var ipStr = addrs.length ? (addrs[0].address + '/' + addrs[0].mask) : _('Up');
	var rt = hasDefaultV4Route(ifaceStatus);
	var mStr = rt && rt.metric !== undefined ? (', ' + _('metric ') + rt.metric) : (', ' + _('no default route'));
	var extra = '';
	if (probeKv && probeKv.mode === 'balance' && ifaceName) {
		var pst = probeKv['member_' + ifaceName + '_state'];
		var rtt = probeKv['member_' + ifaceName + '_rtt_ms'];
		var w = probeKv['member_' + ifaceName + '_weight'];
		var parts = [];
		if (pst) parts.push(pst);
		if (w !== undefined && w !== '') parts.push('w=' + w);
		if (rtt && rtt !== '0') parts.push(rtt + 'ms');
		if (parts.length) extra = ' [' + parts.join(', ') + ']';
	}
	return ipStr + mStr + extra;
}

return baseclass.extend({
	callWanStatus: callWanStatus,
	callWwanStatus: callWwanStatus,
	callWifiwanStatus: callWifiwanStatus,
	parseKvText: parseKvText,

	ensureCss: function() {
		var id = 'lg6151m-css';
		if (!document.getElementById(id)) {
			var link = document.createElement('link');
			link.id = id;
			link.rel = 'stylesheet';
			var ver = (L.env && L.env.resource_version) ? ('?v=' + encodeURIComponent(L.env.resource_version)) : '';
			link.href = L.resource('lg6151m/lg6151m.css') + ver;
			document.head.appendChild(link);
		}
	},

	badge: function(text, kind) {
		return E('span', { 'class': 'lg-badge lg-badge-' + (kind || 'info') }, text);
	},

	kvRow: function(label, value) {
		return E('div', { 'class': 'lg-kv' }, [
			E('span', { 'class': 'lg-kv-label' }, label),
			E('span', { 'class': 'lg-kv-val' }, value)
		]);
	},

	detectMode: function() {
		var cfgMode = uci.get('lg6151m', 'egress', 'mode');
		var valid = [
			'balance', 'wan_failover', 'wwan_primary', 'wifiwan_primary',
			'wan_only', 'wwan_only', 'wifiwan_only'
		];
		if (cfgMode && valid.indexOf(cfgMode) >= 0)
			return cfgMode;

		var wanDef = getUciDefaultRoute('wan');
		var wwanDef = getUciDefaultRoute('wwan');
		var wanMetric = getUciMetric('wan', 10);
		var wwanMetric = getUciMetric('wwan', 20);

		if (wanDef && !wwanDef)
			return 'wan_only';
		if (!wanDef && wwanDef)
			return 'wwan_only';
		if (wanDef && wwanDef && wwanMetric < wanMetric)
			return 'wwan_primary';
		return 'wan_failover';
	},

	getBalanceConfig: function() {
		return {
			policy: (uci.get('lg6151m', 'egress', 'policy') === 'sticky') ? 'sticky' : 'flow',
			weight_wan: clampWeight(uci.get('lg6151m', 'egress', 'weight_wan'), 1),
			weight_wwan: clampWeight(uci.get('lg6151m', 'egress', 'weight_wwan'), 1),
			weight_wifiwan: clampWeight(uci.get('lg6151m', 'egress', 'weight_wifiwan'), 1)
		};
	},

	resolveActiveUplink: function(wanStatus, wwanStatus, probeKv, wifiwanStatus) {
		if (probeKv && probeKv.mode === 'balance' && probeKv.active_uplink === 'balanced')
			return 'balanced';
		var wanUp = !!(wanStatus && wanStatus.up);
		var wwanUp = !!(wwanStatus && wwanStatus.up);
		var wifiUp = !!(wifiwanStatus && wifiwanStatus.up);
		var wanRoute = wanUp ? hasDefaultV4Route(wanStatus) : null;
		var wwanRoute = wwanUp ? hasDefaultV4Route(wwanStatus) : null;
		var wifiRoute = wifiUp ? hasDefaultV4Route(wifiwanStatus) : null;
		var probeEnabled = (uci.get('lg6151m', 'wanprobe', 'enabled') !== '0');

		if (probeEnabled && probeKv && probeKv.active_uplink) {
			if (probeKv.active_uplink === 'wan' && wanRoute) return 'wan';
			if (probeKv.active_uplink === 'wwan' && wwanRoute) return 'wwan';
			if (probeKv.active_uplink === 'wifiwan' && wifiRoute) return 'wifiwan';
		}

		var candidates = [];
		if (wanRoute) candidates.push({ name: 'wan', m: wanRoute.metric !== undefined ? wanRoute.metric : getUciMetric('wan', 10) });
		if (wwanRoute) candidates.push({ name: 'wwan', m: wwanRoute.metric !== undefined ? wwanRoute.metric : getUciMetric('wwan', 20) });
		if (wifiRoute) candidates.push({ name: 'wifiwan', m: wifiRoute.metric !== undefined ? wifiRoute.metric : getUciMetric('wifiwan', 30) });
		if (!candidates.length) return 'none';
		candidates.sort(function(a, b) { return a.m - b.m; });
		return candidates[0].name;
	},

	buildStatus: function(wanStatus, wwanStatus, probeRaw, wifiwanStatus) {
		var probeKv = parseKvText(probeRaw);
		var active = this.resolveActiveUplink(wanStatus, wwanStatus, probeKv, wifiwanStatus);
		var healthyList = (probeKv.healthy_uplinks && probeKv.healthy_uplinks !== 'none')
			? probeKv.healthy_uplinks.split(',').filter(Boolean) : [];
		var activeBadge, activeText;

		if (active === 'balanced') {
			activeBadge = this.badge(_('Aggregated (%d uplinks)').format(healthyList.length || 2), 'ok');
			activeText = _('Weighted Load Balance') + (healthyList.length ? (' (' + healthyList.join(' + ') + ')') : '');
		} else if (active === 'wan') {
			activeBadge = this.badge(_('Wired WAN (eth1)'), 'ok');
			activeText = _('Wired WAN (eth1)');
		} else if (active === 'wwan') {
			activeBadge = this.badge(_('5G Cellular (wwan0)'), 'info');
			activeText = _('5G Cellular (wwan0)');
		} else if (active === 'wifiwan') {
			activeBadge = this.badge(_('WiFi Relay (wifiwan)'), 'info');
			activeText = _('WiFi Relay (wifiwan)');
		} else {
			activeBadge = this.badge(_('No Active Uplink'), 'err');
			activeText = _('Offline');
		}

		var probeEnabled = (uci.get('lg6151m', 'wanprobe', 'enabled') !== '0');
		var primaryIface = (probeKv.primary_iface || uci.get('lg6151m', 'wanprobe', 'primary_iface') || 'wan');
		var primaryLabel = uplinkLabel(primaryIface);
		var backupLabel = uplinkLabel(probeKv.backup_iface || uci.get('lg6151m', 'wanprobe', 'backup_iface') || 'wwan');
		var probeText;

		if (probeKv.mode === 'balance') {
			probeText = healthyList.length
				? (_('Active balance pool: ') + healthyList.join(', '))
				: _('Standby / No healthy uplinks');
		} else if (!probeEnabled) {
			probeText = _('Disabled (metric-only)');
		} else if (probeKv.primary_state === 'healthy') {
			probeText = _('Healthy (%s reachable)').format(primaryLabel);
		} else if (probeKv.primary_state === 'demoted') {
			probeText = _('Failover active (%s demoted to %s)').format(primaryLabel, backupLabel);
		} else {
			probeText = _('Standby / %s unreachable').format(primaryLabel);
		}

		return {
			badge: activeBadge,
			rows: E('div', { 'class': 'lg-kv-list' }, [
				this.kvRow(_('Active Traffic Path'), activeText),
				this.kvRow(_('Wired WAN (eth1)'), formatIfaceSummary(wanStatus, probeKv, 'wan')),
				this.kvRow(_('5G WWAN (wwan0)'), formatIfaceSummary(wwanStatus, probeKv, 'wwan')),
				this.kvRow(_('WiFi Relay (wifiwan)'), formatIfaceSummary(wifiwanStatus, probeKv, 'wifiwan')),
				this.kvRow(_('Failover Probe'), probeText)
			])
		};
	},

	buildModeSelect: function(currentMode) {
		return E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'balance', 'selected': currentMode === 'balance' ? 'selected' : null }, _('Multi-Uplink Weighted Aggregation (Load Balance)')),
			E('option', { 'value': 'wan_failover', 'selected': currentMode === 'wan_failover' ? 'selected' : null }, _('Wired WAN First (Auto-failover to 5G)')),
			E('option', { 'value': 'wwan_primary', 'selected': currentMode === 'wwan_primary' ? 'selected' : null }, _('5G Cellular First (Wired WAN Backup)')),
			E('option', { 'value': 'wifiwan_primary', 'selected': currentMode === 'wifiwan_primary' ? 'selected' : null }, _('WiFi Relay First (Wired WAN Backup)')),
			E('option', { 'value': 'wan_only', 'selected': currentMode === 'wan_only' ? 'selected' : null }, _('Wired WAN Only')),
			E('option', { 'value': 'wwan_only', 'selected': currentMode === 'wwan_only' ? 'selected' : null }, _('5G Cellular Only')),
			E('option', { 'value': 'wifiwan_only', 'selected': currentMode === 'wifiwan_only' ? 'selected' : null }, _('WiFi Relay Only'))
		]);
	},

	applyMode: function(mode, opts) {
		var o = opts || {};
		if (!uci.get('lg6151m', 'wanprobe'))
			uci.add('lg6151m', 'wanprobe', 'wanprobe');
		if (!uci.get('lg6151m', 'egress'))
			uci.add('lg6151m', 'egress', 'egress');

		uci.set('lg6151m', 'egress', 'mode', mode);
		if (o.policy === 'flow' || o.policy === 'sticky')
			uci.set('lg6151m', 'egress', 'policy', o.policy);
		if (o.weight_wan !== undefined)
			uci.set('lg6151m', 'egress', 'weight_wan', String(clampWeight(o.weight_wan, 1)));
		if (o.weight_wwan !== undefined)
			uci.set('lg6151m', 'egress', 'weight_wwan', String(clampWeight(o.weight_wwan, 1)));
		if (o.weight_wifiwan !== undefined)
			uci.set('lg6151m', 'egress', 'weight_wifiwan', String(clampWeight(o.weight_wifiwan, 1)));

		function setDef(sec, def, metric) {
			if (!uci.get('network', sec)) return;
			uci.set('network', sec, 'defaultroute', def);
			uci.set('network', sec, 'metric', String(metric));
		}

		if (mode === 'balance') {
			setDef('wan', '1', 10);
			setDef('wan6', '1', 10);
			setDef('wwan', '1', 20);
			setDef('wifiwan', '1', 30);
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wwan');
		} else if (mode === 'wan_failover') {
			setDef('wan', '1', 10);
			setDef('wan6', '1', 10);
			setDef('wwan', '1', 20);
			setDef('wifiwan', '1', 30);
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wwan');
		} else if (mode === 'wwan_primary') {
			setDef('wan', '1', 20);
			setDef('wan6', '1', 20);
			setDef('wwan', '1', 10);
			setDef('wifiwan', '1', 30);
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wwan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wan');
		} else if (mode === 'wifiwan_primary') {
			setDef('wan', '1', 20);
			setDef('wan6', '1', 20);
			setDef('wwan', '1', 30);
			setDef('wifiwan', '1', 10);
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wifiwan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wan');
		} else if (mode === 'wan_only') {
			setDef('wan', '1', 10);
			setDef('wan6', '1', 10);
			setDef('wwan', '0', 20);
			setDef('wifiwan', '0', 30);
			uci.set('lg6151m', 'wanprobe', 'enabled', '0');
		} else if (mode === 'wwan_only') {
			setDef('wan', '0', 20);
			setDef('wan6', '0', 20);
			setDef('wwan', '1', 10);
			setDef('wifiwan', '0', 30);
			uci.set('lg6151m', 'wanprobe', 'enabled', '0');
		} else if (mode === 'wifiwan_only') {
			setDef('wan', '0', 20);
			setDef('wan6', '0', 20);
			setDef('wwan', '0', 30);
			setDef('wifiwan', '1', 10);
			uci.set('lg6151m', 'wanprobe', 'enabled', '0');
		}

		return uci.save().then(function() {
			return uci.apply();
		});
	}
});
