# The gateway GUI: first sign-in, reset, lockout

> Owner of the *procedure*. The contract is
> [gui-plane.md](../reference/gui-plane.md), the decisions
> [ADR-0027](../archive/adr/0027-gui-password.md) (password) and
> [ADR-0026](../archive/adr/0026-gui-plane.md) (the plane). Nothing here writes a
> partition.

## 1. First sign-in

A fresh image carries one account (`admin`) and one published default password.
It is quoted from `k_image_default` in `src/v5webd/cred.c`, which is where it
lives; the page never prints it and neither does the log:

| | |
|---|---|
| account | `admin` |
| image default password | `v5gw-first` |

Open **`http://192.168.9.1/`** (or `http://[fd00:9::1]/`) from a host on
`br-lan`, sign in with that default, and the gateway immediately asks for a new
password: **it serves no device fact until you set one.** Pick 10 to 128
characters; the default and a short refusal list are rejected.

That is the default plane and it is **cleartext**
([ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)): the password crosses the LAN
unencrypted and the session cookie can be replayed from it. The operator
accepted that in exchange for a page no client's security software intercepts;
the sign-in form says so while it collects the password, and SSH (section 2) is
the encrypted way in.

> **Type the address.** A bare `192.168.9.1` now serves the page itself: since
> [ADR-0039](../archive/adr/0039-gui-cleartext-plane.md) the default plane is cleartext
> HTTP on 80, which is the port a browser picks when no scheme is typed. A
> **refused** connection means the plane is not serving at all - no credential
> record binds no port - so read `web.state` before blaming the browser.
>
> Started with `--tls on`, the box is a TLS plane on 443 with a `308` on 80
> ([ADR-0029](../archive/adr/0029-cleartext-redirect.md)) instead, and then the address
> must be typed as `https://` or reached through that redirect: HSTS never
> applies to an address literal (RFC 6797 section 8.1.1).

**Only the `--tls on` mode has a certificate at all.** There it is minted on the
box ([ADR-0028](../archive/adr/0028-gui-tls.md)), so the first visit is a browser
warning, and the fingerprint is the whole trust decision - the box prints it at
start and publishes it as a fact (`web.transport` reads `http`, `web.tls` reads
0 and `web.tls_fingerprint` reads `-` on the default plane, because nothing was
minted):

```sh
# the fact lives in the state document; v5ctl has no `state` verb (fixed
# 2026-11-19 - the old line here asked for one and printed nothing)
grep -o '"web.tls_fingerprint":"[^"]*"' /run/v5/state.json
# or the GUI's Facts page, filtered for web.tls_fingerprint
```

The browser's "view certificate" panel shows the same `SHA256:…` digest once the
colons are read as separators. Accepting once is the whole trust decision: this
is trust-on-first-use on a LAN, not a public CA.

Nothing has to be provisioned over SSH first: if `/data/v5/secrets/gui.passwd` is
absent, the daemon writes it from the default (0600, `must_change=1`) before it
binds. The sign-in is recorded in `web.must_change` (fact) while the default
still works, and in the `v5webd` log lines.

```sh
v5ctl diag | grep v5webd              # matches=1
v5health --once | grep -E 'service.v5webd|web.serving'
grep -o '"web.must_change":"[01]"' /run/v5/state.json   # 1 before the change, 0 after
```

## 2. Change the password later

The GUI has no "account" page in M1: the change form appears when the credential
still carries the default. For any other change, reset it (section 3) and set a
new one at the next sign-in. A dedicated page is the natural M2 addition; the
endpoint it would call already exists (`POST /api/v1/password`).

## 3. Forgot it, or locked out of the account

Root on the box is the break-glass, and it costs one command:

```sh
ssh -i _local/keys/v5-agent-ed25519 root@192.168.9.1
v5webd --reset-password             # rewrite /data/v5/secrets/gui.passwd from the default
```

The running daemon stats the record on every sign-in attempt, so the next attempt
picks the reset up, drops every session, and lands on the change form. No restart
is needed; `kill -HUP <pid>` forces the same reload immediately.

Lockout is separate and shorter: five failed sign-ins in a minute lock that source
address for five minutes, thirty in a minute lock every source for one. The
lockout is in-memory state, so `v5ctl restart v5webd` clears it. Watch the
attempts in `web.auth_failures` and the `v5webd` log lines: source address and
verdict, never the password.

## 4. Test it without a browser

```sh
curl -s -o /dev/null -w '%{http_code}\n' http://192.168.9.1/                 # 200
curl -s -o /dev/null -w '%{http_code}\n' http://192.168.9.1/api/v1/snapshot  # 401
read -rs -p 'password: ' PW; echo
curl -s -i -X POST -H 'Content-Type: application/json' \
     -d "{\"password\":\"$PW\"}" http://192.168.9.1/api/v1/session | head -5  # 200 + Set-Cookie
unset PW
```

