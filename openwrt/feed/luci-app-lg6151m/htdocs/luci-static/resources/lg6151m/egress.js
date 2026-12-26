'use strict';
'require baseclass';
'require uci';
'require lg6151m.rpc as lgRpc';

var MEMBERS = [ 'wan', 'wwan', 'wifiwan' ];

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

function clampInt(v, fallback, min, max) {
	var n = parseInt(v, 10);
	if (isNaN(n)) return fallback;
	if (n < min) return min;
	if (n > max) return max;
	return n;
}

function normalizeRole(v) {
	return (v === 'active' || v === 'standby' || v === 'disabled') ? v : '';
}

function uplinkLabel(iface) {
	if (iface === 'wan') return _('Wired WAN (eth1)');
	if (iface === 'wwan') return _('5G Cellular (wwan0)');
	if (iface === 'wifiwan') return _('WiFi Relay (wifiwan)');
	return String(iface || _('Offline'));
}

function shortUplinkLabel(iface) {
	if (iface === 'wan') return 'WAN';
	if (iface === 'wwan') return '5G';
	if (iface === 'wifiwan') return 'WiFi';
	return String(iface || '');
}

function formatIfaceSummary(ifaceStatus, probeKv, ifaceName, policyCfg) {
	if (!ifaceStatus || !ifaceStatus.up) {
		var downRole = '';
		if (policyCfg && policyCfg.roles && policyCfg.roles[ifaceName] === 'disabled')
			downRole = ' [' + _('Disabled') + ']';
		return _('Disconnected') + downRole;
	}
	var addrs = Array.isArray(ifaceStatus['ipv4-address']) ? ifaceStatus['ipv4-address'] : [];
	var ipStr = addrs.length ? (addrs[0].address + '/' + addrs[0].mask) : _('Up');
	var rt = hasDefaultV4Route(ifaceStatus);
	var mStr = rt && rt.metric !== undefined ? (', ' + _('metric ') + rt.metric) : (', ' + _('no default route'));
	var parts = [];
	if (ifaceName && policyCfg && policyCfg.roles) {
		var r = policyCfg.roles[ifaceName];
		if (r === 'active')
			parts.push(_('Active (w=%d)').format(policyCfg.weights[ifaceName]));
		else if (r === 'standby')
			parts.push(_('Standby (#%d)').format(policyCfg.priorities[ifaceName]));
		else if (r === 'disabled')
			parts.push(_('Disabled'));
	}
	if (probeKv && (probeKv.mode === 'policy' || probeKv.mode === 'balance') && ifaceName) {
		var pst = probeKv['member_' + ifaceName + '_state'];
		var rtt = probeKv['member_' + ifaceName + '_rtt_ms'];
		if (pst && (!policyCfg || policyCfg.roles[ifaceName] !== 'disabled'))
			parts.push(pst);
		if (rtt && rtt !== '0')
			parts.push(rtt + 'ms');
	}
	return ipStr + mStr + (parts.length ? (' [' + parts.join(', ') + ']') : '');
}

