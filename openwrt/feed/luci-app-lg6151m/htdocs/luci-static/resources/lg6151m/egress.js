'use strict';
'require baseclass';
'require uci';
'require lg6151m.rpc as lgRpc';

var callWanStatus = lgRpc.wanStatus;
var callWwanStatus = lgRpc.wwanStatus;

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

function formatIfaceSummary(ifaceStatus) {
	if (!ifaceStatus || !ifaceStatus.up)
		return _('Disconnected');
	var addrs = Array.isArray(ifaceStatus['ipv4-address']) ? ifaceStatus['ipv4-address'] : [];
	var ipStr = addrs.length ? (addrs[0].address + '/' + addrs[0].mask) : _('Up');
	var rt = hasDefaultV4Route(ifaceStatus);
	var mStr = rt && rt.metric !== undefined ? (', ' + _('metric ') + rt.metric) : (', ' + _('no default route'));
	return ipStr + mStr;
}

return baseclass.extend({
	callWanStatus: callWanStatus,
	callWwanStatus: callWwanStatus,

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

	resolveActiveUplink: function(wanStatus, wwanStatus, probeKv) {
		var wanUp = !!(wanStatus && wanStatus.up);
		var wwanUp = !!(wwanStatus && wwanStatus.up);
		var wanRoute = wanUp ? hasDefaultV4Route(wanStatus) : null;
		var wwanRoute = wwanUp ? hasDefaultV4Route(wwanStatus) : null;
		var probeEnabled = (uci.get('lg6151m', 'wanprobe', 'enabled') !== '0');

		if (probeEnabled && probeKv && probeKv.active_uplink && wanUp && wwanUp) {
			if (probeKv.active_uplink === 'wan' && wanRoute)
				return 'wan';
			if (probeKv.active_uplink === 'wwan' && wwanRoute)
				return 'wwan';
		}
		if (wanRoute && wwanRoute) {
			var wm = (wanRoute.metric !== undefined) ? wanRoute.metric : getUciMetric('wan', 10);
			var cm = (wwanRoute.metric !== undefined) ? wwanRoute.metric : getUciMetric('wwan', 20);
			return (cm < wm) ? 'wwan' : 'wan';
		}
		if (wanRoute) return 'wan';
		if (wwanRoute) return 'wwan';
		return 'none';
	},

	buildStatus: function(wanStatus, wwanStatus, probeRaw) {
		var probeKv = parseKvText(probeRaw);
		var active = this.resolveActiveUplink(wanStatus, wwanStatus, probeKv);
		var activeBadge = active === 'wan'
			? this.badge(_('Wired WAN (eth1)'), 'ok')
			: (active === 'wwan' ? this.badge(_('5G Cellular (wwan0)'), 'info') : this.badge(_('No Active Uplink'), 'err'));

		var probeEnabled = (uci.get('lg6151m', 'wanprobe', 'enabled') !== '0');
		var primaryIface = (probeKv.primary_iface || uci.get('lg6151m', 'wanprobe', 'primary_iface') || 'wan');
		var primaryLabel = primaryIface === 'wwan' ? _('5G Cellular') : _('Wired WAN');
		var backupLabel = primaryIface === 'wwan' ? _('Wired WAN') : _('5G');
		var probeText = !probeEnabled
			? _('Disabled (metric-only)')
			: (probeKv.primary_state === 'healthy'
				? _('Healthy (%s reachable)').format(primaryLabel)
				: (probeKv.primary_state === 'demoted'
					? _('Failover active (%s demoted to %s)').format(primaryLabel, backupLabel)
					: _('Standby / %s unreachable').format(primaryLabel)));

		return {
			badge: activeBadge,
			rows: E('div', { 'class': 'lg-kv-list' }, [
				this.kvRow(_('Active Traffic Path'), active === 'wan' ? _('Wired WAN (eth1)') : (active === 'wwan' ? _('5G Cellular (wwan0)') : _('Offline'))),
				this.kvRow(_('Wired WAN (eth1)'), formatIfaceSummary(wanStatus)),
				this.kvRow(_('5G WWAN (wwan0)'), formatIfaceSummary(wwanStatus)),
				this.kvRow(_('Failover Probe'), probeText)
			])
		};
	},

	buildModeSelect: function(currentMode) {
		return E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'wan_failover', 'selected': currentMode === 'wan_failover' ? 'selected' : null }, _('Wired WAN First (Auto-failover to 5G)')),
			E('option', { 'value': 'wwan_primary', 'selected': currentMode === 'wwan_primary' ? 'selected' : null }, _('5G Cellular First (Wired WAN Backup)')),
			E('option', { 'value': 'wan_only', 'selected': currentMode === 'wan_only' ? 'selected' : null }, _('Wired WAN Only')),
			E('option', { 'value': 'wwan_only', 'selected': currentMode === 'wwan_only' ? 'selected' : null }, _('5G Cellular Only'))
		]);
	},

	applyMode: function(mode) {
		if (!uci.get('lg6151m', 'wanprobe'))
			uci.add('lg6151m', 'wanprobe', 'wanprobe');

		if (mode === 'wan_failover') {
			uci.set('network', 'wan', 'defaultroute', '1');
			uci.set('network', 'wan', 'metric', '10');
			if (uci.get('network', 'wan6')) {
				uci.set('network', 'wan6', 'defaultroute', '1');
				uci.set('network', 'wan6', 'metric', '10');
			}
			uci.set('network', 'wwan', 'defaultroute', '1');
			uci.set('network', 'wwan', 'metric', '20');
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wwan');
		} else if (mode === 'wwan_primary') {
			uci.set('network', 'wan', 'defaultroute', '1');
			uci.set('network', 'wan', 'metric', '20');
			if (uci.get('network', 'wan6')) {
				uci.set('network', 'wan6', 'defaultroute', '1');
				uci.set('network', 'wan6', 'metric', '20');
			}
			uci.set('network', 'wwan', 'defaultroute', '1');
			uci.set('network', 'wwan', 'metric', '10');
			uci.set('lg6151m', 'wanprobe', 'enabled', '1');
			uci.set('lg6151m', 'wanprobe', 'primary_iface', 'wwan');
			uci.set('lg6151m', 'wanprobe', 'backup_iface', 'wan');
		} else if (mode === 'wan_only') {
			uci.set('network', 'wan', 'defaultroute', '1');
			uci.set('network', 'wan', 'metric', '10');
			if (uci.get('network', 'wan6')) {
				uci.set('network', 'wan6', 'defaultroute', '1');
				uci.set('network', 'wan6', 'metric', '10');
			}
			uci.set('network', 'wwan', 'defaultroute', '0');
			uci.set('network', 'wwan', 'metric', '20');
			uci.set('lg6151m', 'wanprobe', 'enabled', '0');
		} else if (mode === 'wwan_only') {
			uci.set('network', 'wan', 'defaultroute', '0');
			uci.set('network', 'wan', 'metric', '20');
			if (uci.get('network', 'wan6')) {
				uci.set('network', 'wan6', 'defaultroute', '0');
				uci.set('network', 'wan6', 'metric', '20');
			}
			uci.set('network', 'wwan', 'defaultroute', '1');
			uci.set('network', 'wwan', 'metric', '10');
			uci.set('lg6151m', 'wanprobe', 'enabled', '0');
		}

		return uci.save().then(function() {
			return uci.apply();
		});
	}
});
