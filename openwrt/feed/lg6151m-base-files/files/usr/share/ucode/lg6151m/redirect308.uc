{%

// ADR-0064 decision 2 & 3 + ADR-0068:
// In sticky forced-HTTPS mode, port 80 does not serve the application; it emits
// HTTP 308 Permanent Redirect to HTTPS and HSTS with max-age=600.
global.handle_request = function(env) {
	let host = env.HTTP_HOST || env.SERVER_NAME || '192.168.9.1';
	host = replace(host, /:\d+$/, '');
	let uri = env.REQUEST_URI || '/';
	uhttpd.send("Status: 308 Permanent Redirect\r\n");
	uhttpd.send(sprintf("Location: https://%s%s\r\n", host, uri));
	uhttpd.send("Strict-Transport-Security: max-age=600\r\n");
	uhttpd.send("Content-Type: text/plain\r\n\r\n");
	uhttpd.send("HTTPS is required.\n");
};
