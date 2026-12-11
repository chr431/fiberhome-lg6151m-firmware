# wget could not fetch one URL: the image had no `/etc/services`

## Question

On `alpha.37.dev.20`, every `wget` on the box answered `bad port 'http'` - with
a scheme, without one, with an explicit port. What stops a BusyBox that is
built `allyesconfig`, and who else does it stop?

## Method

- Read the BusyBox tree the image is built from (`_local/build/bb`, 1.36.1):
  `networking/wget.c` and `libbb/xconnect.c`.
- A/B on the box, rung 2: the image's own static busybox in a chroot under
  `/data/v5/tmp`, once with no `etc/services`, once with a one-line file.
- The full tracked file verified the same way against the real binary, with
  an empty file as the control, so every lookup is shown to be exercised.
- Every entry of the tracked file cross-checked against the IANA registry
  (the CSV downloaded to the evidence directory).

## Evidence

**The source.** `parse_url()` sets the port by *service name*:
`h->port = bb_lookup_std_port(P_HTTP, "tcp", 80)`, and the same for https,
ftp and ftps. `bb_lookup_std_port` is `bb_lookup_port` whenever
`CONFIG_FEATURE_ETC_SERVICES` is set, which `allyesconfig` sets:
[full.fragment](../../configs/busybox/full.fragment) pins the deliberate
choices and does not turn it off. `bb_lookup_port` parses a number; when the
text is not one it calls `getservbyname(port, protocol)`, and on a NULL answer
it **dies** - `bb_error_msg_and_die("bad port '%s'", port)`. It never falls
back to the default it was given. musl's `getservbyname` reads
`/etc/services`, and the image shipped none.

The call is unconditional at scheme detection, so an explicit port does not
dodge it: `wget http://host:80/` dies exactly the same.

**The set.** Every call site in the tree that names a service
(`grep bb_lookup_port\|bb_lookup_std_port\|getservby`):

| file | names | without the file |
|---|---|---|
| `networking/wget.c` | `http`, `https`, `ftp`, `ftps` | every https and http fetch dies |
| `networking/telnet.c` | `telnet` when no port is given | dies |
| `util-linux/rdate.c` | `time` | dies |
| `networking/isrv_identd.c` | `identd` - BusyBox's own name; IANA lists `ident` and `auth` on 113 | dies |
| `ftpgetput.c`, `tftp.c`, `nc.c`, `nc_bloaty.c`, `tcpudp.c` | whatever the operator typed | a service name dies |
| `netstat.c`, `pscan.c` | `getservbyport` | NULL-safe: prints the number |

**On the box (dev.20).** The chroot with no file: `wget: bad port 'http'`,
rc 1. With `http 80/tcp`: the same binary fetches the GUI page, rc 0. With
only that line, https dies with `bad port 'https'`. The full tracked file
against the real binary: http fetches, https passes the lookup, `ftpget -P
ftp`, `telnet` with no port and `rdate` reach `Connection refused` (the port
resolved; nothing listens on 127.0.0.1), `fakeidentd -f -b 127.0.0.1` binds
and runs until the timeout kills it. The empty-file control prints
`bad port '<name>'` for all seven.

Evidence: (local workstation capture).

## Conclusion

- A missing database, not a broken binary: since P1 every image has shipped a
  BusyBox that asks for one and no file to answer. [rootfs/etc/services](../../rootfs/etc/services)
  is that file; the numbers are IANA's, checked line by line against the
  registry (63 entries, 0 problems), and the selection is this image's.
- A new file reaches the layered image only by being named in
  `rootfs_release.overlay_files`, as `etc/passwd` and `rcS` are; the P1
  from-scratch path copies the whole tree. [test_etc_services.py](../../tests/unit/test_etc_services.py)
  parses the file the way libc does, checks the seven names BusyBox looks
  up, and runs `overlay_files` into a venue to see the file installed 0644.
- Why not netbase's file: that package is GPL-2 and declares no exception
  for its data, and this tree is MIT. The IANA registry is the fact; the
  two aliases are this image's convenience (`identd` for BusyBox, `rdp` for
  `ms-wbt-server`).

## Open items

1. **https is still dead in this BusyBox, for a second reason.** The fragment
   also sets `CONFIG_FEATURE_WGET_OPENSSL=y`, so for an https URL wget spawns
   `openssl s_client` as its TLS helper - and the image has no `openssl`
   binary ([openssl_build.sh](../../tools/build/openssl_build.sh) builds the
   libraries with `no-apps`, on purpose). The helper child fails its exec and
   exits; the parent is meant to fall back to the internal TLS code
   (`if (fd < 0) { /* no openssl? try internal */ }`), but it does not: a
   qemu `-strace` run of the image's busybox shows the child `exit_group(1)`
   without an `execve`, the parent write its request into the dead socketpair
   and read `ECONNRESET` - `wget: error getting response: Connection reset by
   peer` for every https URL, including a port nothing listens on. The
   fallback's note (`TLS certificate validation not implemented`) never
   prints. So with the services file http works and https does not.
   Three ways out, and a decision rather than a patch: build the CLI from the
   pinned OpenSSL with `--openssldir=/etc/ssl` (the CA bundle is already
   there; 7,471,304 bytes stripped, measured 2026-11-24; the validating path
   the fragment asks for); drop `CONFIG_FEATURE_WGET_OPENSSL` (no binary,
   but the internal TLS validates no certificate - a security decision, so
   an ADR); or drop HTTPS too and have wget refuse https explicitly.
   **Decided 2026-11-23, shipped 2026-11-24.** [ADR-0040](../archive/adr/0040-wget-https.md)
   records it - the app from the pinned build (7,471,304 B), the shipped
   bundle as the default store, and BusyBox's own
   `-verify_return_error`/`-verify_hostname` as the enforcement. On
   `alpha.38.dev.1`, `wget https://www.baidu.com/` fetches, and a local
   self-signed server fails the fetch (the helper exits 1 with
   `verify error:num=18`).
2. `telnet`, `rdate` and `ftpget` resolve their names now; none was run
   against a live server on the box (nothing listens), only to the refused
   connection.
3. **Some OpenSSL subcommands have no config to read.** `openssl req` and
   `openssl ca` fail with `Can't open "/etc/ssl/openssl.cnf"` - the app loads
   the default config, and the image ships none; `s_client`, the wget
   helper, does not need it, which is why the fetch is unaffected. Working
   around it with `OPENSSL_CONF=/dev/null` is not a device feature: the next
   image should ship the upstream `apps/openssl.cnf` at
   `/etc/ssl/openssl.cnf` (one tracked file plus an overlay rule).
