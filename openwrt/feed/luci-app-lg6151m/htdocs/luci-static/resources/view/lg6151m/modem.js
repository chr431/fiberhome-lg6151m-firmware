'use strict';
'require view';
'require rpc';
'require ui';

var callModemCells = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_cells',
	expect: {}
});

var callModemConfigGet = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_config_get',
	expect: {}
});

var callModemConfigSet = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_config_set',
	params: [ 'network_mode', 'nr_mode', 'band_lock', 'cell_lock' ],
	expect: {}
});

var callModemReattach = rpc.declare({
	object: 'luci.lg6151m',
	method: 'modem_reattach',
	expect: {}
});

function inferNetMode(live, saved) {
	if (saved && saved.network_mode)
		return saved.network_mode;
	if (!live || live.erat === null || live.erat === undefined)
		return 'auto';
	if (live.erat === 15) return '5g_only';
	if (live.erat === 3) return '4g_only';
	return 'auto';
}

function inferNrMode(live, saved) {
	if (saved && saved.nr_mode)
		return saved.nr_mode;
	if (!live || live.endc === null || live.endc === undefined)
		return 'sa_nsa';
	if (live.endc === 3) return 'sa';
	if (live.endc === 5) return 'nsa';
	return 'sa_nsa';
}

function inferLockMode(live, saved) {
	if (saved && saved.cell_lock && saved.cell_lock.enabled)
		return 'cell';
	if (saved && saved.band_lock && saved.band_lock.enabled)
		return 'band';
	if (live && live.cell_locked)
		return 'cell';
	return 'none';
}

function actName(act) {
	if (act === 11) return 'NR (11)';
	if (act === 7) return 'LTE (7)';
	if (act === 13) return 'ENDC (13)';
	return (act !== null && act !== undefined) ? String(act) : '-';
}

return view.extend({
	load: function() {
		return Promise.all([
			L.resolveDefault(callModemCells(), {}),
			L.resolveDefault(callModemConfigGet(), {})
		]);
	},

	render: function(results) {
		var cellsRes = results[0] || {};
		var cfgRes = results[1] || {};
		var live = cfgRes.live || {};
		var saved = cfgRes.saved || {};

		var cells = Array.isArray(cellsRes.cells) ? cellsRes.cells : [];
		var bands = Array.isArray(cellsRes.bands) ? cellsRes.bands : [];

		var netMode = inferNetMode(live, saved);
		var nrMode = inferNrMode(live, saved);
		var lockMode = inferLockMode(live, saved);
		var savedLte = (saved.band_lock && saved.band_lock.lte) ? saved.band_lock.lte : '';
		var savedNr = (saved.band_lock && saved.band_lock.nr) ? saved.band_lock.nr : '';
		var cellList = (saved.cell_lock && Array.isArray(saved.cell_lock.cells) && saved.cell_lock.cells.length)
			? saved.cell_lock.cells.map(function(c) {
				return { rat: c.rat || 'nr', arfcn: String(c.arfcn || ''), pci: String(c.pci || '') };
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

		var bandsTable = E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, _('RAT')),
				E('th', { 'class': 'th' }, _('Band')),
				E('th', { 'class': 'th' }, _('ARFCN')),
				E('th', { 'class': 'th' }, _('CQI')),
				E('th', { 'class': 'th' }, _('Bandwidth'))
			])
		]);
		if (bands.length === 0) {
			bandsTable.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td', 'colspan': '5' }, cellsRes.error || _('No active band telemetry'))
			]));
		} else {
			bands.forEach(function(b) {
				bandsTable.appendChild(E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td' }, b.rat === 2 ? 'NR' : (b.rat === 1 ? 'LTE' : String(b.rat))),
					E('td', { 'class': 'td' }, b.band || '-'),
					E('td', { 'class': 'td' }, String(b.arfcn || '-')),
					E('td', { 'class': 'td' }, String(b.cqi)),
					E('td', { 'class': 'td' }, b.bw || '-')
				]));
			});
		}

		var cellsTable = E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, _('Role')),
				E('th', { 'class': 'th' }, _('Band')),
				E('th', { 'class': 'th' }, _('PCI')),
				E('th', { 'class': 'th' }, _('ARFCN')),
				E('th', { 'class': 'th' }, _('RSRP (dBm)')),
				E('th', { 'class': 'th' }, _('RSRQ (dB)')),
				E('th', { 'class': 'th' }, _('SINR (dB)')),
				E('th', { 'class': 'th' }, _('TAC / PLMN')),
				E('th', { 'class': 'th' }, _('Action'))
			])
		]);
		if (cells.length === 0) {
			cellsTable.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td', 'colspan': '9' }, cellsRes.error || _('No cells reported by modem'))
			]));
		} else {
			cells.forEach(function(c) {
				var guessRat = (c.arfcn && c.arfcn >= 100000) ? 'nr' : 'lte';
				cellsTable.appendChild(E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td' }, c.serving ? E('strong', {}, _('Serving')) : _('Neighbor')),
					E('td', { 'class': 'td' }, c.band || '-'),
					E('td', { 'class': 'td' }, String(c.pci)),
					E('td', { 'class': 'td' }, String(c.arfcn)),
					E('td', { 'class': 'td' }, String(c.rsrp)),
					E('td', { 'class': 'td' }, String(c.rsrq)),
					E('td', { 'class': 'td' }, String(c.sinr)),
					E('td', { 'class': 'td' }, (c.tac || '-') + ' / ' + (c.plmn || '-')),
					E('td', { 'class': 'td' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-action',
							'click': function() {
								lockSel.value = 'cell';
								syncLockVisibility();
								cellList = [ { rat: guessRat, arfcn: String(c.arfcn), pci: String(c.pci) } ];
								renderCellRows();
								ui.addNotification(null, E('p', _('Pre-filled Cell Lock with PCI ') + c.pci + ' / ARFCN ' + c.arfcn + _('. Click "Apply & Save" to activate.')));
							}
						}, _('Lock Cell'))
					])
				]));
			});
		}

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('5G RF Telemetry & Modem Lock')),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Live Modem Radio State')),
				E('table', { 'class': 'table' }, [
					E('tr', { 'class': 'tr' }, [
						E('td', { 'class': 'td left', 'width': '33%' }, _('Active RAT / ERAT')),
						E('td', { 'class': 'td left' }, actName(live.act) + ' / ERAT=' + (live.erat !== null && live.erat !== undefined ? live.erat : '-'))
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
				bandsTable,
				E('h3', {}, _('Serving & Neighbor Cells')),
				cellsTable,
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function() { window.location.reload(); }
					}, _('Refresh RF Telemetry'))
				])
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
