# Walkie-Salties

Push-to-talk walkie-talkies that work over the internet. Each one is an ESP32-S3 board with a
microphone, a speaker and a talk button. They all connect to one small relay server, so they can
be on different WiFi networks anywhere.

By Caleb Turner, Zachary Wyatt, Ethan Weaver and Evan Haught.

```
walkie ──┐                                   ┌── walkie
         ├─ WiFi ─ wss:// ─ relay server ────┤
walkie ──┘                                   └── walkie
```

## What's here

| Folder | Contents |
|---|---|
| `server/` | The relay server (Python, aiohttp) |
| `deploy/` | Installer, systemd unit and nginx site for a Linux server |
| `docs/PROTOCOL.md` | How a walkie talks to the server |
| `tools/relay_check.py` | Tests a running relay with simulated walkies |
| `firmware/walkie_board_test/` | Arduino sketch that tests a newly soldered board |

## Status

- Relay server: works with simulated walkies. Not yet used by a real board.
- Board test sketch: compiles. Not yet run on a board.
- Walkie firmware: not written yet.

## Run the server

Needs Python 3.12 or newer.

```
cd server
python -m venv .venv
.venv/bin/pip install -r requirements.txt          # Windows: .venv\Scripts\pip
export WALKIE_DEVICES=devices.json                 # PowerShell: $env:WALKIE_DEVICES = "devices.json"
python -m walkie_relay.devices add salt-1 --name "Caleb"
python -m walkie_relay.devices add salt-2 --name "Zach"
python -m walkie_relay
```

`devices add` prints that walkie's secret token once. The server stores only a hash of it, so copy
the token straight away. Restart the server after changing the device list.

| Variable | Default | Meaning |
|---|---|---|
| `WALKIE_HOST` | `127.0.0.1` | Address to listen on |
| `WALKIE_PORT` | `8002` | Port |
| `WALKIE_DEVICES` | `/etc/walkie-relay/devices.json` | Device list |
| `WALKIE_MAX_TALK_S` | `120` | Longest single transmission, in seconds |

The server speaks plain HTTP and WebSocket. Put it behind something that adds TLS, such as a reverse
proxy or a Cloudflare Tunnel, before you expose it to the internet.

## Deploy

`deploy/` installs the relay on a Linux server as a locked-down systemd service behind nginx, for use
with a Cloudflare Tunnel:

```
sudo deploy/install.sh v0.1.0
sudo walkie-devices add salt-1 --name "Caleb"
```

`walkie-devices add` prints the walkie's token on the screen. Run it in a plain terminal, not in a session that
records its output, such as an AI agent, `script` or CI.

Point the tunnel's hostname at `http://127.0.0.1:8097`. Don't put a Cloudflare Access login in front of it,
because the walkies can't sign in.

## Tests

```
cd server
pip install -r requirements-dev.txt
python -m pytest
```

To check a running server, put two or more device tokens in `WALKIE_TOKENS`, separated by commas:

```
python tools/relay_check.py wss://<host>/ws
```
