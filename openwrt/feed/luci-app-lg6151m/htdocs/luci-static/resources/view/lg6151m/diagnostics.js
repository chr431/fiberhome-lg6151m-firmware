'use strict';
'require view';
'require ui';
'require fs';
'require uci';
'require network';
'require lg6151m.egress as egress';
'require lg6151m.rpc as lgRpc';
'require lg6151m.speedtest as stMod';

var SVG_NS = 'http://www.w3.org/2000/svg';
var CHART_W = 600;
var CHART_H = 140;

function svgEl(tag, attrs) {
	var el = document.createElementNS(SVG_NS, tag);
	if (attrs) {
		Object.keys(attrs).forEach(function(k) {
			el.setAttribute(k, String(attrs[k]));
		});
	}
	return el;
}

function fmtMbps(v) {
	if (typeof v !== 'number' || !isFinite(v) || v <= 0)
		return '--';
	return (v >= 100) ? v.toFixed(1) : v.toFixed(2);
}

function fmtMs(v) {
	if (typeof v !== 'number' || !isFinite(v))
		return '--';
	return v.toFixed(v >= 10 ? 1 : 2) + ' ms';
}

function phaseMeta(phase) {
	switch (phase) {
		case 'starting': return { label: _('Starting engine...'), kind: 'info' };
		case 'probe': return { label: _('Checking reachability...'), kind: 'info' };
		case 'ping': return { label: _('Testing latency...'), kind: 'info' };
		case 'download': return { label: _('Testing download...'), kind: 'ok' };
		case 'upload': return { label: _('Testing upload...'), kind: 'info' };
		case 'done': return { label: _('Complete'), kind: 'ok' };
		case 'stopped': return { label: _('Stopped'), kind: 'warn' };
		case 'error': return { label: _('Error'), kind: 'err' };
		default: return { label: _('Ready'), kind: 'info' };
	}
}

