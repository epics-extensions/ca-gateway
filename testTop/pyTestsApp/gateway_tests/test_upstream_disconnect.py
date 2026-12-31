"""
Upstream disconnects and the upstream channel lifecycle:

- when an upstream channel disconnects (its IOC went away), the downstream channels bound to
  it are disconnected too (CA_PROTO_SERVER_DISCONN), without dropping the rest of the clients'
  circuits, and they reconnect once the IOC is back;
- a connected upstream channel no client uses is removed after gateSetInactiveTimeout, a
  disconnected one after gateSetDisconnectTimeout;
- when a disconnected upstream channel reconnects, the gateway restarts its fast beacon
  sequence (a "beacon anomaly", so that downstream clients search for their disconnected
  channels at once), at most once per gateSetReconnectInhibit.

Each test runs its own IOC, which it stops and restarts, and a gateway whose beacons go to
the test's own UDP socket.
"""

import contextlib
import socket
import struct
import tempfile
import threading
import time
from typing import Callable, Generator, List, Optional

import epics
import pytest

from . import config, conftest

IOC_PORT = config.default_ioc_port + 20
# Where the other tests' gateways send their beacons (nothing listens there).
BEACON_PORT = config.default_gateway_port + 20

IOC_DB = """
record(ao, "dc:val") { field(VAL, "42") }
"""

CA_PROTO_RSRV_IS_UP = 13

# rsrv keeps a disconnected downstream channel for this long (RSRV_GATE_ZOMBIE_GRACE in the
# vendored camessage.c) before it releases the gateway's claim on the upstream channel.
ZOMBIE_GRACE = 10.0


class Ioc:
    """The test's IOC, which can be stopped and started again (on the same port)."""

    def __init__(self, db_text: str, port: int):
        self._db = tempfile.NamedTemporaryFile(mode="wt", suffix=".db")
        self._db.write(db_text)
        self._db.flush()
        self._port = port
        self._stack: Optional[contextlib.ExitStack] = None

    def start(self):
        assert self._stack is None
        self._stack = contextlib.ExitStack()
        self._stack.enter_context(conftest.run_ioc(db_file=self._db.name, ioc_port=self._port))

    def stop(self):
        if self._stack is not None:
            self._stack.close()
            self._stack = None

    def close(self):
        self.stop()
        self._db.close()


@contextlib.contextmanager
def disconnect_env(*gateway_commands: str, beacon_port: int = BEACON_PORT) -> Generator[Ioc, None, None]:
    """The test's IOC (running) and a gateway serving everything from it."""
    ioc = Ioc(IOC_DB, IOC_PORT)
    ioc.start()
    try:
        with (
            conftest.run_gateway(
                access="",
                pvlist="",
                ioc_port=IOC_PORT,
                extra_commands=list(gateway_commands),
                beacon_addrlist=f"127.0.0.1:{beacon_port}",
            ),
            conftest.gateway_channel_access_env(),
        ):
            yield ioc
    finally:
        ioc.close()


def stat(name: str) -> int:
    chid = epics.ca.create_channel(f"gwtest:{name}")
    try:
        assert epics.ca.connect_channel(chid, timeout=10.0)
        return epics.ca.get(chid, timeout=5.0)
    finally:
        epics.ca.clear_channel(chid)


def wait_for(predicate: Callable[[], bool], timeout: float, interval: float = 0.25) -> bool:
    deadline = time.monotonic() + timeout
    while True:
        if predicate():
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(interval)


class ConnectionLog:
    """A PV's connection callbacks."""

    def __init__(self):
        self.events: List[bool] = []
        self.lock = threading.Lock()

    def __call__(self, pvname=None, conn=None, **kws):
        with self.lock:
            self.events.append(bool(conn))

    @property
    def disconnects(self) -> int:
        with self.lock:
            return self.events.count(False)


