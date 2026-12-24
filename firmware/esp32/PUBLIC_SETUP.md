# Install Aspen on a XIAO ESP32-S3

Run Aspen on a Seeed XIAO ESP32-S3R8 with a Wio SX1262, an antenna and
a 2.4 GHz WiFi network. Prepare its radio profile and private credentials
with the browser wizard or the offline USB procedure below.
For Heltec V4 R8 or LilyGO T-Beam Supreme SX1262, follow the
[board-specific source build and USB install](BOARDS.md); the published ZIP
and browser installer select XIAO hardware.

For a new board, use the
[browser setup wizard](https://ve6slp.ca/projects/meshcore/install/):
download the published release ZIP, choose your network's radio profile and
services, and save the private setup ZIP and combined BIN. Image preparation
and key generation stay in your browser.

**First installation erases the entire board, including existing identities
and data. Use this route for a new board.** Open
[the MeshCore flasher](https://flasher.meshcore.io), select the private
`-merged.bin` through **Custom Firmware**, and flash over USB. Keep the private
setup ZIP securely: it contains credentials and the operator signing seed.
After first boot, download an [encrypted node backup](../../NODE_BACKUP.md)
to save the radio's generated identities and running configuration.

For an existing node, use the
[application-only update procedure](https://ve6slp.ca/projects/meshcore/setup/#updates).
Do not use the MeshCore flasher for an Aspen application update: its fixed
application address can overwrite the wrong OTA slot.

The offline USB procedure below provisions a blank board's credentials
without the website. This ESP32-S3 profile uses `.bin` files with esptool.
Get the latest [published Aspen bundle](https://github.com/slepp/meshcore-aspen/releases)
(tags named `aspen-vVERSION`) or build the generic image using the
source-build procedure below. Keep public application files separate from your private
per-node setup image. See the
[release guide](../../release/README.md) for source builds.

The Aspen image includes repeater, room, companion,
observer, Management, Lua/Wasm, HTTPS and the native shared-room frontend.
Select roles, programs and network services through saved configuration.
The companion service is TCP port 5000 when WiFi is
enabled; KISS is port 8001. Management uses your initial password and optional
trusted companion public key. Each on-device identity is generated locally
after valid setup.
One external KISS connection on port 8001 supports multiple logical MKISS
ports; two companion clients and two live dashboard viewers remain available.
The [shared-room guide](https://github.com/slepp/aspen-shared-room/blob/main/NATIVE.md) covers joining,
creating and converting rooms, plus private aliases, CA and token configuration.
Shared rooms stay off until you join or create one.

**SPIFFS provisioning is for a blank board only. Replacing SPIFFS on an existing
node destroys its role preferences, ACLs, contacts, channels, source programs,
Lua/Wasm data and caller banks. An application update must never run
`install-config`, `uploadfs`, an erase command or a full/factory flash.** NVS,
including existing node identities and saved shared radio settings, is never
written by the offline setup installer. The browser combined-image route
instead erases the whole flash and is only for a new board.

Before maintaining an initialized node, download its
[encrypted logical backup](../../NODE_BACKUP.md) over authenticated WiFi or RF.
Keep the matching operator seed; an application image is not a state backup.

## Before connecting USB

For the browser route, use Chrome or Edge on a desktop computer with a
USB data cable. The wizard prepares files; the separate MeshCore flasher
uses Web Serial to write the board. A phone can read the guides, but use a
computer for this USB installation. If the flasher reports that Web Serial
is unavailable, switch to a supported desktop browser or use the Linux
esptool procedure below. [Chrome’s Web Serial documentation](https://developer.chrome.com/docs/capabilities/serial)
lists the desktop platforms and explains the browser’s device permission.

Fit the Wio SX1262 and an antenna suitable for your chosen band. Use your
network’s frequency, bandwidth, spreading factor and coding rate; do not
copy the example profile unless it is appropriate and permitted where you
operate. For the app and dashboard, enable WiFi and use a **2.4 GHz**
network that lets your phone/computer reach the board. A guest network’s
client isolation can prevent that connection. Aspen does not create a
setup access point. The Aspen download’s companion connection uses
**WiFi/TCP port 5000**; it does not provide a BLE or USB companion connection.

Before replacing firmware on any board that has already been used, decide
whether its existing identities and data must survive. The private setup
ZIP is a record of initial credentials and operator authority; it is not
an encrypted node backup. Use [node backup](../../NODE_BACKUP.md) for an
initialized Aspen. For migration from another MeshCore firmware, read the
[installation and migration choices](https://ve6slp.ca/projects/meshcore/setup/#migration)
before using a whole-board erase.

### If USB or the first connection fails

| Symptom | Next action |
| --- | --- |
| No board in the port chooser | Try a known USB data cable and a direct USB port. Hold BOOT while connecting, then release BOOT. Select the newly appearing XIAO port. |
| Port busy, access denied or connection fails | Close serial monitors, other flasher tabs and programs using the port. Check OS serial permissions; on Linux the serial-device group is commonly `dialout` or `uucp`. |
| No serial data or wrong boot mode | Re-enter ROM bootloader mode with BOOT while connecting USB, and retry the connection. Do not erase storage as a connection fix. |
| Flash completed but board stays in the bootloader | Release BOOT and press RESET. Select the runtime port again if USB enumerates with a different port name. |
| `aspen-XXXXXX.local` does not resolve | Check the name in the USB boot log line `WiFi hostname: aspen-XXXXXX` (the last six hex digits of the board's MAC). If mDNS is unavailable, find the board’s DHCP address in your router or the boot log and open `http://ADDRESS/` and `http://ADDRESS/admin`. |
| Dashboard works but app does not connect | Enable the Companion role, choose the app’s WiFi connection, and use the same board address with port `5000`. Check LAN client isolation. |
| App connects but a separate radio cannot exchange messages | Match the RF profile, send that companion’s advert, then address the bot’s own contact with `!ping`. A local reply through Aspen’s Base alone does not check the RF path. |
| Setup invalid or RF/administration disabled | Keep the private setup files and inspect the USB error. Follow the recovery procedure below; preserve existing NVS/SPIFFS before considering replacement. |

The XIAO ESP32-S3 uses native USB; do not install a CH340 or CP210x driver
merely because instructions for another board mention one. If the OS still
cannot enumerate the device, consult [Seeed’s board guide](https://wiki.seeedstudio.com/xiao_esp32s3_getting_started/)
and [Espressif’s serial troubleshooting](https://docs.espressif.com/projects/esptool/en/latest/esp32s3/troubleshooting.html).
The offline commands below are for Linux; `/dev/serial/by-id/` is not a
Windows or macOS path.

## Download and prepare the USB tools

On a Linux host, install Python 3.11 or newer with its `venv` support, `unzip`
and `tar`. Download the Aspen ZIP, manifest and SHA256SUMS from the
[GitHub release](https://github.com/slepp/meshcore-aspen/releases) for the Aspen version you
are installing into one new working directory. Extract the ZIP **before** checking SHA256SUMS:
the checksums cover both the ZIP and its extracted manifest.

```sh
WORK="$HOME/aspen-install"
mkdir -p "$WORK"
cd "$WORK"
# Put the three downloaded release files here.
unzip 'aspen-v*-xiao-esp32s3-sx1262-*.zip'
sha256sum --check aspen-v*-xiao-esp32s3-sx1262-*.SHA256SUMS
APP=$(find "$WORK" -maxdepth 1 -type d -name 'aspen-v*-xiao-esp32s3-sx1262-*')
mkdir "$WORK/source"
tar -xzf "$APP/source.tar.gz" -C "$WORK/source"
cd "$WORK/source"
```

Use the files from one Aspen version together in this directory. The filename suffix
identifies the source revision. The commands
below run from this extracted source directory; no Git checkout or firmware
compiler is needed. The release bundle supplies all four initial-install BIN
files, including `boot_app0.bin`.

Install the USB and image tools in an isolated Python environment:

```sh
python3 -m venv "$HOME/.local/share/aspen-setup-venv"
. "$HOME/.local/share/aspen-setup-venv/bin/activate"
python3 -m pip install 'esptool==4.5.1' 'platformio==6.1.19' 'cryptography>=37,<46'
pio pkg install --global --tool 'platformio/tool-mkspiffs@2.230.0'
ESPTOOL="$HOME/.local/share/aspen-setup-venv/bin/esptool.py"
MKSPIFS="$HOME/.platformio/packages/tool-mkspiffs/mkspiffs_espressif32_arduino"
```

Keep this shell open so `APP` and the Python environment remain selected.
Reopen it by activating the same environment and setting `APP`, `ESPTOOL` and
`MKSPIFS` again. Fit the antenna before the first normal boot.

## Make your private setup image

From the repository root, create an owner-only directory outside the repository:

```sh
umask 077
mkdir -p "$HOME/.config/aspen-private"
chmod 700 "$HOME/.config/aspen-private"
install -m 600 firmware/esp32/public-profile.example.json \
  "$HOME/.config/aspen-private/profile.json"
```

Edit that private JSON file locally. Set `admin_password` (native role
administrator) and `mast_password` (Management/Web login) to your own 1..15-byte
printable ASCII passwords. An empty `room_password` permits guest room access;
set it if guest access needs a password. The example deliberately has an
invalid operator key so it cannot be used unchanged.

`operator_public_key` is the lowercase, 64-hex-digit **Ed25519 verification
public key** belonging to your operator signing seed. Generate an operator key
using the existing helper if needed:

```sh
python3 tools/hardware/rf.py init-key \
  --key-file "$HOME/.config/aspen-private/operator.seed"
```

Copy only the printed verification public key into the profile. Keep the seed
on the operator's host, outside the repository and image; do not paste a seed,
private identity key or signing key into any profile. Leave
`trusted_companion_public_key` empty or supply your own companion's public key.
It is separate from the signing authority.

Choose legal radio settings **before enabling any role**. The example is
912.525 MHz, 250 kHz bandwidth, SF7, CR5, TX 2 dBm, with three-byte paths; this
is not authorization to use that frequency or power in your location.
Frequency and bandwidth are integer Hz. Supported bandwidths are 7800, 10400,
15600, 20800, 31250, 41700, 62500, 125000, 250000 and 500000 Hz. Frequency must
be 150..960 MHz, SF 5..12, CR 5..8 and TX 0..22 dBm. Select a supported regional
frequency and antenna before booting.

`roles` is a bitmask: repeater=1, room=2, companion=4, observer=8; zero disables
these four roles, not Management or the command bot. `path_width` is 1..3 bytes.
Set `wifi_enabled` to `true` and supply `wifi_ssid`/`wifi_password` for a station
connection, or leave WiFi disabled for RF-only operation. An empty WiFi password
means an open station network. WiFi setup does not create an AP. There are no
MQTT credentials in this minimal setup; MQTT is disabled in the public profile.
All documented JSON fields are required; unknown, duplicate, wrong-type and
out-of-range fields are rejected without printing their values.

With `APP` still pointing to the extracted bundle, build your private
filesystem image:

```sh
python3 firmware/esp32/public_setup.py image \
  --profile "$HOME/.config/aspen-private/profile.json" \
  --output "$HOME/.config/aspen-private/setup-spiffs.bin" \
  --partitions "$APP/partitions.bin" --mkspiffs "$MKSPIFS"
```

For a local source build, set `APP` to the absolute
`.tmp/public-aspen-setup-validation/.pio/build/public_aspen` directory instead.
To include configured room frontends on first boot, append
`--cloudroom-profile "$HOME/.config/aspen-private/cloudroom.json"` using the
[private JSON format](https://github.com/slepp/aspen-shared-room/blob/main/NATIVE.md#configure-the-generic-image).
Keep that file mode 0600 in the same owner-only directory. The application
image remains generic.

`image` accesses no hardware. The output is a private mode-0600 regular file;
the tool refuses symlinks, public directories and overwriting an existing file.
**Never put the JSON, private SPIFFS image, backup or operator seed in a public
ZIP or build directory.** A public ZIP may contain only the generic application,
initial-install boot files and this invalid example.

## First install: blank board, USB bootloader

Hold BOOT while connecting USB, then select the USB port explicitly. Keep the
board in its ROM bootloader until both configuration and application have been
written. This operation needs esptool **4.5.1** and its Python dependencies.

```sh
ls -l /dev/serial/by-id/
PORT='/dev/serial/by-id/<selected-radio>'
python3 "$ESPTOOL" --chip esp32s3 --port "$PORT" --after no_reset read_mac
python3 firmware/esp32/public_setup.py install-config \
  --image "$HOME/.config/aspen-private/setup-spiffs.bin" \
  --partitions "$APP/partitions.bin" \
  --backup "$HOME/.config/aspen-private/before-setup-spiffs.bin" \
  --esptool "$ESPTOOL" --port "$PORT"
```

Confirm the printed MAC belongs to the intended board before running
`install-config`, especially when several radios are attached. The installer
checks the connected chip, partition table and NVS/SPIFFS
contents, saves a private **SPIFFS-only** backup, then writes and verifies only
the existing `0x180000`-byte SPIFFS partition at `0x670000`; it does not write the
separate coredump partition. It leaves USB bootloader mode active. NVS is
inspected in memory for blankness; its identity/private-key records are not
exported. Existing storage is refused by default. An already-run generic app
may have initialized NVS; this counts as existing storage too.

For a truly blank first install, write the bootloader, unchanged partition
table, initial OTA selection and app0 using the files in the downloaded bundle:

```sh
python3 "$ESPTOOL" --chip esp32s3 --port "$PORT" --after no_reset write_flash \
  --flash_size 8MB \
  0x0 "$APP/bootloader.bin" \
  0x8000 "$APP/partitions.bin" \
  0xe000 "$APP/boot_app0.bin" \
  0x10000 "$APP/firmware.bin"
```

Reset the board after both operations. USB diagnostics should report
`Public setup loaded; saved role preferences and identities retained`, then
the selected native roles becoming ready. With WiFi enabled, use
`http://aspen-XXXXXX.local/admin` (the name printed as `WiFi hostname:`) or
the printed IP address and your `mast_password`
to log in. The dashboard shows the roles and shared PHY; confirm the intended
frequency/power before sending messages. With WiFi disabled there is no Web UI;
use your companion radio for authenticated Management RF interaction.

From a **separate companion radio** on the same RF profile, advertise once so
the bot learns its contact, then send a private `!ping` to the Aspen bot.
Expect `Pong`. This checks the radio path; messaging through Aspen's own
companion endpoint can deliver a local copy instead. Restart Aspen and confirm
that the dashboard shows the same role public keys, radio settings and WiFi,
then send another `!ping` from the separate radio.

Missing/malformed setup, failed SPIFFS mount or a wrong layout reports
`Public setup ...; RF and administration disabled; restore private setup over USB`.
It must not generate/broadcast identities, start RF listeners or confirm an OTA
application as healthy. There is no unauthenticated network repair path.

For an intentional **destructive SPIFFS replacement** on an existing node,
first retain its original SPIFFS backup securely and understand that NVS
identities/shared PHY may survive while role data is lost. Run the same
`install-config` command with a new backup filename and
`--confirm-replace-spiffs-with-backup`. It refuses to proceed unless it can
create the private backup. Do not use this as an update or password-change
procedure. Use existing authenticated role/Management commands for ordinary
setting changes.

## Optional telemetry and HTTPS

The public application includes native HTTPS and telemetry, with
no configured endpoint, CA or token. It sends no telemetry until an
administrator configures the collector and enables publishing. Use
[telemetry setup](TELEMETRY.md) through authenticated Management RF to stage
credentials, then read `telemetry status` and `telemetry counts`.
Use `help syslog` for independent UDP logging; it needs no HTTPS collector.
The public image reserves sockets for HTTPS and two native room frontends,
and accepts one external KISS connection with several logical MKISS ports
and two companion TCP clients. UDP syslog uses no additional socket-table slot.

## Later updates: application only

The two application slots remain app0=`0x10000`, app1=`0x340000`, each
`0x330000` bytes. Public updates keep SPIFFS and NVS: passwords, operator
verification authority, role preferences, identities, programs and caller
banks remain. Saved runtime settings override the initial setup defaults.
The persisted operator verification key remains the authority for signed
updates targeting `xiao-esp32s3`; the generic app supplies no signing authority.
See [signed field updates](ESP_FIELD_UPDATES.md) for the existing Web/BLE flows.

For USB app-only recovery/update, find the currently selected, health-confirmed
slot rather than guessing `0x10000`. This command reads only partitions and OTA
selection, not NVS identities:

```sh
SLOT="$(PYTHONPATH=. python3 -c \
  'import sys; from pathlib import Path; from tools.hardware.esp32_slot import live_app_slot; address,size=live_app_slot(sys.argv[1],sys.argv[2],sys.argv[3],Path(sys.argv[4]).read_bytes()); print(hex(address))' \
  "$ESPTOOL" "$PORT" "$HOME/.config/aspen-private" "$APP/partitions.bin")" &&
python3 "$ESPTOOL" --chip esp32s3 --port "$PORT" write_flash \
  "$SLOT" "$APP/firmware.bin"
```

A pending, invalid or ambiguous OTA selection is refused; confirm or roll back
the previous signed update first. This writes **one application slot only**.
Do not write a merged/factory image, bootloader, partitions, OTA selection,
SPIFFS or NVS for ordinary updates.

## Join a shared room

After first boot and a few minutes on WiFi, an operator can join a shared room
from the companion app's Management console without a profile upload:

```text
cloudroom join ABCD-EFGH-JKMN-PQRS@HOST
cloudroom result
```

The room's owner supplies the code and host with `cloudroom invite`. The node
saves the room and restarts 10 seconds later. `cloudroom create` makes a new
room across your nodes, and `cloudroom convert` shares the room this node
already serves; see [shared rooms on an Aspen node](https://github.com/slepp/aspen-shared-room/blob/main/NATIVE.md#join-create-or-convert-a-room).
The node needs a trusted clock first: send `get sntp.server` and wait for SNTP.

## Move an initialized private build to a generic application

An initialized private build can save its initial settings without replacing
SPIFFS. First install the updated **private application only**, keeping its
operator authority, WiFi and role defaults. Through authenticated Management:

```text
setup migrate
setup status
mqtt commit
bot https retain home
bot https commit
cloudroom config retain
cloudroom config status
```

`setup migrate` adds and reads back only `/public-setup.bin`, using committed
radio settings, roles, WiFi, passwords and public authorities. Identities and
existing files/NVS remain; a different existing setup record is refused.
`mqtt commit` saves the private build's initial observer settings. If a home
HTTPS endpoint is configured, the last two commands retain and save its
address, CA, token and allowed operations without printing them. Omit them
when unused; inspect `bot https status` if already staged or saved.
For a private build running the native shared-room frontend, the last two
commands retain its endpoint, alias metadata and frontend credentials for the
generic application. Omit them when that frontend is unused.

Restart the private application and check setup, MQTT, HTTPS and role keys.
Then use the same signed [application-only update](ESP_FIELD_UPDATES.md)
authority to install the generic application. Check the running image,
settings, keys and RF operation afterward. Do **not** run `install-config`
or `uploadfs` on this initialized node.

## Build and offline checks

Use the pinned native revision
`a2921870ce519bc05db29e1a8aa6d717ba19624c`, ESP32 platform 6.11.0, and
`platformio.public.ini.example`, not a private fleet profile or `.env.dev.local`.
From the repository root:

```sh
env -i HOME="$HOME" USER="$USER" PATH="$HOME/.local/bin:/usr/local/bin:/usr/bin:/bin" \
  PYTHONDONTWRITEBYTECODE=1 \
  make -C firmware/esp32 bot-firmware \
  BUILD="$PWD/.tmp/public-aspen-setup-validation" \
  CONFIG="$PWD/firmware/esp32/platformio.public.ini.example" ENV=public_aspen
make -C firmware/esp32 public-provisioning-test
make -C firmware/esp32 public-update-test
make -C firmware/esp32 cloudroom-preferences-test
```

The fixed setup record `/public-setup.bin` is 336 bytes: `MCP` plus version 1,
role mask/path width, little-endian radio integers, bounded zero-padded ASCII
credentials/public keys, WiFi enable byte, zero reserved bytes and a SHA256
digest over the first 304 bytes. The digest detects damaged records; it is not
authentication. Physical USB access and private handling of the image are the
setup trust boundary. Existing fleet builds without
`MESHCORE_PUBLIC_PROVISIONING=1` keep their compiled defaults.

Startup loads the private setup before board, WiFi, radio or identity
initialization. Signed updates use its operator verification key, and OTA
confirmation requires valid setup as well as healthy roles. Non-public builds
retain their compiled credentials and settings.
