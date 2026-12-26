'use strict';
'require baseclass';

var PROTO_HTMODES = {
	'2g': {
		'be': [ 'EHT20', 'EHT40' ],
		'ax': [ 'HE20', 'HE40' ],
		'n':  [ 'HT20', 'HT40' ]
	},
	'5g': {
		'be': [ 'EHT20', 'EHT40', 'EHT80', 'EHT160' ],
		'ax': [ 'HE20', 'HE40', 'HE80', 'HE160' ],
		'ac': [ 'VHT20', 'VHT40', 'VHT80', 'VHT160' ]
	}
};

var MLO_ENCRYPTIONS = [
	{ value: 'sae-compat', label: 'WPA2/WPA3 Compatibility (Recommended for MLO)' },
	{ value: 'sae',        label: 'WPA3-SAE (Highest Security)' },
	{ value: 'sae-mixed',  label: 'WPA2-PSK/WPA3-SAE Mixed' },
	{ value: 'owe',        label: 'OWE (Enhanced Open)' }
];

var STANDARD_ENCRYPTIONS = [
	{ value: 'sae-mixed',  label: 'WPA2-PSK/WPA3-SAE Mixed (Recommended)' },
	{ value: 'sae-compat', label: 'WPA2/WPA3 Compatibility (Wi-Fi 7)' },
	{ value: 'sae',        label: 'WPA3-SAE (Highest Security)' },
	{ value: 'psk2',       label: 'WPA2-PSK (Legacy Devices)' },
	{ value: 'owe',        label: 'OWE (Enhanced Open)' },
	{ value: 'none',       label: 'Open (No Encryption)' }
];

var PSK_HEX_RE = /^[0-9a-fA-F]{64}$/;

function toArray(v) {
	if (Array.isArray(v))
		return v.filter(function(x) { return x != null && String(x) !== ''; }).map(String);
	if (v == null || v === '')
		return [];
	return [ String(v) ];
}

function isTrueFlag(v) {
	return v === '1' || v === 1 || v === true || v === 'true';
}

function utf8ByteLength(str) {
	var s = String(str || '');
	var bytes = 0;
	for (var i = 0; i < s.length; i++) {
		var code = s.charCodeAt(i);
		if (code < 0x80) {
			bytes += 1;
		} else if (code < 0x800) {
			bytes += 2;
		} else if (code >= 0xd800 && code <= 0xdbff && i + 1 < s.length) {
			var next = s.charCodeAt(i + 1);
			if (next >= 0xdc00 && next <= 0xdfff) {
				bytes += 4;
				i++;
			} else {
				bytes += 3;
			}
		} else {
			bytes += 3;
		}
	}
	return bytes;
}

function widthFromHtmode(htmode) {
	var m = /(20|40|80|160|320)$/.exec(String(htmode || ''));
	return m ? parseInt(m[1], 10) : 20;
}

function protoFromHtmode(htmode) {
	var h = String(htmode || '');
	if (/^EHT/.test(h)) return 'be';
	if (/^HE/.test(h)) return 'ax';
	if (/^VHT/.test(h)) return 'ac';
	if (/^HT/.test(h)) return 'n';
	return 'be';
}

function defaultHtmode(band) {
	return band === '5g' ? 'EHT80' : 'EHT20';
}

function formatHtmodeLabel(htmode) {
	var w = widthFromHtmode(htmode);
	return w + ' MHz';
}

function needsPassphrase(enc) {
	return enc !== 'none' && enc !== 'owe';
}

function isSaeEncryption(enc) {
	return enc === 'sae' || enc === 'sae-mixed' || enc === 'sae-compat';
}

