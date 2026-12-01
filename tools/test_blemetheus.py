"""Checks for blemetheus.py: what it refuses to send, and the bytes it sends.

Run: python3 tools/test_blemetheus.py. Needs no Bluetooth and no bleak.
"""

import asyncio
import io
import sys
from pathlib import Path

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

    async def fake_connect():
        return next(clients)

    saved = blemetheus._connect_with_backoff, sys.stdin, sys.stderr
    blemetheus._connect_with_backoff = fake_connect
    sys.stdin, sys.stderr = io.StringIO('{"id":1}\n'), io.StringIO()
    try:
        asyncio.run(blemetheus._stream())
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
