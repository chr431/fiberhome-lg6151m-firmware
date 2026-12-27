'use strict';

import { access } from 'fs';
import { cursor } from 'uci';

// ADR-0064 decision 3, 4 & 9 (amended by ADR-0068):
// - If first-boot setup is still pending (/etc/lg6151m/firstboot.pending),
//   redirect any direct /cgi-bin/luci visit to /cgi-bin/lg6151m-firstboot.
// - When served over plain HTTP on LAN, display a single localized cleartext
//   warning notice (amber on GET; red error + notice on failed POST).
// - When served over HTTPS in forced-HTTPS mode, emit HSTS with max-age=600
//   and never emit HSTS on plain HTTP responses.
function is_zh(http, cfg) {
	let lang = lc(cfg.get('luci', 'main', 'lang') || 'auto');
	if (lang == 'auto' || !lang)
		return index(lc(http.getenv('HTTP_ACCEPT_LANGUAGE') || ''), 'zh') >= 0;
	return substr(lang, 0, 2) == 'zh';
}

return {
	priority: 10,

	check: function(http, user) {
		if (access('/etc/lg6151m/firstboot.pending')) {
			http.redirect('/cgi-bin/lg6151m-firstboot');
			http.write_headers();
			exit(0);
		}

		let is_https = (http.getenv('HTTPS') == 'on');
		let cfg = cursor();
		let force_https = cfg.get('lg6151m', 'security', 'force_https') == '1';

		if (is_https) {
			if (force_https)
				http.header('Strict-Transport-Security', 'max-age=600');
			return { required: false };
		}

		let is_post = (http.getenv('REQUEST_METHOD') == 'POST');
		let zh = is_zh(http, cfg);
		let notice = zh
			? 'HTTP 明文提示：当前为默认局域网 HTTP 明文连接（unencrypted），密码将以明文传输；如需加密请在后台启用 HTTPS。'
			: 'HTTP cleartext notice: the password crosses the LAN unencrypted; plain HTTP is the default plane, and HTTPS is the opt-in mode.';

		// Style the initial GET cleartext notice as an amber warning across themes
		// (Bootstrap .alert-message and ARIA [role="alert"]) while keeping failed POST errors red.
		let warn_css = is_post
			? null
			: '<style>form .alert-message,form [role="alert"]{background:rgba(245,158,11,.12)!important;color:#b45309!important;border:1px solid rgba(245,158,11,.35)!important}@media (prefers-color-scheme:dark){form .alert-message,form [role="alert"]{background:rgba(245,158,11,.14)!important;color:#fbbf24!important;border-color:rgba(245,158,11,.35)!important}}html[data-darkmode="true"] form .alert-message,html[data-darkmode="true"] form [role="alert"]{background:rgba(245,158,11,.14)!important;color:#fbbf24!important;border-color:rgba(245,158,11,.35)!important}</style>';

		return {
			required: true,
			priority: 10,
			fields: [],
			html: warn_css,
			message: is_post
				? (zh ? ('用户名或密码错误，请重试！（' + notice + '）') : ('Invalid username and/or password! (' + notice + ')'))
				: notice
		};
	},

	verify: function(http, user) {
		return { success: true };
	}
};
