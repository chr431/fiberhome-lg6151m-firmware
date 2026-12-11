# ADR-0047: source-built MIPC asynchronous IND and netagent for MD1's own interfaces

Status: **accepted 2026-11-30**

> **Amended 2026-11-29, the evening after it was drafted.** The first draft
> said the missing netagent was what left IMS unregistered. That was then
> measured and does not hold: with the netagent below running, conformant
> to the vendor library and with the modem's databases mounted
> ([ADR-0048](0048-modem-configuration-databases.md)), IMS still does not
> register. The component stays - MD1 does raise its interfaces to the AP
> and does wait for the confirmations - but it is one prerequisite among
> others that are not found yet, and item 3 of the decision is deferred.
>
> **Amended again 2026-11-30, late in the evening.** The prerequisite is
> found and measured: the modem starts with its IMS configuration disabled -
> `0x0A02` reads six zero bytes - and nothing in V5 enabled it; `0x0A00`
> with `[01,00,00,00,01,01]` registers IMS within six seconds, and
> `AT+CSMS=1` then selects the SMS domain
> ([modem-ims-netagent](../investigations/modem-ims-netagent.md), the
> evening resolution). Item 3 is no longer deferred. The netagent is a
> supervised service that brings IMS up itself, and on its port it carries
> two more of MD1's services, the modem clock and the SMS store: items 4 to
> 6 below.
>
> **Amended 2026-11-30, at night, after the operator's test.** Sending and receiving
> work on the box, and the test showed what the stock sender's request does
> on this modem: `0x0605` is refused - cause `0x00210201`, "not able to
> send", within 10 ms - whatever port, service centre, first octet or length
> field it is given. The send is `AT+CMGS` in PDU mode with the PDU of one
> message (first octet `0x01`: the modem refuses a status report request, a
> validity period and a user-data header as it refuses the native request),
> and `AT+EMGS` stays behind it. The fifteen seconds the first test measured
> on a send were this repository's own: an AT answer is NUL-terminated and
> its CRs follow the result code, and the daemon's AT exchange searched for
> `\r\nOK`, so every command that answers a bare OK waited out its timeout.
> Item 6 says the send as it is now
> ([modem-ims-netagent](../investigations/modem-ims-netagent.md), the last
> section).

> V6 applicability: revised for V6 by ADR-0060 - the MIPC library and netagent carry over as a feed package, decoupled from `v5state`/`v5logd` (decision 2).

## Context

MD1 runs its own IP stacks (IMS, emergency, XCAP) on PDNs it activates
itself. For each such interface it raises an "EIF" transaction to the AP
(IND `0x4302`) and waits for the AP to confirm on `0x0313` that the Linux
side of the `ccmni` is configured; it also asks the AP to keep TCP/UDP ports
reserved (CMD `0x8303`, answered `0x8304`). On this box the internet bearer
raises the same indication, and nothing else in V5 answered any of them.

Importing vendor `mtk_netagent` or `libnetagent.so` would violate
[ADR-0012](0012-source-built-implementation-boundary.md). Forcing 4G-only
mode to do without IMS sacrifices 5G NR SA.

## Decision

1. **`src/libmipc/` carries the asynchronous plane**: IND and CMD
   subscription (`0x0307`/`0x0309`, `0x030b`/`0x030d`, each answered with a
   result the caller can read), a `poll()` dispatcher that separates `0x4xxx`
   indications and `0x8xxx` commands from synchronous replies, and one rule
   for the whole library: **a TLV's identity is its low 15 bits**. Bit 15 is
   a type flag a sender may set (`0x8100` for AT text going up) or clear
   (`0x0100` for the same field coming back); `libmipc_msg.so` keys its
   table on `tag & 0x7fff`, and MD1 sends the EIF address blocks as
   `0x0105`/`0x0107` while the vendor netagent asks for `0x8105`/`0x8107`.
   The first netagent here compared all 16 bits and never saw an address.
2. **`v5modemd netagent`** (`netagent.c`, a codec with no I/O, and
   `netagent_run.c`, the Linux side) answers for those interfaces, on the
   netagent port (`/dev/ttyCMIPC3`):
   - it subscribes to IND `0x4302` (EIF, both SIM types), `0x4006` (MD
     state) and `0x4401` (registration), and to CMD `0x8303`;
   - on IFUP (event 0) it brings the named `ccmni` up with the addresses the
     indication carries and confirms with cmd 0; on IFDOWN (event 1) it takes
     back what it added and confirms with cmd 1; event 4 is the MTU; event 5
     ("ifchange") gets no confirmation, as in the vendor library; the ccmni
     index is `transIntfId % 100`, the vendor's rule
     (`configureNetworkInterface`) and the one the modem's own `+EIF` text
     names - TLV `0x0108` changes within one transaction (`3`, then `2`,
     on transaction 402) and is logged, not used;
   - the global address SLAAC forms on the interface is reported with cmd 2
     and a 32-byte block (`u32` length, the address, the vendor's `0xffffffff`
     at +28), and every table-1000 route and source rule it adds is recorded
     so IFDOWN removes exactly that;
   - port reservations are held by bound sockets and answered `0x8304`;
   - only interfaces MD1 names are written, and only with their own
     addresses, rules and routes in table `NETAGENT_TABLE_IMS` (1000):
     `wwan0`, the main table and V5's own bearer stay v5netd's and
     `v5modem-up.sh`'s ([ADR-0007](../archive/adr/0007-network-single-writer.md),
     [ADR-0020](0020-default-path-arbitration.md)). While the dial chain's
     marker (`/run/v5/modem.keep`) is absent - `v5modem-up.sh` removes it
     when it starts and writes it back once the route is in - the netagent
     only confirms and never configures a netdev, and it never clears the
     bearer `wan.map` names, whoever raises it.
