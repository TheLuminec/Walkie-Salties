"""Runs the real server on a local port and talks to it with real WebSockets."""

import asyncio
import contextlib
import json
import struct

import pytest
from aiohttp import WSMsgType, WSServerHandshakeError
from aiohttp.test_utils import TestClient, TestServer

from walkie_relay import __version__
from walkie_relay.app import create_app
from walkie_relay.config import Device, Settings, hash_token
from walkie_relay.relay import MAX_QUEUED, Client

DEVICES = (
    Device("salt-1", "Caleb", "main", hash_token("token-1")),
    Device("salt-2", "Zach", "main", hash_token("token-2")),
    Device("salt-3", "Ethan", "main", hash_token("token-3")),
    Device("other-1", "Elsewhere", "other", hash_token("token-other")),
)


def frame(seq: int, size: int = 324, codec: int = 1) -> bytes:
    return struct.pack("<BBH", codec, 0, seq) + bytes([seq % 256]) * size


def run(test, **settings):
    """Start a server, run the async test with it, stop the server."""

    async def main():
        app = create_app(Settings(devices=DEVICES, **settings))
        async with TestClient(TestServer(app)) as http:
            await asyncio.wait_for(test(http), 20)

    asyncio.run(main())


async def connect(http, token):
    ws = await http.ws_connect("/ws", headers={"Authorization": f"Bearer {token}"})
    return ws, await ws.receive_json(timeout=2)


async def expect(ws, kind):
    """The next message must be this type."""
    message = await ws.receive(timeout=2)
    assert message.type == WSMsgType.TEXT, message
    data = json.loads(message.data)
    assert data["type"] == kind, data
    return data


async def expect_nothing(ws, seconds=0.2):
    with contextlib.suppress(asyncio.TimeoutError):
        pytest.fail(f"unexpected {await ws.receive(timeout=seconds)}")


async def expect_close(ws, code):
    while (message := await ws.receive(timeout=2)).type in (WSMsgType.TEXT, WSMsgType.BINARY):
        pass
    assert message.type in (WSMsgType.CLOSE, WSMsgType.CLOSED, WSMsgType.CLOSING)
    assert ws.close_code == code


@pytest.mark.parametrize("header", [None, "Bearer wrong", "Bearer ", "Basic token-1", "token-1"])
def test_rejects_bad_tokens(header):
    async def test(http):
        with pytest.raises(WSServerHandshakeError) as e:
            await http.ws_connect("/ws", headers={"Authorization": header} if header else {})
        assert e.value.status == 401

    run(test)


def test_welcome_and_presence():
    async def test(http):
        one, welcome = await connect(http, "token-1")
        assert welcome == {
            "type": "welcome",
            "id": "salt-1",
            "name": "Caleb",
            "channel": "main",
            "max_talk_s": 120.0,
            "speaker": None,
            "peers": [
                {"id": "salt-2", "name": "Zach", "online": False},
                {"id": "salt-3", "name": "Ethan", "online": False},
            ],
        }
        three, welcome = await connect(http, "token-3")
        assert [p["online"] for p in welcome["peers"]] == [True, False]
        assert [p["online"] for p in (await expect(one, "presence"))["peers"]] == [False, True]
        await three.close()
        assert [p["online"] for p in (await expect(one, "presence"))["peers"]] == [False, False]

    run(test)


def test_one_speaker_at_a_time():
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        await expect(one, "presence")

        await one.send_json({"type": "talk"})
        await expect(one, "granted")
        assert (await expect(two, "talking"))["id"] == "salt-1"
        await two.send_json({"type": "talk"})
        assert (await expect(two, "busy"))["speaker"] == "salt-1"

        three, welcome = await connect(http, "token-3")
        assert welcome["speaker"] == "salt-1"

        await one.send_json({"type": "release"})
        await expect(two, "presence")
        await expect(two, "idle")
        await two.send_json({"type": "talk"})
        await expect(two, "granted")

    run(test)


def test_audio_reaches_only_the_other_walkies_in_the_channel():
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        three, _ = await connect(http, "token-3")
        other, _ = await connect(http, "token-other")
        for ws, count in ((one, 2), (two, 1)):
            for _ in range(count):
                await expect(ws, "presence")

        await two.send_bytes(frame(99))  # no grant: thrown away
        await one.send_json({"type": "talk"})
        await expect(one, "granted")
        sent = [frame(n) for n in range(50)]
        for f in sent:
            await one.send_bytes(f)
        await one.send_json({"type": "release"})
        for ws in (two, three):
            await expect(ws, "talking")
            assert [(await ws.receive(timeout=2)).data for _ in sent] == sent
            await expect(ws, "idle")
        await expect_nothing(one)
        await expect_nothing(other)

    run(test)


def test_long_turn_is_ended():
    async def test(http):
        one, _ = await connect(http, "token-1")
        await one.send_json({"type": "talk"})
        await expect(one, "granted")

        async def keep_talking():
            for n in range(1000):
                await one.send_bytes(frame(n))
                await asyncio.sleep(0.02)

        talking = asyncio.create_task(keep_talking())
        assert (await expect(one, "revoked"))["reason"] == "too_long"
        talking.cancel()

    run(test, max_talk_s=0.8, silent_s=0.4)