function findRadios(uci) {
	var devs = uci.sections('wireless', 'wifi-device') || [];
	var r2g = null;
	var r5g = null;
	for (var i = 0; i < devs.length; i++) {
		var d = devs[i];
		var name = d['.name'];
		var band = String(d.band || '').toLowerCase();
		if (band === '2g' && !r2g)
			r2g = name;
		else if (band === '5g' && !r5g)
			r5g = name;
	}
	if (!r2g && uci.get('wireless', 'radio0'))
		r2g = 'radio0';
	if (!r5g && uci.get('wireless', 'radio1'))
		r5g = 'radio1';
	return { r2g: r2g, r5g: r5g };
}

function detectBandMode(ifaceSec, r2g, r5g) {
	var devs = toArray(ifaceSec && ifaceSec.device);
	var has2g = !!(r2g && devs.indexOf(r2g) >= 0);
	var has5g = !!(r5g && devs.indexOf(r5g) >= 0);
	var mlo = isTrueFlag(ifaceSec && ifaceSec.mlo);

	if (has2g && has5g)
		return mlo ? 'mlo' : 'dual';
	if (has2g && devs.length === 1)
		return '2g';
	if (has5g && devs.length === 1)
		return '5g';
	return 'custom';
}

function parseFreqList(results, band) {
	var wantBand = band === '5g' ? 5 : 2;
	var items = [
		{
			value: 'auto',
			channel: 'auto',
			mhz: 0,
			label: 'Auto',
			isDfs: false,
			isIndoor: false,
			no160: false,
			no80: false,
			no40: false
		}
	];
	var arr = Array.isArray(results) ? results : [];
	for (var i = 0; i < arr.length; i++) {
		var item = arr[i];
		if (!item || item.band !== wantBand)
			continue;
		var flags = Array.isArray(item.flags) ? item.flags : [];
		if (item.restricted && flags.indexOf('no_ir') >= 0)
			continue;
		var ch = parseInt(item.channel, 10);
		if (isNaN(ch))
			continue;
		var mhz = parseInt(item.mhz, 10) || 0;
		var isDfs = (band === '5g') && (flags.indexOf('radar') >= 0 || (ch >= 52 && ch <= 144));
		var isIndoor = flags.indexOf('indoor_only') >= 0;
		var no160 = flags.indexOf('no_160mhz') >= 0;
		var no80 = flags.indexOf('no_80mhz') >= 0;
		var no40 = flags.indexOf('no_ht40+') >= 0 && flags.indexOf('no_ht40-') >= 0;
		var tags = [];
		if (isDfs) tags.push('DFS');
		if (isIndoor) tags.push('Indoor');
		var label = ch + (mhz ? (' (' + mhz + ' MHz)') : '') + (tags.length ? (' [' + tags.join(', ') + ']') : '');
		items.push({
			value: String(ch),
			channel: ch,
			mhz: mhz,
			label: label,
			isDfs: isDfs,
			isIndoor: isIndoor,
			no160: no160,
			no80: no80,
			no40: no40
		});
	}
	return items;
}

function buildFreqMap(freqItems) {
	var map = {};
	var arr = Array.isArray(freqItems) ? freqItems : [];
	for (var i = 0; i < arr.length; i++)
		map[String(arr[i].value)] = arr[i];
	return map;
}

function htmodesForBand(band, proto, supported, isMlo) {
	var table = PROTO_HTMODES[band] || PROTO_HTMODES['2g'];
	var effectiveProto = isMlo ? 'be' : proto;
	if (!table[effectiveProto])
		effectiveProto = 'be';
	var candidates = table[effectiveProto];
	if (Array.isArray(supported) && supported.length > 0) {
		var sup = {};
		for (var i = 0; i < supported.length; i++)
			sup[supported[i]] = true;
		var filtered = candidates.filter(function(h) { return !!sup[h]; });
		if (filtered.length > 0)
			return filtered;
	}
	return candidates.slice();
}

function normalizeHtmodeForMode(band, htmode, isMlo) {
	var cur = String(htmode || defaultHtmode(band));
	if (!isMlo)
		return cur;
	if (/^EHT(20|40|80|160)$/.test(cur)) {
		if (band === '2g' && (cur === 'EHT80' || cur === 'EHT160'))
			return 'EHT40';
		return cur;
	}
	var w = widthFromHtmode(cur);
	if (band === '2g')
		return (w >= 40) ? 'EHT40' : 'EHT20';
	if (w >= 160) return 'EHT160';
	if (w >= 80) return 'EHT80';
	if (w >= 40) return 'EHT40';
	return 'EHT20';
}