return view.extend({
	_running: false,
	_abortCtrl: null,
	_proto: null,
	_cleanupBound: false,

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
			if (!lgRpc.assertFresh(_rev, [ lgRpc, egress, stMod ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
		egress.ensureCss();
		return Promise.all([
			L.resolveDefault(fs.stat('/bin/ping6').catch(function() { return fs.stat('/usr/bin/ping6'); }), false),
			L.resolveDefault(fs.stat('/bin/traceroute6').catch(function() { return fs.stat('/usr/bin/traceroute6'); }), false),
			L.resolveDefault(fs.stat('/usr/bin/arp-scan'), false),
			L.resolveDefault(network.getDevices(), []),
			L.resolveDefault(uci.load('luci'), null)
		]);
	},

	bindCleanup: function() {
		var self = this;
		if (self._cleanupBound)
			return;
		self._cleanupBound = true;
		function onLeave() {
			if (self._running) {
				if (self._abortCtrl)
					self._abortCtrl.abort();
				try {
					if (typeof lgRpc.speedtestStop === 'function')
						lgRpc.speedtestStop();
				} catch (e) {}
			}
		}
		window.addEventListener('pagehide', onLeave);
		window.addEventListener('beforeunload', onLeave);
	},

	setNotice: function(msg, kind, showRestart) {
		var self = this;
		if (!self._ui || !self._ui.notice)
			return;
		var box = self._ui.notice;
		box.innerHTML = '';
		if (!msg) {
			box.style.display = 'none';
			return;
		}
		box.style.display = 'flex';
		box.className = 'lg-notice lg-st-notice ' + (kind === 'warn' ? 'lg-notice-warn' : 'lg-notice-info');
		box.appendChild(E('span', {}, msg));
		if (showRestart) {
			box.appendChild(E('button', {
				'type': 'button',
				'class': 'cbi-button cbi-button-action',
				'click': function() {
					self.stopAndRestart();
				}
			}, _('Stop & Restart')));
		}
	},

	updatePhaseBadge: function(phase) {
		if (!this._ui || !this._ui.phaseBadge)
			return;
		var meta = phaseMeta(phase);
		var badge = this._ui.phaseBadge;
		badge.textContent = meta.label;
		badge.className = 'lg-badge lg-badge-' + meta.kind;
	},

	updateProtoBadge: function(proto) {
		if (!this._ui || !this._ui.protoBadge)
			return;
		var b = this._ui.protoBadge;
		if (proto === 'https') {
			b.textContent = _('HTTPS TLS');
			b.className = 'lg-badge lg-badge-ok';
		} else {
			b.textContent = _('HTTP');
			b.className = 'lg-badge lg-badge-info';
		}
	},

	updateMetrics: function(state) {
		var uiEls = this._ui;
		if (!uiEls || !state)
			return;

		uiEls.dlVal.textContent = fmtMbps(state.dlMbps);
		uiEls.dlSub.textContent = (state.phase === 'download' && state.dlCurrentMbps > 0)
			? (_('Live: %s Mbps').format(fmtMbps(state.dlCurrentMbps)))
			: _('Mbps');

		uiEls.ulVal.textContent = fmtMbps(state.ulMbps);
		uiEls.ulSub.textContent = (state.phase === 'upload' && state.ulCurrentMbps > 0)
			? (_('Live: %s Mbps').format(fmtMbps(state.ulCurrentMbps)))
			: _('Mbps (router-verified)');

		uiEls.rttVal.textContent = fmtMs(state.idleRttMs);
		var rttParts = [];
		if (state.jitterMs !== null)
			rttParts.push(_('Jitter %s').format(fmtMs(state.jitterMs)));
		if (state.loadedDlRttMs !== null)
			rttParts.push(_('DL %s').format(fmtMs(state.loadedDlRttMs)));
		if (state.loadedUlRttMs !== null)
			rttParts.push(_('UL %s').format(fmtMs(state.loadedUlRttMs)));
		uiEls.rttSub.textContent = rttParts.length ? rttParts.join(' · ') : _('Idle RTT');

		uiEls.cpuVal.textContent = (state.cpuPct > 0 || state.phase !== 'idle')
			? (state.cpuPct.toFixed(1) + '%')
			: '--';
		var cpuHint = _('Peak core: %s').format((state.cpuMaxPct > 0 ? state.cpuMaxPct.toFixed(1) + '%' : '--'));
		if (state.cpuMaxPct >= 90)
			cpuHint += ' · ' + (this._proto === 'https' ? _('TLS CPU near saturation') : _('CPU near saturation'));
		uiEls.cpuSub.textContent = cpuHint;

		var pct = Math.round(Math.max(0, Math.min(1, state.progress || 0)) * 100);
		if (state.phase === 'done') pct = 100;
		uiEls.progressFill.className = (state.phase === 'upload') ? 'lg-bar-fill lg-bar-fill-ul' : 'lg-bar-fill';
		uiEls.progressFill.style.width = pct + '%';

		var maxVal = 100;
		var i;
		for (i = 0; i < state.dlSeries.length; i++)
			if (state.dlSeries[i] > maxVal) maxVal = state.dlSeries[i];
		for (i = 0; i < state.ulSeries.length; i++)
			if (state.ulSeries[i] > maxVal) maxVal = state.ulSeries[i];
		maxVal = Math.ceil((maxVal * 1.15) / 50) * 50;
		if (maxVal < 100) maxVal = 100;

		uiEls.chartMax.textContent = maxVal + ' Mbps';
		uiEls.chartMid.textContent = Math.round(maxVal / 2) + ' Mbps';
		uiEls.dlLine.setAttribute('points', stMod.buildSvgPoints(state.dlSeries, CHART_W, CHART_H, maxVal));
		uiEls.ulLine.setAttribute('points', stMod.buildSvgPoints(state.ulSeries, CHART_W, CHART_H, maxVal));
	},

	setRunning: function(running) {
		this._running = running;
		if (!this._ui)
			return;
		this._ui.startBtn.disabled = running ? true : false;
		this._ui.startBtn.style.display = running ? 'none' : '';
		this._ui.stopBtn.style.display = running ? '' : 'none';
		this._ui.stopBtn.disabled = false;
		this._ui.streamSelect.disabled = running ? true : false;
	},

	stopAndRestart: function() {
		var self = this;
		self.setNotice('', 'info', false);
		return L.resolveDefault(lgRpc.speedtestStop(), {}).then(function() {
			return self.startSpeedtest();
		});
	},

	stopSpeedtest: function() {
		var self = this;
		if (self._ui && self._ui.stopBtn)
			self._ui.stopBtn.disabled = true;
		if (self._abortCtrl)
			self._abortCtrl.abort();
		self.updatePhaseBadge('stopped');
		return L.resolveDefault(lgRpc.speedtestStop(), {}).finally(function() {
			self.setRunning(false);
		});
	},

	updateLinkBar: function(info) {
		if (!this._ui || !this._ui.linkBar)
			return;
		var bar = this._ui.linkBar;
		bar.innerHTML = '';
		if (!info || info.ok === false) {
			bar.style.display = 'none';
			return;
		}
		bar.style.display = 'flex';
		bar.appendChild(E('span', { 'class': 'lg-egress-muted' }, _('Client Link')));

		var badgeText = _('LAN');
		var badgeKind = 'info';
		var parts = [];

		if (info.type === 'wifi') {
			badgeText = _('Wi-Fi');
			badgeKind = 'ok';
			if (info.ssid)
				parts.push(info.ssid + (info.band ? (' (' + info.band + ')') : ''));
			else if (info.band)
				parts.push(info.band);
			if (info.signal_dbm !== null && info.signal_dbm !== undefined)
				parts.push('RSSI ' + String(info.signal_dbm) + ' dBm');
			if (info.tx_bitrate_mbps || info.rx_bitrate_mbps) {
				parts.push('TX ' + (info.tx_bitrate_mbps || '-') + ' / RX ' + (info.rx_bitrate_mbps || '-') + ' Mbps');
			}
		} else if (info.type === 'wired') {
			badgeText = _('Wired LAN');
			badgeKind = 'ok';
			if (info.iface)
				parts.push(info.iface);
			if (info.speed_mbps && info.speed_mbps > 0) {
				var dup = info.duplex ? (' ' + _(info.duplex)) : '';
				parts.push(String(info.speed_mbps) + ' Mbps' + dup);
			}
		} else if (info.type === 'usb') {
			badgeText = _('USB-C LAN');
			badgeKind = 'info';
			if (info.iface)
				parts.push(info.iface);
		}

		if (info.ip)
			parts.push(info.ip);

		bar.appendChild(E('span', { 'class': 'lg-badge lg-badge-' + badgeKind }, badgeText));
		if (parts.length)
			bar.appendChild(E('span', { 'class': 'lg-st-link-detail' }, parts.join(' · ')));
	},

	startSpeedtest: function() {
		var self = this;
		if (self._running)
			return Promise.resolve();

		self.bindCleanup();
		self.setNotice('', 'info', false);
		self.setRunning(true);
		self.updatePhaseBadge('starting');
		if (self._ui && self._ui.progressFill) {
			self._ui.progressFill.className = 'lg-bar-fill';
			self._ui.progressFill.style.width = '0%';
		}

		var streams = parseInt(self._ui.streamSelect.value, 10) || 4;
		var preferHttps = (window.location.protocol === 'https:');
		var ctrl = new AbortController();
		self._abortCtrl = ctrl;

		return L.resolveDefault(lgRpc.speedtestStart(preferHttps), { ok: false, error: _('RPCD call failed') })
			.then(function(res) {
				if (ctrl.signal.aborted)
					throw { code: 'ABORTED' };
				if (!res || res.ok !== true) {
					if (res && res.busy) {
						self.updatePhaseBadge('error');
						self.setNotice(_('Another speedtest session is already running.'), 'warn', true);
						return;
					}
					self.updatePhaseBadge('error');
					self.setNotice(_('Failed to start speedtest engine: ') + ((res && res.error) ? res.error : _('unknown error')), 'warn', false);
					return;
				}
				self._proto = res.proto || 'http';
				self.updateProtoBadge(self._proto);
				self.updateLinkBar(null);
				var linkFetched = false;
				var baseUrl = stMod.formatBaseUrl(self._proto, window.location.hostname, res.port);
				return stMod.run({
					baseUrl: baseUrl,
					auth: res.token,
					streams: streams,
					dlDurationMs: 8000,
					ulDurationMs: 8000,
					warmupMs: 1500,
					signal: ctrl.signal,
					onClientIp: function(ip) {
						if (linkFetched || typeof lgRpc.speedtestClientInfo !== 'function')
							return;
						linkFetched = true;
						L.resolveDefault(lgRpc.speedtestClientInfo(ip), null).then(function(info) {
							if (info)
								self.updateLinkBar(info);
						});
					},
					onPhase: function(phase) {
						self.updatePhaseBadge(phase);
					},
					onUpdate: function(st) {
						self.updateMetrics(st);
					}
				});
			})
			.catch(function(err) {
				if (err && err.code === 'ABORTED') {
					self.updatePhaseBadge('stopped');
					return;
				}
				self.updatePhaseBadge('error');
				if (err && (err.code === 'UNREACHABLE' || err.code === 'TIMEOUT')) {
					self.setNotice(
						_('Cannot reach the LAN speedtest port directly. Connect over the local network (port-80/443-only proxies or SSH tunnels are not supported).'),
						'warn',
						false
					);
				} else {
					self.setNotice(_('Speedtest failed: ') + ((err && err.message) ? err.message : String(err)), 'warn', false);
				}
			})
			.finally(function() {
				self._abortCtrl = null;
				L.resolveDefault(lgRpc.speedtestStop(), {});
				self.setRunning(false);
			});
	},

	buildSpeedtestCard: function() {
		var self = this;
		var initProto = (window.location.protocol === 'https:') ? 'https' : 'http';

		var phaseBadge = E('span', { 'class': 'lg-badge lg-badge-info' }, _('Ready'));
		var protoBadge = E('span', { 'class': initProto === 'https' ? 'lg-badge lg-badge-ok' : 'lg-badge lg-badge-info' }, initProto === 'https' ? _('HTTPS TLS') : _('HTTP'));

		var streamSelect = E('select', { 'class': 'cbi-input-select', 'style': 'width:auto;' }, [
			E('option', { 'value': '1' }, _('1 stream')),
			E('option', { 'value': '4', 'selected': 'selected' }, _('4 streams (Recommended)')),
			E('option', { 'value': '6' }, _('6 streams'))
		]);

		var startBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-action',
			'click': function() { self.startSpeedtest(); }
		}, _('Start Speedtest'));

		var stopBtn = E('button', {
			'type': 'button',
			'class': 'cbi-button cbi-button-reset',
			'style': 'display:none;',
			'click': function() { self.stopSpeedtest(); }
		}, _('Stop'));

		var notice = E('div', { 'class': 'lg-notice lg-st-notice lg-notice-info', 'style': 'display:none;' });
		var linkBar = E('div', { 'class': 'lg-st-link-bar', 'style': 'display:none;' });

		var dlVal = E('div', { 'class': 'lg-st-metric-val lg-st-dl' }, '--');
		var dlSub = E('div', { 'class': 'lg-st-metric-sub' }, _('Mbps'));
		var ulVal = E('div', { 'class': 'lg-st-metric-val lg-st-ul' }, '--');
		var ulSub = E('div', { 'class': 'lg-st-metric-sub' }, _('Mbps (router-verified)'));
		var rttVal = E('div', { 'class': 'lg-st-metric-val' }, '--');
		var rttSub = E('div', { 'class': 'lg-st-metric-sub' }, _('Idle RTT'));
		var cpuVal = E('div', { 'class': 'lg-st-metric-val' }, '--');
		var cpuSub = E('div', { 'class': 'lg-st-metric-sub' }, _('Peak core: --'));

		var progressFill = E('div', { 'class': 'lg-bar-fill', 'style': 'width:0%;' });

		var dlLine = svgEl('polyline', {
			'fill': 'none',
			'stroke': '#2dce89',
			'stroke-width': '2.5',
			'stroke-linejoin': 'round',
			'stroke-linecap': 'round',
			'vector-effect': 'non-scaling-stroke',
			'points': ''
		});
		var ulLine = svgEl('polyline', {
			'fill': 'none',
			'stroke': '#5e72e4',
			'stroke-width': '2.5',
			'stroke-linejoin': 'round',
			'stroke-linecap': 'round',
			'vector-effect': 'non-scaling-stroke',
			'points': ''
		});
		var chartMax = E('span', { 'class': 'lg-st-y-label lg-st-y-max' }, '100 Mbps');
		var chartMid = E('span', { 'class': 'lg-st-y-label lg-st-y-mid' }, '50 Mbps');

		var svg = svgEl('svg', {
			'class': 'lg-st-chart',
			'viewBox': '0 0 ' + CHART_W + ' ' + CHART_H,
			'preserveAspectRatio': 'none'
		});
		svg.appendChild(svgEl('line', { 'x1': '0', 'y1': String(CHART_H / 2), 'x2': String(CHART_W), 'y2': String(CHART_H / 2), 'stroke': 'currentColor', 'stroke-opacity': '0.12', 'stroke-dasharray': '4 4', 'vector-effect': 'non-scaling-stroke' }));
		svg.appendChild(svgEl('line', { 'x1': '0', 'y1': String(CHART_H - 1), 'x2': String(CHART_W), 'y2': String(CHART_H - 1), 'stroke': 'currentColor', 'stroke-opacity': '0.18', 'vector-effect': 'non-scaling-stroke' }));
		svg.appendChild(dlLine);
		svg.appendChild(ulLine);

		self._ui = {
			phaseBadge: phaseBadge,
			protoBadge: protoBadge,
			streamSelect: streamSelect,
			startBtn: startBtn,
			stopBtn: stopBtn,
			notice: notice,
			linkBar: linkBar,
			dlVal: dlVal,
			dlSub: dlSub,
			ulVal: ulVal,
			ulSub: ulSub,
			rttVal: rttVal,
			rttSub: rttSub,
			cpuVal: cpuVal,
			cpuSub: cpuSub,
			progressFill: progressFill,
			dlLine: dlLine,
			ulLine: ulLine,
			chartMax: chartMax,
			chartMid: chartMid
		};

		return E('div', { 'class': 'lg-card lg-st-card' }, [
			E('div', { 'class': 'lg-card-head' }, [
				E('div', { 'class': 'lg-st-title-wrap' }, [
					E('h3', { 'class': 'lg-card-title' }, _('LAN Speedtest')),
					E('span', { 'class': 'lg-egress-muted' }, _('Device ↔ Router'))
				]),
				E('div', { 'class': 'lg-st-badges' }, [ protoBadge, phaseBadge ])
			]),
			E('div', { 'class': 'lg-st-controls' }, [
				E('div', { 'class': 'lg-st-ctrl-group' }, [
					E('label', { 'class': 'lg-egress-muted' }, _('Streams')),
					streamSelect
				]),
				E('div', { 'class': 'lg-st-ctrl-group' }, [
					startBtn,
					stopBtn
				])
			]),
			notice,
			linkBar,
			E('div', { 'class': 'lg-st-metrics' }, [
				E('div', { 'class': 'lg-st-metric' }, [
					E('div', { 'class': 'lg-st-metric-label' }, _('Download')),
					dlVal,
					dlSub
				]),
				E('div', { 'class': 'lg-st-metric' }, [
					E('div', { 'class': 'lg-st-metric-label' }, _('Upload')),
					ulVal,
					ulSub
				]),
				E('div', { 'class': 'lg-st-metric' }, [
					E('div', { 'class': 'lg-st-metric-label' }, _('Latency & Jitter')),
					rttVal,
					rttSub
				]),
				E('div', { 'class': 'lg-st-metric' }, [
					E('div', { 'class': 'lg-st-metric-label' }, _('Router CPU')),
					cpuVal,
					cpuSub
				])
			]),
			E('div', { 'class': 'lg-bar lg-st-progress' }, [ progressFill ]),
			E('div', { 'class': 'lg-st-chart-wrap' }, [
				E('div', { 'class': 'lg-st-chart-box' }, [
					svg,
					chartMax,
					chartMid
				]),
				E('div', { 'class': 'lg-st-legend' }, [
					E('span', { 'class': 'lg-st-legend-item' }, [ E('span', { 'class': 'lg-st-dot lg-st-dot-dl' }), _('Download') ]),
					E('span', { 'class': 'lg-st-legend-item' }, [ E('span', { 'class': 'lg-st-dot lg-st-dot-ul' }), _('Upload') ])
				])
			])
		]);
	},

	handleCommand: function(exec, args) {
		var buttons = document.querySelectorAll('.diag-action > .cbi-button');
		var out = document.getElementById('widget.command-output');
		for (var i = 0; i < buttons.length; i++)
			buttons[i].setAttribute('disabled', 'true');
		return fs.exec_direct(exec, args, 'text', false, true, function(ev) {
			if (out && ev && ev.target)
				out.textContent = ev.target.response;
		}).then(function(res) {
			if (out)
				out.textContent = res;
		}).catch(function(err) {
			ui.addNotification(null, E('p', [ err ]));
		}).finally(function() {
			for (var j = 0; j < buttons.length; j++)
				buttons[j].removeAttribute('disabled');
		});
	},

	handlePing: function(ev, cmd) {
		var exec = cmd || 'ping';
		var addr = ev.currentTarget.parentNode.previousSibling.value;
		var args = (exec === 'ping') ? [ '-4', '-c', '5', '-W', '1', addr ] : [ '-6', '-c', '5', addr ];
		return this.handleCommand(exec, args);
	},

	handleTraceroute: function(ev, cmd) {
		var exec = cmd || 'traceroute';
		var addr = ev.currentTarget.parentNode.previousSibling.value;
		var args = (exec === 'traceroute')
			? [ '-4', '-q', '1', '-w', '1', '-n', '-m', String(L.env.rpctimeout || 20), addr ]
			: [ '-q', '1', '-w', '2', '-n', addr ];
		return this.handleCommand(exec, args);
	},

	handleNslookup: function(ev) {
		var addr = ev.currentTarget.parentNode.previousSibling.value;
		return this.handleCommand('nslookup', [ addr ]);
	},

	handleArpScan: function(ev) {
		var addr = ev.currentTarget.parentNode.previousSibling.value;
		return this.handleCommand('arp-scan', [ '-l', '-I', addr ]);
	},

	render: function(results) {
		var has_ping6 = results[0];
		var has_traceroute6 = results[1];
		var has_arpscan = results[2];
		var devices = Array.isArray(results[3]) ? results[3] : [];

		var dns_host = uci.get('luci', 'diag', 'dns') || 'openwrt.org';
		var ping_host = uci.get('luci', 'diag', 'ping') || 'openwrt.org';
		var route_host = uci.get('luci', 'diag', 'route') || 'openwrt.org';

		var table = E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'style': 'overflow:initial' }, [
					E('input', { 'style': 'margin:5px 0', 'type': 'text', 'value': ping_host }),
					E('span', { 'class': 'diag-action' }, [
						has_ping6 ? new ui.ComboButton('ping', {
							'ping': '%s %s'.format(_('IPv4'), _('Ping')),
							'ping6': '%s %s'.format(_('IPv6'), _('Ping'))
						}, {
							'click': ui.createHandlerFn(this, 'handlePing'),
							'classes': {
								'ping': 'btn cbi-button cbi-button-action',
								'ping6': 'btn cbi-button cbi-button-action'
							}
						}).render() : E('button', {
							'class': 'cbi-button cbi-button-action',
							'click': ui.createHandlerFn(this, 'handlePing')
						}, [ _('Ping') ])
					])
				]),
				E('td', { 'class': 'td left', 'style': 'overflow:initial' }, [
					E('input', { 'style': 'margin:5px 0', 'type': 'text', 'value': route_host }),
					E('span', { 'class': 'diag-action' }, [
						has_traceroute6 ? new ui.ComboButton('traceroute', {
							'traceroute': '%s %s'.format(_('IPv4'), _('Traceroute')),
							'traceroute6': '%s %s'.format(_('IPv6'), _('Traceroute'))
						}, {
							'click': ui.createHandlerFn(this, 'handleTraceroute'),
							'classes': {
								'traceroute': 'btn cbi-button cbi-button-action',
								'traceroute6': 'btn cbi-button cbi-button-action'
							}
						}).render() : E('button', {
							'class': 'cbi-button cbi-button-action',
							'click': ui.createHandlerFn(this, 'handleTraceroute')
						}, [ _('Traceroute') ])
					])
				]),
				E('td', { 'class': 'td left' }, [
					E('input', { 'style': 'margin:5px 0', 'type': 'text', 'value': dns_host }),
					E('span', { 'class': 'diag-action' }, [
						E('button', {
							'class': 'cbi-button cbi-button-action',
							'click': ui.createHandlerFn(this, 'handleNslookup')
						}, [ _('Nslookup') ])
					])
				]),
				has_arpscan ? E('td', { 'class': 'td left' }, [
					E('select', { 'style': 'margin:5px 0' }, devices.map(function(device) {
						if (!device.isUp())
							return E([]);
						return E('option', { 'value': device.getName() }, [ device.getI18n() ]);
					})),
					E('span', { 'class': 'diag-action' }, [
						E('button', {
							'class': 'cbi-button cbi-button-action',
							'click': ui.createHandlerFn(this, 'handleArpScan')
						}, [ _('Arp-scan') ])
					])
				]) : E([])
			])
		]);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, [ _('Diagnostics') ]),
			E('div', { 'class': 'cbi-map-descr' }, _('Test local connection speed between this device and the router, or run standard network diagnostic commands.')),
			this.buildSpeedtestCard(),
			E('h3', { 'class': 'lg-section-title' }, _('Network Tools')),
			table,
			E('div', { 'class': 'cbi-section' }, [
				E('div', { 'id': 'command-output' }, E('textarea', {
					'id': 'widget.command-output',
					'style': 'width: 100%; font-family:monospace; white-space:pre',
					'readonly': true,
					'wrap': 'off',
					'rows': '20'
				}))
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