3. **The IMS bring-up is the netagent's** (`mdsvc.c`, a decision with no
   I/O that a host test walks; `netagent_run.c` serves it). At every start
   it reads the registration (`0x0A04`, every 15 s, every 5 s while
   unregistered, and kept fresh by IND `0x4A01`) and the configuration
   (`0x0A02`); a configuration other than the one that registered on this
   box is written with `0x0A00`, read back, and written again after 30 s
   while it does not hold, or after three minutes while it holds and IMS
   still does not register. Registered, it selects the SMS domain with
   `AT+CSMS=1` unless `AT+CSMS?` already reads 1, and re-reads it every 60
   seconds. A modem start that lost the configuration is repaired at the
   next configuration re-read (30 s).
4. **The modem clock is handed over on the same port**: the AP's UTC as
   `0x0041` (six `u32`: year, month, day, hour, minute, second) once when
   the netagent starts and whenever the system clock is set (a `timerfd`
   armed with `TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET`, the stock
   `scd`'s rule). A clock the AP has not set itself (before 2023-11) is not
   handed over.
5. **IND `0x4A03` with `pdn_state == 1 && apn_type == 2` is the IMS PDN
   active**, and the vendor netagent's answer to it is to take the AP-side
   ccmni down again and confirm the interface down:
   `onImsPdnIndCallback` (`libnetagent.so@0x00110b90`) enqueues command
   `0x66`, which `handleEvent` dispatches as `configureNetworkInterface`
   with its down argument, logging "It doesn't need to setup ccmni for
   ims". MD1 runs its IMS stack itself - it registered with the ccmni down
   (measured 2026-11-30) - and the AP is not to hold the interface. V5
   answers the indication the same way, after the EIF IFUP that precedes it
   configured the ccmni.
6. **The SMS store is served natively** (`sms_pdu.c`, and the SMS verbs of
   `v5modemd`), the way the stock firmware serves it: a new message is IND
   `0x4603` on the netagent's port, read with `0x0607`; `v5modemd sms list`
   reads the store the same way and leaves the AT mode alone; `sms send` is
   `AT+CMGS` in PDU mode with the PDU of one message - `AT+CMGF=0`,
   `AT+CGSMS=2`, `AT+CMGS=<length>`, the PDU and Ctrl-Z, a fifth of a
   second to a second and a half on this box - and only the modem's
   explicit refusal hands over to `AT+EMGS`: a request that got no answer
   may have gone out, and nothing is sent twice. The native `0x0605` is not
   asked (refused, see the amendment of that night); a text is one message,
   160 GSM 7-bit septets or 70 UCS2 characters, and a longer one is refused
   before anything is sent, because the modem refuses a user-data header;
   and every AT exchange in the daemon judges a final result code by one
   rule, `v5_at_final`. `sms delete` is `0x0609`, with `AT+CMGD` behind it.
   The forms proved on this box first (the text mode, `AT+EMGS`) stay as
   the fallbacks.

## Consequences

- Zero vendor userspace binaries or libraries are added. Every wire fact in
  item 2 is read from `libnetagent.so`, which carries its symbols, and each
  is named in `netagent.h`.
- The `0x0314` answer to a confirmation carries the constant `21` whatever is
  sent - a right or a bogus transaction id, any cmd, even an empty payload -
  and the vendor library never reads it. It is not a verdict.
- Unsolicited AT lines are not a netagent matter: they are IND `0x4001`
  (atcid's "listen URC"), TLV `0x0100` carrying the text. `V5M_TRACE=1`
  subscribes the netagent port to it so the modem's `+ESIMS`, `+EIF` and the
  rest are seen beside the interface events.
- A modem restart is not available on a live box: ending `v5mdboot` stops
  MD1, and the bring-up then leaves it at `md1:1`. A change that needs a
  modem start is an image-level change.
- Isolated table 1000 keeps IMS traffic out of LAN forwarding and
  `bearer.path`'s checks.
- The netagent is a supervised service (`rootfs/etc/v5/services/netagent.svc`,
  `v5modemd netagent`, row `service.netagent` of the health registry). It is
  not a boot gate: the dial chain dials and confirms nothing before it
  starts, as it did before this amendment, and the supervisor respawns it
  with a backoff when the modem is not up yet.
- `V5M_TRACE=1` still prints every frame, and is how the box showed each
  fact of items 3 to 6
  ((local workstation capture)).
