"""Builds the firmware's portable code for this PC and tests it, alone and against a real relay.

    python firmware/tests/run.py

Needs server/requirements.txt, the ArduinoJson library, and a C++17 compiler: set CXX, or
pip install ziglang. Set ARDUINO_LIBRARIES if your Arduino libraries folder isn't the usual one.
"""

import importlib.util
import os
import shlex
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent


def compiler() -> list[str]:
    if os.environ.get("CXX"):
        return shlex.split(os.environ["CXX"], posix=os.name != "nt")
    if importlib.util.find_spec("ziglang"):
        return [sys.executable, "-m", "ziglang", "c++"]
    sys.exit("No C++ compiler: set CXX or pip install ziglang")


def arduino_json() -> Path:
    home = Path.home()
    folders = [home / "Documents/Arduino/libraries", home / "Arduino/libraries"]
    if os.environ.get("ARDUINO_LIBRARIES"):
        folders.insert(0, Path(os.environ["ARDUINO_LIBRARIES"]))
    for folder in folders:
        if (folder / "ArduinoJson/src/ArduinoJson.h").exists():
            return folder / "ArduinoJson/src"
    sys.exit("ArduinoJson not found: install it in the Arduino IDE, or set ARDUINO_LIBRARIES")


def build(name: str, folder: Path) -> Path:
    program = folder / (name + (".exe" if os.name == "nt" else ""))
    flags = ["-std=c++17", "-O1", "-Wall", "-Wextra", "-D_USE_MATH_DEFINES", "-isystem", str(arduino_json())]
    libraries = ["-lws2_32"] if os.name == "nt" else ["-lpthread"]
    subprocess.run([*compiler(), *flags, str(HERE / f"{name}.cpp"), "-o", str(program), *libraries], check=True)
    return program


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main() -> int:
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        folder = Path(tmp)
        unit, e2e = build("unit", folder), build("e2e", folder)
        if subprocess.run([str(unit)]).returncode:
            return 1

        port = free_port()
        env = os.environ | {"WALKIE_DEVICES": str(folder / "devices.json"), "WALKIE_PORT": str(port), "WALKIE_HOST": "127.0.0.1"}
        server = {"cwd": REPO / "server", "env": env}

        def add(device: str) -> str:
            command = [sys.executable, "-m", "walkie_relay.devices", "add", device]
            return subprocess.run(command, **server, check=True, capture_output=True, text=True).stdout.splitlines()[1]

        walkie, bot = add("walkie"), add("bot")
        url = f"ws://127.0.0.1:{port}/ws"
        running = [subprocess.Popen([sys.executable, "-m", "walkie_relay"], **server, stdout=subprocess.DEVNULL)]
        try:
            for _ in range(100):
                try:
                    urllib.request.urlopen(f"http://127.0.0.1:{port}/healthz", timeout=1).close()
                    break
                except OSError:
                    time.sleep(0.1)
            echo = subprocess.Popen(
                [sys.executable, str(REPO / "tools/echo_bot.py"), url],
                env=env | {"WALKIE_TOKENS": bot},
                stdout=subprocess.PIPE,
                text=True,
            )
            running.append(echo)
            if not echo.stdout.readline().startswith("connected"):
                print("the echo bot could not connect")
                return 1
            return subprocess.run([str(e2e), url, walkie]).returncode
        finally:
            for process in reversed(running):
                process.terminate()
                process.wait()


if __name__ == "__main__":
    sys.exit(main())
