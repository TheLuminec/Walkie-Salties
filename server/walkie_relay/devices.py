"""Manage the device list: python -m walkie_relay.devices add|remove|list"""

import argparse
import json
import secrets
import sys
from pathlib import Path

from .config import ConfigError, devices_path, hash_token, load_devices, parse_devices


def save(path: Path, devices: list[dict]) -> None:
    parse_devices({"devices": devices})  # refuse to write a list the server can't load
    # Written in place, so the file keeps the owner and mode the installer gave it.
    path.write_text(json.dumps({"devices": devices}, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="walkie_relay.devices", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    add = commands.add_parser("add", help="add a walkie and print its token")
    add.add_argument("id", help="for example salt-1")
    add.add_argument("--name", help="shown to the other walkies (default: the id)")
    add.add_argument("--channel", default="main")
    remove = commands.add_parser("remove", help="remove a walkie; its token stops working")
    remove.add_argument("id")
    commands.add_parser("list", help="list the walkies")
    args = parser.parse_args(argv)

    path = devices_path()
    try:
        devices = [vars(d) for d in load_devices(path)] if path.exists() else []
        if args.command == "list":
            for d in devices:
                print(f"{d['id']:<16} {d['channel']:<12} {d['name']}")
            return 0
        if args.command == "add":
            token = secrets.token_urlsafe(32)
            devices.append(
                {
                    "id": args.id,
                    "name": args.name or args.id,
                    "channel": args.channel,
                    "token_sha256": hash_token(token),
                }
            )
            save(path, devices)
            print(f"Token for {args.id} (shown only once):\n{token}", flush=True)
        else:
            left = [d for d in devices if d["id"] != args.id]
            if len(left) == len(devices):
                raise ConfigError(f"no device called {args.id}")
            save(path, left)
            print(f"Removed {args.id}.")
        print("Restart the relay to apply this.", file=sys.stderr)
        return 0
    except (ConfigError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
