"""The admin page: closed unless Cloudflare Access's signed token checks out, and what it shows."""

import asyncio
import json
import time

import jwt
import pytest
from aiohttp import WSServerHandshakeError
from aiohttp.test_utils import TestClient, TestServer
from cryptography.hazmat.primitives.asymmetric import rsa

from walkie_relay.admin import AccessVerifier
from walkie_relay.app import create_app
from walkie_relay.config import Device, Settings, hash_token, load_settings

TEAM = "example-team.cloudflareaccess.com"
AUD = "a" * 64
DEVICES = (
    Device("salt-1", "Caleb", "main", hash_token("token-1")),
    Device("salt-2", "Zach", "main", hash_token("token-2")),
    Device("other-1", "Elsewhere", "other", hash_token("token-other")),
)
PATHS = [
    "/admin",
    "/admin/",
    "/admin/admin.js",
    "/admin/listen.js",
    "/admin/lame.js",
    "/admin/admin.css",
    "/admin/api/status",
    "/admin/api/listen?channel=main",
]


@pytest.fixture(scope="module")
def keys():
    return {kid: rsa.generate_private_key(public_exponent=65537, key_size=2048) for kid in ("k1", "k2", "stranger")}


@pytest.fixture
def jwks_file(tmp_path, keys):
    path = tmp_path / "access-jwks.json"
    public = []
    for kid in ("k1", "k2"):  # "stranger" signs tokens but is not one of the team's keys
        jwk = json.loads(jwt.algorithms.RSAAlgorithm.to_jwk(keys[kid].public_key()))
        public.append({**jwk, "kid": kid})
    path.write_text(json.dumps({"keys": public}))
    return path


def token(keys, kid="k1", alg="RS256", **changes):
    now = int(time.time())
    claims = {"aud": [AUD], "iss": f"https://{TEAM}", "iat": now - 5, "exp": now + 300, "email": "owner@example.com"}
    claims.update(changes)
    claims = {k: v for k, v in claims.items() if v is not None}
    return jwt.encode(claims, keys[kid], algorithm=alg, headers={"kid": kid})


def run(test, jwks_file=None, **settings):
    async def main():
        if jwks_file is not None:
            settings.setdefault("access_team_domain", TEAM)
            settings.setdefault("access_aud", AUD)
            settings["access_jwks_file"] = str(jwks_file)
        app = create_app(Settings(devices=DEVICES, **settings))
        async with TestClient(TestServer(app)) as http:
            await asyncio.wait_for(test(http), 20)

    asyncio.run(main())


def get(http, path, tok=None, cookie=None):
    headers = {}
    if tok:
        headers["Cf-Access-Jwt-Assertion"] = tok
    if cookie:
        headers["Cookie"] = f"CF_Authorization={cookie}"
    return http.get(path, headers=headers, allow_redirects=False)


def test_admin_is_off_until_access_is_configured(keys, jwks_file):
    async def test(http):
        for path in PATHS:
            assert (await get(http, path, token(keys))).status == 503, path
        assert (await http.get("/healthz")).status == 200

    run(test)  # no Access settings
    run(test, jwks_file, access_aud="")  # only half of them


def test_admin_needs_a_token_on_every_path(keys, jwks_file):
    async def test(http):
        for path in PATHS:
            assert (await get(http, path)).status == 403, path
            assert (await get(http, path, "not-a-token")).status == 403, path

    run(test, jwks_file)


