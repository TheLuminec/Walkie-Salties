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
| `tools/echo_bot.py` | A pretend walkie that repeats what it hears, for testing one walkie alone |
| `firmware/walkie/` | Arduino sketch for the walkies |
| `firmware/tests/` | Tests for the firmware that run on a PC |
| `firmware/walkie_board_test/` | Arduino sketch that tests a newly soldered board |

## Status

- Relay server: running, and works with simulated walkies. Real boards connect to it.
- Walkie firmware: first version. Its network and audio code pass tests on a PC against a real relay.
  Runs on the built boards and connects to the relay.
- Board test sketch: the echo and LED tests pass on the built boards.

## Set up a walkie

1. Solder the board and check it with `firmware/walkie_board_test`.
2. Install the ArduinoJson library (version 7) and upload `firmware/walkie`. The board settings are at the
   top of the sketch. Every walkie runs the same sketch.
3. Open the serial monitor at 115200 baud with line ending "Newline". Enter the WiFi network with `wifi add`
   and the walkie's token with `token`, then type `restart`. The board remembers them.

Networks that need a username or a login page, such as most campus WiFi, don't work yet. A phone hotspot does.

| RGB LED | Meaning |
|---|---|
| Purple, blinking | Needs setup |
| Blue, blinking | Connecting to WiFi |
| Cyan, blinking | Connecting to the relay |
| Red, blinking fast | The relay refused the token |
| Dim orange | Ready |
| Yellow | Asking to talk |
| Red | You are on the air |
| Green | Someone else is talking |
| Purple | The button is down but not in use. Release it and press again. |

Each small red LED is one of the other walkies: on means online, blinking means talking.

**Testing with one walkie:** run `tools/echo_bot.py` on a PC with a spare token. It repeats whatever you say.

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
sudo deploy/install.sh v0.3.0
sudo walkie-devices add salt-1 --name "Caleb"
```

`walkie-devices add` prints the walkie's token on the screen. Run it in a plain terminal, not in a session that
records its output, such as an AI agent, `script` or CI.

Point the tunnel's hostname at `http://127.0.0.1:8097`. Don't put a Cloudflare Access login in front of
`/ws` or `/healthz`, because the walkies can't sign in.

### Admin page

`/admin` shows the relay's health, which walkies are connected or talking, and recent connects, turns and
refused connections. You can also listen to a channel there and record it to an MP3. It can't change anything or
talk, and stays off (HTTP 503) until you set it up:

1. In Cloudflare Zero Trust, add a self-hosted Access application for `<hostname>/admin` (path `admin`), with a
   policy that lets you in. Leave the rest of the hostname without Access.
2. Copy the application's audience (AUD) tag and run, in a plain terminal:

```
sudo walkie-admin-access <team>.cloudflareaccess.com <AUD tag>
```

The relay checks Cloudflare's signed login token on every admin request, so the page stays closed even if the
Access rule is removed by mistake. A timer downloads Access's signing keys every hour, because the relay
itself has no outbound network. A third argument limits the page to given emails; `walkie-admin-access off`
turns it off. Both restart the relay, which disconnects the walkies for a moment.

**Recording:** press Record, talk on a walkie, press Stop recording, then use the download link. The MP3 is made in
your browser and exists only in that tab until you download it; the relay never stores audio. The quiet between turns
is cut to half a second. The walkies don't show that someone is listening, so tell the people using them. The page
itself shows how many are listening, and who started and stopped. If a walkie is near the computer, record without
pressing Listen, or the two will howl.

The page's MP3 encoder, `server/walkie_relay/static/lame.js`, is an unmodified copy of
[lamejs](https://github.com/shijinyu/lamejs) (LGPL-3.0), based on [LAME](https://lame.sourceforge.net).

## Tests

```
cd server
pip install -r requirements-dev.txt
python -m pytest
```

The firmware's tests need a C++ compiler (`pip install ziglang` is enough) and the ArduinoJson library:

```
python firmware/tests/run.py
```

To check a running server, put two or more device tokens in `WALKIE_TOKENS`, separated by commas:

```
python tools/relay_check.py wss://<host>/ws
```
