import asyncio
import json
import logging
import os
import secrets
import signal
from pathlib import Path

from aiohttp import web

import duplicates
from players import Players
from provider import Provider
from recorder import Recorder
from server import Server
from store import Store
from tunnel import Tunnel
from ui import UI

DATA = Path(os.environ.get("DATA_DIR", "/data"))
log = logging.getLogger("main")


async def main():
    logging.basicConfig(
        level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s"
    )
    options = json.loads((DATA / "options.json").read_text())
    duplicates.set_local(bbc=options.get("local_bbc"), itv=options.get("local_itv"))
    store = Store(
        DATA / "channels.db", options.get("show_new_groups", True),
        options.get("hide_duplicates", True),
    )
    if not store.get("secret"):
        store.set("secret", secrets.token_hex(32))

    tunnel = Tunnel(options, store)
    provider = Provider(options, tunnel, store, DATA)
    tunnel.on_connected = provider.wake
    tunnel.probe = provider.probe
    server = Server(options, provider, store)
    players = Players(options, server, store, provider)
    recorder = players.recorder = Recorder(options, store, provider, server, players)
    provider.on_guide = recorder.match
    ui = UI(tunnel, provider, store, server, players, recorder, options.get("assistant_app"))

    runners = []
    for app, port in ((server.app(players), 8780), (ui.app(), 8099)):
        # handler_cancellation frees the provider connection as soon as the
        # player leaves a channel. Many accounts allow only one at a time.
        runner = web.AppRunner(
            app, access_log=None, handler_cancellation=True, shutdown_timeout=2
        )
        await runner.setup()
        await web.TCPSite(runner, port=port).start()
        runners.append(runner)

    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(sig, stop.set)
    tasks = [
        asyncio.create_task(tunnel.run()), asyncio.create_task(provider.run()),
        asyncio.create_task(players.run()), asyncio.create_task(recorder.run()),
    ]
    await ui.find_port()
    waiter = asyncio.create_task(stop.wait())
    done, _ = await asyncio.wait([waiter, *tasks], return_when=asyncio.FIRST_COMPLETED)
    try:
        await asyncio.wait_for(recorder.close(), 15)
    except TimeoutError:
        pass
    for task in tasks:
        task.cancel()
    results = await asyncio.gather(*tasks, return_exceptions=True)
    for runner in runners:
        await runner.cleanup()
    if waiter not in done:
        # A background task died. Exit so that Home Assistant restarts the app.
        for result in results:
            if isinstance(result, Exception):
                log.error("Stopped: %s", result)
        raise SystemExit(1)


asyncio.run(main())
