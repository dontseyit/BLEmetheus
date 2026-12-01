"""Checks for blemetheus.py: what it refuses to send, and the bytes it sends.

Run: python3 tools/test_blemetheus.py. Needs no Bluetooth and no bleak.
"""

import asyncio
import contextlib
import io
import os
import sys
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).parent))
import blemetheus  # noqa: E402
from blemetheus import encode_config, encode_update  # noqa: E402


def assert_raises(exc, fn, *args):
    try:
        fn(*args)
    except exc:
        return
    raise AssertionError(f"{fn.__name__}{args!r} did not raise {exc.__name__}")


def test_update_minifies():
    assert encode_update('{ "id": 1, "name": "a" }') == b'{"id":1,"name":"a"}'


def test_update_rejects_missing_or_bad_id():
    for bad in ['{"name":"a"}', '{"id":"7"}', '{"id":-1}', '{"id":1.5}',
                '{"id":4294967296}', '{"id":true}', '[1]', 'not json']:
        assert_raises(ValueError, encode_update, bad)


def test_update_accepts_the_id_bounds():
    assert encode_update('{"id":0}') == b'{"id":0}'
    assert encode_update('{"id":4294967295}') == b'{"id":4294967295}'


def test_update_size_limit_is_512_bytes():
    ok = '{"id":2,"msg":"' + "x" * 495 + '"}'
    assert len(encode_update(ok)) == 512
    assert_raises(ValueError, encode_update, ok.replace('"}', 'x"}'))


def test_update_counts_utf8_bytes():
    assert_raises(ValueError, encode_update, '{"id":1,"msg":"' + "✓" * 200 + '"}')


def test_update_keeps_non_ascii_as_utf8():
    assert encode_update('{"id":1,"msg":"ü"}') == '{"id":1,"msg":"ü"}'.encode()


def test_config_wraps_and_minifies():
    assert encode_config('{"stale_min": 30, "rules": [["state","failed","fail"]]}') == \
        b'{"config":{"stale_min":30,"rules":[["state","failed","fail"]]}}'


def test_config_rejects_a_non_object():
    assert_raises(ValueError, encode_config, '[1, 2]')
    assert_raises(ValueError, encode_config, 'not json')


def test_config_rejects_unknown_keys():
    assert_raises(ValueError, encode_config, '{"rule": [["state","failed","fail"]]}')
    assert_raises(ValueError, encode_config, '{"stale_mins": 5}')
    # A file already wrapped as {"config": ...} would install the defaults.
    assert_raises(ValueError, encode_config, '{"config": {"stale_min": 30}}')


IMPOSTOR = "AAAAAAAA-0000-0000-0000-000000000001"
MINE = "BBBBBBBB-0000-0000-0000-000000000002"
HEADSET = "CCCCCCCC-0000-0000-0000-000000000003"
RULES = str(Path(__file__).parent / "rules.json")
WRITE_COMMANDS = (["send", '{"id":1}'], ["config", RULES], ["stream"])


def advert(address, service_uuids):
    return (SimpleNamespace(address=address, name="Stats"),
            SimpleNamespace(local_name="Stats", service_uuids=service_uuids, rssi=-50))


# The impostor answers the scan first.
IN_RANGE = [
    advert(HEADSET, ["0000110b-0000-1000-8000-00805f9b34fb"]),
    advert(IMPOSTOR, ["9d5baf2f-d12d-4853-bbd3-115d9a18f15c"]),
    advert(MINE, ["9d5baf2f-d12d-4853-bbd3-115d9a18f15c"]),
]