def test_admin_refuses_tokens_that_are_not_for_it(keys, jwks_file):
    bad = {
        "another application's audience": token(keys, aud=["b" * 64]),
        "another team": token(keys, iss="https://other.cloudflareaccess.com"),
        "expired": token(keys, iat=int(time.time()) - 900, exp=int(time.time()) - 600),
        "no expiry": token(keys, exp=None),
        "no audience": token(keys, aud=None),
        "signed by a key that is not the team's": token(keys, kid="stranger"),
        "signed by a stranger claiming a team key id": jwt.encode(
            {"aud": [AUD], "iss": f"https://{TEAM}", "iat": int(time.time()), "exp": int(time.time()) + 300},
            keys["stranger"],
            algorithm="RS256",
            headers={"kid": "k1"},
        ),
        "unsigned": jwt.encode(
            {"aud": [AUD], "iss": f"https://{TEAM}", "iat": int(time.time()), "exp": int(time.time()) + 300},
            None,
            algorithm="none",
            headers={"kid": "k1"},
        ),
        "symmetric, keyed with the public key id": jwt.encode(
            {"aud": [AUD], "iss": f"https://{TEAM}", "iat": int(time.time()), "exp": int(time.time()) + 300},
            "k1-used-as-a-shared-secret-padded-to-32-bytes",
            algorithm="HS256",
            headers={"kid": "k1"},
        ),
    }

    async def test(http):
        for why, tok in bad.items():
            assert (await get(http, "/admin/api/status", tok)).status == 403, why
            assert (await get(http, "/admin", cookie=tok)).status == 403, why
        events = (await (await get(http, "/admin/api/status", token(keys))).json())["events"]
        assert sum(e["kind"] == "admin_refused" for e in events) == 2 * len(bad)

    run(test, jwks_file)


def test_admin_opens_with_a_valid_token_from_header_or_cookie(keys, jwks_file):
    async def test(http):
        page = await get(http, "/admin", token(keys))
        assert page.status == 200 and page.content_type == "text/html"
        html = await page.text()
        assert "/admin/admin.js" in html and "/admin/admin.css" in html
        assert "default-src 'none'" in page.headers["Content-Security-Policy"]
        assert page.headers["Cache-Control"] == "no-store"
        assert (await get(http, "/admin/admin.js", token(keys, kid="k2"))).content_type == "text/javascript"
        assert (await get(http, "/admin/admin.css", cookie=token(keys))).content_type == "text/css"
        slash = await get(http, "/admin/", token(keys))
        assert slash.status == 302 and slash.headers["Location"] == "/admin"

    run(test, jwks_file)


def test_the_page_only_uses_paths_under_admin():
    """Anything outside /admin is not behind the Access login, so the page could not load it."""
    from walkie_relay.admin import STATIC

    html = (STATIC / "admin.html").read_text()
    js = (STATIC / "admin.js").read_text()
    listen = (STATIC / "listen.js").read_text()
    assert 'const API = "/admin/api/status"' in js
    assert '"/admin/api/listen?channel="' in listen and 'script.src = "/admin/lame.js"' in listen
    assert "innerHTML" not in js + listen  # device names are shown as text, never as markup
    for line in html.splitlines():
        for attr in ("href=", "src="):
            if attr in line:
                assert f'{attr}"/admin/' in line, line
    assert "<script>" not in html and "style=" not in html  # the content policy forbids inline code


def test_admin_emails_narrow_who_may_look(keys, jwks_file):
    async def test(http):
        assert (await get(http, "/admin/api/status", token(keys, email="Owner@Example.com"))).status == 200
        assert (await get(http, "/admin/api/status", token(keys, email="guest@example.com"))).status == 403
        assert (await get(http, "/admin/api/status", token(keys, email=None))).status == 403

    run(test, jwks_file, admin_emails=("owner@example.com",))


