'use strict';
'require view';
'require rpc';
'require ui';

var callSmsList = rpc.declare({
	object: 'luci.lg6151m',
	method: 'sms_list',
	expect: {}
});

var callSmsSend = rpc.declare({
	object: 'luci.lg6151m',
	method: 'sms_send',
	params: [ 'number', 'text' ],
	expect: {}
});

var callSmsDelete = rpc.declare({
	object: 'luci.lg6151m',
	method: 'sms_delete',
	params: [ 'indices' ],
	expect: {}
});

function isGsm7Plain(str) {
	for (var i = 0; i < str.length; i++) {
		var code = str.charCodeAt(i);
		if (code < 0x20 || code > 0x7E || str[i] === '"')
			return false;
	}
	return true;
}

return view.extend({
	load: function() {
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
			if (isGsm7Plain(v)) {
				counterEl.textContent = _('Encoding: GSM-7 (') + v.length + ' / 160)';
			} else {
				counterEl.textContent = _('Encoding: UCS-2 (') + v.length + ' / 70)';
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
							var maxLen = isGsm7Plain(txt) ? 160 : 70;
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
							if (txt.length > maxLen) {
								ui.addNotification(null, E('p', _('Message exceeds maximum length (') + maxLen + ').'), 'error');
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
