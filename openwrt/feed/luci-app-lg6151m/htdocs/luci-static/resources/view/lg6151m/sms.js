'use strict';
'require view';
'require ui';
'require lg6151m.rpc as lgRpc';

var callSmsList = lgRpc.smsList;
var callSmsSend = lgRpc.smsSend;
var callSmsDelete = lgRpc.smsDelete;

var GSM7_BASIC = '@\u00A3$\u00A5\u00E8\u00E9\u00F9\u00EC\u00F2\u00C7\n\u00D8\u00F8\r\u00C5\u00E5' +
	'\u0394_\u03A6\u0393\u039B\u03A9\u03A0\u03A8\u03A3\u0398\u039E\u00C6\u00E6\u00DF\u00C9' +
	' !"#\u00A4%&\'()*+,-./0123456789:;<=>?' +
	'\u00A1ABCDEFGHIJKLMNOPQRSTUVWXYZ\u00C4\u00D6\u00D1\u00DC\u00A7' +
	'\u00BFabcdefghijklmnopqrstuvwxyz\u00E4\u00F6\u00F1\u00FC\u00E0';
var GSM7_EXT = '\f^{}\\[~]|\u20AC';

function measureSms(str) {
	var septets = 0;
	for (var i = 0; i < str.length; i++) {
		var ch = str.charAt(i);
		if (ch === '\r')
			return { gsm7: false, count: str.length, max: 70 };
		if (GSM7_BASIC.indexOf(ch) >= 0) {
			septets += 1;
		} else if (GSM7_EXT.indexOf(ch) >= 0) {
			septets += 2;
		} else {
			return { gsm7: false, count: str.length, max: 70 };
		}
	}
	return { gsm7: true, count: septets, max: 160 };
}

