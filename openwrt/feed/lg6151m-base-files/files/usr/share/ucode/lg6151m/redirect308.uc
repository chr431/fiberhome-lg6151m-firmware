{%

// ADR-0064 decision 2 & 3 + ADR-0068:
// In sticky forced-HTTPS mode, port 80 does not serve the application; it emits
// HTTP 308 Permanent Redirect to the configured HTTPS host (never trusts raw
// HTTP_HOST and never emits HSTS over cleartext HTTP per RFC 6797 section 7.2).
import { readfile } from 'fs';

function configured_host() {
	let raw = readfile('/etc/lg6151m/https.conf');
	if (type(raw) != 'string')
		return '192.168.9.1';
	for (let line in split(raw, '\n')) {
		let m = match(trim(line), /^host=([A-Za-z0-9]([A-Za-z0-9.-]*[A-Za-z0-9])?|[0-9a-fA-F:]+|\[[0-9a-fA-F:]+\])$/);
		if (m) {
			let h = m[1];
			if (index(h, ':') >= 0 && substr(h, 0, 1) != '[')
				return '[' + h + ']';
			return h;
		}
	}
	return '192.168.9.1';
}

global.handle_request = function(env) {
	let host = configured_host();
	let uri = replace(env.REQUEST_URI || '/', /[\r\n]/g, '');
	if (substr(uri, 0, 1) != '/')
		uri = '/';
	uhttpd.send("Status: 308 Permanent Redirect\r\n");
	uhttpd.send(sprintf("Location: https://%s%s\r\n", host, uri));
	uhttpd.send("Content-Type: text/plain\r\n\r\n");
	uhttpd.send("HTTPS is required.\n");
};