function isDfsWarning(ch5g, htmode5g, acsExcludeDfs, freqMap5g) {
	var ch = String(ch5g || 'auto');
	var width = widthFromHtmode(htmode5g);
	if (ch === 'auto')
		return !acsExcludeDfs;
	var chNum = parseInt(ch, 10);
	var item = freqMap5g ? freqMap5g[ch] : null;
	if (item && item.isDfs)
		return true;
	if (!isNaN(chNum) && chNum >= 52 && chNum <= 144)
		return true;
	if (width >= 160 && !isNaN(chNum) && chNum >= 36 && chNum <= 64)
		return true;
	return false;
}

function validateChannelWidth(band, ch, htmode, freqItem) {
	var chStr = String(ch || 'auto');
	if (chStr === 'auto')
		return null;
	var width = widthFromHtmode(htmode);
	var chNum = parseInt(chStr, 10);
	if (band === '2g' && width > 40)
		return '2.4 GHz only supports 20 MHz or 40 MHz channel width.';
	if (freqItem) {
		if (width >= 160 && freqItem.no160)
			return { msg: 'Channel %s does not support 160 MHz width in the current regulatory domain.', args: [ chStr ] };
		if (width >= 80 && freqItem.no80)
			return { msg: 'Channel %s does not support 80 MHz width in the current regulatory domain.', args: [ chStr ] };
		if (width >= 40 && freqItem.no40)
			return { msg: 'Channel %s only supports 20 MHz width in the current regulatory domain.', args: [ chStr ] };
	}
	if (band === '5g' && chNum === 165 && width > 20)
		return 'Channel 165 only supports 20 MHz width.';
	return null;
}

function allowedEncryptions(isMlo) {
	return (isMlo ? MLO_ENCRYPTIONS : STANDARD_ENCRYPTIONS).slice();
}

function isEncryptionAllowed(enc, isMlo) {
	var list = isMlo ? MLO_ENCRYPTIONS : STANDARD_ENCRYPTIONS;
	for (var i = 0; i < list.length; i++) {
		if (list[i].value === enc)
			return true;
	}
	return false;
}

function validateDraft(draft, freqMap2g, freqMap5g) {
	var errors = [];
	var mode = draft.bandMode;
	var isMlo = (mode === 'mlo');
	var use2g = (mode === '2g' || mode === 'dual' || mode === 'mlo');
	var use5g = (mode === '5g' || mode === 'dual' || mode === 'mlo');

	var ssid = String(draft.ssid || '');
	var ssidBytes = utf8ByteLength(ssid);
	if (ssidBytes < 1 || ssidBytes > 32)
		errors.push('SSID must be between 1 and 32 bytes (UTF-8).');

	var enc = String(draft.encryption || '');
	if (isMlo && !isEncryptionAllowed(enc, true))
		errors.push('MLO requires WPA2/WPA3 Compatibility, WPA3-SAE, WPA2/WPA3 Mixed, or OWE encryption.');

	if (needsPassphrase(enc)) {
		var key = String(draft.key || '');
		if ((isMlo || isSaeEncryption(enc)) && PSK_HEX_RE.test(key)) {
			errors.push('A 64-character hex raw PSK cannot be used with WPA3-SAE or MLO. Use an 8-63 character passphrase.');
		} else if (key.length < 8 || key.length > 63) {
			errors.push('Wireless password must be between 8 and 63 characters.');
		}
	}

	if (isMlo) {
		if (!/^EHT/.test(String(draft.htmode2g || '')) || !/^EHT/.test(String(draft.htmode5g || '')))
			errors.push('MLO requires Wi-Fi 7 (EHT) mode on both 2.4 GHz and 5 GHz radios.');
	}

	if (use2g) {
		var e2 = validateChannelWidth('2g', draft.channel2g, draft.htmode2g, freqMap2g ? freqMap2g[String(draft.channel2g)] : null);
		if (e2) errors.push(e2);
	}

	if (use5g) {
		var e5 = validateChannelWidth('5g', draft.channel5g, draft.htmode5g, freqMap5g ? freqMap5g[String(draft.channel5g)] : null);
		if (e5) errors.push(e5);
	}

	return errors;
}

