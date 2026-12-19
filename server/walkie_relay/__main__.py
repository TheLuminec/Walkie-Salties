"""Run the relay: python -m walkie_relay"""

import logging
import sys

from aiohttp import web

from . import __version__
from .app import create_app
from .config import ConfigError, load_settings


def main() -> int:
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s", stream=sys.stdout)
    try:
        settings = load_settings()
    except ConfigError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    log = logging.getLogger("walkie_relay")
    log.info("walkie relay %s, %d devices, http://%s:%d", __version__, len(settings.devices), settings.host, settings.port)
    if not settings.devices:
        log.warning("the device list is empty, so nothing can connect")
    web.run_app(create_app(settings), host=settings.host, port=settings.port, access_log=None, print=None)
    return 0


if __name__ == "__main__":
    sys.exit(main())
