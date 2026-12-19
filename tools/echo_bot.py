"""A pretend walkie that repeats whatever it hears. Lets you test one real walkie on its own.

    WALKIE_TOKENS=<token> python tools/echo_bot.py ws://127.0.0.1:8002/ws

Use a token from a spare device in the same channel. Talk, release the button, and it talks back.
Needs aiohttp (server/requirements.txt). Ctrl+C stops it.
"""

import asyncio
import json
import os
import sys

import aiohttp

FRAME_S = 0.04


async def echo(url: str, token: str) -> None:
    async with aiohttp.ClientSession() as session:
        async with session.ws_connect(url, headers={"Authorization": f"Bearer {token}"}) as ws:
            heard, playing = [], None

            async def play(frames):
                start = asyncio.get_running_loop().time()
                for n, frame in enumerate(frames):
                    await asyncio.sleep(max(0, start + n * FRAME_S - asyncio.get_running_loop().time()))
                    await ws.send_bytes(frame)
                await ws.send_json({"type": "release"})
                print("done", flush=True)

            async for message in ws:
                if message.type == aiohttp.WSMsgType.BINARY:
                    heard.append(message.data)
                    continue
                data = json.loads(message.data)
                if data["type"] == "welcome":
                    print(f"connected as {data['id']}. Talk to me.", flush=True)
                elif data["type"] == "talking":
                    heard = []
                elif data["type"] == "idle" and heard:
                    print(f"heard {len(heard) * FRAME_S:.1f} s from a walkie, repeating it", flush=True)
                    await asyncio.sleep(0.5)
                    await ws.send_json({"type": "talk"})
                elif data["type"] == "granted":
                    playing = asyncio.create_task(play(heard))
                elif data["type"] in ("busy", "revoked") and playing:
                    playing.cancel()
            print(f"disconnected ({ws.close_code})")


def main() -> int:
    token = os.environ.get("WALKIE_TOKENS", "").split(",")[0].strip()
    if len(sys.argv) != 2 or not token:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        asyncio.run(echo(sys.argv[1], token))
    except KeyboardInterrupt:
        pass
    except (aiohttp.ClientError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
