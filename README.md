# BLEmetheus

A small status board for the Flipper Zero. A script on your Mac sends short
JSON updates over Bluetooth LE, and the Flipper shows the latest one for each
item. The idea is borrowed from Prometheus: the newest value wins, and an item
that stops reporting goes stale.

```
Status        1 FAIL    1/3
  summary     3 of 4 up       <- id 0 is always the top row
● build-api   running tes…    <- then active rows
● vpn         up
✕ deploy      exit 2          <- then failed: whole row inverted
○ backup      idle       42m  <- stale: no update for 42 minutes
```

Anything that can print a line of JSON can feed it, such as a build, a backup
or a cron job.

This is a hobby project, tested on one Flipper and one Mac. The
[known limits](#known-limits) list what has not been tried yet. It is not
affiliated with Flipper Devices or the Prometheus project.

## What you need

- A Flipper Zero. The app was built for and tested on Unleashed firmware
  (`unlshd-095`, API 88.26). Official firmware 1.5.1 has the Bluetooth
  functions the app uses, going by its source code, but the app has not been
  built for it or run on it.
- A Mac with Python 3.10 or later. The `python3` from Apple's developer tools
  can be older, so check with `python3 --version`. The script uses
  [bleak](https://github.com/hbldh/bleak), which also supports Linux and
  Windows, but only macOS has been tested.

## Set up the Mac

From the root of this repository:

```sh
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
```

The commands below assume this environment is active. The first time the
script runs, macOS asks whether your terminal may use Bluetooth. Allow it.

## Install the Flipper app

Build the app with the SDK for the firmware on your Flipper. Firmware with an
older API than the SDK may refuse to load the app.

```sh
pip install ufbt
ufbt update --channel=release --index-url=https://up.unleashedflip.com/directory.json
cd flipper
ufbt launch       # builds it, installs it over USB and starts it
cd ..
```

That is the Unleashed SDK. For official firmware, use
`--index-url=https://update.flipperzero.one/firmware/directory.json` instead.
ufbt remembers the last source it used, so name it each time you switch.

To install without USB, run `ufbt` in `flipper/` and copy
`flipper/dist/blemetheus.fap` to `/ext/apps/Bluetooth/` on the SD card. The app
is under Apps > Bluetooth > BLEmetheus.

## Pair

1. Open BLEmetheus on the Flipper. It advertises as `Stats`.
2. Send a throwaway update. The write that starts pairing is not encrypted (see
   [Security](#security)).
   ```sh
   python tools/blemetheus.py send '{"id":1,"name":"hello"}'
   ```
3. The Flipper refuses the write, and macOS starts pairing. The Flipper shows
   "Verify code" with six digits, and the Mac should show the same number.
   Check that they match, then confirm on the Mac and press OK on the Flipper.

After that, the Mac should reconnect without asking.

macOS does not always show its half of the dialog. If the Flipper shows a code
and the Mac shows nothing, run the command again (it can take a few tries), and
look in Notification Center with Focus turned off. You can also try System
Settings > Bluetooth > Nearby Devices > Stats > Connect.

## Send updates

```sh
# one update
python tools/blemetheus.py send '{"id":7,"name":"deploy","state":"failed","msg":"exit 2"}'

# a feed of updates, one JSON object per line, over one connection
my_monitor | python tools/blemetheus.py stream

# rules and timings
python tools/blemetheus.py config tools/rules.json
```

`send` connects, writes and disconnects. `stream` keeps the connection open
and reconnects if it drops. Before sending, the script checks that a message
is a JSON object with a valid `id` (or a config with known keys) and fits in
512 bytes. The Flipper checks the rest.

### Updates

```json
{"id": 7, "name": "deploy", "state": "failed", "msg": "exit 2"}
```

| Field | Meaning |
|---|---|
| `id` | Required. An integer from 0 to 4294967295. Each id is one row. The id itself is not shown. |
| `name` | The first column. Up to 31 bytes are kept. |
| `msg` | The second column. Up to 63 bytes are kept. |
| anything else | Not shown, but any top-level string field can match a rule. |

An update replaces everything about its item. The board holds 48 items. When
it is full, a new id pushes out the item that was updated longest ago.

The Flipper cannot tell that something has ended, so its row keeps its last
state. When a job or session ends, send one last update with a final state,
such as `"state": "closed"`. Without a rule for that state, the row loses its
mark and moves below the ordered rows until it expires.

### Rules and timings

```json
{
  "stale_min": 30,
  "expire_min": 360,
  "rules": [
    ["state", "active", "green", 1],
    ["state", "idle",   "grey",  3],
    ["state", "failed", "red",   2]
  ]
}
```

These are the defaults. A rule is `[field, value, colour]` or
`[field, value, colour, order]`. The first rule whose field and value match an
update sets that row's mark and its place on the board. If none match, the row
has no mark.

A config replaces all the rules and timings, and anything you leave out goes
back to its default. If any part is invalid, the Flipper rejects all of it and
keeps the old one. Its header shows "config saved" or "config rejected". If
the SD card write fails, it shows "config not saved", and the new config lasts
only until you close the app. New rules apply to a row at its next update. New
timings apply at once.

Limits:

- 16 rules
- fields up to 15 bytes and values up to 23
- orders from 0 to 255
- `1 <= stale_min <= expire_min <= 1440`, in whole minutes
- 512 bytes for the whole message, after the script removes the whitespace and
  adds the `{"config": ...}` around it

`tools/rules.json` is an example with short timings, so you can watch items go
stale.

### Row order

Id 0 is always the top row, on page 1, so it suits a summary. The other rows
are sorted by the order of the rule they matched, lowest first, then by id.
Rows that matched no rule, or a rule without an order, come last, sorted by id.
With the defaults, that means active, failed, idle, then everything else.

## Reading the screen

| Colour | Mark |
|---|---|
| `green` | ● |
| `grey` | ○ |
| `amber` | ▲ |
| `cyan` | ■ |
| `red` | ✕, with the whole row inverted |

A row goes stale after `stale_min` minutes without an update. It is then no
longer inverted, and it shows how long ago it last reported (`42m`, `3h`). It
keeps its mark and its place, so the mark shows the last known state, which may
be out of date. After `expire_min` minutes the row is removed.

The header shows the first of these that applies: `N FAIL` (red items,
including stale ones), `N STALE`, or `NO LINK` when no Mac is connected. `send`
disconnects after each write, so `NO LINK` is normal between updates. The page
number is on the right.

| Button | Board | Link screen |
|---|---|---|
| Left / Up | previous page | |
| Right / Down | next page | |
| OK | open the link screen | hold: forget paired Macs |
| Back | exit | back to the board |

The link screen shows the connection state, the advertised name, and how many
writes were lost on the way to the board. After you forget paired Macs, remove
`Stats` from the Mac's Bluetooth settings too.

The screen stays lit while the app is open, which uses more battery. The
Flipper's usual Bluetooth connection, such as the phone app, is unavailable
until you exit. The board starts empty each time you open the app.

## Security

Please read this before you send anything sensitive. Nobody has audited the
app.

- The app does not encrypt the JSON itself. It relies on Bluetooth's link
  encryption, and the Flipper is set to accept writes only over an encrypted
  link that was paired by comparing the codes. That code check is what protects
  you from a device in the middle, so make sure the numbers match. It uses LE
  Secure Connections, which is designed so that recording the radio traffic is
  not enough to read it.
- The write that starts pairing is sent unencrypted, even though the Flipper
  refuses it. That is why the steps above use a throwaway message. Do the same
  whenever you pair again.
- Once paired, macOS should encrypt each new connection before it writes. This
  has not been checked with a Bluetooth sniffer.
- The pairing keys are stored unencrypted on the SD card, in
  `/ext/apps_data/blemetheus/.bt_status.keys`. Anyone who copies that file could
  pose as your Mac or decrypt traffic they recorded.
- Anyone nearby can see a device called `Stats` advertising this service from
  a fixed address. They can also see when messages are sent and roughly how
  long they are.
- A stranger can connect without pairing and hold the only connection until
  they leave. They cannot write to the board, but your Mac cannot connect
  either.

## Protocol

If you want to write your own sender, there is one GATT service,
`9d5baf2f-d12d-4853-bbd3-115d9a18f15c`, with one characteristic,
`437108a2-090f-4d89-bd1f-6fe3621e3131`. Write each message to it with
response. A message is one UTF-8 JSON object of at most 512 bytes, either an
update or `{"config": {...}}`. A message that has an `id` is always treated as
an update.

A successful write only means that the Flipper received the message. If the
app cannot use it, it drops it and logs the reason (`log debug` in the Flipper
CLI).

## Storage on the Flipper

| Path | What |
|---|---|
| `/ext/apps_data/blemetheus/config.json` | The last config the Flipper accepted, exactly as received, including the `{"config": ...}` around it. You can edit it on the SD card. It is read when the app starts. |
| `/ext/apps_data/blemetheus/.bt_status.keys` | Keys for paired Macs, kept apart from those for your phone. |

## Known limits

- The advertised name can have at most 5 characters. The 128-bit service UUID
  and the fields the Bluetooth stack adds take up the rest of the 31-byte
  advertisement.
- The Flipper's built-in font has no accented letters, symbols or emoji, so
  they are not shown.
- Not yet confirmed on a Flipper:
  - A full 512-byte config. Anything over about 245 bytes reaches the app in
    pieces, which it puts back together.
  - Pairing that survives closing and reopening the app after "forget" and a
    fresh pairing.
  - Official firmware.
- Linux and Windows have not been tried. Pairing works differently there.

## Development

```
flipper/
  application.fam      app manifest
  blemetheus.c         the app: screen, buttons, config file
  status_link.c/.h     the Bluetooth profile
  status_board.c/.h    the board, the message parser, and joining long writes
  jsmn.h               JSON tokenizer (zserge/jsmn, unmodified)
  icon.png             the 10x10 app icon
  test_status_board.c
tools/
  blemetheus.py        the sender
  test_blemetheus.py
  rules.json           example config
```

`status_board.c` is plain C with no Flipper dependencies, so you can test it
on a computer. Neither test needs Bluetooth, and the Python test does not need
bleak:

```sh
cd flipper
cc -std=c11 -Wall -Wextra -Werror test_status_board.c status_board.c -o /tmp/t && /tmp/t
cd ..
python3 tools/test_blemetheus.py
```

Bug reports and fixes are welcome, as are notes on firmware or computers not
listed here.

## License

MIT, see [LICENSE](LICENSE). `flipper/jsmn.h` is by Serge Zaitsev, also under
the MIT license.
