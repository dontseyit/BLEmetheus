#!/usr/bin/env python3
"""Prints made-up updates that fill the board, for a screenshot.

    python tools/demo.py | python tools/blemetheus.py stream

`backup` goes first and the rest follow 2 minutes later, so `backup` turns
stale while they are still fresh. 2 minutes suits tools/rules.json. For other
timings, pass the minutes to wait: `python tools/demo.py 30`.
"""

import json
import sys
import time

BACKUP = {"id": 4, "name": "backup", "state": "idle", "msg": "idle"}

REST = [
    # Page 1, with backup as its last row.
    {"id": 0, "name": "summary", "msg": "3 of 4 up"},
    {"id": 1, "name": "build-api", "state": "active", "msg": "running test suite"},
    {"id": 2, "name": "vpn", "state": "active", "msg": "up"},
    {"id": 3, "name": "deploy", "state": "failed", "msg": "exit 2"},
    # Six more rows make three pages.
    {"id": 5, "name": "cron", "state": "idle", "msg": "next 02:00"},
    {"id": 6, "name": "mirror", "state": "idle", "msg": "in sync"},
    {"id": 7, "name": "printer", "state": "idle", "msg": "idle"},
    {"id": 8, "name": "disk", "msg": "61% used"},
    {"id": 9, "name": "load", "msg": "0.42"},
    {"id": 10, "name": "uptime", "msg": "12 days"},
]


def main():
    minutes = float(sys.argv[1]) if len(sys.argv) > 1 else 2
    print(json.dumps(BACKUP), flush=True)
    print(f"backup goes first, the other {len(REST)} rows in {minutes:g} min", file=sys.stderr)
    time.sleep(minutes * 60)
    for item in REST:
        print(json.dumps(item), flush=True)


if __name__ == "__main__":
    main()
