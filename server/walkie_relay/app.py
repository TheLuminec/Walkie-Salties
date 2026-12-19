"""The HTTP side: /ws for the walkies and /healthz for monitoring."""

import asyncio
import contextlib
import logging

from aiohttp import WSMsgType, web

from . import __version__
from .admin import add_admin_routes
from .config import Device, Settings, hash_token
from .relay import Client, Relay

log = logging.getLogger("walkie_relay")

RELAY = web.AppKey("relay", Relay)


def authenticate(request: web.Request, relay: Relay) -> Device | None:
    scheme, _, token = request.headers.get("Authorization", "").partition(" ")
    if scheme.lower() != "bearer" or not token:
        return None
    # Looking up the hash, not the token, leaves nothing useful to a timing attack.
    return relay.devices_by_hash.get(hash_token(token.strip()))


async def websocket(request: web.Request) -> web.StreamResponse:
    relay = request.app[RELAY]
    device = authenticate(request, relay)
    # The proxy connects from localhost, so its header has the real address.
    source = request.headers.get("CF-Connecting-IP", request.remote or "?")[:45]
    if device is None:
        relay.note("rejected", address=source)
        log.warning("rejected a connection from %.45r", source)
        raise web.HTTPUnauthorized(text="bad or missing token\n")

    ws = web.WebSocketResponse(
        heartbeat=relay.settings.heartbeat_s,
        max_msg_size=2048,
        compress=False,  # audio doesn't compress, and the ESP32 has better things to do
        writer_limit=4096,
    )
    await ws.prepare(request)
    if request.transport:
        # Keep little audio in the socket buffer, so a slow walkie drops frames and doesn't lag.
        request.transport.set_write_buffer_limits(high=8192)

    client = Client(device, ws, relay.settings.stale_s, source)
    relay.attach(client)
    try:
        async for message in ws:
            if message.type == WSMsgType.BINARY:
                relay.handle_audio(client, message.data)
            elif message.type == WSMsgType.TEXT:
                relay.handle_text(client, message.data)
    finally:
        relay.detach(client)
    return ws


async def healthz(request: web.Request) -> web.Response:
    return web.json_response({"status": "ok", "version": __version__, "connected": request.app[RELAY].connected})


def create_app(settings: Settings) -> web.Application:
    app = web.Application()
    relay = app[RELAY] = Relay(settings)
    app.router.add_get("/ws", websocket)
    app.router.add_get("/healthz", healthz)
    add_admin_routes(app, relay)

    async def background(_: web.Application):
        task = asyncio.create_task(relay.watch_turns())
        yield
        task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await task

    async def shutdown(_: web.Application) -> None:
        await relay.close_all()

    app.cleanup_ctx.append(background)
    app.on_shutdown.append(shutdown)
    return app