def test_status_shows_who_is_connected_and_never_a_token(keys, jwks_file):
    async def test(http):
        ws = await http.ws_connect(
            "/ws", headers={"Authorization": "Bearer token-1", "CF-Connecting-IP": "203.0.113.7"}
        )
        await ws.receive_json(timeout=2)
        bad = await http.get("/ws", headers={"Authorization": "Bearer wrong", "CF-Connecting-IP": "198.51.100.9"})
        assert bad.status == 401
        await ws.send_json({"type": "talk"})
        assert (await ws.receive_json(timeout=2))["type"] == "granted"

        response = await get(http, "/admin/api/status", token(keys))
        text = await response.text()
        data = json.loads(text)
        assert data["status"] == "ok" and data["connected"] == 1 and data["registered"] == 3
        assert data["viewer"] == "owner@example.com"
        main = next(c for c in data["channels"] if c["name"] == "main")
        assert main["speaker"] == "salt-1"
        caleb, zach = main["devices"]
        assert caleb["online"] and caleb["talking"] and caleb["address"] == "203.0.113.7"
        assert caleb["name"] == "Caleb" and caleb["dropped"] == 0 and caleb["connected_at"] <= data["now"]
        assert not zach["online"] and zach["address"] is None and zach["last_seen"] is None
        kinds = [e["kind"] for e in data["events"]]
        assert kinds == ["rejected", "connected"]  # newest first
        assert data["events"][0]["address"] == "198.51.100.9"
        for secret in ("token-1", "token-2", hash_token("token-1"), "token_sha256"):
            assert secret not in text

        await ws.send_json({"type": "release"})
        await ws.close()
        await asyncio.sleep(0.1)
        data = await (await get(http, "/admin/api/status", token(keys))).json()
        caleb = data["channels"][0]["devices"][0]
        assert data["connected"] == 0 and not caleb["online"] and caleb["last_seen"] is not None
        assert [e["kind"] for e in data["events"]][:2] == ["disconnected", "talked"]
        assert data["events"][1]["ended"] == "released"

    run(test, jwks_file)


async def walkie(http, tok):
    ws = await http.ws_connect("/ws", headers={"Authorization": f"Bearer {tok}"})
    await ws.receive_json(timeout=2)
    return ws


def listen(http, tok, channel="main", origin=None):
    here = f"http://{http.host}:{http.port}"
    return http.ws_connect(
        f"/admin/api/listen?channel={channel}", headers={"Cf-Access-Jwt-Assertion": tok}, origin=origin or here
    )


def test_a_listener_hears_its_channel_and_nothing_else(keys, jwks_file):
    async def test(http):
        caleb, zach, other = [await walkie(http, t) for t in ("token-1", "token-2", "token-other")]
        ear = await listen(http, token(keys))
        assert await ear.receive_json(timeout=2) == {"type": "listening", "channel": "main", "speaker": None}

        for ws in (other, caleb):  # the other channel talks first, and must not be heard
            await ws.send_json({"type": "talk"})
            while (await ws.receive_json(timeout=2))["type"] != "granted":
                pass
            await ws.send_bytes(bytes([1, 0, 7 if ws is caleb else 9, 0]) + bytes(324))
        assert await ear.receive_json(timeout=2) == {"type": "talking", "id": "salt-1"}
        assert await ear.receive_bytes(timeout=2) == bytes([1, 0, 7, 0]) + bytes(324)

        late = await listen(http, token(keys))  # joins in the middle of a turn
        assert (await late.receive_json(timeout=2))["speaker"] == "salt-1"
        data = await (await get(http, "/admin/api/status", token(keys))).json()
        assert [c["listeners"] for c in data["channels"]] == [2, 0]
        assert data["connected"] == 3  # listeners are not walkies

        await caleb.send_json({"type": "release"})
        assert await ear.receive_json(timeout=2) == {"type": "idle"}
        await ear.close()
        await late.close()
        await asyncio.sleep(0.1)
        data = await (await get(http, "/admin/api/status", token(keys))).json()
        assert [c["listeners"] for c in data["channels"]] == [0, 0]
        events = [(e["kind"], e.get("email")) for e in data["events"]]
        assert events.count(("listening", "owner@example.com")) == 2
        assert events.count(("listened", "owner@example.com")) == 2

    run(test, jwks_file)


def test_a_listener_cannot_talk(keys, jwks_file):
    async def test(http):
        caleb = await walkie(http, "token-1")
        ear = await listen(http, token(keys))
        await ear.receive_json(timeout=2)
        await ear.send_json({"type": "talk"})
        assert (await ear.receive(timeout=2)).type.name in ("CLOSE", "CLOSED", "CLOSING")
        with pytest.raises(asyncio.TimeoutError):
            await caleb.receive(timeout=0.2)

    run(test, jwks_file)