`read -rs` keeps the password out of the shell history and off the screen; a
literal on the `curl` command line is visible in `ps` to every local user.

In the `--tls on` mode the same four lines over `https://` need `-k`, which is
the command-line form of the trust decision the browser asks for. To check the
certificate instead of skipping it:

```sh
scp -i _local/keys/v5-agent-ed25519 root@192.168.9.1:/data/v5/secrets/gui.crt .
curl -s --cacert gui.crt -o /dev/null -w '%{http_code}\n' https://192.168.9.1/
```

From the host, `ssh -L 8080:192.168.9.1:80 root@192.168.9.1` gives the same
surface on `http://127.0.0.1:8080/`: the browser never joins the LAN's broadcast
domain, and the hop is encrypted by the tunnel it rides.

## 5. The certificate

Minted on first start, at `/data/v5/secrets/gui.crt` (0644) and `gui.key`
(0600): a self-signed P-256 leaf with a fixed window (2020-01-01 .. 2040-01-01)
covering `192.168.9.1`, `127.0.0.1`, `localhost` and the host name. The window is
fixed on purpose: a box with no uplink has no clock, and the client judges the
dates, not the box.

```sh
# re-mint after moving the LAN address (--san is repeatable, up to 8 names).
# It mints, prints the new fingerprint and exits, like --provision.
v5webd --san 10.0.0.1 --san v5-lab.local --regen-cert
v5ctl restart v5webd      # a restart re-reads both; SIGHUP does it without one
```

A replaced certificate is picked up by SIGHUP or a restart; live sessions keep
the context they negotiated and the next connection uses the new one.

## 6. Port forwards

The Forwards page is one of the pages that writes. It edits
`/data/v5/etc/portmap.json` (`v5.portmap.v1`, root-owned 0600) and the box
judges and applies it in the same call, so a saved row is a rule in the kernel.

- A row is `proto`, `listen_port`, `to_host`, `to_port`; `to_host` must be
  an address inside the LAN subnet `net.json` declares, never the gateway
  itself, and `listen_port` may not be a port the image serves (22, 53, 67, 68,
  80, 443, 547). The page prints the validator's own refusal.
- Removing a row and saving is the way to close a port; `disable` keeps the row
  and drops the rule.
- The same file can be written over SSH and applied without the GUI:

```sh
cat > /data/v5/etc/portmap.json <<'EOF'
{"schema":"v5.portmap.v1","forwards":[
  {"proto":"tcp","listen_port":8081,"to_host":"192.168.9.50","to_port":80,"name":"nas"}]}
EOF
chmod 600 /data/v5/etc/portmap.json
v5nft check --portmap /data/v5/etc/portmap.json   # judge first: it prints the model or the reason
v5nft apply --config /etc/v5/net/nft.json          # the default --portmap picks the file up
nft list table inet v5 | grep -A2 dnat            # the node, and the counter that proves it matched
```

`S35lan`'s boot apply and `v5fw`'s reconcile merge the same file, so a row
survives a daemon restart and a firewall repair.

- **DMZ is deliberately not on the page.** It is one catch-all
  (`"dmz":{"to_host":"..."}`) and an SSH action; see
  [port-forwards.md](../archive/reference/port-forwards.md).
- Reachability from outside is the carrier's half: the uplink is a private
  address behind the venue's NAT, so a forward is proved from the LAN side.

The **QoS** page (`#/qos`) is another writer: it edits
`/data/v5/etc/qos.json` (`v5.qos.v1`), which [v5qos](../../src/v5qos/v5qos.c)
owns - it judges the document, applies one pass with `tc` and reads the kernel
back, and the page shows that answer. An aggregate limit is **one queue on the
path** (the device carrying the default route, plus `ifb0` for download), not
one per port; the table under the form is the daemon's own
`/run/v5/qos.json`. The document and the CLI are
[qos-shaping.md](../archive/reference/qos-shaping.md).

## 7. Port 80 answers one redirect, and bulk moves go over SSH

Since [ADR-0029](../archive/adr/0029-cleartext-redirect.md) port 80 carries one status
line and nothing else: a `308` to the same URL over TLS (a foreign `Host` is
421, a method other than GET/HEAD is 405, and no body is ever sent). That is what
makes a typed address work. It binds only while 443 does.

The bulk transfer channel that used to take 80 on demand is gone - `devput.py`
refuses a box whose `web.redirect` fact is 1. Push files with
[push.py](../../tools/devkit/push.py) instead:

```sh
python tools/devkit/push.py --local out/release/rootfs-....squashfs \
    --remote /data/v5/update/rootfs.sq --yes --mode 644 --skip-if-match
```

Measured on this box: 18.5 MiB in 24 s through push.py's paramiko transport,
6.2 s through the system `ssh` binary. `--skip-if-match` makes a file the box
already holds cost one hash instead of one transfer.