function findPeerRedundantIfaces(allIfaces, currentSid, bandMode, targetNet, r2g, r5g) {
	if (bandMode !== 'dual' && bandMode !== 'mlo')
		return [];
	var net = String(targetNet || 'lan');
	var arr = Array.isArray(allIfaces) ? allIfaces : [];
	var out = [];
	for (var i = 0; i < arr.length; i++) {
		var sec = arr[i];
		if (!sec || sec['.name'] === currentSid)
			continue;
		if (sec.mode && sec.mode !== 'ap')
			continue;
		if (isTrueFlag(sec.disabled))
			continue;
		var nets = toArray(sec.network);
		if (nets.indexOf(net) < 0)
			continue;
		var bm = detectBandMode(sec, r2g, r5g);
		if (bm === '2g' || bm === '5g') {
			out.push({
				sid: sec['.name'],
				ssid: sec.ssid || sec['.name'],
				bandMode: bm
			});
		}
	}
	return out;
}

function nextIfaceSid(allIfaces) {
	var used = {};
	var arr = Array.isArray(allIfaces) ? allIfaces : [];
	for (var i = 0; i < arr.length; i++) {
		if (arr[i] && arr[i]['.name'])
			used[arr[i]['.name']] = true;
	}
	var idx = 0;
	while (used['wifinet_' + idx])
		idx++;
	return 'wifinet_' + idx;
}