def run_cli(argv, env_device=None):
    """Runs main() with bleak faked. Returns the exit code, the addresses written to, and stdout."""
    written = []

    class Client:
        is_connected = True

        def __init__(self, device):
            self.address = device.address

        async def connect(self):
            pass

        async def write_gatt_char(self, uuid, data, response):
            written.append(self.address)

        async def disconnect(self):
            pass

    class Scanner:
        @staticmethod
        async def find_device_by_filter(match, timeout):
            return next((dev for dev, adv in IN_RANGE if match(dev, adv)), None)

        @staticmethod
        async def discover(timeout, return_adv):
            assert return_adv
            return {dev.address: (dev, adv) for dev, adv in IN_RANGE}

    out, code = io.StringIO(), None
    with mock.patch.dict(sys.modules, bleak=SimpleNamespace(BleakClient=Client, BleakScanner=Scanner)), \
            mock.patch.dict(os.environ), mock.patch("sys.stdin", io.StringIO('{"id":1}\n')), \
            contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
        os.environ.pop("BLEMETHEUS_DEVICE", None)
        if env_device is not None:
            os.environ["BLEMETHEUS_DEVICE"] = env_device
        try:
            blemetheus.main(argv)
        except SystemExit as e:
            code = e.code
    return code, written, out.getvalue()


def test_commands_write_only_to_the_chosen_board():
    for argv in WRITE_COMMANDS:
        # IDs match in either case.
        code, written, _ = run_cli([*argv, "--device", MINE.lower()])
        assert (code, written) == (None, [MINE]), (argv, code, written)


def test_the_environment_sets_the_board_and_the_flag_overrides_it():
    assert run_cli(["send", '{"id":1}'], env_device=MINE)[:2] == (None, [MINE])
    assert run_cli(["send", '{"id":1}', "--device", MINE], env_device=IMPOSTOR)[:2] == (None, [MINE])


def test_commands_refuse_to_write_without_a_board():
    for argv in WRITE_COMMANDS:
        for env_device in (None, ""):
            code, written, _ = run_cli(argv, env_device)
            assert (code, written) == (2, []), (argv, env_device, code, written)


def test_another_board_is_not_used_when_the_chosen_one_is_missing():
    code, written, _ = run_cli(["send", '{"id":1}', "--device", "out-of-range"])
    # A string is the connection error. A usage error would be 2.
    assert isinstance(code, str) and written == [], (code, written)


def test_the_chosen_id_must_advertise_the_service():
    code, written, _ = run_cli(["send", '{"id":1}', "--device", HEADSET])
    assert isinstance(code, str) and written == [], (code, written)


def test_scan_lists_boards_without_writing():
    code, written, out = run_cli(["scan"])
    assert (code, written) == (None, []), (code, written)
    assert [line.split()[0] for line in out.splitlines()] == [IMPOSTOR, MINE], out


class FakeClient:
    def __init__(self, fail):
        self.fail = fail
        self.is_connected = True
        self.writes = []
        self.disconnects = 0

    async def write_gatt_char(self, uuid, data, response):
        if self.fail:
            raise OSError("gatt error")
        self.writes.append(data)

    async def disconnect(self):
        self.disconnects += 1
        self.is_connected = False


def test_stream_disconnects_a_client_whose_write_failed():
    # A failed client left connected holds the Flipper's only connection.
    bad, good = FakeClient(fail=True), FakeClient(fail=False)
    clients = iter([bad, good])

    async def fake_connect(_device_id):
        return next(clients)

    saved = blemetheus._connect_with_backoff, sys.stdin, sys.stderr
    blemetheus._connect_with_backoff = fake_connect
    sys.stdin, sys.stderr = io.StringIO('{"id":1}\n'), io.StringIO()
    try:
        asyncio.run(blemetheus._stream(MINE))
    finally:
        blemetheus._connect_with_backoff, sys.stdin, sys.stderr = saved
    assert bad.disconnects == 1, bad.disconnects
    assert good.writes == [b'{"id":1}']


def test_the_example_rules_file_fits():
    text = (Path(__file__).parent / "rules.json").read_text()
    assert len(encode_config(text)) <= 512


if __name__ == "__main__":
    failed = []
    for name, fn in sorted(globals().items()):
        if not name.startswith("test_"):
            continue
        try:
            fn()
            print("ok", name)
        except Exception as e:  # report every failure, not just the first
            failed.append(name)
            print("FAIL", name, "-", type(e).__name__, e)
    if failed:
        raise SystemExit(f"{len(failed)} failed: {', '.join(failed)}")
    print("all checks passed")