## 8. Turn it off

```sh
v5ctl stop v5webd
```

The box keeps every other surface: SSH, serial, `v5ctl`, the health plane. The rows
`service.v5webd` and `web.serving` go down/unknown, which is the truth - a stopped
GUI is a missing capability, not a broken box.

## 9. What replaced the token

ADR-0026's token file `/data/v5/secrets/gui.token` is gone: no flag writes it, no
request accepts it. A box upgraded across this change may still hold one; it is
inert and can be deleted (`rm /data/v5/secrets/gui.token`). The record that
matters is `/data/v5/secrets/gui.passwd`, and it holds a PBKDF2 hash, never the
password.

## 10. The GUI drill: what a release records

The gate has no browser (CI runs Python and C; the toolchain pins no DOM), so the
pages' behaviour is judged by a recorded drill, not by a test that types. On the
image under test:

1. Sign in; visit every page once. A page that throws shows as an empty card, so
   "visited" means every card rendered.
2. Open `#/health` with `?selftest=1` and keep the tab in front for 60 s; the
   console then holds seven `v5web selftest` lines. What they must show:
   `paints` stays at 1 (the route mounted once), `regionUpdates` stops growing
   once nothing changes, and `regionSkips` grows.
3. Scroll halfway down `#/health`, wait 30 s, and confirm the scroll position
   did not move; then type a filter on `#/facts`, wait 30 s, and confirm the
   text and the cursor are still there.
4. On `#/forwards`, type a row and do not save; wait 30 s, then reload: the draft
   must still be there (and `applied` must be unchanged).
5. Languages: a browser set to `zh-CN` lands in Chinese with no click;
   `?lang=en` overrides it for that load; the picker in the top bar switches,
   and the choice survives a reload. `window.__v5web.missing` must be `[]`
   after visiting every page in each language - a non-empty list is a key the
   catalog does not define, and it is showing on the screen as itself.
6. Screenshots: one per page, and two of the same page 60 s apart for the
   pixel comparison that backs step 2; plus one page in each language, and the
   sign-in screen in each language (it is what every operator sees first).

Store the transcript, the screenshots and the console lines in
`_local/evidence/<date>-gui-<topic>/`; the drill's own report is
[drill.md](drill.md).

## 11. An agent in the browser

Section 10 used to mean a person with a keyboard and a screenshot tool. The
workstation also runs **BrowserSkill** - a `bsk` CLI, a local daemon and an
Edge/Chrome extension - which the dsh `browser-skill` plugin exposes as six
`bsk_*` tools, so an agent can navigate, read, type, click and screenshot the
box's own pages and report what it saw. Configured and proved end to end on
2026-11-19 (navigate, fill, click, read back, screenshot, stop):

| Piece | Where | Why it is there |
|---|---|---|
| CLI | `%APPDATA%\npm\bsk.exe`, 0.5.0 | a directory on the user `PATH`; that is the whole discovery rule for the plugin (`bsk doctor` names what is missing, and the plugin's `bskPath` option is the other way to point at it) |
| Daemon | `bsk daemon start --foreground` | it has to outlive whatever asked for it. A dsh profile runs inside a Windows Job Object that forbids breakaway, so a daemon *it* spawns dies with the profile and every later tool call fails. The logon entry `BrowserSkill daemon.vbs` (user Startup folder) runs `~\.bsk\daemon-autostart.vbs`, which starts it outside any job |
| Extension | Edge, extension 0.5.0 | reconnects to a restarted daemon in about 40 s; `bsk browsers` lists the instance id, browser and extension version |
| Session | `bsk_session start` → `sync` → act → `stop` | the plugin's own skill carries the protocol; `sync`'s `context_id` is what the DOM actions pass as `contextId` |

Two consequences for section 10's steps: the certificate warning of section 5 is
a **manual** "continue", once per browser profile - an agent may not click
through it - and a screenshot arrives as a file, so the evidence directory gets
the file rather than a person's description.

**When the certificate warning is the blocker, use the venue.**
[tests/unit/web_fixture.py](../../tests/unit/web_fixture.py) serves the real
bundle from `rootfs/usr/share/v5web` on loopback against a stubbed API and the
daemon's own CSP, so the pages render in a browser with no box, no credential and
no certificate to accept:

```text
python tests/unit/web_fixture.py --port 8770            # signed in
python tests/unit/web_fixture.py --port 8771 --anon     # the sign-in screen
```

It proves rendering and the locale layer - every page in every language, no key
on the screen as a raw identifier, a switch that repaints the route. It does not
prove the API shapes; `tests/unit/webd_http_test.py` owns that contract, and the
stub bodies are shaped from [gui-plane.md](../reference/gui-plane.md) section 5.
A screenshot taken here is evidence about the *bundle*; a fact about the box still
comes from the box.