def test_upstream_disconnect_is_forwarded():
    """
    Downstream channels follow their upstream channel's disconnect and reconnect; the
    client's other channels (here a statistics PV) stay connected throughout, even with the
    client busy reading the disconnected channel.
    """
    with disconnect_env() as ioc:
        log = ConnectionLog()
        pv = epics.PV("dc:val", connection_callback=log, auto_monitor=True)
        assert pv.wait_for_connection(timeout=10.0)
        assert pv.get(timeout=5.0) == 42
        other_log = ConnectionLog()
        other = epics.PV("gwtest:pvtotal", connection_callback=other_log)
        assert other.wait_for_connection(timeout=10.0)
        assert stat("vctotal") == 1

        # Requests in flight when the gateway disconnects the channel must not cost the
        # client its circuit.
        stop = threading.Event()

        def poll():
            while not stop.is_set():
                try:
                    pv.get(timeout=0.2, use_monitor=False)
                except (epics.ca.ChannelAccessException, epics.ca.CASeverityException,
                        epics.ca.ChannelAccessGetFailure):
                    # Disconnected, or (a get forwarded to the IOC as it went away) failed.
                    time.sleep(0.05)

        poller = threading.Thread(target=poll, daemon=True)
        poller.start()
        try:
            ioc.stop()
            assert wait_for(lambda: log.disconnects >= 1, 5.0), "downstream channel stayed connected"
            assert not pv.connected
            # rsrv releases the claim after its grace time.
            assert wait_for(lambda: stat("vctotal") == 0, ZOMBIE_GRACE + 5.0)
        finally:
            stop.set()
            poller.join()

        ioc.start()
        assert pv.wait_for_connection(timeout=15.0), "downstream channel didn't reconnect"
        assert pv.get(timeout=5.0) == 42
        assert stat("vctotal") == 1
        assert other.connected and other_log.disconnects == 0, "the client's circuit was dropped"
        pv.disconnect()
        other.disconnect()


def test_inactive_channels_are_removed():
    """A connected channel no client uses is kept for gateSetInactiveTimeout, then removed."""
    with disconnect_env("gateSetUnsubscribeDelay 1", "gateSetInactiveTimeout 4"):
        chid = epics.ca.create_channel("dc:val")
        assert epics.ca.connect_channel(chid, timeout=10.0)
        # Claimed for longer than the timeout: kept.
        time.sleep(5.0)
        assert epics.ca.get(chid, timeout=5.0) == 42
        assert stat("pvtotal") == 1
        epics.ca.clear_channel(chid)
        time.sleep(2.0)
        assert stat("pvtotal") == 1, "removed before the inactive timeout"
        assert wait_for(lambda: stat("pvtotal") == 0, 5.0), "inactive channel not removed"
        # Claiming it again creates it anew. (Kept open: connecting for the statistic right after
        # the client's last channel was cleared takes libca up to 10 s now and then, also with an
        # IOC, longer than the inactive timeout.)
        chid = epics.ca.create_channel("dc:val")
        assert epics.ca.connect_channel(chid, timeout=10.0)
        assert epics.ca.get(chid, timeout=5.0) == 42
        assert stat("pvtotal") == 1
        epics.ca.clear_channel(chid)


def test_inactive_timeout_zero_keeps_channels():
    with disconnect_env("gateSetUnsubscribeDelay 1", "gateSetInactiveTimeout 0"):
        assert conftest.pyepics_caget("dc:val", form="native")["value"] == 42
        time.sleep(4.0)
        assert stat("pvtotal") == 1


def test_disconnected_channels_are_removed():
    """
    A channel whose IOC went away is kept for gateSetDisconnectTimeout once no client uses it
    (its downstream channels are disconnected), then removed.
    """
    with disconnect_env("gateSetDisconnectTimeout 4") as ioc:
        log = ConnectionLog()
        pv = epics.PV("dc:val", connection_callback=log)
        assert pv.wait_for_connection(timeout=10.0)
        ioc.stop()
        assert wait_for(lambda: log.disconnects >= 1, 5.0)
        # Stop the client searching for it, which would create the channel anew.
        pv.disconnect()
        assert stat("pvtotal") == 1
        assert wait_for(lambda: stat("vctotal") == 0, ZOMBIE_GRACE + 5.0)
        time.sleep(2.0)
        assert stat("pvtotal") == 1, "removed before the disconnect timeout"
        assert wait_for(lambda: stat("pvtotal") == 0, 5.0), "disconnected channel not removed"


