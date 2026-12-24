# Management protocol and bulk transfers

Use the current admin client for source uploads. After login it checks
`bulk api` and falls back to numbered chunks on older firmware. The native
`mast-beta-v1` packet envelope stays the same. Clients for the new firmware
must distinguish buffered and saved progress and read the activation state.
See [bulk transfers](#bulk-transfers) for the block format and retries.

Management has its own identity, independent of the repeater, room,
companion and bot roles. Set `ONCHIP_MAST_PASSWORD` explicitly in beta
build profiles. Role passwords do not grant management access.

Use `source api` to check for the `named-commands-v1` Lua handler API.
See [BOT_RUNTIME.md](../runtime/BOT_RUNTIME.md#restricted-handler-api) for named exports,
argument schemas, reserved diagnostics and migration.

## Public users versus owners

MeshCore 1.17+ interoperability means ordinary **other users**, not just our
owners running a stock radio. Enabled repeater, room, companion and command-bot
identities must remain ordinary MeshCore participants: native signed adverts,
contacts, routing and role-appropriate message/login behavior. Public users
need no firmware/client modification, package installation, mast-admin login,
CLI correlation tag or knowledge of the source-transfer extension. A room's
normal access policy is separate from mast ownership.

Management uses encrypted MeshCore `TXT_MSG` packets for commands and
receipts and encrypted `REQ` packets for packed upload data. Repeaters
forward these packets using ordinary flood or direct routes. Only the
management endpoint authenticates, reassembles and activates uploads.

Acceptance separates these concerns: an unrelated disposable stock identity
exercises public bot messaging without any admin login; an owner identity
exercises the private installer. Native routed-packet tests are not a
substitute for a physical unmodified-repeater test. Current physical evidence
and remaining role/route coverage are recorded in [MAST_ADMIN.md](MAST_ADMIN.md).

## Transport and authentication

Use MeshCore `a2921870ce519bc05db29e1a8aa6d717ba19624c` framing/crypto.
Reference implementation: [admin.py](../../tools/admin.py). Reuse native helpers,
not a parallel encryption/framing implementation.

| Surface | Contract |
| --- | --- |
| RF login | Native `ANON_REQ`, addressed to the full management key; plaintext `timestamp:u32le + password`, optional NUL, native zero padding. The stock exactly-12-byte non-NUL password is supported. Empty password requires an exact trusted full companion public key; otherwise explicitly configured `ONCHIP_MAST_PASSWORD`, 1..15 bytes |
| RF login response | Native 13-byte response: timestamp[4], zero[2], admin=1, permission=3, random[4], revision=2. Flood login may return it inside native `PATH`/path-return framing; preserve encoded path/hash widths |
| RF command | Encrypted native `TXT_MSG`: `timestamp:u32le + flags:u8 + ASCII text`; use CLI flags `4`. Reply also uses CLI flags `4`; its timestamp is not a request-ID echo |
| RF binary reads | Native `REQ`: timestamp:u32le, type:u8, native padding; type 1=status, 3=telemetry, 7=owner information. Type 7 returns the echoed timestamp followed by `firmware_version\nmanagement_name\nowner_text`, without a required NUL. Long owner text is shortened to fit cipher padding and the return path; `get owner.info` reads all 119 bytes. Other role-specific requests remain unsupported |
| Public owner lookup | Native direct `ANON_REQ`: timestamp:u32le, type=2, encoded return path and native padding. Reply is timestamp echo:u32le, server clock:u32le, `management_name\nowner_text`; returned directly along the supplied path. No login or replay slot is required. Four valid queries per three-minute window; owner text is public |
| RF correlation | Send `hhhhhhhhhhhhhhhh|COMMAND` with a unique 16-lowercase-hex tag. Reply echoes that prefix; strip it before parsing. Existing two-hex tags and untagged CLI also work |
| RF limits/session | Text maximum 162 bytes **including tag**: 145 command bytes with the recommended tag. Aspen stores durable timestamp limits for ten ordinary principals and the compiled owner. Persist strictly increasing u32 timestamps across distinct requests and restarts; exact authenticated retries reuse their cached result. Sessions expire after 15 minutes idle and are lost on reboot. Successful login is limited to once/second per principal; invalid credentials do not consume that gate |
| Web login | `POST /admin/login`, raw password body, no newline or JSON. Success: HTTP 200, body is 32 lowercase hex characters. A wrong password is answered with 403 after a fixed 300 ms wait; there is no lockout |
| Web command | `POST /admin/command`, header `X-Mast-Session: TOKEN`, raw printable ASCII command body, 1..162 bytes except for [bulk transfers](#bulk-transfers). Success transport response: HTTP 200, raw command-result text, maximum 162 bytes; no RF tag |
| Web logout | `POST /admin/logout` with the same header; empty body allowed. Success body `Logged out` |
| Web session/errors | Two explicitly occupied sessions, fixed ten-minute elapsed lifetime, reboot invalidates them. Host must be the configured hostname, its `.local` name, the current WiFi IP or `ONCHIP_MAST_WEB_HOST`, on the configured HTTP port. Origin, if supplied, must equal `http://Host` or `https://Host`. HTTP 400=bad body, 403=auth/origin/host, 429=capacity/rate/busy, 503=administration unavailable, 504=outcome unknown. Command-level errors can still arrive with HTTP 200 |

Use an independent radio for RF: either a stock USB/BLE companion or a KISS
gateway, never the mast's own same-device endpoint as an OTA substitute.
RF command/result text is native encrypted text, **not JSON**. Public web is
HTTP only: trusted LAN or appropriately configured TLS tunnel; a CLI should
omit `Origin`. Never send a mast session token to an unrelated host service.

Flood replies use pinned `chooseReplyRoute`/`chooseReplyScope`; authenticated
native PATH returns establish reciprocal direct routes. Transport-flood hints
are accepted without replacing payload authentication. Set
`ONCHIP_SERVICE_REGION` to the public hashtag region needed by restrictive
repeaters. The native region helper derives its key and recomputes transport
codes for each reply; incoming codes cannot be copied to another payload.
One configured public region is supported. An unknown/private region key
cannot be recovered from its short transport code.

Existing `meshcli` supports `add_contact KEY 2 NAME`, `reset_path NAME`,
`login NAME PASSWORD`, `cmd NAME COMMAND`, `wmt8` and bounded script files.
It sends the same command strings through the stock companion; no different
upload envelope is needed. Stock 1.19.0 generates CLI timestamps from its
own unique RTC sequence, so keep that RTC synchronized and let it construct
RF packets. Persisting host-side timestamp counters is necessary for clients
that construct native RF packets themselves, such as the KISS reference.
For the companion-radio administration workflow, see
[MAST_ADMIN.md](MAST_ADMIN.md#native-rf-and-web-access).
The bounded stock CLI test uses the already supported two-hex tag; this is
not a new RF envelope or a relaxation of hash/activation checks.

## Common commands and results

Commands are case-sensitive; integer fields below are unsigned decimal.
Successful command results and errors are plain text, without JSON wrapping.

| Command | Stable result/meaning |
| --- | --- |
| `status` | `roles applied=A saved=S generation=G bot-saved=B PHY=HZ,BW,SF,CR,DBM effective-gen=E temp=T` |
| `ver`, `board` | Firmware profile/version and platform description; protocol revisions are unchanged |
| `help TOPIC`, `wifi help` | Short syntax; an incomplete namespace returns `Error: usage: ...` |
| `get name`, `set name TEXT` | Read/change the saved Management name, not another role or identity |
| `get owner.info`, `set owner.info TEXT` | Management-local persisted text, 0..119 printable ASCII bytes; `|` separates lines |
| `get radio`, `get freq`, `get tx` | Effective shared PHY readback; persistent and temporary setters keep the existing explicit mast syntax |
| `get cad`, `set cad on\|off` | Effective shared hardware CAD; response-gated, saved for all modem users |
| `get int.thresh`, `set int.thresh N` | Saved shared interference threshold, `0..255`; `0` disables detection |
| `get agc.reset.interval`, `set agc.reset.interval N` | Saved shared AGC interval, `0..1020` seconds, rounded down to four-second units; `0` disables resets |
| `get rxboost`, `set rxboost on\|off` | Effective/saved boosted receiver gain; explicit error if the driver does not expose it |
| `get af`, `set af F` | Saved aggregate airtime factor, finite `0..9`; native role `af` remains a separate source budget |
| `bot status` | `bot applied=A saved=S ready=R state=TEXT` |
| `bot key` | `KEY ` followed by 64 lowercase hex characters, or an error if disabled |
| `roles MASK` | Save mask 0..15: repeater=1, room=2, companion=4, observer=8 |
| `roles`, `roles list [1\|2]` | Read-only named applied/saved bits on page 1; Management availability, separate applied/saved bot and KISS service on page 2. `roles N` remains a mask write |
| `bot on`, `bot off` | Save independent next-boot bot selection |
| `apply`, `reboot` | Accept a deferred device reboot; saving native state must succeed before restart |
| `reboot force` | Direct authenticated Management only; skip saving and restart the device after reply transmission plus 1.5 seconds. Unsaved data may be lost; a verified application awaiting reboot is selected, otherwise the running application boots again |
| `wifi ssid TEXT`, `wifi password TEXT` | Encrypted RF only; literal printable SSID 1..32 bytes or password 8..63 bytes/64 ASCII hex digits; `wifi password -` explicitly selects an open network |
| `wifi ssid hex HEX`, `wifi password hex HEX` | Explicit byte setters; no text/hex autodetection; pre-0.1.9 short-form hex clients must add `hex` |
| `get wifi.enabled/ssid/pwd/ip/status` | Separate field commands, native `> VALUE` replies; nonprintable/non-ASCII SSIDs use `> hex HEX`. Enabled is saved 0/1, status is Arduino WiFi status, IP is current station IPv4. Exact password readback requires encrypted RF |
| `set wifi.ssid TEXT`, `set wifi.pwd TEXT` | Encrypted RF only; literal printable text including spaces; an empty password explicitly selects an open network. Save first, then `wifi apply` |
| `set wifi.enabled 0/1` | Encrypted RF only; `off/on` aliases accepted. Save and defer station stop/start until after the response. Default enabled; disabling retains credentials and RF roles |
| `wifi apply`, `wifi forget` | Deferred reconnect using saved fields, or remove mast override for next boot |
| `wifi status` | On ESP32: `wifi saved=S ssid-bytes=N connected=C enabled=E attempts=A retry-ms=R hostname=NAME`; never credentials |
| `radio HZ BW SF CR DBM` | Deferred persistent PHY change |
| `tempradio SECONDS HZ BW SF CR DBM` | Deferred temporary PHY, 1..3600 seconds, then automatic restore |
| `trust KEY`, `trust none` | Replace/remove the legacy singleton full-key authority; compiled trust and all ACLs remain unchanged |
| `setperm KEY64 PERMISSIONS` | Management-local checked ACL, five entries; full key and decimal byte 0..255. Native role mask 3: guest role 0 removes, only administrator role 3 grants passwordless Management/bot administration. Existing sessions expire normally; replay timestamps remain |
| `get acl [KEY64\|1..5]` | Inspect capacity or one entry: full key, permission byte, effective administrator authority and legacy/compiled recovery flags. Repeater/room ACLs remain separate |
| `auth status [KEY64]`, `auth peer 1..10` | Inspect durable full-key replay occupancy/timestamps; six ordinary RF sessions plus the reserved compiled owner. The four original replay slots remain unchanged |
| `auth forget KEY` | Authenticated removal of a noncompiled principal's replay record and current session, freeing a slot. Not password revocation; anyone retaining valid credentials can log in again |
| `role password repeater\|room HEX` | Save/apply the active native role's administrator password; authenticated encrypted Management RF only |
| `job` | Latest deferred-control outcome, human-readable; **no host-visible job ID** |
| `help [TOPIC] [PAGE]`, `source help` | One requested help page; bare `help` lists index 1/3, `help 2` / `help 3` list the remaining topics. WiFi has four pages, source three, bot/get two; other topics have one |

Management's ACL uses MeshCore's native administrator role check. Read-only,
read-write and unrelated upper permission bits do not grant owner authority.
ACL commits require matching readback before live grants; an uncertain/corrupt
ACL disables ACL-derived authority, retaining valid singleton/compiled
recovery. A singleton-trusted key must first be cleared with `trust none`
before `setperm` can downgrade/remove it; compiled recovery cannot be revoked.
See [Management ACL](MAST_ADMIN.md#management-acl) for setup and recovery.

Help content is at most 145 bytes, leaving 17 bytes for the default 16-hex tag
and `|`; complete tagged replies are at most 162 bytes, with 163 bytes of storage
including NUL. No extra help pages are sent without a request.
The combined maximum WiFi hex fields do not fit this text limit. Use separate
setters. `wifi password hex HEX` with a 64-byte ASCII-hex PSK is 146 content
bytes and cannot carry the default tag; use literal `wifi password TEXT` or
`set wifi.pwd TEXT` instead. See [WiFi and role readback](MAST_ADMIN.md#common-control-commands).

`G` is durable role-journal u64; parse without floating-point loss. `E` is
boot-local effective-PHY u32, advancing on change and return, restarting on
boot. Booleans are 0/1. PHY bounds and bandwidth enumeration are in
[MAST_ADMIN.md](MAST_ADMIN.md#common-control-commands).

`Error:` denotes command failure; do not bind to the following prose.
`Saved ...` confirms the named durable save, not its later application.
`Accepted ...` confirms admission only. Retune/reboot/reconnect waits for
old-PHY reply TX completion or web-response send. Reboot and Wi-Fi changes
allow another 500 ms for the response to leave TCP. Radio changes apply when
the shared radio is idle.
`reboot force` instead uses an independent timer and a 1.5-second guard; its
unacknowledged reservation expires after 30 seconds. An active application
transfer/activation refuses it; a verified update waiting to boot permits it.
Inspect `job` and read back state; failure/timeout may leave saved and applied
state different. Serialize control workflows: there is one pending effect.
KISS `CONFIG GET` wire format is unchanged and reports effective PHY/generation.
CAD, threshold, aggregate `af` and shared control changes use the same response
fence and advance the effective generation, retiring old-generation jobs.
AGC/RX boost use a separate versioned control record, not an extension to the
18-byte KISS profile. Legacy installs retain a 30-second AGC interval and their
hardware's initial RX gain until an owner saves controls. Control commit or
hardware-application failures may leave saved and applied state different;
the radio stops admission until a successful restart restores valid controls.
`tempradio` requires a durable profile and returns to that complete profile,
not a preceding transient configuration; restoration does not write NVS.
Failed/cancelled acceptance transmission replaces the cached `Accepted`
result with `Error:`. Corrupt replay storage disables native/web administration
without halting signed role management, ordinary KISS or other native roles.

`role password ROLE HEX` requires the full sender of an active authenticated
Management RF session, not just a caller-supplied encrypted-transport flag.
Web, Lua/program administration and host owner sockets cannot perform this
write. `ROLE` is `repeater` or `room`; `HEX` decodes to 1..15 bytes in
`0x20..0x7e`, with no NUL or truncation. Invalid role/encoding/length changes
nothing. The operator client requires `role-password ROLE --new-password-file
PATH`, separate from the Management authentication `--password-file`.

Success is `Saved and applied ROLE administrator password; ACL/sessions
unchanged`, after native preference save and password readback. The new role
password is live immediately and survives a restart; existing ACL admissions
remain valid. Management/guest credentials, role identities, other preferences
and other roles are unchanged. An inactive/busy role reports no change.
Preference IO/readback failure restores the previous live administrator
password but reports saved state unknown; a partial file or a complete new
save is possible. A lost reply likewise does not establish failure. Verify
native role login/settings before retry or restart; never echo the password
or its hexadecimal command in outcomes.

## Source envelope, progress and receipts

Source is 1..L uncompressed bytes, source-only Lua 5.5.1: no NUL, binary
bytecode or compression. `source api` reports L as `source-bytes=L`: 32768 on
ESP32 and the Linux host, 4096 on compact Pine and on firmware that omits the
field. The last chunk and read index is `ceil(L/48)-1` (682 or 85). The same
source commands run over authenticated RF and web. ID is 16 lowercase hex
characters; using SHA-256's first 16 characters is recommended, not required.
HASH is full 64-lowercase-hex SHA-256 of the exact source bytes.

The raw-KISS reference completes the native reciprocal PATH exchange after
flood login. It can retransmit a command twice within its bounded deadline,
changing only native attempt bits while retaining timestamp, text and
correlation tag. This avoids relay packet dedup without repeating an admitted
backend action. On a fixed route, the client can retry a lost management login once
with a fresh timestamp. Stock companions already own their native route handling.

| Command | Stable result/meaning |
| --- | --- |
| `source begin ID SIZE HASH` | `ACK ID next=N`; resume only an identical ID/size/hash manifest; another upload requires explicit cancel |
| `source chunk ID INDEX HEX` | `ACK ID next=N [buffered]`; zero-based sequential index, exactly 48 decoded bytes except the final remainder; at most `ceil(L/48)` chunks |
| `source commit ID` | `Accepted verification; source status reports durable activation outcome` |
| `source status` | `gen=G active=A prev=P size=S upload=ID_OR_none next=N/T state=STATE; OUTCOME` |
| `source hash` | `SHA256 HASH gen=G` for the durable selected source; not proof of live activation |
| `source read INDEX` | `DATA HEX`, up to 48 source bytes, or `EOF`; legal indexes 0..`ceil(L/48)-1` |
| `source help TEXT`, `source help -` | Save/change or clear help, at most 96 printable ASCII bytes |
| `source helptext` | Raw help text, or `(no source help)`; not structured status |
| `source rollback`, `source remove` | Asynchronously validate/select previous source+help or bundled handlers; inspect status |
| `source cancel` | Cancel the upload, preserving active source |
| `source retry` | Retry loading the durable selection without changing its generation/hash; also retries exhausted bundled VM initialization |

A reply ending in `buffered` counts cells in RAM. A plain `ACK` reports the
next cell after the last verified write and journal commit. Both `begin` and
`status` report only that saved position. Repeat the same manifest after a
timeout or restart and send from that position. The receiver accepts identical
duplicates and rejects gaps or conflicting bytes. A partial block expires after
120 idle seconds. Upgrading from the separate upload-file format keeps both
program selections and starts any unfinished upload over.

Source `G` is independent durable u32, advancing on activation/help changes.
Slots 0/1/2 are private durable slots; 3 means bundled. Do not expose paths
or assume a particular slot for the next install. Explicit corrupt-journal
recovery through `remove` resets its unusable generation to 1.

Poll `source status` after commit, rollback or removal. While `state=pending`,
keep polling even if the detail reports a live-load error. Aspen retries after
one, two and three seconds. `active` means the program is running. `saved`
means the disabled bot will load it on its next enabled boot. Confirm the
selected hash and generation. On `failed`, read the error and `source hash`
before choosing `source retry`, rollback or removal. A failed live load can
leave the prior program running with a different selection saved for restart.

For download, read declared `size` and exactly `ceil(size/48)` chunks; verify
length, full hash and unchanged generation/hash before and after reading.
Do not request an index past `ceil(L/48)-1` to find EOF at the maximum size.
Help is raw content and can itself start with `Error:`; do not treat it as a
machine-readable deployment result.

## Bulk transfers

After login, encrypted Management RF answers `bulk api` with
`Bulk v2 cells=64 bytes=3072 timeout=120 pack=3 lz4=1 reserve=512`.
Earlier v2 radios accept raw packed cells. Use only advertised options.
The same query returns `Bulk v1 cells=64 bytes=3072 timeout=120`
on the web. Older RF endpoints advertising v1 take `part HASH16 I HEX`
as untagged encrypted CLI text, one cell at a time. Without a supported
bulk capability, use numbered `chunk` commands.

Run the destination's normal `begin` before sending blocks. Each block starts
on a 48-byte cell boundary. `BASE` is the zero-based cell index in the upload,
`SIZE` is 1 through 3072 decoded bytes and `HASH` is the lowercase SHA-256
of this block. `ID` is the original upload ID. Use `lua`, `wasm`, `packet0`,
`packet1`, `data` or, over encrypted Management RF only, `room` as `KIND`.

* With `reserve=512`, a radio client can send the tagged command
  `bulk reserve` at timestamp T. Before transmission, persist T + 512
  as the clock value for the next connection. Aspen saves the same upper
  bound before replying `Reserved 512`. Only the current login can use
  T + 1 through T + 512. Commands consume increasing timestamps in RAM.
  Parts may arrive out of order above the last consumed timestamp.
  After a lost reply, disconnect or restart, log in above the saved bound.
  Outside a reservation, Aspen persists each command timestamp.
* On the web, POST `bulk KIND ID BASE SIZE HASH HEX` to `/admin/command`
  with the session header. Only this command accepts the larger body, up to
  6271 ASCII bytes. Send a full 3072 bytes except at the end of the file.
* On RF v2, send native encrypted `REQ` packets with plaintext
  `timestamp:u32le | 0xb1 | SHA256[0:8] | I:u8 | N:u8 | data[N]` and
  native zero padding. Use a fresh timestamp per packet. The digest prefix
  is eight raw bytes of the window hash. `I` is the first cell relative to
  this window (0 through 63). `N` is 1 through 144 bytes covering up to
  three consecutive cells. Only the final cell may contain fewer than
  48 bytes. Never extend a packet past cell 63.
* Send `bulk KIND ID BASE SIZE HASH` as a tagged CLI command after the
  window. Each login has one window. Parts may arrive in any order and
  have no individual reply or flash effect. The block command advances
  the session's replay cursor and submits verified bytes to the destination.
  Direct transfers use up to eight data packets per window. Routed transfers
  can fill a 64-cell block. The client listens for up to two nearby forwards
  per packet. It starts with the quicker of the capability and reservation
  round trips when both are available. After four matching forwards it uses
  the 75th percentile of the last eight observed delays, multiplied by 1.5
  plus 50 ms, with a minimum of 350 ms and a maximum of four seconds.
  A missed forward contributes no timing sample. Only the receiver’s bitmap
  determines which cells to resend.
* On a repeated route the uploader pauses after each packet when the upper
  median of the last eight matching forward delays reaches 250 ms. Below
  that threshold it can send pairs, with a longer pause after the second
  packet. The client varies the pause with relay delays and adds jitter
  to avoid synchronizing with periodic traffic. On slower routes it leaves
  a shorter gap after the first forward timeout. Consecutive misses add
  backoff. If the gateway reports other KISS data during the gap, the client
  allows 180–800 ms for a reply. The pause ends after at most two seconds,
  even on a busy channel. Modem status frames do not extend it.
* During repair the uploader yields after each packet. A bitmap missing
  at least half the window, a full resend or an unresolved receipt timeout
  limits the next window to 32 cells. One clean window restores the 64-cell
  limit. The current window keeps its original base, length and digest
  through all repairs. A smaller window can end with a buffered receipt
  inside a 3,072-byte flash block.
* With `lz4=1`, a Lua or Wasm window can use
  `bulk KIND ID BASE SIZE HASH lz4=RAW`. Send one independent LZ4 block
  without a frame header, size prefix or dictionary. Here `SIZE` counts
  compressed bytes and `RAW` counts original bytes, with
  `1 <= SIZE < RAW <= 3072`. Cell numbers within this window and missing
  bits refer to compressed bytes. `BASE`, `HASH`, its eight-byte prefix,
  the saved cursor and `next` always refer to the original bytes. The
  receiver checks the output length and hash before accepting any of it.
  A source window must fit within one storage block and end on a 48-byte
  boundary or at EOF. Raw and compressed windows can alternate.
* `MISS HASH16 MASK` requests missing or wrong-length cells. `HASH16` is
  the first 16 hex digits of the window hash. Bit zero of the 16-digit hex
  mask requests cell zero. Pack adjacent requested cells together, use
  fresh timestamps and repeat the block request. `RESEND HASH16` requests
  the whole window after a decoding error or digest mismatch. Incomplete
  windows expire after 120 seconds without a part. A new login starts empty.
* Success returns the destination's last chunk reply. Only whole storage
  blocks and the final remainder reach flash. If a source block reply times
  out, the CLI checks the upload ID, total cells and durable next cell before
  sending more parts. It stops after five exchanges without a smaller missing
  count or ten exchanges in total. Resume from `begin` if the client disconnects.
  Cloud-room settings and bot data stay in memory until their own validation
  and publication steps. A reset drops these uploads and packet upload
  progress. Source uploads resume from the journal.

Finish with the normal destination command and verify its result. Never
replay an uncertain publication, restore or reboot as a block retry.

## Reuse and uncertainty

Existing signed [rf.py](../../tools/hardware/rf.py) status/update/receipt envelopes and
role journals are unchanged; reuse `query_with_context`, `frame_with_context`,
`verify_status`, `verify_receipt` and native KISS framing. Signed verified
requests have a one-second admission interval. Their operator verification
key is separate from native trusted-companion login. Role-local `setperm`
does not grant mast permission.

Firmware integration remains `MastAdmin::execute` plus its internal
reply-completion acknowledgment, and the existing
`stageSourceFile` / `pollSourceResult` / `activateStaged` source hooks.
Hosts do not call those hooks or invent a second installer protocol.

Disconnect, RF silence, HTTP 504 or missing acceptance means **outcome
unknown**, not rollback or guaranteed failure. Read status/hash before
retrying. There is no exactly-once mutation guarantee across lost replies
or reboot. Reference client/tests already exist in `admin.py`,
`tools/hardware/tests/test_admin.py`, `firmware/esp32/tests/beta_native.cpp`
and `tools/hardware/management_rf_checks.py`;
reuse or relocate them for the independent tooling lane.
