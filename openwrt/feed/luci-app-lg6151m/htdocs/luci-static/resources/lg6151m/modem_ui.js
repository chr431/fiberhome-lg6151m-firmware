'use strict';
'require baseclass';

return baseclass.extend({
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
				E('td', { 'class': 'td' }, String(b.arfcn || '-')),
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
				E('td', { 'class': 'td' }, (c.tac || '-') + ' / ' + (c.plmn || '-')),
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
	}
});