function hasForbiddenCtrl(str) {
	for (var i = 0; i < str.length; i++) {
		var code = str.charCodeAt(i);
		if (code !== 0x0A && (code < 0x20 || code === 0x7F))
			return true;
	}
	return false;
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
			if (!lgRpc.assertFresh(_rev, [ lgRpc ]))
				return Promise.reject(new Error(_('Cached UI assets detected. Please hard-refresh the page and try again.')));
		}
		return L.resolveDefault(callSmsList(), {});
	},

	render: function(res) {
		var data = res || {};
		var messages = Array.isArray(data.messages) ? data.messages : [];
		var cpms = data.cpms || {};
		var storageName = data.storage || cpms.storage;
		var storageUsed = (data.used !== undefined) ? data.used : (cpms.used || 0);
		var storageTotal = (data.total !== undefined) ? data.total : (cpms.total || 0);
		var storageText = storageName
			? (storageName + ' (' + storageUsed + ' / ' + storageTotal + ')')
			: '-';

		var numInput = E('input', {
			'type': 'text',
			'class': 'cbi-input-text',
			'placeholder': '+8613800138000'
		});
		var textInput = E('textarea', {
			'class': 'cbi-input-textarea',
			'rows': '4',
			'style': 'width:100%;max-width:520px',
			'placeholder': _('Enter message text (single SMS: up to 160 ASCII or 70 UCS2 chars)')
		});
		var counterEl = E('div', { 'class': 'cbi-value-description' }, _('Encoding: GSM-7 (0 / 160)'));

		textInput.addEventListener('input', function() {
			var v = textInput.value || '';
			var m = measureSms(v);
			if (m.gsm7) {
				counterEl.textContent = _('Encoding: GSM-7 (') + m.count + ' / ' + m.max + ')';
			} else {
				counterEl.textContent = _('Encoding: UCS-2 (') + m.count + ' / ' + m.max + ')';
			}
		});

		var inboxTable = E('table', { 'class': 'table' }, [
			E('tr', { 'class': 'tr table-titles' }, [
				E('th', { 'class': 'th' }, _('Slot')),
				E('th', { 'class': 'th' }, _('From')),
				E('th', { 'class': 'th' }, _('Time')),
				E('th', { 'class': 'th' }, _('Status')),
				E('th', { 'class': 'th' }, _('Message')),
				E('th', { 'class': 'th' }, _('Action'))
			])
		]);

		if (messages.length === 0) {
			inboxTable.appendChild(E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td', 'colspan': '6' }, data.ok === false ? (data.error || _('Failed to read SMS inbox')) : _('No messages stored'))
			]));
		} else {
			messages.forEach(function(m) {
				var idxs = (Array.isArray(m.indices) && m.indices.length) ? m.indices : [ m.idx ];
				inboxTable.appendChild(E('tr', { 'class': 'tr' }, [
					E('td', { 'class': 'td' }, idxs.join(',')),
					E('td', { 'class': 'td' }, m.from || '-'),
					E('td', { 'class': 'td' }, m.time || '-'),
					E('td', { 'class': 'td' }, m.status || '-'),
					E('td', { 'class': 'td', 'style': 'white-space:pre-wrap;word-break:break-word' }, m.text || ''),
					E('td', { 'class': 'td' }, [
						E('button', {
							'type': 'button',
							'class': 'cbi-button cbi-button-negative',
							'click': function(ev) {
								var btn = ev.currentTarget;
								if (!confirm(_('Delete SMS slot(s) ') + idxs.join(',') + '?'))
									return;
								btn.disabled = true;
								return callSmsDelete(idxs).then(function(delRes) {
									if (delRes && delRes.ok) {
										ui.addNotification(null, E('p', _('Deleted SMS slot(s): ') + idxs.join(',')));
										window.location.reload();
									} else {
										ui.addNotification(null, E('p', _('Delete failed: ') + ((delRes && delRes.error) || _('unknown error'))), 'error');
									}
								}).catch(function(err) {
									ui.addNotification(null, E('p', _('Delete request failed: ') + (err && err.message ? err.message : String(err))), 'error');
								}).finally(function() {
									btn.disabled = false;
								});
							}
						}, _('Delete'))
					])
				]));
			});
		}

		return E('div', { 'class': 'cbi-map' }, [
			E('h2', {}, _('5G Modem SMS')),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Send SMS')),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title' }, _('Recipient Number')),
					E('div', { 'class': 'cbi-value-field' }, [ numInput ])
				]),
				E('div', { 'class': 'cbi-value' }, [
					E('label', { 'class': 'cbi-value-title' }, _('Message')),
					E('div', { 'class': 'cbi-value-field' }, [ textInput, counterEl ])
				]),
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-save',
						'click': function(ev) {
							var btn = ev.currentTarget;
							var num = (numInput.value || '').trim();
							var txt = textInput.value || '';
							var m = measureSms(txt);
							if (!/^\+?[0-9]{3,20}$/.test(num)) {
								ui.addNotification(null, E('p', _('Invalid recipient number (3-20 digits, optional leading +).')), 'error');
								return;
							}
							if (!txt.length) {
								ui.addNotification(null, E('p', _('Message text cannot be empty.')), 'error');
								return;
							}
							if (txt.charAt(0) === '-') {
								ui.addNotification(null, E('p', _('Message text cannot begin with -.')), 'error');
								return;
							}
							if (hasForbiddenCtrl(txt)) {
								ui.addNotification(null, E('p', _('Control characters forbidden in SMS text.')), 'error');
								return;
							}
							if (m.count > m.max) {
								ui.addNotification(null, E('p', _('Message exceeds maximum length (') + m.max + ').'), 'error');
								return;
							}
							btn.disabled = true;
							return callSmsSend(num, txt).then(function(sendRes) {
								if (sendRes && sendRes.ok) {
									ui.addNotification(null, E('p', _('SMS sent via ') + (sendRes.via || 'modem') + ' (' + (sendRes.encoding || '') + ').'));
									textInput.value = '';
								} else {
									ui.addNotification(null, E('p', _('Send failed: ') + ((sendRes && sendRes.error) || _('unknown error'))), 'error');
								}
							}).catch(function(err) {
								ui.addNotification(null, E('p', _('Send request failed: ') + (err && err.message ? err.message : String(err))), 'error');
							}).finally(function() {
								btn.disabled = false;
							});
						}
					}, _('Send SMS'))
				])
			]),
			E('div', { 'class': 'cbi-section' }, [
				E('h3', {}, _('Inbox') + ' — ' + storageText),
				inboxTable,
				E('div', { 'class': 'cbi-page-actions' }, [
					E('button', {
						'type': 'button',
						'class': 'cbi-button cbi-button-neutral',
						'click': function() { window.location.reload(); }
					}, _('Refresh Inbox'))
				])
			])
		]);
	},

	handleSaveApply: null,
	handleSave: null,
	handleReset: null
});
