# ADR-0002: OpenWrt MT6990 base

Status: **superseded 2026-11-18 by [ADR-0024](../../adr/0024-openwrt-package-source.md)
without ever being accepted**. The full-base proposal (OpenWrt rootfs,
procd/ubus/hotplug, a v5 feed) is closed; what survived into ADR-0024 is the
part that proved itself in practice - the pinned `openwrt-mt6990` fork as a
kernel-overlay donor and package source, and the rejection of vendor
packages and LuCI.

## Context

V5 needs a bootable rootfs, procd/ubus, a package build system, and a kernel close to the MT6990 source overlay. Building a rootfs from scratch would consume the project in plumbing.

## Proposed decision

Use the OpenWrt MT6990 port as the base, pinned at `a40df9a5afb46716dea799acea69f17480df4d82`, with a V5 feed for `v5*` services. Do not use vendor packages, LuCI, or the vendor `gw/` shell stack.

## Open points

- procd capability: respawn, watchdog, ubus, hotplug. If measured insufficient, evaluate a small `v5svc` supervisor, not a shell watchdog.
- BusyBox configuration and full-applet policy.
- OpenWrt version and package feed pinning.

## Status

Draft until P1 proves boot, procd behavior, and package reproducibility.