function applyDraft(uci, draft, radios) {
	var r2g = radios.r2g;
	var r5g = radios.r5g;
	var mode = draft.bandMode;
	var isMlo = (mode === 'mlo');
	var use2g = (mode === '2g' || mode === 'dual' || mode === 'mlo');
	var use5g = (mode === '5g' || mode === 'dual' || mode === 'mlo');

	var sid = draft.sid;
	if (!sid) {
		sid = nextIfaceSid(uci.sections('wireless', 'wifi-iface'));
		uci.add('wireless', 'wifi-iface', sid);
		uci.set('wireless', sid, 'mode', 'ap');
	} else {
		var curMode = uci.get('wireless', sid, 'mode');
		if (!curMode || curMode === 'ap')
			uci.set('wireless', sid, 'mode', 'ap');
	}

	uci.set('wireless', sid, 'ssid', String(draft.ssid || ''));
	uci.set('wireless', sid, 'network', String(draft.network || 'lan'));

	if (mode === '2g') {
		uci.set('wireless', sid, 'device', r2g);
		uci.unset('wireless', sid, 'mlo');
	} else if (mode === '5g') {
		uci.set('wireless', sid, 'device', r5g);
		uci.unset('wireless', sid, 'mlo');
	} else if (mode === 'dual') {
		uci.set('wireless', sid, 'device', [ r2g, r5g ]);
		uci.unset('wireless', sid, 'mlo');
	} else if (mode === 'mlo') {
		uci.set('wireless', sid, 'device', [ r2g, r5g ]);
		uci.set('wireless', sid, 'mlo', '1');
	}

	var enc = String(draft.encryption || 'sae-mixed');
	uci.set('wireless', sid, 'encryption', enc);
	if (needsPassphrase(enc))
		uci.set('wireless', sid, 'key', String(draft.key || ''));
	else
		uci.unset('wireless', sid, 'key');

	if (enc === 'sae-compat' || enc === 'none')
		uci.unset('wireless', sid, 'ieee80211w');
	else if (enc === 'sae' || enc === 'owe')
		uci.set('wireless', sid, 'ieee80211w', '2');
	else
		uci.set('wireless', sid, 'ieee80211w', '1');

	if (draft.disabled)
		uci.set('wireless', sid, 'disabled', '1');
	else
		uci.set('wireless', sid, 'disabled', '0');

	if (draft.hidden)
		uci.set('wireless', sid, 'hidden', '1');
	else
		uci.unset('wireless', sid, 'hidden');

	if (draft.isolate)
		uci.set('wireless', sid, 'isolate', '1');
	else
		uci.unset('wireless', sid, 'isolate');

	if (mode === 'dual' && draft.roamAssist) {
		uci.set('wireless', sid, 'ieee80211k', '1');
		uci.set('wireless', sid, 'bss_transition', '1');
	} else {
		uci.unset('wireless', sid, 'ieee80211k');
		uci.unset('wireless', sid, 'bss_transition');
	}

	if (use2g && r2g) {
		uci.set('wireless', r2g, 'channel', String(draft.channel2g || 'auto'));
		uci.set('wireless', r2g, 'htmode', normalizeHtmodeForMode('2g', draft.htmode2g, isMlo));
		if (!draft.disabled)
			uci.set('wireless', r2g, 'disabled', '0');
	}

	if (use5g && r5g) {
		var ch5g = String(draft.channel5g || 'auto');
		uci.set('wireless', r5g, 'channel', ch5g);
		uci.set('wireless', r5g, 'htmode', normalizeHtmodeForMode('5g', draft.htmode5g, isMlo));
		if (ch5g === 'auto' && draft.acsExcludeDfs)
			uci.set('wireless', r5g, 'acs_exclude_dfs', '1');
		else
			uci.unset('wireless', r5g, 'acs_exclude_dfs');
		if (!draft.disabled)
			uci.set('wireless', r5g, 'disabled', '0');
	}

	var disablePeers = Array.isArray(draft.disablePeers) ? draft.disablePeers : [];
	for (var i = 0; i < disablePeers.length; i++) {
		var peerSid = disablePeers[i];
		if (peerSid && peerSid !== sid && uci.get('wireless', peerSid))
			uci.set('wireless', peerSid, 'disabled', '1');
	}

	return sid;
}

var RELAY_ENCRYPTIONS = [
	{ value: 'psk2',      label: 'WPA2-PSK (Most Compatible)' },
	{ value: 'sae-mixed', label: 'WPA2-PSK/WPA3-SAE Mixed' },
	{ value: 'sae',       label: 'WPA3-SAE' },
	{ value: 'owe',       label: 'OWE (Enhanced Open)' },
	{ value: 'none',      label: 'Open (No Encryption)' }
];