class BeaconListener:
    """Records the arrival times of the gateway's beacons, on a free port (``port``)."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.sock.settimeout(0.2)
        self.times: List[float] = []
        self.lock = threading.Lock()
        self.stopped = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while not self.stopped.is_set():
            try:
                data = self.sock.recv(1024)
            except socket.timeout:
                continue
            if len(data) >= 16 and struct.unpack(">H", data[:2])[0] == CA_PROTO_RSRV_IS_UP:
                with self.lock:
                    self.times.append(time.monotonic())

    def close(self):
        self.stopped.set()
        self.thread.join()
        self.sock.close()

    def since(self, t0: float) -> List[float]:
        with self.lock:
            return [t for t in self.times if t >= t0]

    def wait_until_quiet(self, gap: float = 1.0, timeout: float = 20.0):
        """Until the beacon period exceeds ``gap`` (after start-up or an anomaly)."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            recent = self.since(time.monotonic() - gap)
            if self.since(0) and not recent:
                return
            time.sleep(0.1)
        pytest.fail("beacons never slowed down")

    def burst_since(self, t0: float) -> Optional[float]:
        """
        When, since ``t0``, 4 beacons started arriving within 0.5 s (only an anomaly does
        that), or None.
        """
        times = self.since(t0)
        for i in range(len(times) - 3):
            if times[i + 3] - times[i] < 0.5:
                return times[i]
        return None


def restart_ioc(ioc: Ioc):
    ioc.stop()
    time.sleep(1.0)
    ioc.start()
    # The gateway's own (upstream) search finds it within a few seconds.
    assert wait_for(lambda: stat("connected") == 1, 15.0), "upstream channel didn't reconnect"


def test_reconnect_generates_beacon_anomaly(monkeypatch: pytest.MonkeyPatch):
    """
    An upstream reconnect restarts the gateway's fast beacon sequence. Another one within
    gateSetReconnectInhibit doesn't at once, but once the inhibit time has passed -- once,
    however many reconnects there were.
    """
    # Short steady-state beacon period, inherited by the gateway: a burst stands out at once.
    monkeypatch.setenv("EPICS_CAS_BEACON_PERIOD", "2.0")
    inhibit = 30.0
    listener = BeaconListener()
    try:
        with disconnect_env(f"gateSetReconnectInhibit {inhibit}", beacon_port=listener.port) as ioc:
            pv = epics.PV("dc:val")
            assert pv.wait_for_connection(timeout=10.0)
            listener.wait_until_quiet()

            # No anomaly without a reconnect.
            mark = time.monotonic()
            time.sleep(3.0)
            assert listener.burst_since(mark) is None

            mark = time.monotonic()
            restart_ioc(ioc)
            time.sleep(2.0)
            first = listener.burst_since(mark)
            assert first is not None, "no beacon anomaly after the upstream reconnect"
            listener.wait_until_quiet()

            # Within the inhibit time: none yet, for two reconnects.
            mark = time.monotonic()
            restart_ioc(ioc)
            restart_ioc(ioc)
            time.sleep(2.0)
            assert time.monotonic() - first < inhibit - 2.0, "test too slow for its inhibit time"
            assert listener.burst_since(mark) is None, "beacon anomaly within the reconnect inhibit time"

            # One once it has passed (the sweep checks every second).
            time.sleep(max(0.0, first + inhibit + 3.0 - time.monotonic()))
            deferred = listener.burst_since(first + inhibit - 0.5)
            assert deferred is not None, "no deferred beacon anomaly after the reconnect inhibit time"
            assert deferred - first < inhibit + 2.5, "deferred beacon anomaly late"

            # And no more.
            listener.wait_until_quiet()
            mark = time.monotonic()
            time.sleep(4.0)
            assert listener.burst_since(mark) is None, "more than one deferred beacon anomaly"
            pv.disconnect()
    finally:
        listener.close()
