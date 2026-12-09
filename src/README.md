# V5 services

C sources for the image's own daemons and tools - 29 components plus the
two shared libraries (`common/`, `libmipc/`). No vendor source or generated
binaries. The boundary table that says what each one owns is
[docs/architecture.md](../docs/architecture.md) section 3; the build that
turns them into static aarch64 binaries is `tools/build/build_services.sh`
(supervision, state, health, GUI and friends) and `tools/build/build_net.sh`
(v5netd, v5nft, v5dhcp, v5wan, v5uplink, v5wifid), both under the host
compile gate (`make compile`).
