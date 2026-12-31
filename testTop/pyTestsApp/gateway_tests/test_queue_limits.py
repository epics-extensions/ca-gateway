"""
Bounded per-client event queues: gateSetQueueLimits <maxElements> <maxBytes> <oldest|newest>
and gateQueueReport <level>.

A raw CA client subscribes to two PVs and then sends CA_PROTO_EVENTS_OFF, which pauses its
queue's delivery (as libca does when it can't keep up), so updates pile up in its queue
deterministically. Puts through the gateway (from another client) then overflow it. Only
superseded values may be dropped: once the client sends CA_PROTO_EVENTS_ON, each
subscription's latest value must still arrive, in order.

With a limit of 4 entries (or 4 entries' bytes: a DBR_TIME_DOUBLE event is 24 bytes) and
20 puts to `a`, then one to `b`:
- oldest: every put beyond the 4th drops `a`'s oldest queued entry (16), and `b`'s update,
  which has nothing of its own to replace, drops the oldest superseded entry, `a`'s (1): the
  client gets a=18, 19, 20 and b=100.
- newest: each put beyond the 4th replaces `a`'s newest queued entry instead, so the oldest
  values stay; with a limit of 3 and 10 puts, `a` keeps 1, 2 and the latest (7 dropped), and
  `b`'s update drops `a`'s oldest (1): the client gets a=2, 10 and b=100.
"""

import contextlib
import re
import struct
import tempfile
import time
from typing import Generator, List, Tuple

import pytest
from epics import ca

from . import conftest
from .test_error_replies import RawCaClient

CA_PROTO_EVENT_ADD = 1
CA_PROTO_EVENTS_OFF = 8
CA_PROTO_EVENTS_ON = 9
DBR_DOUBLE = 6
DBE_VALUE = 1

DB = """
record(ao, "ioc:ql:a") {
    field(PINI, "YES")
}
record(ao, "ioc:ql:b") {
    field(PINI, "YES")
}
"""


@contextlib.contextmanager
def queue_env(*commands: str) -> Generator[object, None, None]:
    with tempfile.NamedTemporaryFile(mode="wt", suffix=".db") as db:
        db.write(DB)
        db.flush()
        with (
            conftest.run_ioc(db_file=db.name),
            conftest.run_gateway(extra_commands=list(commands)) as gateway,
            conftest.gateway_channel_access_env(),
        ):
            yield gateway


def command(gateway, line: str) -> int:
    """Sends a console command; returns the output position to look for its answer from."""
    mark = len(gateway.output)
    gateway.stdin.write((line + "\n").encode())
    gateway.stdin.flush()
    return mark


def wait_for_output(gateway, pattern: str, mark: int = 0, timeout: float = 5.0) -> str:
    """The first output line from position ``mark`` on that matches ``pattern``."""
    deadline = time.monotonic() + timeout
    while True:
        for raw in gateway.output[mark:]:
            line = re.sub(r"\x1b\[[0-9;]*m", "", raw.decode(errors="replace"))
            if re.search(pattern, line):
                return line
        if time.monotonic() > deadline:
            text = b"".join(gateway.output[mark:]).decode(errors="replace")
            raise AssertionError(f"no output matching {pattern!r} in:\n{text}")
        time.sleep(0.05)


def connect(pvname: str) -> int:
    chid = ca.create_channel(pvname)
    assert ca.connect_channel(chid, timeout=10.0), f"{pvname} doesn't connect"
    return chid


def stat(name: str) -> float:
    return ca.get(connect(f"gwtest:{name}"), timeout=5.0)


def wait_for_stat(name: str, value: float, timeout: float = 10.0):
    deadline = time.monotonic() + timeout
    while (current := stat(name)) != value:
        if time.monotonic() > deadline:
            raise AssertionError(f"gwtest:{name} is {current}, expected {value}")
        time.sleep(0.1)


class Subscriber(RawCaClient):
    """A raw CA client with monitors, which can turn its event delivery off and on."""

    def subscribe(self, sid: int) -> int:
        """
        Subscribes to channel ``sid`` (DBR_DOUBLE, DBE_VALUE); returns the subscription ID.
        Create all channels first: create_channel() skips the updates arriving meanwhile.
        """
        subid = self.next_id
        self.next_id += 1
        payload = struct.pack(">fffHH", 0.0, 0.0, 0.0, DBE_VALUE, 0)
        self.send(CA_PROTO_EVENT_ADD, payload, dtype=DBR_DOUBLE, count=1, p1=sid, p2=subid)
        return subid

    def events(self, n: int, timeout: float = 5.0) -> List[Tuple[int, float]]:
        """The next ``n`` monitor updates: (subscription ID, value)."""
        out = []
        for _ in range(n):
            header, payload = self.receive(CA_PROTO_EVENT_ADD, timeout=timeout)
            out.append((header[5], struct.unpack(">d", payload[:8])[0]))
        return out

    def no_more_events(self, wait: float = 0.5):
        self.sock.settimeout(wait)
        try:
            header, _ = self.receive_any()
        except (TimeoutError, OSError):
            return
        assert header[0] != CA_PROTO_EVENT_ADD, f"unexpected update {header}"


