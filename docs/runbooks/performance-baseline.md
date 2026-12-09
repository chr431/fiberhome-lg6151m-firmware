# V4 Performance Baseline (P0.1b, night window only)

> Do not run this during the P0 read-only session. Cold boots are cut by the serial power socket (power-cycle); load tests can affect availability.

## 1. Purpose

Capture a V4 baseline so V5 can be compared with a fixed method: boot time, NAT throughput, WiFi 2.4/5 GHz throughput, 20-client behavior, idle load, and thermal.

## 2. Preconditions

- Night window; operator present; device lock.
- Raw serial log; SSH available; PC on wired LAN.
- `iperf3` on PC and device, or an approved equivalent.
- WiFi client(s) available for 2.4/5 GHz; 20-client test uses real or virtual clients, documented.
- No background firmware updates or proxy/VPN interference on the PC.

## 3. Boot time (10 cold starts)

1. Power off; start serial timestamp capture; power on.
2. Record t0 at power-on and t1 at the first SSH banner (or the defined boot-complete marker).
3. Repeat 10 times; report median, p90, min, max, and failures.
4. Separate BIOS/LK time from kernel/rootfs time where the serial log allows.

Evidence: `boot_times.tsv` with run, t0, t1, seconds, boot_id, notes.

## 4. NAT throughput

```sh
# PC -> device WAN-side test target, or device LAN -> PC, with a fixed direction
iperf3 -c <peer> -t 30 -P 4
```

Run 3 times per direction; report median. Record CPU idle, softirq, and thermal at start/end. Do not compare results from different paths.

## 5. WiFi throughput

- 2.4 GHz and 5 GHz, one client at a time, same location and channel.
- 3 runs each, 30 s, report median and PHY rate.
- Record band, channel, width, MCS/PHY, RSSI, and client model.
- 160 MHz is measured only if the client supports it; record capability, do not assume.

## 6. 20-client test

- 20 clients associated (real or documented virtual clients), 30 minutes.
- Record association failures, disconnects, DHCP failures, latency samples, and device CPU/thermal.
- Do not run at the same time as the NAT throughput test.

## 7. Idle and thermal

- 30 minutes idle after boot; sample loadavg, `procs_blocked`, thermal zones, fan state, and `/data`/`/tmp` usage every 60 s.
- Record the ambient temperature if available.

## 8. Evidence layout

```text
_local/evidence/p0-perf-YYYYMMDD/
  manifest.sha256
  boot_times.tsv
  nat_iperf3.tsv
  wifi_iperf3.tsv
  clients20.tsv
  idle_thermal.tsv
  serial.raw
  notes.md
```

## 9. Acceptance use

The baseline is a comparison point, not a V5 pass. V5 M1/M3/M4 use the fixed methods and the 80% throughput floor where applicable.

## 10. Current status

Not executed. Deferred to the night window with P0.2.