function getPolicyConfig() {
	var policy = (uci.get('lg6151m', 'egress', 'policy') === 'sticky') ? 'sticky' : 'flow';
	var rawRoles = {
		wan: normalizeRole(uci.get('lg6151m', 'egress', 'role_wan')),
		wwan: normalizeRole(uci.get('lg6151m', 'egress', 'role_wwan')),
		wifiwan: normalizeRole(uci.get('lg6151m', 'egress', 'role_wifiwan'))
	};
	var roles = {};
	var weights = {};
	var priorities = {};

	if (rawRoles.wan || rawRoles.wwan || rawRoles.wifiwan) {
		roles.wan = rawRoles.wan || 'disabled';
		roles.wwan = rawRoles.wwan || 'disabled';
		roles.wifiwan = rawRoles.wifiwan || 'disabled';
		weights.wan = clampInt(uci.get('lg6151m', 'egress', 'weight_wan'), 1, 1, 10);
		weights.wwan = clampInt(uci.get('lg6151m', 'egress', 'weight_wwan'), 1, 1, 10);
		weights.wifiwan = clampInt(uci.get('lg6151m', 'egress', 'weight_wifiwan'), 1, 1, 10);
		priorities.wan = clampInt(uci.get('lg6151m', 'egress', 'priority_wan'), 1, 1, 3);
		priorities.wwan = clampInt(uci.get('lg6151m', 'egress', 'priority_wwan'), 2, 1, 3);
		priorities.wifiwan = clampInt(uci.get('lg6151m', 'egress', 'priority_wifiwan'), 3, 1, 3);
		return { policy: policy, roles: roles, weights: weights, priorities: priorities };
	}

	// Legacy fallback when role_* options are all unset.
	var cfgMode = uci.get('lg6151m', 'egress', 'mode');
	var rawW = {
		wan: clampInt(uci.get('lg6151m', 'egress', 'weight_wan'), 1, 0, 10),
		wwan: clampInt(uci.get('lg6151m', 'egress', 'weight_wwan'), 1, 0, 10),
		wifiwan: clampInt(uci.get('lg6151m', 'egress', 'weight_wifiwan'), 1, 0, 10)
	};
	priorities = { wan: 1, wwan: 2, wifiwan: 3 };

	if (!cfgMode) {
		var wanDef = getUciDefaultRoute('wan');
		var wwanDef = getUciDefaultRoute('wwan');
		var wanMetric = getUciMetric('wan', 10);
		var wwanMetric = getUciMetric('wwan', 20);
		if (wanDef && !wwanDef) cfgMode = 'wan_only';
		else if (!wanDef && wwanDef) cfgMode = 'wwan_only';
		else if (wanDef && wwanDef && wwanMetric < wanMetric) cfgMode = 'wwan_primary';
		else cfgMode = 'wan_failover';
	}

	if (cfgMode === 'balance') {
		roles.wan = rawW.wan > 0 ? 'active' : 'disabled';
		roles.wwan = rawW.wwan > 0 ? 'active' : 'disabled';
		roles.wifiwan = rawW.wifiwan > 0 ? 'active' : 'disabled';
	} else if (cfgMode === 'wwan_primary') {
		roles = { wan: 'standby', wwan: 'active', wifiwan: 'standby' };
		priorities = { wan: 1, wwan: 1, wifiwan: 2 };
	} else if (cfgMode === 'wifiwan_primary') {
		roles = { wan: 'standby', wwan: 'standby', wifiwan: 'active' };
		priorities = { wan: 1, wwan: 2, wifiwan: 1 };
	} else if (cfgMode === 'wan_only') {
		roles = { wan: 'active', wwan: 'disabled', wifiwan: 'disabled' };
	} else if (cfgMode === 'wwan_only') {
		roles = { wan: 'disabled', wwan: 'active', wifiwan: 'disabled' };
	} else if (cfgMode === 'wifiwan_only') {
		roles = { wan: 'disabled', wwan: 'disabled', wifiwan: 'active' };
	} else {
		roles = { wan: 'active', wwan: 'standby', wifiwan: 'standby' };
		priorities = { wan: 1, wwan: 1, wifiwan: 2 };
	}

	weights.wan = rawW.wan >= 1 ? rawW.wan : 1;
	weights.wwan = rawW.wwan >= 1 ? rawW.wwan : 1;
	weights.wifiwan = rawW.wifiwan >= 1 ? rawW.wifiwan : 1;
	return { policy: policy, roles: roles, weights: weights, priorities: priorities };
}

