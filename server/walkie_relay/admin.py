"""The admin page: /admin shows health and who is connected. Read-only.

It sits behind a Cloudflare Access login, and the relay checks Access's signed token itself, so the page
stays closed if the Access rule is ever missing or wrong. The service has no outbound network, so a
timer (deploy/walkie-relay-jwks.service) downloads the team's signing keys into a file that is read here.

Everything, including the page's own API and files, lives under /admin so the Access login covers it.
"""

import json
import logging
import os
import time
from pathlib import Path

import jwt
from aiohttp import web

from . import __version__
from .config import Settings

log = logging.getLogger("walkie_relay")

STATIC = Path(__file__).parent / "static"
HEADERS = {
    "Cache-Control": "no-store",
    "Content-Security-Policy": "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; "
    "base-uri 'none'; form-action 'none'; frame-ancestors 'none'",
    "X-Content-Type-Options": "nosniff",
    "Referrer-Policy": "no-referrer",
}


class AccessVerifier:
    """Checks a Cloudflare Access token against the signing keys in a file."""

    def __init__(self, team_domain: str, aud: str, jwks_file: str):
        self.aud = aud
        self.issuer = f"https://{team_domain}"
        self.jwks_file = jwks_file
        self._keys: dict[str, object] = {}
        self._mtime = 0.0
        self._checked = 0.0

    def _load(self) -> None:
        now = time.monotonic()
        if self._checked and now - self._checked < 30:
            return
        self._checked = now
        try:
            mtime = os.path.getmtime(self.jwks_file)
            if mtime == self._mtime:
                return
            with open(self.jwks_file, encoding="utf-8") as f:
                data = json.load(f)
            keys = {}
            for k in data.get("keys", []):
                if k.get("kty") == "RSA" and k.get("kid"):
                    keys[k["kid"]] = jwt.PyJWK.from_dict(k).key
            self._keys, self._mtime = keys, mtime
            log.info("loaded %d Access signing keys", len(keys))
        except (OSError, ValueError, AttributeError, jwt.PyJWTError) as e:
            log.warning("can't read the Access keys from %s: %s", self.jwks_file, e)

    def verify(self, token: str) -> dict:
        """The token's claims, or jwt.PyJWTError."""
        self._load()
        key = self._keys.get(jwt.get_unverified_header(token).get("kid"))
        if key is None:
            raise jwt.InvalidTokenError("unknown signing key")
        return jwt.decode(
            token,
            key,
            algorithms=["RS256"],
            audience=self.aud,
            issuer=self.issuer,
            options={"require": ["exp", "iat", "aud", "iss"]},
        )


def add_admin_routes(app: web.Application, relay) -> None:
    settings: Settings = relay.settings
    configured = bool(settings.access_team_domain and settings.access_aud)
    verifier = (
        AccessVerifier(settings.access_team_domain, settings.access_aud, settings.access_jwks_file)
        if configured
        else None
    )
    if configured:
        log.info("admin page on, behind Cloudflare Access (%s)", settings.access_team_domain)
    else:
        log.info("admin page off: WALKIE_ACCESS_TEAM_DOMAIN and WALKIE_ACCESS_AUD are not set")

    def who(request: web.Request) -> str:
        """The signed-in email, or an HTTP error. Every admin route calls this first."""
        source = request.headers.get("CF-Connecting-IP", request.remote or "?")[:45]
        if verifier is None:
            raise web.HTTPServiceUnavailable(text="the admin page is not set up on this server\n", headers=HEADERS)
        token = request.headers.get("Cf-Access-Jwt-Assertion") or request.cookies.get("CF_Authorization")
        if not token:
            relay.note("admin_refused", address=source, reason="no Access token")
            raise web.HTTPForbidden(text="sign in through Cloudflare Access\n", headers=HEADERS)
        try:
            claims = verifier.verify(token)
        except jwt.PyJWTError as e:
            relay.note("admin_refused", address=source, reason=type(e).__name__)
            log.warning("refused an admin request from %r: %s", source, e)
            raise web.HTTPForbidden(text="that Access token is not valid here\n", headers=HEADERS) from e
        email = str(claims.get("email", "")).lower()
        if settings.admin_emails and email not in settings.admin_emails:
            relay.note("admin_refused", address=source, reason="email not allowed")
            log.warning("refused an admin request from %r: %r is not in WALKIE_ADMIN_EMAILS", source, email)
            raise web.HTTPForbidden(text="this account may not open the admin page\n", headers=HEADERS)
        return email

    def file(name: str, content_type: str):
        async def handler(request: web.Request) -> web.Response:
            who(request)
            return web.Response(body=(STATIC / name).read_bytes(), content_type=content_type, charset="utf-8", headers=HEADERS)

        return handler

    async def status(request: web.Request) -> web.Response:
        email = who(request)
        data = relay.status()
        data.update(status="ok", version=__version__, viewer=email)
        return web.json_response(data, headers=HEADERS)

    async def slash(request: web.Request) -> web.Response:
        who(request)
        raise web.HTTPFound("/admin")

    app.router.add_get("/admin", file("admin.html", "text/html"))
    app.router.add_get("/admin/", slash)
    app.router.add_get("/admin/admin.js", file("admin.js", "text/javascript"))
    app.router.add_get("/admin/admin.css", file("admin.css", "text/css"))
    app.router.add_get("/admin/api/status", status)
