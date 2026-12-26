'use strict';
'require view';
'require ui';
'require lg6151m.rpc as lgRpc';
'require lg6151m.modem_ui as modemUi';
'require lg6151m.egress as egress';

var callModemCells = lgRpc.modemCells;
var callModemConfigGet = lgRpc.modemConfigGet;
var callModemConfigSet = lgRpc.modemConfigSet;
var callModemReattach = lgRpc.modemReattach;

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
			if (!lgRpc.assertFresh(_rev, [ lgRpc, modemUi, egress ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
		return L.resolveDefault(callModemCells(), {}).then(function(cellsRes) {
			return L.resolveDefault(callModemConfigGet(), {}).then(function(cfgRes) {
				return [ cellsRes, cfgRes ];
			});
		});
	},

	render: function(results) {
		egress.ensureCss();
		var cellsRes = results[0] || {};
		var cfgRes = results[1] || {};
		var live = cfgRes.live || {};
		var saved = cfgRes.saved || {};

		var cells = Array.isArray(cellsRes.cells) ? cellsRes.cells : [];
		var bands = Array.isArray(cellsRes.bands) ? cellsRes.bands : [];
		var lastCellsError = cellsRes.error;
		var rsrpHistory = [];
		var sinrHistory = [];
		var peakRsrp = null;
		var peakSinr = null;
		var alignTimer = null;
		var alignRunning = false;
		var alignInFlight = false;

		var netMode = modemUi.inferNetMode(live, saved);
		var nrMode = modemUi.inferNrMode(live, saved);
		var lockMode = modemUi.inferLockMode(live, saved);
		var savedLte = (saved.band_lock && saved.band_lock.lte) ? saved.band_lock.lte : '';
		var savedNr = (saved.band_lock && saved.band_lock.nr) ? saved.band_lock.nr : '';
		var cellList = (saved.cell_lock && Array.isArray(saved.cell_lock.cells) && saved.cell_lock.cells.length)
			? saved.cell_lock.cells.map(function(c) {
				return {
					rat: c.rat || 'nr',
					arfcn: (c.arfcn !== undefined && c.arfcn !== null) ? String(c.arfcn) : '',
					pci: (c.pci !== undefined && c.pci !== null) ? String(c.pci) : ''
				};
			})
			: [ { rat: 'nr', arfcn: '', pci: '' } ];

		var netSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'auto', 'selected': netMode === 'auto' ? 'selected' : null }, _('Auto (5G Preferred)')),
			E('option', { 'value': '5g_only', 'selected': netMode === '5g_only' ? 'selected' : null }, _('5G Only')),
			E('option', { 'value': '4g_only', 'selected': netMode === '4g_only' ? 'selected' : null }, _('4G Only'))
		]);

		var nrSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'sa_nsa', 'selected': nrMode === 'sa_nsa' ? 'selected' : null }, _('SA + NSA')),
			E('option', { 'value': 'sa', 'selected': nrMode === 'sa' ? 'selected' : null }, _('SA Only')),
			E('option', { 'value': 'nsa', 'selected': nrMode === 'nsa' ? 'selected' : null }, _('NSA Only'))
		]);

		var lockSel = E('select', { 'class': 'cbi-input-select' }, [
			E('option', { 'value': 'none', 'selected': lockMode === 'none' ? 'selected' : null }, _('Unlocked (All Bands & Cells)')),
			E('option', { 'value': 'band', 'selected': lockMode === 'band' ? 'selected' : null }, _('Band Lock')),
			E('option', { 'value': 'cell', 'selected': lockMode === 'cell' ? 'selected' : null }, _('Cell Lock'))
		]);

		var lteInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'placeholder': '1,3,8,38,39,40,41',
			'value': savedLte
		});
		var nrInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'placeholder': '1,28,41,78,79',
			'value': savedNr
		});

		var bandBox = E('div', { 'style': lockMode === 'band' ? '' : 'display:none' }, [
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('LTE Bands')),
				E('div', { 'class': 'cbi-value-field' }, [
					lteInput,
					E('div', { 'class': 'cbi-value-description' }, _('Comma-separated LTE band numbers (empty = all LTE bands).'))
				])
			]),
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('5G NR Bands')),
				E('div', { 'class': 'cbi-value-field' }, [
					nrInput,
					E('div', { 'class': 'cbi-value-description' }, _('Comma-separated NR band numbers (empty = all NR bands).'))
				])
			])
		]);

		var cellRowsBody = E('div', {});
		var cellBox = E('div', { 'style': lockMode === 'cell' ? '' : 'display:none' }, [
			E('div', { 'class': 'cbi-value' }, [
				E('label', { 'class': 'cbi-value-title' }, _('Locked Cells (max 8)')),
				E('div', { 'class': 'cbi-value-field' }, [
					cellRowsBody,
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-add',
						'click': function() {
							if (cellList.length >= 8) {
								ui.addNotification(null, E('p', _('Maximum 8 cells allowed.')), 'warning');
								return;
							}
							cellList.push({ rat: 'nr', arfcn: '', pci: '' });
							renderCellRows();
						}
					}, _('Add Cell'))
				])
			])
		]);

		function renderCellRows() {
			while (cellRowsBody.firstChild)
				cellRowsBody.removeChild(cellRowsBody.firstChild);

			cellList.forEach(function(item, idx) {
				var rSel = E('select', {
					'class': 'cbi-input-select',
					'style': 'width:90px;margin-right:6px',
					'change': function() { item.rat = this.value; }
				}, [
					E('option', { 'value': 'nr', 'selected': item.rat === 'nr' ? 'selected' : null }, 'NR'),
					E('option', { 'value': 'lte', 'selected': item.rat === 'lte' ? 'selected' : null }, 'LTE')
				]);
				var aIn = E('input', {
					'type': 'number',
					'class': 'cbi-input-text',
					'style': 'width:130px;margin-right:6px',
					'placeholder': 'ARFCN',
					'value': item.arfcn,
					'input': function() { item.arfcn = this.value; }
				});
				var pIn = E('input', {
					'type': 'number',
					'class': 'cbi-input-text',
					'style': 'width:100px;margin-right:6px',
					'placeholder': 'PCI',
					'value': item.pci,
					'input': function() { item.pci = this.value; }
				});
				var rmBtn = E('button', {
					'type': 'button',
					'class': 'cbi-button cbi-button-remove',
					'click': function() {
						if (cellList.length > 1) {
							cellList.splice(idx, 1);
						} else {
							cellList[0] = { rat: 'nr', arfcn: '', pci: '' };
						}
						renderCellRows();
					}
				}, _('Remove'));
				cellRowsBody.appendChild(E('div', { 'style': 'margin-bottom:6px' }, [ rSel, aIn, pIn, rmBtn ]));
			});
		}
		renderCellRows();

		function syncLockVisibility() {
			bandBox.style.display = (lockSel.value === 'band') ? '' : 'none';
			cellBox.style.display = (lockSel.value === 'cell') ? '' : 'none';
		}
		lockSel.addEventListener('change', syncLockVisibility);

		var alignBody = E('div', {});
		var bandsHost = E('div', {});
		var cellsHost = E('div', {});
		var alignToggleBtn = E('button', { 'type': 'button', 'class': 'cbi-button cbi-button-positive' }, _('Start Live Alignment (2s)'));

		function onPickCell(guessRat, c) {
			lockSel.value = 'cell';
			syncLockVisibility();
			cellList = [ { rat: guessRat, arfcn: String(c.arfcn), pci: String(c.pci) } ];
			renderCellRows();
			ui.addNotification(null, E('p', _('Pre-filled Cell Lock with PCI ') + c.pci + ' / ARFCN ' + c.arfcn + _('. Click "Apply & Save" to activate.')));
		}

		function replaceChild(host, node) {
			while (host.firstChild)
				host.removeChild(host.firstChild);
			host.appendChild(node);
		}

		function renderTelemetry(curCells, curBands, errText) {
			var serving = null;
			for (var i = 0; i < curCells.length; i++) {
				if (curCells[i].serving) { serving = curCells[i]; break; }
			}
			var q = serving ? modemUi.signalQuality(serving.rsrp, serving.sinr) : { label: _('Offline'), kind: 'err', rsrpPct: 0, sinrPct: 0 };
			if (serving) {
				var rVal = Number(serving.rsrp);
				var sVal = Number(serving.sinr);
				if (!isNaN(rVal)) {
					rsrpHistory.push(rVal);
					if (rsrpHistory.length > 30) rsrpHistory.shift();
					if (peakRsrp === null || rVal > peakRsrp) peakRsrp = rVal;
				}
				if (!isNaN(sVal)) {
					sinrHistory.push(sVal);
					if (sinrHistory.length > 30) sinrHistory.shift();
					if (peakSinr === null || sVal > peakSinr) peakSinr = sVal;
				}
			}
			var coWarn = modemUi.detectCoChannelWarning(curCells);
			var primaryBand = curBands.length ? curBands[0] : null;
			var alignNodes = [];
			if (coWarn) {
				alignNodes.push(E('div', { 'class': 'lg-notice lg-notice-warn', 'style': 'margin-bottom:8px' },
					_('Co-channel interference alert: neighbor PCI %s on ARFCN %s is %s dBm (only %d dB below serving). Try rotating or relocating the device.').format(
						String(coWarn.pci), String(coWarn.arfcn), String(coWarn.rsrp), Math.round(coWarn.delta))));
			}
			var rsrpDelta = (serving && peakRsrp !== null) ? (Number(serving.rsrp) - peakRsrp) : 0;
			var sinrDelta = (serving && peakSinr !== null) ? (Number(serving.sinr) - peakSinr) : 0;
			var barColor = q.kind === 'ok' ? '#2dce89' : (q.kind === 'info' ? '#5e72e4' : (q.kind === 'warn' ? '#fb6340' : '#f5365c'));
			alignNodes.push(E('div', { 'class': 'lg-align-grid' }, [
				E('div', { 'class': 'lg-align-metric' }, [
					E('div', { 'class': 'lg-kv' }, [
						E('span', { 'class': 'lg-kv-label' }, 'RSRP'),
						egress.badge(q.label, q.kind)
					]),
					E('div', { 'class': 'lg-align-val' }, serving ? (String(serving.rsrp) + ' dBm') : '-'),
					E('div', { 'class': 'lg-bar' }, [ E('div', { 'class': 'lg-bar-fill', 'style': 'width:' + q.rsrpPct + '%;background:' + barColor }) ]),
					E('div', { 'class': 'lg-align-peak' }, peakRsrp !== null ? (_('Peak: %d dBm (%s dB)').format(peakRsrp, rsrpDelta >= 0 ? ('+' + rsrpDelta) : String(rsrpDelta))) : _('Peak: -')),
					modemUi.buildSparklineSvg(rsrpHistory, -120, -70, barColor)
				]),
				E('div', { 'class': 'lg-align-metric' }, [
					E('div', { 'class': 'lg-kv' }, [
						E('span', { 'class': 'lg-kv-label' }, 'SINR'),
						E('span', { 'class': 'lg-kv-val' }, serving ? ('RSRQ ' + String(serving.rsrq) + ' dB') : '-')
					]),
					E('div', { 'class': 'lg-align-val' }, serving ? (String(serving.sinr) + ' dB') : '-'),
					E('div', { 'class': 'lg-bar' }, [ E('div', { 'class': 'lg-bar-fill', 'style': 'width:' + q.sinrPct + '%;background:#5e72e4' }) ]),
					E('div', { 'class': 'lg-align-peak' }, peakSinr !== null ? (_('Peak: %d dB (%s dB)').format(peakSinr, sinrDelta >= 0 ? ('+' + sinrDelta) : String(sinrDelta))) : _('Peak: -')),
					modemUi.buildSparklineSvg(sinrHistory, -5, 30, '#5e72e4')
				]),
				E('div', { 'class': 'lg-align-metric' }, [
					E('div', { 'class': 'lg-kv-label' }, _('Serving Carrier')),
					E('div', { 'class': 'lg-align-val' }, serving ? (serving.band || '-') : '-'),
					E('div', { 'class': 'lg-align-peak' }, serving ? ('PCI ' + serving.pci + ' / ARFCN ' + serving.arfcn) : (errText || _('No serving cell'))),
					E('div', { 'class': 'lg-align-peak' }, primaryBand ? (_('BW %s / CQI %s / TA %s').format(primaryBand.bw || '-', String(primaryBand.cqi), String(serving ? serving.ta : '-'))) : _('BW: -'))
				])
			]));
			var wrap = E('div', {}, alignNodes);
			replaceChild(alignBody, wrap);
			replaceChild(bandsHost, modemUi.buildBandsTable(curBands, errText));
			replaceChild(cellsHost, modemUi.buildCellsTable(curCells, errText, onPickCell));
		}

		function pollOnce() {
			if (alignInFlight) return Promise.resolve();
			alignInFlight = true;
			return L.resolveDefault(callModemCells(), {}).then(function(res) {
				var c = Array.isArray(res.cells) ? res.cells : [];
				var b = Array.isArray(res.bands) ? res.bands : [];
				cells = c;
				bands = b;
				lastCellsError = res.error;
				renderTelemetry(c, b, lastCellsError);
			}).finally(function() {
				alignInFlight = false;
			});
		}

		function stopAlignment() {
			alignRunning = false;
			if (alignTimer) {
				clearInterval(alignTimer);
				alignTimer = null;
			}
			alignToggleBtn.textContent = _('Start Live Alignment (2s)');
			alignToggleBtn.className = 'cbi-button cbi-button-positive';
		}

		function startAlignment() {
			if (alignRunning) return;
			alignRunning = true;
			alignToggleBtn.textContent = _('Pause Live Alignment');
			alignToggleBtn.className = 'cbi-button cbi-button-negative';
			pollOnce();
			alignTimer = setInterval(function() {
				if (!document.hidden && alignRunning)
					pollOnce();
			}, 2000);
		}

		alignToggleBtn.addEventListener('click', function() {
			if (alignRunning) stopAlignment(); else startAlignment();
		});
		window.addEventListener('beforeunload', stopAlignment, { once: true });
		renderTelemetry(cells, bands, cellsRes.error);

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('5G RF Telemetry & Modem Lock')),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Live 5G Signal Alignment (Placement Assistant)')),
				alignBody,
				E('div', { 'class': 'cbi-page-actions' }, [
					alignToggleBtn,
					' ',
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function() {
							rsrpHistory = [];
							sinrHistory = [];
							peakRsrp = null;
							peakSinr = null;
							renderTelemetry(cells, bands, lastCellsError);
						}
					}, _('Reset Peak')),
					' ',
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function() { pollOnce(); }
					}, _('Refresh Now'))
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Live Modem Radio State')),
				(cfgRes.ok === false) ? E('div', { 'class': 'lg-notice lg-notice-warn', 'style': 'margin-bottom:8px' },
					_('Failed to query modem config: ') + (cfgRes.error || _('unknown error'))) : null,
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'width': '33%' }, _('Active RAT / ERAT')),
						E('td', { 'class': 'td left' }, modemUi.actName(live.act) + ' / ERAT=' + (live.erat !== null && live.erat !== undefined ? live.erat : '-'))
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('NR Mode (ENDC)')),
						E('td', { 'class': 'td left' }, live.endc !== null && live.endc !== undefined ? String(live.endc) : '-')
					]),
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left' }, _('Cell Lock Active')),
						E('td', { 'class': 'td left' }, live.cell_locked ? _('Yes') : _('No'))
					])
				]),
				bandsHost,
				E('h3', {}, _('Serving & Neighbor Cells')),
				cellsHost
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('RAT, Band & Cell Lock Configuration')),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title' }, _('Network Mode')),
					E('div', { 'class': 'cbi-value-field' }, [ netSel ])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title' }, _('5G NR Mode')),
					E('div', { 'class': 'cbi-value-field' }, [ nrSel ])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title' }, _('Lock Type')),
					E('div', { 'class': 'cbi-value-field' }, [
						lockSel,
						E('div', { 'class': 'cbi-value-description' }, _('Band Lock and Cell Lock are mutually exclusive on MT6990.'))
					])
				]),
				bandBox,
				cellBox,
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-save',
						'click': function(ev) {
							var btn = ev.currentTarget;
							var mode = lockSel.value;
							var bandLock = { enabled: false };
							var cellLock = { enabled: false };
							if (mode === 'band') {
								bandLock = {
									enabled: true,
									lte: lteInput.value.trim(),
									nr: nrInput.value.trim()
								};
							} else if (mode === 'cell') {
								var cellsPayload = [];
								for (var i = 0; i < cellList.length; i++) {
									var a = parseInt(cellList[i].arfcn, 10);
									var p = parseInt(cellList[i].pci, 10);
									if (isNaN(a) || isNaN(p)) {
										ui.addNotification(null, E('p', _('Each locked cell requires valid numeric ARFCN and PCI.')), 'error');
										return;
									}
									cellsPayload.push({ rat: cellList[i].rat, arfcn: a, pci: p });
								}
								cellLock = { enabled: true, cells: cellsPayload };
							}
							btn.disabled = true;
							return callModemConfigSet(netSel.value, nrSel.value, bandLock, cellLock).then(function(res) {
								if (res && res.ok) {
									var msg = _('Modem configuration applied.');
									if (res.reattach)
										msg += _(' CFUN reattach triggered in background (~20 s).');
									ui.addNotification(null, E('p', msg));
								} else {
									ui.addNotification(null, E('p', _('Apply failed: ') + ((res && res.error) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Apply request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Apply & Save')),
					' ',
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-negative',
						'click': function(ev) {
							var btn = ev.currentTarget;
							if (!confirm(_('Run CFUN=0/1 modem reattach and re-dial 5G now?')))
								return;
							btn.disabled = true;
							return callModemReattach().then(function(res) {
								if (res && res.ok) {
									ui.addNotification(null, E('p', res.message || _('Modem reattach started.')));
								} else {
									ui.addNotification(null, E('p', _('Reattach failed: ') + ((res && res.error) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Reattach request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Reattach Modem (CFUN Cycle)'))
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
