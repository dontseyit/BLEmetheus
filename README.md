# BLEmetheus

BLEmetheus is a small status board app for the Flipper Zero. A Mac script sends short JSON updates over Bluetooth LE. The Flipper displays the latest update per item.

![BLEmetheus on a Flipper Zero. The header reads "1 FAIL" and "1/3". The rows are summary, build-api, vpn, deploy and backup, each with a message and an age.](screenshots/board.png)

Demo items, all [stale](#screen-and-buttons): each row shows its age, and the failed `deploy` row isn't inverted.

The name comes from Prometheus, but BLEmetheus is a push-based monitoring tool. 
It receives BLE messages as JSON lines from linked sources.

It is unaffiliated with Flipper Devices or the Prometheus project. I built it to monitor processes 
and agent sessions when I'm away from keyboard.

Read [security](#security) before sending anything sensitive.

App built for and tested on Unleashed firmware (`unlshd-095`, API 88.26). Read [limits and untested things](#limits-and-untested-things).

## Requirements

### BLEmetheus-only
- Flipper Zero 

### Mac script to send messages
- Mac with Python 3.10+. Check `python3 --version`.
- [bleak](https://github.com/hbldh/bleak), which the script needs

## Flipper install

Use the SDK for the installed firmware. Firmware with an API older than the SDK's may refuse to load the app.

For Unleashed firmware:

```sh
pip install ufbt
ufbt update --channel=release --index-url=https://up.unleashedflip.com/directory.json
cd flipper
ufbt launch
cd ..
```

`ufbt launch` builds, installs (over USB) and starts the app.

For official firmware, use `--index-url=https://update.flipperzero.one/firmware/directory.json` instead. ufbt remembers the last source, so pass the URL at each switch.

Without USB, run `ufbt` in `flipper/`, then copy `flipper/dist/blemetheus.fap` to `/ext/apps/Bluetooth/` on the SD card.

## Pairing

1. On the Flipper, open Apps > Bluetooth > BLEmetheus. It advertises as `Stats`.
2. Send a throwaway update. The write that triggers pairing is [unencrypted](#security).

   ```sh
   python tools/blemetheus.py send '{"id":1,"name":"hello"}'
   ```

3. The Flipper refuses the write, and macOS starts pairing. The Flipper shows "Verify code" and six digits. The Mac should show the same number.
4. If the numbers match, confirm on the Mac and press OK on the Flipper.

Later reconnections should need no prompt.

Sometimes only the Flipper shows the code. Rerun the command (possibly a few times) and check Notification Center with Focus off, or use System Settings > Bluetooth > Nearby Devices > Stats > Connect.

## Sending

```sh
python tools/blemetheus.py send '{"id":7,"name":"deploy","state":"failed","msg":"exit 2"}'
my_monitor | python tools/blemetheus.py stream
python tools/blemetheus.py config tools/rules.json
```

- `send` connects, writes one update and disconnects.
- `stream` sends one JSON object per stdin line over one open connection and reconnects after drops.
- `config` sends [rules and timings](#config-format).

The script sends only JSON objects within 512 bytes, with a valid `id` (configs: only known keys).

## Update format

```json
{"id": 7, "name": "deploy", "state": "failed", "msg": "exit 2"}
```

- `id`: required integer, 0 to 4294967295, not displayed, one row per id
- `name`: first column, max 31 bytes kept
- `msg`: second column, max 63 bytes kept

Updates replace items entirely, without merging. At the 48-item limit, a new id evicts the least recently updated item. Other fields aren't displayed. 

The Flipper is only the receiver, it doesn't know the item state until told, so stale rows keep their last state. When a job or session ends, send a final state such as `"state": "closed"`. 

## Config format

Defaults:

```json
{
  "stale_min": 30,
  "expire_min": 360,
  "rules": [
    ["state", "active", "ok",   1],
    ["state", "idle",   "idle", 3],
    ["state", "failed", "fail", 2]
  ]
}
```

Rules are `[field, value, mark]` or `[field, value, mark, order]`. The first rule whose field and value both match decides the row's [mark](#screen-and-buttons) and [position](#row-order). No match means no mark.

A config replaces all rules and timings. Omitted parts revert to defaults. The Flipper rejects any config with an invalid part and keeps the previous one. New rules affect rows from their next update. New timings apply immediately.

The header shows "config saved" or "config rejected". "config not saved" means the SD card write failed and the new config lasts only until the app closes.

Limits:

- 16 rules
- 15-byte field, 23-byte value, order 0 to 255
- whole-minute timings, `1 <= stale_min <= expire_min <= 1440`
- 512-byte complete message, after the script strips whitespace and adds the `{"config": ...}` wrapper

## Row order

1. ID 0, always first on page 1
2. Followed by state sorted items
3. Then any other row by ID

The default state sort: active, failed, idle.

## Screen and buttons

| Mark | On screen |
|---|---|
| `ok` | ● |
| `idle` | ○ |
| `info` | ■ |
| `warn` | ▲ |
| `fail` | ✕, with the whole row inverted |

Items turn stale after `stale_min` minutes without an update and are removed after `expire_min`. Stale rows aren't inverted and show the time since their last update (`42m`, `3h`). They keep their position and mark. The mark shows the last known state, possibly outdated.

The header shows the page number (right) and the summary:

1. `N FAIL`: `fail` items, including stale ones
2. `N STALE`
3. `NO LINK`: no Mac connected, normal between `send` calls

While open, the app keeps the screen lit, which uses more battery. The Flipper's usual Bluetooth connection (e.g. phone app) is unavailable until the app exits. The board always starts empty.

## Security

Currently the app is not audited. It relies on Bluetooth link encryption and doesn't encrypt the JSON itself. The Flipper is configured to accept writes only on encrypted links paired by code comparison. The comparison protects against a device in the middle. 

The link uses LE Secure Connections, designed so that a radio recording isn't enough to read the traffic.

Once paired, macOS should encrypt every new connection before writing (not verified with a Bluetooth sniffer).

Pairing keys are unencrypted on the SD card in `/ext/apps_data/blemetheus/.bt_status.keys`. Whoever copies that file could pose as the Mac or decrypt traffic they recorded.

Anyone nearby can see message times, approximate lengths and a device named `Stats` advertising this service from a fixed address.

A third party can connect without pairing and occupy the only connection until they leave. They can't write to the board, but the Mac can't connect meanwhile.

## Wire protocol

The one GATT service, `9d5baf2f-d12d-4853-bbd3-115d9a18f15c`, has one characteristic, `437108a2-090f-4d89-bd1f-6fe3621e3131`.

Write each message with response. A message is one UTF-8 JSON object (max 512 bytes): an update or `{"config": {...}}`. Objects with `id` are always handled as updates.

A successful write confirms only receipt. The app drops unusable messages and logs why (`log debug` in the Flipper CLI).

## Flipper files

- `/ext/apps_data/blemetheus/config.json`: last accepted config, exactly as received with its `{"config": ...}` wrapper, read at app start, editable on the SD card
- `/ext/apps_data/blemetheus/.bt_status.keys`: paired Macs' keys

## Limits and untested things

The 128-bit service UUID and Bluetooth stack fields leave at most 5 characters of the 31-byte advertisement for the name.

The Flipper's built-in font can't display accented letters, symbols or emoji.

Only macOS is tested. `bleak` also supports Linux and Windows, but they are not tested and pair differently.

Not yet confirmed on a Flipper:

- a full 512-byte config (above about 245 bytes, messages arrive in pieces that the app rejoins)
- a fresh pairing after a "forget" surviving an app restart
- official firmware

## Contributing and license

Bug reports, fixes and notes on firmware or computers not listed here are welcome.

BLEmetheus is MIT licensed ([LICENSE](LICENSE)). `flipper/jsmn.h`, by Serge Zaitsev, is also MIT.
