"""Who is connected, who is talking, and passing audio on.

Everything runs on one asyncio event loop and no method here awaits while it changes
shared state, so there are no locks.
"""

import asyncio
import json
import logging
import time
from collections import deque

from aiohttp import web

from .config import Device, Settings

log = logging.getLogger("walkie_relay")

HEADER_BYTES = 4
MAX_FRAME_BYTES = 1500
CODECS = {1, 2}  # IMA ADPCM, PCM

MAX_QUEUED = 100  # audio is dropped beyond this many waiting messages
MAX_QUEUED_CONTROL = 200  # the connection is hopeless beyond this many
MAX_EVENTS = 100  # recent connects, disconnects, turns and refusals kept for the admin page

CLOSE_REPLACED = 4000
CLOSE_POLICY = 1008
CLOSE_GOING_AWAY = 1001


class RateLimit:
    """Token bucket."""

    def __init__(self, per_second: float, burst: float):
        self.per_second = per_second
        self.burst = burst
        self.level = burst
        self.updated = time.monotonic()

    def allow(self, cost: float = 1) -> bool:
        now = time.monotonic()
        self.level = min(self.burst, self.level + (now - self.updated) * self.per_second)
        self.updated = now
        if self.level < cost:
            return False
        self.level -= cost
        return True


class Client:
    """One connection and its queue of outgoing messages: a walkie, or a listener on the admin page.

    The queue means a walkie with bad WiFi never slows down the others.
    """

    def __init__(self, device: Device | None, ws: web.WebSocketResponse, stale_s: float, address: str = ""):
        self.device = device  # None for a listener
        self.ws = ws
        self.stale_s = stale_s
        self.address = address  # shown on the admin page
        self.connected_at = time.time()
        self.audio_rate = RateLimit(40_000, 80_000)
        self.control_rate = RateLimit(10, 30)
        self.dropped = 0
        self._queue: deque[tuple[float, str | bytes]] = deque()
        self._ready = asyncio.Event()
        self._writer = asyncio.create_task(self._write())

    def send(self, message: dict) -> None:
        if len(self._queue) >= MAX_QUEUED_CONTROL:
            self.close(CLOSE_POLICY, "too slow")
            return
        self._queue.append((time.monotonic(), json.dumps(message, separators=(",", ":"))))
        self._ready.set()

    def send_audio(self, frame: bytes) -> None:
        if len(self._queue) >= MAX_QUEUED:
            self.dropped += 1
            return
        self._queue.append((time.monotonic(), frame))
        self._ready.set()

    async def _write(self) -> None:
        try:
            while True:
                await self._ready.wait()
                self._ready.clear()
                while self._queue:
                    queued_at, message = self._queue.popleft()
                    if isinstance(message, str):
                        await self.ws.send_str(message)
                    elif time.monotonic() - queued_at > self.stale_s:
                        self.dropped += 1
                    else:
                        await self.ws.send_bytes(message)
        except ConnectionError:
            pass  # the reading side notices too, and cleans up

    def close(self, code: int, reason: str) -> None:
        self._writer.cancel()
        task = asyncio.create_task(self.ws.close(code=code, message=reason.encode()))
        _closing.add(task)
        task.add_done_callback(_closing.discard)

    def stop(self) -> None:
        self._writer.cancel()


_closing: set[asyncio.Task] = set()  # keeps the close tasks from being garbage-collected


class Channel:
    """A group of walkies that hear each other. One may talk at a time."""

    def __init__(self, name: str, devices: list[Device], note=None):
        self.name = name
        self.devices = devices
        self.note = note or (lambda kind, **fields: None)  # the relay's event list, for the admin page
        self.clients: dict[str, Client] = {}
        self.listeners: set[Client] = set()  # admin pages: they hear everything and never talk
        self.speaker: Client | None = None
        self.talk_started = 0.0
        self.last_audio = 0.0

    def peers(self, client: Client) -> list[dict]:
        return [
            {"id": d.id, "name": d.name, "online": d.id in self.clients}
            for d in self.devices
            if d.id != client.device.id
        ]

    def others(self, client: Client) -> list[Client]:
        return [c for c in self.clients.values() if c is not client]

    def send_presence(self, but: Client | None = None) -> None:
        for client in self.clients.values():
            if client is not but:
                client.send({"type": "presence", "peers": self.peers(client)})

    def start_talking(self, client: Client) -> None:
        if self.speaker is client:
            client.send({"type": "granted"})
            return
        if self.speaker is not None:
            client.send({"type": "busy", "speaker": self.speaker.device.id})
            return
        self.speaker = client
        self.talk_started = self.last_audio = time.monotonic()
        client.send({"type": "granted"})
        for other in self.others(client):
            other.send({"type": "talking", "id": client.device.id})
        for listener in self.listeners:
            listener.send({"type": "talking", "id": client.device.id})
        log.info("%s started talking in %s", client.device.id, self.name)

    def stop_talking(self, client: Client, revoked: str | None = None) -> None:
        if self.speaker is not client:
            return
        self.speaker = None
        if revoked:
            client.send({"type": "revoked", "reason": revoked})
        for other in self.others(client):
            other.send({"type": "idle"})
        for listener in self.listeners:
            listener.send({"type": "idle"})
        seconds = time.monotonic() - self.talk_started
        self.note("talked", id=client.device.id, seconds=round(seconds, 1), ended=revoked or "released")
        log.info("%s stopped talking after %.1f s%s", client.device.id, seconds, f" ({revoked})" if revoked else "")

    def relay_audio(self, client: Client, frame: bytes) -> None:
        if self.speaker is not client:
            return  # no grant, or the turn has just ended
        self.last_audio = time.monotonic()
        for other in self.others(client):
            other.send_audio(frame)
        for listener in self.listeners:
            listener.send_audio(frame)


