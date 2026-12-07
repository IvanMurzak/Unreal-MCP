"""A private Zen server for every editor the suite and the smokes launch (DEV-296). Python stdlib only.

An installed engine's DDC graph ([InstalledDerivedDataBackendGraph]) depends on ZenLocal, the zenserver the editor
auto-launches on the fixed port 8558 (Engine/Config/BaseEngine.ini [Zen.AutoLaunch]). When another zenserver
already runs there with another data dir (an interactive editor in the user's session, or a CI editor of another
account), the editor tries to shut that one down; when it may not ("Failed to terminate zenserver process ...
access denied") ZenLocal stays down and the editor dies at startup with "no writable nodes".

So each launch gets its own Zen: `-ZenDataPath` (a data dir of this checkout, which keeps the DDC warm between
runs) and `-ini:Engine:[Zen.AutoLaunch]:DesiredPort` (a port derived from that dir, never 8558). Its zenserver then
never meets another one, in either direction. UE 5.5 to 5.9 read both the same way (ZenServerInterface.cpp; 5.9's
opt-in `[Zen.AutoLaunch] bDesiredPortFromDataPath`, which would replace DesiredPort, is off by default).
"""
from __future__ import annotations

import errno
import hashlib
import os
from pathlib import Path
import socket

# The engine's own Zen port, which interactive editors use. Never handed out.
ZEN_DEFAULT_PORT = 8558
# Below every OS's dynamic range, and below 32768: UE passes the port to zenserver through an int16.
PORT_BASE, PORT_SLOTS = 28558, 100
# bind() errors that mean "taken": in use, or reserved (Windows reports an excluded port range as access denied).
_BUSY = {errno.EADDRINUSE, errno.EACCES, 10048, 10013}  # 10048/10013: WSAEADDRINUSE / WSAEACCES


def _bindable(port: int) -> bool:
    """Whether `port` is free on IPv4 and IPv6, wildcard and loopback (zenserver binds it, with --http-forceloopback,
    only when the editor launches it). A wildcard probe alone can miss a loopback holder (BSD/macOS)."""
    for family, hosts in ((socket.AF_INET, ("0.0.0.0", "127.0.0.1")), (socket.AF_INET6, ("::", "::1"))):
        for host in hosts:
            try:
                probe = socket.socket(family, socket.SOCK_STREAM)
            except OSError:
                break  # no such family on this host
            with probe:
                try:
                    if os.name != "nt":
                        # POSIX: a just-closed zenserver's TIME_WAIT must not move the port (on Windows this flag steals ports).
                        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    if family == socket.AF_INET6:
                        probe.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
                    probe.bind((host, port))
                except OSError as error:
                    if family == socket.AF_INET6 and error.errno not in _BUSY:
                        break  # IPv6 present but unusable here (e.g. no ::1): zenserver cannot use it either
                    return False  # taken, or IPv4 refuses this port for another reason: do not hand it out
    return True


def zen_port(data_dir: Path) -> int:
    """The first free port from this data dir's own slot: the same dir keeps the same port while it is free."""
    start = int(hashlib.sha256(str(data_dir).encode()).hexdigest(), 16) % PORT_SLOTS
    for step in range(PORT_SLOTS):
        port = PORT_BASE + (start + step) % PORT_SLOTS
        if _bindable(port):
            return port
    raise RuntimeError(f"no free Zen port in {PORT_BASE}-{PORT_BASE + PORT_SLOTS - 1}")


def editor_args(data_dir: Path) -> list[str]:
    """The editor arguments that give it a private Zen server on `data_dir` (created here)."""
    data_dir = data_dir.resolve()
    data_dir.mkdir(parents=True, exist_ok=True)
    port = zen_port(data_dir)
    print(f"Zen: private server on port {port}, data dir {data_dir}", flush=True)
    return [f"-ZenDataPath={data_dir}", f"-ini:Engine:[Zen.AutoLaunch]:DesiredPort={port}"]
