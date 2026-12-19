"""Settings from the environment, and the device list file."""

import hashlib
import json
import os
import re
from dataclasses import dataclass, field
from pathlib import Path

ID_PATTERN = re.compile(r"[a-z0-9][a-z0-9-]{0,31}")
HASH_PATTERN = re.compile(r"[0-9a-f]{64}")


class ConfigError(Exception):
    """The settings or the device list can't be used. The message says why."""


@dataclass(frozen=True)
class Device:
    id: str
    name: str
    channel: str
    token_sha256: str


@dataclass(frozen=True)
class Settings:
    host: str = "127.0.0.1"
    port: int = 8002
    devices: tuple[Device, ...] = field(default=())
    max_talk_s: float = 120.0
    silent_s: float = 3.0  # a turn ends after this long without audio
    stale_s: float = 1.0  # queued audio older than this is dropped, not sent
    heartbeat_s: float = 25.0  # Cloudflare closes connections idle for about 100 s
    # The admin page (/admin) sits behind a Cloudflare Access login. It stays off until both are set.
    access_team_domain: str = ""  # <team>.cloudflareaccess.com
    access_aud: str = ""  # the Access application's audience tag
    access_jwks_file: str = "/var/lib/walkie-relay/access-jwks.json"
    admin_emails: tuple[str, ...] = ()  # empty: anyone the Access policy lets in


def hash_token(token: str) -> str:
    return hashlib.sha256(token.encode()).hexdigest()


def parse_devices(data: object) -> tuple[Device, ...]:
    if not isinstance(data, dict) or not isinstance(data.get("devices"), list):
        raise ConfigError('the device list must look like {"devices": [...]}')
    devices = []
    for n, entry in enumerate(data["devices"], start=1):
        if not isinstance(entry, dict):
            raise ConfigError(f"device {n} is not an object")
        device_id = entry.get("id")
        if not isinstance(device_id, str) or not ID_PATTERN.fullmatch(device_id):
            raise ConfigError(f"device {n}: id must be lowercase letters, digits and dashes")
        name = entry.get("name", device_id)
        channel = entry.get("channel", "main")
        token_sha256 = entry.get("token_sha256")
        if not isinstance(name, str) or not 1 <= len(name) <= 32:
            raise ConfigError(f"{device_id}: name must be 1 to 32 characters")
        if not isinstance(channel, str) or not ID_PATTERN.fullmatch(channel):
            raise ConfigError(f"{device_id}: channel must be lowercase letters, digits and dashes")
        if not isinstance(token_sha256, str) or not HASH_PATTERN.fullmatch(token_sha256):
            raise ConfigError(f"{device_id}: token_sha256 must be 64 hex digits")
        devices.append(Device(device_id, name, channel, token_sha256))
    if len({d.id for d in devices}) != len(devices):
        raise ConfigError("two devices have the same id")
    if len({d.token_sha256 for d in devices}) != len(devices):
        raise ConfigError("two devices have the same token")
    return tuple(devices)


def load_devices(path: Path) -> tuple[Device, ...]:
    try:
        return parse_devices(json.loads(path.read_text(encoding="utf-8")))
    except OSError as e:
        raise ConfigError(f"can't read the device list {path}: {e.strerror}") from e
    except ValueError as e:
        raise ConfigError(f"{path} is not valid JSON: {e}") from e


def devices_path() -> Path:
    return Path(os.environ.get("WALKIE_DEVICES", "/etc/walkie-relay/devices.json"))


def load_settings() -> Settings:
    try:
        port = int(os.environ.get("WALKIE_PORT", "8002"))
        max_talk_s = float(os.environ.get("WALKIE_MAX_TALK_S", "120"))
    except ValueError as e:
        raise ConfigError(f"WALKIE_PORT and WALKIE_MAX_TALK_S must be numbers: {e}") from e
    if not 1 <= port <= 65535 or not 1 <= max_talk_s <= 3600:
        raise ConfigError("WALKIE_PORT must be 1-65535 and WALKIE_MAX_TALK_S 1-3600")
    return Settings(
        host=os.environ.get("WALKIE_HOST", "127.0.0.1"),
        port=port,
        devices=load_devices(devices_path()),
        max_talk_s=max_talk_s,
        access_team_domain=os.environ.get("WALKIE_ACCESS_TEAM_DOMAIN", "").strip(),
        access_aud=os.environ.get("WALKIE_ACCESS_AUD", "").strip(),
        access_jwks_file=os.environ.get("WALKIE_ACCESS_JWKS_FILE", "/var/lib/walkie-relay/access-jwks.json"),
        admin_emails=tuple(e.strip().lower() for e in os.environ.get("WALKIE_ADMIN_EMAILS", "").split(",") if e.strip()),
    )