var BSSID_RE = /^([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$/;

function hasApOnRadio(allIfaces, radioName) {
	if (!radioName) return false;
	var arr = Array.isArray(allIfaces) ? allIfaces : [];
	for (var i = 0; i < arr.length; i++) {
		var sec = arr[i];
		if (!sec || sec['.name'] === 'wifi_relay_sta') continue;
		if (sec.mode && sec.mode !== 'ap') continue;
		if (isTrueFlag(sec.disabled)) continue;
		if (toArray(sec.device).indexOf(radioName) >= 0)
			return true;
	}
	return false;
}

function hasMloOnRadio(allIfaces, radioName) {
	if (!radioName) return false;
	var arr = Array.isArray(allIfaces) ? allIfaces : [];
	for (var i = 0; i < arr.length; i++) {
		var sec = arr[i];
		if (!sec || sec['.name'] === 'wifi_relay_sta') continue;
		if (sec.mode && sec.mode !== 'ap') continue;
		if (isTrueFlag(sec.disabled)) continue;
		if (!isTrueFlag(sec.mlo)) continue;
		if (toArray(sec.device).indexOf(radioName) >= 0)
			return true;
	}
	return false;
}

function filterScanByRadio(list, radioName) {
	var arr = Array.isArray(list) ? list : [];
	return arr.filter(function(item) {
		if (!item) return false;
		if (radioName === 'radio0') {
			if (item.band != null) return Number(item.band) === 2;
			if (item.channel != null) return Number(item.channel) > 0 && Number(item.channel) <= 14;
			return true;
		}
		if (radioName === 'radio1') {
			if (item.band != null) return Number(item.band) === 5;
			if (item.channel != null) return Number(item.channel) > 14;
			return true;
		}
		return true;
	});
}

function detectScanEncryption(encInfo) {
	if (!encInfo || !encInfo.enabled)
		return 'none';
	var auth = Array.isArray(encInfo.authentication) ? encInfo.authentication : [];
	var hasSae = auth.indexOf('sae') >= 0;
	var hasPsk = auth.indexOf('psk') >= 0;
	if (auth.indexOf('owe') >= 0 && !hasSae && !hasPsk)
		return 'owe';
	if (hasSae && hasPsk)
		return 'sae-mixed';
	if (hasSae)
		return 'sae';
	return 'psk2';
}

function validateRelayDraft(draft, allIfaces) {
	var errors = [];
	if (!draft || (draft.device !== 'radio0' && draft.device !== 'radio1'))
		errors.push('Please select a valid radio (2.4 GHz or 5 GHz).');
	if (!draft.enabled)
		return errors;

	var ssid = String(draft.ssid || '');
	var ssidBytes = utf8ByteLength(ssid);
	if (ssidBytes < 1 || ssidBytes > 32)
		errors.push('SSID must be between 1 and 32 bytes (UTF-8).');

	if (draft.bssid && !BSSID_RE.test(String(draft.bssid)))
		errors.push('BSSID must be a valid 6-byte colon-separated MAC address.');

	var enc = String(draft.encryption || 'psk2');
	var allowed = [ 'psk2', 'sae-mixed', 'sae', 'owe', 'none' ];
	if (allowed.indexOf(enc) < 0)
		errors.push('Unsupported encryption mode for WiFi relay.');

	if (needsPassphrase(enc)) {
		var key = String(draft.key || '');
		if (key.length < 8 || key.length > 63)
			errors.push('Wireless password must be between 8 and 63 characters.');
	}

	return errors;
}

function applyRelayDraft(uci, draft, allIfaces) {
	if (!uci.get('lg6151m', 'wifi_relay'))
		uci.add('lg6151m', 'wifi_relay', 'wifi_relay');

	var savedDev = uci.get('lg6151m', 'wifi_relay', 'saved_device');
	var savedCh = uci.get('lg6151m', 'wifi_relay', 'saved_channel');
	if (!draft.enabled || (savedDev && savedDev !== String(draft.device || 'radio1'))) {
		if (savedDev && savedCh && savedCh !== 'auto')
			uci.set('wireless', savedDev, 'channel', String(savedCh));
		uci.unset('lg6151m', 'wifi_relay', 'saved_channel');
		uci.unset('lg6151m', 'wifi_relay', 'saved_device');
	}

	uci.set('lg6151m', 'wifi_relay', 'enabled', draft.enabled ? '1' : '0');
	uci.set('lg6151m', 'wifi_relay', 'device', String(draft.device || 'radio1'));
	uci.set('lg6151m', 'wifi_relay', 'ssid', String(draft.ssid || ''));
	if (draft.bssid)
		uci.set('lg6151m', 'wifi_relay', 'bssid', String(draft.bssid));
	else
		uci.unset('lg6151m', 'wifi_relay', 'bssid');
	uci.set('lg6151m', 'wifi_relay', 'encryption', String(draft.encryption || 'psk2'));
	if (needsPassphrase(draft.encryption))
		uci.set('lg6151m', 'wifi_relay', 'key', String(draft.key || ''));
	else
		uci.unset('lg6151m', 'wifi_relay', 'key');
	uci.set('lg6151m', 'wifi_relay', 'watchdog', draft.watchdog === false ? '0' : '1');

	if (draft.enabled) {
		if (!uci.get('network', 'wifiwan')) {
			uci.add('network', 'interface', 'wifiwan');
			uci.set('network', 'wifiwan', 'proto', 'dhcp');
			uci.set('network', 'wifiwan', 'metric', '30');
			uci.set('network', 'wifiwan', 'defaultroute', '1');
		}
		uci.set('network', 'wifiwan', 'auto', '1');

		if (!uci.get('wireless', 'wifi_relay_sta'))
			uci.add('wireless', 'wifi-iface', 'wifi_relay_sta');
		uci.set('wireless', draft.device, 'disabled', '0');
		if (hasApOnRadio(allIfaces, draft.device)) {
			var curCh = uci.get('wireless', draft.device, 'channel');
			if (curCh && curCh !== 'auto') {
				uci.set('lg6151m', 'wifi_relay', 'saved_device', String(draft.device));
				uci.set('lg6151m', 'wifi_relay', 'saved_channel', String(curCh));
			}
			uci.set('wireless', draft.device, 'channel', 'auto');
		}
		uci.set('wireless', 'wifi_relay_sta', 'device', String(draft.device));
		uci.set('wireless', 'wifi_relay_sta', 'mode', 'sta');
		uci.set('wireless', 'wifi_relay_sta', 'network', 'wifiwan');
		uci.set('wireless', 'wifi_relay_sta', 'ssid', String(draft.ssid || ''));
		if (draft.bssid)
			uci.set('wireless', 'wifi_relay_sta', 'bssid', String(draft.bssid));
		else
			uci.unset('wireless', 'wifi_relay_sta', 'bssid');
		uci.set('wireless', 'wifi_relay_sta', 'encryption', String(draft.encryption || 'psk2'));
		if (needsPassphrase(draft.encryption))
			uci.set('wireless', 'wifi_relay_sta', 'key', String(draft.key || ''));
		else
			uci.unset('wireless', 'wifi_relay_sta', 'key');
		uci.set('wireless', 'wifi_relay_sta', 'disabled', '0');
	} else {
		if (uci.get('wireless', 'wifi_relay_sta'))
			uci.set('wireless', 'wifi_relay_sta', 'disabled', '1');
		if (uci.get('network', 'wifiwan'))
			uci.set('network', 'wifiwan', 'auto', '0');
	}
}

return baseclass.extend({
	ASSET_REV: '__LG_ASSET_REV__',
	RELAY_ENCRYPTIONS: RELAY_ENCRYPTIONS,
	toArray: toArray,
	isTrueFlag: isTrueFlag,
	utf8ByteLength: utf8ByteLength,
	widthFromHtmode: widthFromHtmode,
	protoFromHtmode: protoFromHtmode,
	defaultHtmode: defaultHtmode,
	formatHtmodeLabel: formatHtmodeLabel,
	needsPassphrase: needsPassphrase,
	isSaeEncryption: isSaeEncryption,
	findRadios: findRadios,
	detectBandMode: detectBandMode,
	parseFreqList: parseFreqList,
	buildFreqMap: buildFreqMap,
	htmodesForBand: htmodesForBand,
	normalizeHtmodeForMode: normalizeHtmodeForMode,
	isDfsWarning: isDfsWarning,
	validateChannelWidth: validateChannelWidth,
	allowedEncryptions: allowedEncryptions,
	isEncryptionAllowed: isEncryptionAllowed,
	validateDraft: validateDraft,
	findPeerRedundantIfaces: findPeerRedundantIfaces,
	nextIfaceSid: nextIfaceSid,
	applyDraft: applyDraft,
	hasApOnRadio: hasApOnRadio,
	hasMloOnRadio: hasMloOnRadio,
	filterScanByRadio: filterScanByRadio,
	detectScanEncryption: detectScanEncryption,
	validateRelayDraft: validateRelayDraft,
	applyRelayDraft: applyRelayDraft
});
