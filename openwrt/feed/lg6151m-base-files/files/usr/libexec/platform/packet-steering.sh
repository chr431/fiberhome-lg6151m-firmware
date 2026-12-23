#!/bin/sh
# Platform packet-steering hook invoked by /etc/init.d/packet_steering.
set -u

IRQ_BIN="${LG_IRQ_BIN:-/usr/sbin/lg6151m-irq}"
[ -x "$IRQ_BIN" ] || exit 0

if [ "${1:-1}" = "0" ]; then
	exec "$IRQ_BIN" clear
fi
exec "$IRQ_BIN" apply