return baseclass.extend({
	ASSET_REV: '__LG_ASSET_REV__',
	MEMBERS: MEMBERS,
	callWanStatus: callWanStatus,
	callWwanStatus: callWwanStatus,
	callWifiwanStatus: callWifiwanStatus,
	parseKvText: parseKvText,
	uplinkLabel: uplinkLabel,
	getPolicyConfig: getPolicyConfig,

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

	summarizePolicy: function(cfg) {
		var c = cfg || getPolicyConfig();
		var activeList = [];
		var standbyList = [];
		var disabledList = [];

		MEMBERS.forEach(function(iface) {
			var role = c.roles[iface];
			if (role === 'active')
				activeList.push({ iface: iface, w: c.weights[iface] });
			else if (role === 'standby')
				standbyList.push({ iface: iface, p: c.priorities[iface] });
			else
				disabledList.push(shortUplinkLabel(iface));
		});
		standbyList.sort(function(a, b) { return a.p - b.p; });

		var parts = [];
		if (activeList.length >= 2) {
			parts.push(_('Active: %s').format(activeList.map(function(x) {
				return shortUplinkLabel(x.iface) + ' (w=' + x.w + ')';
			}).join(' + ')));
		} else if (activeList.length === 1) {
			parts.push(_('Active: %s').format(shortUplinkLabel(activeList[0].iface)));
		}
		if (standbyList.length) {
			parts.push(_('Standby: %s').format(standbyList.map(function(x) {
				return shortUplinkLabel(x.iface) + ' (#' + x.p + ')';
			}).join(' > ')));
		}
		if (disabledList.length)
			parts.push(_('Disabled: %s').format(disabledList.join(', ')));
		return parts.join('  ·  ');
	},

	resolveActiveUplink: function(wanStatus, wwanStatus, probeKv, wifiwanStatus) {
		if (probeKv && (probeKv.mode === 'policy' || probeKv.mode === 'balance')) {
			if (probeKv.active_uplink === 'balanced') return 'balanced';
			if (probeKv.active_uplink === 'wan' && wanStatus && wanStatus.up) return 'wan';
			if (probeKv.active_uplink === 'wwan' && wwanStatus && wwanStatus.up) return 'wwan';
			if (probeKv.active_uplink === 'wifiwan' && wifiwanStatus && wifiwanStatus.up) return 'wifiwan';
		}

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
		var policyCfg = getPolicyConfig();
		var active = this.resolveActiveUplink(wanStatus, wwanStatus, probeKv, wifiwanStatus);
		var selectedRaw = probeKv.selected_uplinks || probeKv.healthy_uplinks || '';
		var selectedList = (selectedRaw && selectedRaw !== 'none')
			? selectedRaw.split(',').filter(Boolean) : [];
		var isFailover = (probeKv.failover_active === '1');
		var activeBadge, activeText;

		if (active === 'balanced') {
			activeBadge = this.badge(_('Aggregated (%d uplinks)').format(selectedList.length || 2), 'ok');
			activeText = _('Weighted Load Balance') + (selectedList.length ? (' (' + selectedList.join(' + ') + ')') : '');
		} else if (isFailover && active !== 'none') {
			activeBadge = this.badge(_('Failover Active (%s)').format(shortUplinkLabel(active)), 'warn');
			activeText = uplinkLabel(active);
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

		if (probeKv.mode === 'policy' || probeKv.mode === 'balance') {
			if (isFailover && active !== 'none')
				probeText = _('Failover active (standby takeover: %s)').format(uplinkLabel(active));
			else if (selectedList.length)
				probeText = _('Active traffic pool: ') + selectedList.join(', ');
			else
				probeText = _('Standby / No healthy uplinks');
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
				this.kvRow(_('Wired WAN (eth1)'), formatIfaceSummary(wanStatus, probeKv, 'wan', policyCfg)),
				this.kvRow(_('5G WWAN (wwan0)'), formatIfaceSummary(wwanStatus, probeKv, 'wwan', policyCfg)),
				this.kvRow(_('WiFi Relay (wifiwan)'), formatIfaceSummary(wifiwanStatus, probeKv, 'wifiwan', policyCfg)),
				this.kvRow(_('Failover Probe'), probeText)
			])
		};
	},

	applyPolicy: function(cfg) {
		var c = cfg || {};
		var roles = c.roles || {};
		var weights = c.weights || {};
		var priorities = c.priorities || {};
		var activeCount = 0;

		MEMBERS.forEach(function(iface) {
			if (roles[iface] === 'active')
				activeCount++;
		});
		if (activeCount < 1)
			return Promise.reject(new Error(_('At least one uplink must be set to Active / Aggregate.')));

		if (!uci.get('lg6151m', 'wanprobe'))
			uci.add('lg6151m', 'wanprobe', 'wanprobe');
		if (!uci.get('lg6151m', 'egress'))
			uci.add('lg6151m', 'egress', 'egress');

		uci.unset('lg6151m', 'egress', 'mode');
		uci.set('lg6151m', 'egress', 'policy', c.policy === 'sticky' ? 'sticky' : 'flow');

		var activeMetrics = { wan: 10, wwan: 11, wifiwan: 12 };
		function setNetDef(sec, def, metric) {
			if (!uci.get('network', sec)) return;
			uci.set('network', sec, 'defaultroute', def);
			uci.set('network', sec, 'metric', String(metric));
		}

		MEMBERS.forEach(function(iface, idx) {
			var r = normalizeRole(roles[iface]) || 'disabled';
			var w = clampInt(weights[iface], 1, 1, 10);
			var p = clampInt(priorities[iface], idx + 1, 1, 3);
			uci.set('lg6151m', 'egress', 'role_' + iface, r);
			uci.set('lg6151m', 'egress', 'weight_' + iface, String(w));
			uci.set('lg6151m', 'egress', 'priority_' + iface, String(p));

			if (r === 'active') {
				setNetDef(iface, '1', activeMetrics[iface]);
				if (iface === 'wan') setNetDef('wan6', '1', activeMetrics.wan);
			} else if (r === 'standby') {
				var sm = 20 + p * 10;
				setNetDef(iface, '1', sm);
				if (iface === 'wan') setNetDef('wan6', '1', sm);
			} else {
				setNetDef(iface, '0', 90);
				if (iface === 'wan') setNetDef('wan6', '0', 90);
			}
		});

		uci.set('lg6151m', 'wanprobe', 'enabled', '1');

		return uci.save().then(function() {
			return uci.apply();
		});
	}
});
