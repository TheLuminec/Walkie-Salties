"""Checks a running relay with simulated walkies, in real time.

    WALKIE_TOKENS=<token>,<token>[,...] python tools/relay_check.py ws://127.0.0.1:8002/ws

The tokens must belong to devices in one channel, and those walkies must be switched off.
Needs aiohttp (server/requirements.txt).
"""

import argparse
import asyncio
import json
import os
import struct
import sys
import time

import aiohttp

FRAME_S = 0.04  # 40 ms of 16 kHz audio per frame
FRAME_BYTES = 324  # IMA ADPCM: 4 bytes of state + 320 bytes of samples


class Walkie:
    def __init__(self, ws, welcome):
        self.ws = ws
        self.id = welcome["id"]
        self.peers = welcome["peers"]
        self.messages = asyncio.Queue()
        self.audio = []  # (arrival time, frame)
        self.reader = asyncio.create_task(self.read())

    async def read(self):
        async for m in self.ws:
            if m.type == aiohttp.WSMsgType.BINARY:
                self.audio.append((time.perf_counter(), m.data))
            elif m.type == aiohttp.WSMsgType.TEXT:
                data = json.loads(m.data)
                if data["type"] == "presence":
                    self.peers = data["peers"]
                else:
                    self.messages.put_nowait(data)

    async def expect(self, kind):
        data = await asyncio.wait_for(self.messages.get(), 5)
        if data["type"] != kind:
            raise AssertionError(f"{self.id}: expected {kind}, got {data}")


async def check(url: str, tokens: list[str], seconds: float) -> bool:
    latencies, lost, sent_total = [], 0, 0
    async with aiohttp.ClientSession() as session:
        walkies = []
        for token in tokens:
            ws = await session.ws_connect(url, headers={"Authorization": f"Bearer {token}"})
            walkies.append(Walkie(ws, await ws.receive_json(timeout=5)))
        await asyncio.sleep(0.5)
        for w in walkies:
            online = {p["id"] for p in w.peers if p["online"]}
            missing = {o.id for o in walkies if o is not w} - online
            if missing:
                raise AssertionError(f"{w.id} can't see {', '.join(sorted(missing))}. Same channel?")
        print(f"{len(walkies)} walkies connected: {', '.join(w.id for w in walkies)}")

        for speaker in walkies:
            others = [w for w in walkies if w is not speaker]
            await speaker.ws.send_json({"type": "talk"})
            await speaker.expect("granted")
            for w in others:
                await w.expect("talking")
            await others[0].ws.send_json({"type": "talk"})
            await others[0].expect("busy")

            sent = []
            start = time.perf_counter()
            for seq in range(int(seconds / FRAME_S)):
                await asyncio.sleep(max(0, start + seq * FRAME_S - time.perf_counter()))
                frame = struct.pack("<BBH", 1, 0, seq) + os.urandom(FRAME_BYTES)
                sent.append((time.perf_counter(), frame))
                await speaker.ws.send_bytes(frame)
            await speaker.ws.send_json({"type": "release"})

            for w in others:
                await w.expect("idle")
                arrived = {data: at for at, data in w.audio}
                delays = [arrived[f] - at for at, f in sent if f in arrived]
                latencies += delays
                lost += len(sent) - len(delays)
                sent_total += len(sent)
                order = [data for _, data in w.audio]
                if order != [f for _, f in sent if f in arrived]:
                    raise AssertionError(f"{w.id} got frames out of order or changed")
                w.audio.clear()
            print(f"  {speaker.id} talked for {seconds:g} s and {len(others)} heard it")

        for w in walkies:
            await w.ws.close()

    latencies.sort()
    pick = lambda q: 1000 * latencies[min(len(latencies) - 1, int(q * len(latencies)))]
    print(f"frames lost: {lost} of {sent_total}")
    print(f"delay through the relay: median {pick(0.5):.1f} ms, 95% {pick(0.95):.1f} ms, worst {pick(1):.1f} ms")
    return lost == 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("url")
    parser.add_argument("--seconds", type=float, default=3, help="how long each walkie talks")
    args = parser.parse_args()
    tokens = [t for t in os.environ.get("WALKIE_TOKENS", "").replace("\n", ",").split(",") if t]
    if len(tokens) < 2:
        print("Put at least two device tokens in WALKIE_TOKENS.", file=sys.stderr)
        return 2
    try:
        ok = asyncio.run(check(args.url, tokens, args.seconds))
    except (AssertionError, aiohttp.ClientError, asyncio.TimeoutError, OSError) as e:
        print(f"FAIL: {e or type(e).__name__}", file=sys.stderr)
        return 1
    print("PASS" if ok else "FAIL: frames were lost")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