@contextlib.contextmanager
def paused_subscriber() -> Generator[Tuple[Subscriber, int, int, int, int], None, None]:
    """
    A raw client monitoring gateway:ql:a and gateway:ql:b, its initial updates received and
    its delivery turned off; also yields this client's (libca) channels for the puts.
    """
    # A raw claim without a search is refused until the gateway's upstream channel is
    # connected: libca's search and claim take care of that.
    chan_a = connect("gateway:ql:a")
    chan_b = connect("gateway:ql:b")
    with Subscriber() as client:
        sid_a = client.create_channel("gateway:ql:a")
        sid_b = client.create_channel("gateway:ql:b")
        sub_a = client.subscribe(sid_a)
        sub_b = client.subscribe(sid_b)
        assert sorted(subid for subid, _ in client.events(2)) == sorted([sub_a, sub_b])
        client.send(CA_PROTO_EVENTS_OFF)
        client.read(sid_a)  # answered after it: no update of the following puts gets through
        yield client, sub_a, sub_b, chan_a, chan_b


def put_all(chan: int, values):
    for value in values:
        ca.put(chan, float(value), wait=True, timeout=5.0)


@pytest.mark.parametrize(
    "limits, max_bytes",
    [("4 0", 0), ("0 96", 96)],
    ids=["elements", "bytes"],
)
def test_oldest_policy(limits: str, max_bytes: int):
    """Set at start-up: a full queue drops a subscription's oldest values, never its latest."""
    with queue_env(f"gateSetQueueLimits {limits} oldest") as gateway:
        wait_for_output(gateway, rf"maxElements={limits.split()[0]} maxBytes={max_bytes} policy=oldest")
        with paused_subscriber() as (client, sub_a, sub_b, chan_a, chan_b):
            put_all(chan_a, range(1, 21))
            put_all(chan_b, [100])
            wait_for_stat("queueDropped", 17)
            assert stat("queueDepth") == 4
            assert stat("queueMaxDepth") == 4
            assert stat("queueBytes") == 96
            client.no_more_events()  # delivery is off

            mark = command(gateway, "gateQueueReport 1")
            wait_for_output(gateway, r"pushed=\d+ delivered=\d+ dropped=17 \(oldest 17, newest 0\)", mark)
            wait_for_output(gateway, r"depth=4 \(max 4\) bytes=96 \(max 96\) .* dropped=17/0 \[events off\]", mark)

            client.send(CA_PROTO_EVENTS_ON)
            assert client.events(4) == [(sub_a, 18.0), (sub_a, 19.0), (sub_a, 20.0), (sub_b, 100.0)]
            client.no_more_events()
            wait_for_stat("queueDepth", 0)

            # Delivery on again: updates flow without loss.
            put_all(chan_a, [21, 22])
            assert client.events(2) == [(sub_a, 21.0), (sub_a, 22.0)]
            assert stat("queueDropped") == 17


def test_newest_policy_at_run_time():
    """Changed at run time: a full queue replaces a subscription's newest value instead."""
    with queue_env() as gateway:
        mark = command(gateway, "gateSetQueueLimits 3 0 newest")
        wait_for_output(gateway, r"maxElements=3 maxBytes=0 policy=newest", mark)
        # A bad policy and negative limits change nothing.
        mark = command(gateway, "gateSetQueueLimits -1 -1 bogus")
        wait_for_output(gateway, r"unknown policy 'bogus'", mark)
        wait_for_output(gateway, r"maxElements=3 maxBytes=0 policy=newest", mark)

        with paused_subscriber() as (client, sub_a, sub_b, chan_a, chan_b):
            put_all(chan_a, range(1, 11))
            put_all(chan_b, [100])
            wait_for_stat("queueDropped", 8)
            assert stat("queueDepth") == 3

            mark = command(gateway, "gateQueueReport 0")
            wait_for_output(gateway, r"maxElements=3 maxBytes=0 policy=newest", mark)
            wait_for_output(gateway, r"depth=3 \(max 3\)", mark)
            wait_for_output(gateway, r"dropped=8 \(oldest 1, newest 7\)", mark)

            client.send(CA_PROTO_EVENTS_ON)
            assert client.events(3) == [(sub_a, 2.0), (sub_a, 10.0), (sub_b, 100.0)]
            client.no_more_events()

        # Unlimited again: nothing is dropped any more.
        mark = command(gateway, "gateSetQueueLimits 0 0 oldest")
        wait_for_output(gateway, r"maxElements=0 maxBytes=0 policy=oldest", mark)
        with paused_subscriber() as (client, sub_a, sub_b, chan_a, chan_b):
            put_all(chan_a, range(11, 21))
            wait_for_stat("queueDepth", 10)
            client.send(CA_PROTO_EVENTS_ON)
            assert client.events(10) == [(sub_a, float(v)) for v in range(11, 21)]
            assert stat("queueDropped") == 8
