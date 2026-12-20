# Shared POSIX-sh helpers for FiberHome LG6151M V6 scripts.
# Sourced by lg6151m-base-files, lg6151m-slot, and luci-app-lg6151m.
# shellcheck shell=dash

lg_active_slot() {
	local cmdline="${1:-${CMDLINE:-/proc/cmdline}}"
	case " $(cat "$cmdline" 2>/dev/null) " in
		*" bootslot=a "*) echo a ;;
		*" bootslot=b "*) echo b ;;
		*) return 1 ;;
	esac
}

lg_peer_of() {
	case "${1:-}" in
		a) echo b ;;
		b) echo a ;;
		*) return 1 ;;
	esac
}

lg_manifest_get() {
	awk -F= -v k="$2" '$1 == k { val = substr($0, length($1) + 2); sub(/\r$/, "", val); print val; found = 1; exit }
		END { exit found ? 0 : 1 }' "$1"
}

lg_running_version() {
	local rel="${1:-${RELEASE:-/etc/lg6151m-release}}" v
	[ -f "$rel" ] || return 1
	v=$(awk -F'"' '/"version"/ { print $4; exit }' "$rel" 2>/dev/null)
	if [ -z "$v" ]; then
		v=$(awk -F= '$1 == "version" { print substr($0, 9); exit }' "$rel" 2>/dev/null | tr -d '"\r')
	fi
	[ -n "$v" ] || return 1
	printf '%s\n' "$v"
}

lg_ver_key() {
	[ -n "${1:-}" ] || return 1
	printf '%s' "$1" | awk -F'[.-]' '
		$1 !~ /^[0-9]+$/ || $2 !~ /^[0-9]+$/ || $3 !~ /^[0-9]+$/ { exit 1 }
		NF == 3 { printf "%04d%04d%04d%d%08d%d%08d", $1, $2, $3, 3, 0, 1, 0; exit }
		$4 != "alpha" && $4 != "beta" && $4 != "rc" { exit 1 }
		$5 !~ /^[0-9]+$/ { exit 1 }
		{ s = ($4 == "alpha") ? 0 : ($4 == "beta") ? 1 : 2 }
		NF == 5 { printf "%04d%04d%04d%d%08d%d%08d", $1, $2, $3, s, $5, 1, 0; exit }
		NF == 7 && $6 == "dev" && $7 ~ /^[0-9]+$/ {
			printf "%04d%04d%04d%d%08d%d%08d", $1, $2, $3, s, $5, 0, $7; exit }
		{ exit 1 }'
}

lg_ver_cmp() {
	local a b
	a=$(lg_ver_key "$1") || return 2
	b=$(lg_ver_key "$2") || return 2
	awk -v a="$a" -v b="$b" \
		'BEGIN { print (a "" == b "") ? 0 : ((a "") < (b "")) ? -1 : 1 }'
}

lg_json_escape() {
	printf '%s' "${1:-}" | awk '
		BEGIN {
			for (i = 0; i < 32; i++) {
				c = sprintf("%c", i)
				esc[c] = (i == 9) ? "\\t" : (i == 10 || i == 13) ? " " : sprintf("\\u%04x", i)
			}
			esc["\\"] = "\\\\"
			esc["\""] = "\\\""
			ORS = ""
		}
		{
			line = $0
			if (NR > 1) print " "
			n = length(line)
			for (j = 1; j <= n; j++) {
				ch = substr(line, j, 1)
				if (ch in esc) print esc[ch]
				else print ch
			}
		}'
}
