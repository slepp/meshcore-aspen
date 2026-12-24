# Aspen Rooms in the terminal

Join the same IP/radio conversation as the web interface from a Linux terminal.
This client uses Bubble Tea v2, Bubbles and Lip Gloss, in its own Go module; it
does not run room services or require a local radio.

## Install on Linux

Download the archive for **amd64** (Intel/AMD 64-bit) or **arm64** (64-bit ARM,
including a Raspberry Pi running a 64-bit OS) from
[Room TUI 0.1.1](https://github.com/slepp/meshcore-aspen/releases/tag/room-tui-v0.1.1).
These are static Linux binaries; no Go compiler or local radio is needed.
Download `SHA256SUMS` alongside the archive, then, for amd64:

```sh
sha256sum --ignore-missing -c SHA256SUMS
tar -xzf room-tui-v0.1.1-linux-amd64.tar.gz
cd room-tui-v0.1.1-linux-amd64
./room-tui --version
./room-tui --service https://aspen.ve6slp.ca
```

For arm64, replace `amd64` with `arm64` in the archive and directory names.
Keep the default state directory when upgrading: replacing the executable
does not replace your device key, login, drafts or uncertain posts.
Each archive includes its source revision, dependency licenses and source.

To build from source instead, with Go 1.26.7 or newer:

```sh
cd clients/room-tui
go build -o room-tui .
./room-tui --service https://aspen.ve6slp.ca
```

Select a channel with the arrow keys and press Enter to focus sign-in, then
Enter again to resume an approved device or show a five-minute QR/copy code.
On a browser signed into `https://aspen.ve6slp.ca` with your passkey, scan the QR
or open **Devices**, paste the code, inspect the full requesting key and approve
it. The TUI claims the approval and joins as another device on that account.
No password or passkey private key is copied into the terminal.
An account needs a grant for each channel you join. Use the configured passkey
origin, without a path; HTTP is accepted only for loopback development.
Isolated services that have not enabled passkeys retain their older
account-password or room-password development flows.

Enter sends a message. Use Alt+Enter or Ctrl+J for a new line; pasted multiline
text stays in the composer until you send it. Press F1 for keyboard help.

Joined channels remain connected while you switch, with unread counts for
other channels. Scrolling back keeps your place as new messages arrive;
Ctrl+End returns to the latest message. Loading earlier messages keeps the
conversation you were reading in view. Messages show the author's name and key fingerprint. Radio names
come from signed adverts verified by the Worker; repeated names remain separate
full-key identities. **Saved** means the service stored the post in room history.
Check its RF and recipient-ACK status for radio delivery. F2 shows full delivery
details and message sequence numbers.
[Account setup and the shared API](https://github.com/slepp/aspen-shared-room/blob/main/WEB.md)
also apply to this client.

Message status separates **Saved**, RF queueing, confirmed or uncertain
transmission, native recipient ACKs, paused retries and an exhausted retry
budget. Recipient ACKs confirm reception after transmission. The active
channel refreshes its latest 100 messages' status every five seconds; older
pages show status when loaded. If the retry budget is exhausted, a late ACK
still completes delivery, or the companion can rejoin to request history
again. [RF status and count meanings](https://github.com/slepp/aspen-shared-room/blob/main/WEB.md#writing-and-reconnecting)
also cover multiple room aliases and history saved before ACK tracking.

| Key | Action |
| --- | --- |
| Tab / Shift+Tab | Focus channels, history or input |
| Up / Down, Enter in channels | Select a channel and focus its input |
| Alt+Down / Alt+Up, Ctrl+N / Ctrl+P | Next / previous channel |
| Enter in composer (also Ctrl+S) | Send, within 151 UTF-8 bytes including `Name: ` |
| Alt+Enter / Ctrl+J | Add a line break; Shift+Enter also works in terminals that report it |
| Page Up / Page Down | Scroll the conversation while keeping input focus |
| Ctrl+Home / Ctrl+End | Oldest / latest loaded messages; resume following new messages |
| F1 / Ctrl+G | Open keyboard help; Esc returns to chat |
| F2 | Toggle message sequence numbers and full RF status |
| Ctrl+L | Redraw the screen |
| Ctrl+R | Explicitly check/retry an uncertain post, or reconnect |
| Ctrl+O | Load older history |
| Ctrl+X | Leave the selected room after confirmation, or cancel device sign-in; keep drafts |
| Ctrl+Z | Save and suspend; `fg` resumes the client |
| Ctrl+Q / Ctrl+C | Save and quit |

The layout uses a sidebar at 80 columns, collapses it below that, and requires
at least 40 columns by 18 rows. It follows the terminal's reported background;
an unreported background defaults to dark. `NO_COLOR=1` disables color styles.
Radio text and names are stripped of terminal control sequences for rendering.

## Device state and reconnecting

The first run creates a local Ed25519 keypair. Device linking and later sign-in
sign the Worker's origin/action/key-bound single-use challenge; the public key
is this desktop's message author. Another
terminal state directory or browser profile is another device, even for the
same account. This key is not moved to radios or advertised over RF.

State defaults to `$XDG_CONFIG_HOME/aspen-rooms/<service-hash>/state.json`
(or `$HOME/.config/...`). It holds the private seed, scoped login cookies,
username, selected channel, drafts and uncertain posts. Keep this private
directory: removing it loses that identity and unsent work. Files are `0600`,
the leaf directory is `0700`, and a lock prevents two clients sharing it at
once. The client refuses public files or symlinks at the state leaf/files.
To use another account or device:

```sh
./room-tui --service https://YOUR_ROOM_WORKER --state-dir "$HOME/.config/aspen-other-device"
```

`YOUR_ROOM_WORKER` is a Worker you deploy with browser accounts configured
([self-hosting](https://github.com/slepp/aspen-shared-room/blob/main/SELF_HOSTING.md) for the Worker,
[WEB.md](https://github.com/slepp/aspen-shared-room/blob/main/WEB.md) for accounts). Rooms made with
`cloudroom` commands are radio-only and do not appear in this client.

Drafts save as you type. Before sending, the client saves a UUID, author and
text. A lost response retains this outbox entry through quit and restart;
**Ctrl+R** explicitly sends that same ID, so an already stored post is returned
without another copy. There is no automatic post retry. Rejected content keeps
the draft for editing; an expired login requires signing in again before
checking the pending post. A different author cannot resend it.

The client catches up history and reconnects its room sockets automatically.
Cookies retain their original expiry after restart. A changed account password,
name, grant or room configuration ends those sessions; sign in again with the
same device state. If saving state fails, resolve the displayed file error
before sending. A second Ctrl+Q after a quit-save warning exits with an error
and does not claim the latest changes were saved.

Link receipts stay in memory and expire five minutes after creation. Cancelling
or restarting requires a new code; it does not erase the private key or drafts.
The small QR is shown when there is room, and the copy code/URL remains available
in narrower layouts. Device revocation in the browser ends TUI room access.
A revoked key stays revoked; use a new state directory rather than deleting
the original device's drafts.

## Local checks

```sh
go test -race ./...
# Requires Node.js 22 or newer and Python 3. Run from clients/room-tui.
git -C ../.. submodule update --init services/shared-room
npm --prefix ../../services/shared-room ci
node test/worker.mjs
```

The second command starts an isolated local Worker with public fixture keys,
checks Go signatures against its native verifier, drops a committed post's
response to check same-ID recovery, and drives login, send, resize, quit and
restart through a PTY. It also waits for a real Worker alarm to retry native
history after a missing ACK, without another client request. It uses no
production credentials and sends nothing
over RF. It removes its local Worker state and test binary on completion.
`ROOM_TUI_DIR="$PWD/../../clients/room-tui" npm run test:browser` in
`services/shared-room` also registers and authenticates
a local Chrome virtual passkey, approves distinct browser and TUI keys, and
drives the real TUI through QR/code approval, posting, resize and restart.
