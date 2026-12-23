#!/bin/sh
# netifd protocol handler for MT6990 5G bearer (wwan0).
# Adds only the DNS resolver handed down by the modem (ADR-0064 decision 7).

[ -n "$INCLUDE_ONLY" ] || {
	. /lib/functions.sh
	. ../netifd-proto.sh
	init_proto "$@"
}

proto_lg6151m_5g_init_config() {
	no_device=1
	available=1
	proto_config_add_string "apn"
	proto_config_add_int "metric"
	proto_config_add_int "ip_type"
	proto_config_add_boolean "defaultroute"
}

proto_lg6151m_5g_setup() {
	local config="$1"
	local apn metric defaultroute
	local modem_up="${LG_MODEM_UP:-/usr/sbin/lg6151m-modem-up}"
	local modem_log="${LG_MODEM_LOG:-/data/v6/logs/modem-up.log}"
	local init_log="${LG_MODEM_INIT_LOG:-/data/v6/logs/modem-init.log}"
	local run_dir="${LG_RUN_DIR:-/run/lg6151m}"
	local retries="${LG_DIAL_RETRIES:-6}"
	local sleep_s="${LG_DIAL_RETRY_SLEEP:-3}"

	json_get_vars apn metric ip_type defaultroute
	[ -n "$metric" ] || metric=20
	[ -n "$defaultroute" ] || defaultroute=1

	mkdir -p "$run_dir" "${modem_log%/*}"

	local ok=0 i=1
	while [ "$i" -le "$retries" ]; do
		if LG_NETIFD_MANAGED=1 LG_RUN_DIR="$run_dir" LG_MODEM_LOG="$modem_log" LG_APN="${apn:-}" LG_IP_TYPE="${ip_type:-}" "$modem_up" >>"$init_log" 2>&1; then
			ok=1
			break
		fi
		[ "$i" -lt "$retries" ] && sleep "$sleep_s"
		i=$((i + 1))
	done

	if [ "$ok" -ne 1 ]; then
		proto_notify_error "$config" "DIAL_FAILED"
		return 1
	fi

	local cidr ip mask gw dns dns2 v6_addr v6_dns1 v6_dns2
	local state_file="$run_dir/bearer.state"
	if [ -f "$state_file" ]; then
		ip=$(sed -n 's/^ADDR=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		mask=$(sed -n 's/^PREFIX=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		gw=$(sed -n 's/^GW=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		dns=$(sed -n 's/^DNS1=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		dns2=$(sed -n 's/^DNS2=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		v6_addr=$(sed -n 's/^V6_ADDR=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		v6_dns1=$(sed -n 's/^V6_DNS1=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
		v6_dns2=$(sed -n 's/^V6_DNS2=//p' "$state_file" 2>/dev/null | head -n 1 | tr -d '\r')
	fi
	if [ -z "$ip" ] || [ -z "$mask" ]; then
		cidr=$(ip -4 -o addr show dev wwan0 2>/dev/null | awk '{print $4}' | head -n 1)
		ip="${cidr%/*}"
		mask="${cidr#*/}"
		[ -z "$gw" ] && gw=$(sed -n 's/.* gw=\([0-9.]*\).*/\1/p' "$modem_log" 2>/dev/null | tail -n 1)
		[ -z "$dns" ] && dns=$(sed -n 's/.* dns=\([0-9.]*\).*/\1/p' "$modem_log" 2>/dev/null | tail -n 1)
	fi

	if [ -z "$ip" ] || [ -z "$mask" ] || [ "$ip" = "${cidr:-}" ]; then
		proto_notify_error "$config" "NO_IP"
		return 1
	fi

	proto_init_update "wwan0" 1
	proto_add_ipv4_address "$ip" "$mask"
	if [ "$defaultroute" != "0" ]; then
		proto_add_ipv4_route "0.0.0.0" 0 "" "$ip" "$metric"
	fi
	[ -n "$dns" ] && proto_add_dns_server "$dns"
	[ -n "$dns2" ] && proto_add_dns_server "$dns2"
	if [ -n "${v6_addr:-}" ]; then
		proto_add_ipv6_address "$v6_addr" 64
		if [ "$defaultroute" != "0" ]; then
			proto_add_ipv6_route "::" 0 "" "$metric"
		fi
		[ -n "${v6_dns1:-}" ] && proto_add_dns_server "$v6_dns1"
		[ -n "${v6_dns2:-}" ] && proto_add_dns_server "$v6_dns2"
	fi
	proto_send_update "$config"
}

proto_lg6151m_5g_teardown() {
	local config="$1"
	proto_init_update "wwan0" 0
	proto_send_update "$config"
}

[ -n "$INCLUDE_ONLY" ] || add_protocol lg6151m_5g