def test_silent_turn_is_ended():
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        await expect(one, "presence")
        await one.send_json({"type": "talk"})
        await expect(one, "granted")
        assert (await expect(one, "revoked"))["reason"] == "silent"
        await expect(two, "talking")
        await expect(two, "idle")

    run(test, silent_s=0.2)


def test_speaker_disconnecting_frees_the_channel():
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        await one.send_json({"type": "talk"})
        await expect(two, "talking")
        await one.close()
        await expect(two, "idle")
        await expect(two, "presence")
        await two.send_json({"type": "talk"})
        await expect(two, "granted")

    run(test)


def test_reconnecting_replaces_the_old_connection():
    async def test(http):
        two, _ = await connect(http, "token-2")
        old, _ = await connect(http, "token-1")
        await expect(two, "presence")
        await old.send_json({"type": "talk"})
        await expect(two, "talking")

        new, welcome = await connect(http, "token-1")
        assert welcome["speaker"] is None
        await expect(two, "idle")
        await expect_close(old, 4000)
        await expect_nothing(two)  # the old one leaving must not look like salt-1 going offline
        assert (await (await http.get("/healthz")).json())["connected"] == 2
        await new.send_json({"type": "talk"})
        await expect(new, "granted")

    run(test)


@pytest.mark.parametrize("bad", ["not json", "[]", "{}", '{"type":"dance"}', '{"type":["talk"]}', "[" * 1500])
def test_unknown_messages_get_an_error(bad):
    async def test(http):
        one, _ = await connect(http, "token-1")
        await one.send_str(bad)
        await expect(one, "error")
        await one.send_json({"type": "talk"})
        await expect(one, "granted")

    run(test)


@pytest.mark.parametrize("bad", [b"", b"\x01\x00\x00\x00", frame(0, codec=9), frame(0, size=1600)])
def test_bad_frames_are_not_forwarded(bad):
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        await expect(one, "presence")
        await one.send_json({"type": "talk"})
        await expect(one, "granted")
        await expect(two, "talking")
        await one.send_bytes(bad)
        await expect(one, "error")
        await expect_nothing(two)

    run(test)


def test_huge_message_closes_the_connection():
    async def test(http):
        one, _ = await connect(http, "token-1")
        await one.send_bytes(b"x" * 5000)
        await expect_close(one, 1009)

    run(test)


def test_message_flood_closes_the_connection():
    async def test(http):
        one, _ = await connect(http, "token-1")
        for _ in range(60):
            await one.send_json({"type": "talk"})
        await expect_close(one, 1008)

    run(test)


def test_audio_flood_is_limited():
    async def test(http):
        one, _ = await connect(http, "token-1")
        two, _ = await connect(http, "token-2")
        await one.send_json({"type": "talk"})
        await expect(two, "talking")
        for n in range(400):  # 400 x 1004 bytes: five times the burst allowance
            await one.send_bytes(frame(n, size=1000))
        await one.send_json({"type": "release"})
        received = 0
        while (await two.receive(timeout=2)).type == WSMsgType.BINARY:
            received += 1
        assert 20 <= received <= 120

    run(test)


def test_slow_walkie_skips_old_audio_but_keeps_messages():
    class StuckSocket:
        def __init__(self):
            self.sent = []
            self.unblock = asyncio.Event()

        async def send_bytes(self, data):
            await self.unblock.wait()
            self.sent.append(data)

        async def send_str(self, data):
            await self.unblock.wait()
            self.sent.append(json.loads(data)["type"])

    async def test():
        ws = StuckSocket()
        client = Client(DEVICES[0], ws, stale_s=0.2)
        client.send({"type": "talking"})
        for n in range(MAX_QUEUED + 50):
            client.send_audio(frame(n))
        client.send({"type": "idle"})
        await asyncio.sleep(0.3)
        client.send_audio(frame(7))  # queue full: dropped, and nothing blocks or raises
        ws.unblock.set()
        await asyncio.sleep(0.05)
        client.send_audio(frame(8))
        await asyncio.sleep(0.05)
        client.stop()
        assert ws.sent == ["talking", "idle", frame(8)]

    asyncio.run(test())


def test_shutdown_tells_the_walkies():
    async def main():
        http = TestClient(TestServer(create_app(Settings(devices=DEVICES))))
        await http.start_server()
        one, _ = await connect(http, "token-1")
        closing = asyncio.create_task(http.server.close())
        await expect_close(one, 1001)
        await closing
        await http.close()

    asyncio.run(main())


def test_healthz():
    async def test(http):
        assert await (await http.get("/healthz")).json() == {"status": "ok", "version": __version__, "connected": 0}
        await connect(http, "token-1")
        assert (await (await http.get("/healthz")).json())["connected"] == 1

    run(test)
