'use strict';
'require baseclass';

return baseclass.extend({
	ASSET_REV: '__LG_ASSET_REV__',
	inferNetMode: function(live, saved) {
		if (saved && saved.network_mode)
			return saved.network_mode;
		if (!live || live.erat === null || live.erat === undefined)
			return 'auto';
		if (live.erat === 15) return '5g_only';
		if (live.erat === 3) return '4g_only';
		return 'auto';
	},

	inferNrMode: function(live, saved) {
		if (saved && saved.nr_mode)
			return saved.nr_mode;
		if (!live || live.endc === null || live.endc === undefined)
			return 'sa_nsa';
		if (live.endc === 3) return 'sa';
		if (live.endc === 5) return 'nsa';
		return 'sa_nsa';
	},

	inferLockMode: function(live, saved) {
		if (saved && saved.cell_lock && saved.cell_lock.enabled)
			return 'cell';
		if (saved && saved.band_lock && saved.band_lock.enabled)
			return 'band';
		if (live && live.cell_locked)
			return 'cell';
		return 'none';
	},

	actName: function(act) {
		if (act === 11) return 'NR (11)';
		if (act === 7) return 'LTE (7)';
		if (act === 13) return 'ENDC (13)';
		return (act !== null && act !== undefined) ? String(act) : '-';
	},

	buildBandsTable: function(bands, errorText) {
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
				E('td', { 'class': 'td', 'colspan': '5' }, errorText || _('No active band telemetry'))
			]));
			return bandsTable;
		}
		bands.forEach(function(b) {
			bandsTable.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td' }, b.rat === 2 ? 'NR' : (b.rat === 1 ? 'LTE' : String(b.rat))),
				E('td', { 'class': 'td' }, b.band || '-'),
				E('td', { 'class': 'td' }, (b.arfcn !== undefined && b.arfcn !== null) ? String(b.arfcn) : '-'),
				E('td', { 'class': 'td' }, String(b.cqi)),
				E('td', { 'class': 'td' }, b.bw || '-')
			]));
		});
		return bandsTable;
	},

	buildCellsTable: function(cells, errorText, onLockCell) {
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
				E('td', { 'class': 'td', 'colspan': '9' }, errorText || _('No cells reported by modem'))
			]));
			return cellsTable;
		}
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
				E('td', { 'class': 'td' }, ((c.tac !== undefined && c.tac !== null) ? c.tac : '-') + ' / ' + (c.plmn || '-')),
				E('td', { 'class': 'td' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-action',
						'click': function() {
							onLockCell(guessRat, c);
						}
					}, _('Lock Cell'))
				])
			]));
		});
		return cellsTable;
	},

	signalQuality: function(rsrp, sinr) {
		var rsrpNum = Number(rsrp);
		var sinrNum = Number(sinr);
		var rsrpPct = isNaN(rsrpNum) ? 0 : Math.max(0, Math.min(100, Math.round((rsrpNum + 120) * 100 / 50)));
		var sinrPct = isNaN(sinrNum) ? 0 : Math.max(0, Math.min(100, Math.round((sinrNum + 5) * 100 / 35)));
		var label = _('Poor');
		var kind = 'err';
		if (!isNaN(rsrpNum) && !isNaN(sinrNum)) {
			if (rsrpNum >= -85 && sinrNum >= 15) {
				label = _('Excellent');
				kind = 'ok';
			} else if (rsrpNum >= -95 && sinrNum >= 8) {
				label = _('Good');
				kind = 'info';
			} else if (rsrpNum >= -105 && sinrNum >= 0) {
				label = _('Fair');
				kind = 'warn';
			}
		}
		return { label: label, kind: kind, rsrpPct: rsrpPct, sinrPct: sinrPct };
	},

	detectCoChannelWarning: function(cells) {
		if (!Array.isArray(cells) || cells.length === 0)
			return null;
		var serving = null;
		for (var i = 0; i < cells.length; i++) {
			if (cells[i].serving) { serving = cells[i]; break; }
		}
		if (!serving)
			return null;
		var worst = null;
		for (var j = 0; j < cells.length; j++) {
			var n = cells[j];
			if (n.serving || !n.arfcn || n.arfcn !== serving.arfcn)
				continue;
			var delta = Number(serving.rsrp) - Number(n.rsrp);
			if (delta <= 6 && (!worst || delta < worst.delta)) {
				worst = { pci: n.pci, rsrp: n.rsrp, arfcn: n.arfcn, delta: delta };
			}
		}
		return worst;
	},

	buildSparklineSvg: function(samples, minVal, maxVal, color) {
		var ns = 'http://www.w3.org/2000/svg';
		var w = 240, h = 44, pad = 3;
		var svg = document.createElementNS(ns, 'svg');
		svg.setAttribute('viewBox', '0 0 ' + w + ' ' + h);
		svg.setAttribute('width', '100%');
		svg.setAttribute('height', String(h));
		svg.setAttribute('class', 'lg-sparkline');
		var bg = document.createElementNS(ns, 'rect');
		bg.setAttribute('x', '0');
		bg.setAttribute('y', '0');
		bg.setAttribute('width', String(w));
		bg.setAttribute('height', String(h));
		bg.setAttribute('rx', '4');
		bg.setAttribute('fill', 'rgba(128,128,128,0.08)');
		svg.appendChild(bg);
		if (!Array.isArray(samples) || samples.length < 2)
			return svg;
		var range = (maxVal - minVal) || 1;
		var pts = [];
		for (var i = 0; i < samples.length; i++) {
			var x = pad + (i * (w - 2 * pad)) / (samples.length - 1);
			var v = Math.max(minVal, Math.min(maxVal, Number(samples[i])));
			var y = (h - pad) - ((v - minVal) * (h - 2 * pad)) / range;
			pts.push(x.toFixed(1) + ',' + y.toFixed(1));
		}
		var pl = document.createElementNS(ns, 'polyline');
		pl.setAttribute('fill', 'none');
		pl.setAttribute('stroke', color || '#2dce89');
		pl.setAttribute('stroke-width', '2');
		pl.setAttribute('stroke-linejoin', 'round');
		pl.setAttribute('stroke-linecap', 'round');
		pl.setAttribute('points', pts.join(' '));
		svg.appendChild(pl);
		return svg;
	}
});