def test_listening_is_refused_from_other_sites_and_without_a_login(keys, jwks_file):
    async def status_of(http, tok, **kwargs):
        with pytest.raises(WSServerHandshakeError) as e:
            await listen(http, tok, **kwargs)
        return e.value.status

    async def test(http):
        here = f"http://{http.host}:{http.port}"
        assert await status_of(http, "not-a-token") == 403
        assert await status_of(http, token(keys, email="guest@example.com")) == 403
        for origin in ("https://evil.example", "null", here + ".evil.example", "https://evil.example/" + here):
            assert await status_of(http, token(keys), origin=origin) == 403, origin
        no_origin = await get(http, "/admin/api/listen?channel=main", token(keys))
        assert no_origin.status == 403
        assert await status_of(http, token(keys), channel="nope") == 404

    run(test, jwks_file, admin_emails=("owner@example.com",))


def test_listening_ends_when_the_login_runs_out(keys, jwks_file):
    async def test(http):
        ear = await listen(http, token(keys, exp=int(time.time()) + 2))
        await ear.receive_json(timeout=2)
        assert (await ear.receive(timeout=4)).type.name in ("CLOSE", "CLOSED", "CLOSING")
        assert ear.close_code == 4001

    run(test, jwks_file)


def test_the_relay_stops_promptly_while_someone_listens(keys, jwks_file):
    started = []

    async def test(http):
        await (await listen(http, token(keys))).receive_json(timeout=2)
        started.append(time.monotonic())  # leaves the socket open; run() now stops the server

    run(test, jwks_file)
    assert time.monotonic() - started[0] < 5


def test_events_are_capped(keys, jwks_file):
    async def test(http):
        for _ in range(130):
            await http.get("/ws")
        data = await (await get(http, "/admin/api/status", token(keys))).json()
        assert len(data["events"]) == 100

    run(test, jwks_file)


def test_keys_are_reread_when_the_file_changes(keys, jwks_file, tmp_path):
    verifier = AccessVerifier(TEAM, AUD, str(tmp_path / "missing.json"))
    with pytest.raises(jwt.PyJWTError):
        verifier.verify(token(keys))  # no key file yet: closed, not an error page
    verifier = AccessVerifier(TEAM, AUD, str(jwks_file))
    assert verifier.verify(token(keys))["email"] == "owner@example.com"
    only_k2 = [k for k in json.loads(jwks_file.read_text())["keys"] if k["kid"] == "k2"]
    jwks_file.write_text(json.dumps({"keys": only_k2}))
    import os

    os.utime(jwks_file, (time.time() + 5, time.time() + 5))
    verifier._checked = 0.0  # skip the 30 s wait between looks at the file
    with pytest.raises(jwt.PyJWTError):
        verifier.verify(token(keys, kid="k1"))  # the team retired k1
    assert verifier.verify(token(keys, kid="k2"))
    jwks_file.write_text("not json")
    os.utime(jwks_file, (time.time() + 10, time.time() + 10))
    verifier._checked = 0.0
    assert verifier.verify(token(keys, kid="k2"))  # a broken download keeps the keys already loaded


def test_access_settings_come_from_the_environment(monkeypatch, tmp_path):
    devices = tmp_path / "devices.json"
    devices.write_text('{"devices": []}')
    monkeypatch.setenv("WALKIE_DEVICES", str(devices))
    for name in ("WALKIE_ACCESS_TEAM_DOMAIN", "WALKIE_ACCESS_AUD", "WALKIE_ADMIN_EMAILS", "WALKIE_ACCESS_JWKS_FILE"):
        monkeypatch.delenv(name, raising=False)
    settings = load_settings()
    assert settings.access_team_domain == "" and settings.access_aud == "" and settings.admin_emails == ()
    monkeypatch.setenv("WALKIE_ACCESS_TEAM_DOMAIN", f" {TEAM} ")
    monkeypatch.setenv("WALKIE_ACCESS_AUD", AUD)
    monkeypatch.setenv("WALKIE_ADMIN_EMAILS", "A@Example.com, b@example.com ,")
    settings = load_settings()
    assert settings.access_team_domain == TEAM and settings.access_aud == AUD
    assert settings.admin_emails == ("a@example.com", "b@example.com")