class Relay:
    def __init__(self, settings: Settings):
        self.settings = settings
        self.devices_by_hash = {d.token_sha256: d for d in settings.devices}
        self.started = time.time()
        self.events: deque[dict] = deque(maxlen=MAX_EVENTS)  # newest last; memory only, gone on restart
        self.last_seen: dict[str, float] = {}  # device id -> when it last disconnected
        self.channels: dict[str, Channel] = {}
        for d in settings.devices:
            self.channels.setdefault(d.channel, Channel(d.channel, [], self.note)).devices.append(d)

    def note(self, kind: str, **fields) -> None:
        self.events.append({"t": round(time.time(), 1), "kind": kind, **fields})

    def status(self) -> dict:
        """Everything the admin page shows. No tokens or hashes."""
        channels = []
        for channel in self.channels.values():
            devices = []
            for d in channel.devices:
                client = channel.clients.get(d.id)
                devices.append(
                    {
                        "id": d.id,
                        "name": d.name,
                        "online": client is not None,
                        "talking": client is not None and channel.speaker is client,
                        "connected_at": client.connected_at if client else None,
                        "address": client.address if client else None,
                        "dropped": client.dropped if client else None,
                        "last_seen": self.last_seen.get(d.id),
                    }
                )
            channels.append(
                {
                    "name": channel.name,
                    "speaker": channel.speaker.device.id if channel.speaker else None,
                    "listeners": len(channel.listeners),
                    "devices": devices,
                }
            )
        return {
            "started": self.started,
            "now": time.time(),
            "connected": self.connected,
            "registered": len(self.settings.devices),
            "max_talk_s": self.settings.max_talk_s,
            "channels": channels,
            "events": list(self.events)[::-1],
        }

    @property
    def connected(self) -> int:
        return sum(len(c.clients) for c in self.channels.values())

    def attach(self, client: Client) -> None:
        channel = self.channels[client.device.channel]
        old = channel.clients.get(client.device.id)
        if old:
            channel.stop_talking(old)
            old.close(CLOSE_REPLACED, "replaced by a new connection")
        channel.clients[client.device.id] = client
        client.send(
            {
                "type": "welcome",
                "id": client.device.id,
                "name": client.device.name,
                "channel": channel.name,
                "max_talk_s": self.settings.max_talk_s,
                "speaker": channel.speaker.device.id if channel.speaker else None,
                "peers": channel.peers(client),
            }
        )
        if not old:
            channel.send_presence(but=client)
        self.note("connected", id=client.device.id, address=client.address, replaced=bool(old))
        log.info("%s connected%s", client.device.id, " (replaced its old connection)" if old else "")

    def detach(self, client: Client) -> None:
        client.stop()
        channel = self.channels[client.device.channel]
        if channel.clients.get(client.device.id) is not client:
            return  # already replaced
        channel.stop_talking(client)
        del channel.clients[client.device.id]
        channel.send_presence()
        self.last_seen[client.device.id] = time.time()
        self.note("disconnected", id=client.device.id, dropped=client.dropped)
        log.info("%s disconnected, %d frames dropped", client.device.id, client.dropped)

    def listen(self, channel: Channel, client: Client, email: str) -> None:
        channel.listeners.add(client)
        speaker = channel.speaker.device.id if channel.speaker else None
        client.send({"type": "listening", "channel": channel.name, "speaker": speaker})
        self.note("listening", email=email, channel=channel.name)
        log.info("%r started listening to %s", email, channel.name)

    def stop_listening(self, channel: Channel, client: Client, email: str) -> None:
        client.stop()
        channel.listeners.discard(client)
        seconds = round(time.time() - client.connected_at, 1)
        self.note("listened", email=email, channel=channel.name, seconds=seconds)
        log.info("%r stopped listening to %s after %.1f s", email, channel.name, seconds)

    def handle_text(self, client: Client, text: str) -> None:
        if not client.control_rate.allow():
            log.warning("%s sent too many messages", client.device.id)
            client.close(CLOSE_POLICY, "too many messages")
            return
        try:
            message = json.loads(text)
            kind = message.get("type") if isinstance(message, dict) else None
        except (ValueError, RecursionError):
            kind = None
        channel = self.channels[client.device.channel]
        if kind == "talk":
            channel.start_talking(client)
        elif kind == "release":
            channel.stop_talking(client)
        else:
            client.send({"type": "error", "reason": "unknown message"})

    def handle_audio(self, client: Client, frame: bytes) -> None:
        if not client.audio_rate.allow(len(frame)):
            client.dropped += 1
            return
        if not HEADER_BYTES < len(frame) <= MAX_FRAME_BYTES or frame[0] not in CODECS:
            client.send({"type": "error", "reason": "bad audio frame"})
            return
        self.channels[client.device.channel].relay_audio(client, frame)

    def end_overdue_turns(self) -> None:
        now = time.monotonic()
        for channel in self.channels.values():
            if not channel.speaker:
                continue
            if now - channel.talk_started > self.settings.max_talk_s:
                channel.stop_talking(channel.speaker, revoked="too_long")
            elif now - channel.last_audio > self.settings.silent_s:
                channel.stop_talking(channel.speaker, revoked="silent")

    async def watch_turns(self) -> None:
        while True:
            await asyncio.sleep(min(0.5, self.settings.silent_s / 4))
            self.end_overdue_turns()

    async def close_all(self) -> None:
        clients = [c for channel in self.channels.values() for c in (*channel.clients.values(), *channel.listeners)]
        for client in clients:
            client.stop()
        await asyncio.gather(
            *(c.ws.close(code=CLOSE_GOING_AWAY, message=b"server restarting") for c in clients),
            return_exceptions=True,
        )
