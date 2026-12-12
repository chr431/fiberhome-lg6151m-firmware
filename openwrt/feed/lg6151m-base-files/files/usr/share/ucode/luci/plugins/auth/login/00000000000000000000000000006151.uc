'use strict';

import { cursor } from 'uci';

// ADR-0064 decision 3 & 9 (amended by ADR-0068):
// - When served over plain HTTP on LAN, display the cleartext notice directly
//   on the LuCI login page (translated via LuCI's catalog _()).
// - When served over HTTPS in forced-HTTPS mode, emit HSTS with max-age=600
//   and never emit HSTS on plain HTTP responses.
return {
	priority: 10,

	check: function(http, user) {
		let is_https = (http.getenv('HTTPS') == 'on');
		let cfg = cursor();
		let force_https = cfg.get('lg6151m', 'security', 'force_https') == '1';

		if (is_https) {
			if (force_https)
				http.header('Strict-Transport-Security', 'max-age=600');
			return { required: false };
		}

		return {
			required: true,
			priority: 10,
			fields: [],
			html: '<div class="alert-message warning lg6151m-cleartext-notice"><p>' +
				'HTTP cleartext notice: the password crosses the LAN unencrypted; ' +
				'plain HTTP is the default plane, and HTTPS is the opt-in mode.' +
				'</p></div>'
		};
	},

	verify: function(http, user) {
		return { success: true };
	}
};
