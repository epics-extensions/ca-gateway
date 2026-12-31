"""
Upstream answers a softIoc never gives, from a scriptable IOC (`scripted_ioc.py`): failed
subscriptions, failed gets, a late first update, a PV that appears only later.

- The gateway's data subscription fails (ECA_GETFAIL instead of its first update): through a
  `getcache` server, the claim waits the full 10 s for data that never comes, then succeeds,
  and gets have nothing to answer from (the failed subscription isn't made again). A server
  forwarding gets has no data subscription for a claim: no waiting, and gets work.
- Its property watcher (DBR_CTRL, DBE_PROPERTY) fails: likewise; a `getcache` server then
  answers DBR_CTRL gets without units or precision, a forwarded get has them.
- The property watcher's first update comes late: a monitor's first update waits for it.
- The one-shot metadata refresh after a property event fails: the event is still delivered.
- A forwarded get fails: the client gets the failure, the circuit stays up; a `getcache`
  server answers from the cache.
- The first update arrives after the claim gave up waiting (`getcache`): the claim succeeds
  without data, and gets are answered once it has arrived.
- A claim without a search, on a server with two upstream clients, neither connected: it
  waits for the first to connect, and the other one's channel is cleared; if none connects
  within 10 s, the claim is refused.
"""

import contextlib
import threading
import time
from typing import Generator, Tuple

import pytest
from epics import ca

from . import config, conftest
from .test_error_replies import (CA_MINOR_VERSION, CA_PROTO_CREATE_CH_FAIL,
                                 CA_PROTO_CREATE_CHAN, RawCaClient, pad)

PVS = ["sc:a", "sc:b", "sc:c", "sc:d", "sc:e", "sc:h"]
# No IOC there: the second upstream client never connects anything.
OTHER_IOC_PORT = config.default_ioc_port + 10
SERVER2_PORT = config.default_gateway_port + 1
CLAIM_WAIT = 10.0  # CLAIM_CONNECT_TIMEOUT and the wait for a claimed channel's first data


@contextlib.contextmanager
def faults_env(getcache: bool = False, *faults: str,
               two_clients: bool = False) -> Generator[conftest.ScriptedIoc, None, None]:
    server_options = {"getcache": getcache}
    commands = []
    if two_clients:
        # A second server, with both upstream clients and no routes (allows everything).
        commands += [
            f"gateCreateClient other localhost 0 {OTHER_IOC_PORT}",
            f'gateCreateServer gw2 127.0.0.1 "default other" "" 0 {SERVER2_PORT}',
        ]
    with (
        conftest.run_scripted_ioc(*PVS) as ioc,
        conftest.run_gateway(access="", pvlist="", server_options=server_options,
                             extra_commands=commands),
        conftest.gateway_channel_access_env(),
    ):
        # Before anything connects upstream: nothing has been asked for yet.
        for fault in faults:
            ioc.command(fault)
        yield ioc


def connect(pvname: str) -> Tuple[int, float]:
    """A channel through the gateway, and how long its connect took."""
    t0 = time.monotonic()
    chid = ca.create_channel(pvname)
    assert ca.connect_channel(chid, timeout=CLAIM_WAIT + 5.0), f"{pvname} doesn't connect"
    return chid, time.monotonic() - t0


def get_fails(chid: int, **kwargs) -> bool:
    try:
        ca.get(chid, timeout=5.0, **kwargs)
    except ca.ChannelAccessGetFailure:
        return True
    return False


def ctrl_vars(chid: int):
    return ca.get_ctrlvars(chid, timeout=5.0)


def stat(name: str) -> float:
    return ca.get(ca.create_channel(f"gwtest:{name}"), timeout=5.0)


@pytest.mark.parametrize("getcache", [False, True], ids=["forwarded", "getcache"])
def test_failed_data_subscription(getcache: bool):
    with faults_env(getcache, "fail event sc:a time") as ioc:
        chid, took = connect("sc:a")
        if getcache:
            assert took >= CLAIM_WAIT - 1.0  # waited for the first data in vain
        else:
            assert took < CLAIM_WAIT / 2  # no data subscription for a claim
        ioc.command("put sc:a 5")
        if getcache:
            assert get_fails(chid)
        else:
            assert ca.get(chid, timeout=5.0) == 5.0
        assert stat("connected") >= 1  # the gateway still serves


@pytest.mark.parametrize("getcache", [False, True], ids=["forwarded", "getcache"])
def test_failed_property_watcher(getcache: bool):
    with faults_env(getcache, "fail event sc:b ctrl"):
        chid, took = connect("sc:b")
        if getcache:
            assert took >= CLAIM_WAIT - 1.0  # waited for the metadata in vain
        else:
            assert took < CLAIM_WAIT / 2  # no property watcher for a claim
        assert ca.get(chid, timeout=5.0) == 0.0
        ctrl = ctrl_vars(chid)
        if getcache:
            assert ctrl["units"] == "" and ctrl["precision"] == 0  # none cached
        else:
            assert ctrl["units"] == "mm" and ctrl["precision"] == 2


def test_failed_metadata_refresh():
    """A DBE_PROPERTY update is delivered although the metadata refresh it starts fails."""
    with faults_env(False, "fail read sc:c ctrl") as ioc:
        chid, _ = connect("sc:c")
        units = []
        # Keep pyepics' callback reference alive while subscribed (else it's freed under libca).
        subscription = ca.create_subscription(chid, mask=ca.dbr.DBE_PROPERTY, use_ctrl=True,
                               callback=lambda **kw: units.append(kw.get("units")))
        deadline = time.monotonic() + 5.0
        while not units and time.monotonic() < deadline:
            time.sleep(0.05)
        ioc.command("units sc:c cm")
        deadline = time.monotonic() + 5.0
        while len(units) < 2 and time.monotonic() < deadline:
            time.sleep(0.05)
        assert units == ["mm", "cm"]
        ca.clear_subscription(subscription[2])
        assert get_fails(chid, ftype=ca.promote_type(chid, use_ctrl=True))  # forwarded


def test_slow_property_watcher():
    """
    A monitor's first update waits for the property watcher's, however long the IOC takes (up
    to CLAIM_WAIT): the sweep thread, once a second, used to cancel the watcher meanwhile, as
    it served no monitor yet. The update then came after CLAIM_WAIT, and property changes never.
    """
    delay = 2.5  # more than one sweep
    with faults_env(False, f"delay event sc:d ctrl {delay}") as ioc:
        chid, _ = connect("sc:d")
        updates = []
        t0 = time.monotonic()
        subscription = ca.create_subscription(
            chid, mask=ca.dbr.DBE_VALUE, use_ctrl=True,
            callback=lambda **kw: updates.append((kw["value"], kw["units"], time.monotonic() - t0)))

        def wait_for_update(value: float):
            deadline = time.monotonic() + CLAIM_WAIT + 5.0
            while not (updates and updates[-1][0] == value) and time.monotonic() < deadline:
                time.sleep(0.05)
            assert updates and updates[-1][0] == value, updates

        wait_for_update(0.0)
        value, units, took = updates[0]
        assert (value, units) == (0.0, "mm")
        assert delay - 0.5 <= took < CLAIM_WAIT - 2.0
        ioc.command("units sc:d cm")
        time.sleep(0.5)
        ioc.command("put sc:d 1")
        wait_for_update(1.0)
        assert updates[-1][1] == "cm"
        ca.clear_subscription(subscription[2])


@pytest.mark.parametrize("getcache", [False, True], ids=["forwarded", "getcache"])
def test_failed_forwarded_get(getcache: bool):
    with faults_env(getcache, "fail read sc:d any"):
        chid, took = connect("sc:d")
        assert took < CLAIM_WAIT / 2  # subscriptions work: no waiting
        if getcache:
            assert ca.get(chid, timeout=5.0) == 0.0
            assert ctrl_vars(chid)["units"] == "mm"
        else:
            assert get_fails(chid)
            assert get_fails(chid, ftype=ca.promote_type(chid, use_ctrl=True))
            assert stat("connected") >= 1  # the circuit is still up


@pytest.mark.parametrize("getcache", [False, True], ids=["forwarded", "getcache"])
def test_late_first_update(getcache: bool):
    delay = CLAIM_WAIT + 3.0
    with faults_env(getcache, f"delay event sc:e any {delay}"):
        chid, took = connect("sc:e")
        if not getcache:
            assert took < CLAIM_WAIT / 2  # no data subscription for a claim
            assert ca.get(chid, timeout=5.0) == 0.0
            return
        assert CLAIM_WAIT - 1.0 <= took < delay  # gave up waiting, connected without data
        assert get_fails(chid)
        deadline = time.monotonic() + delay
        while get_fails(chid):
            assert time.monotonic() < deadline, "no data from the cache after the first update"
            time.sleep(0.5)
        assert ca.get(chid, timeout=5.0) == 0.0


def raw_claim(client: RawCaClient, name: str, timeout: float) -> int:
    """Sends CREATE_CHAN (no search first); returns the reply's command."""
    cid = client.next_id
    client.next_id += 1
    client.send(CA_PROTO_CREATE_CHAN, pad(name.encode() + b"\0"), p1=cid, p2=CA_MINOR_VERSION)
    deadline = time.monotonic() + timeout
    while True:
        client.sock.settimeout(max(0.1, deadline - time.monotonic()))
        header, _ = client.receive_any()
        if header[0] in (CA_PROTO_CREATE_CHAN, CA_PROTO_CREATE_CH_FAIL):
            assert header[4] == cid
            return header[0]


def test_claim_waits_for_a_candidate():
    """Neither upstream client has the PV yet: the claim waits until one connects it."""
    with (
        faults_env(False, "hide sc:h", two_clients=True) as ioc,
        RawCaClient(SERVER2_PORT) as client,
    ):
        def appear():
            time.sleep(1.0)
            ioc.command("show sc:h")

        threading.Thread(target=appear, daemon=True).start()
        t0 = time.monotonic()
        reply = raw_claim(client, "sc:h", CLAIM_WAIT + 5.0)
        took = time.monotonic() - t0
        assert reply == CA_PROTO_CREATE_CHAN
        assert 1.0 <= took < CLAIM_WAIT
        # The other client's channel, which never connected, is cleared at once.
        assert stat("pvtotal") == 1
        assert stat("connected") == 1


def test_claim_refused_without_a_candidate():
    with (
        faults_env(False, "hide sc:h", two_clients=True),
        RawCaClient(SERVER2_PORT) as client,
    ):
        t0 = time.monotonic()
        assert raw_claim(client, "sc:h", CLAIM_WAIT + 5.0) == CA_PROTO_CREATE_CH_FAIL
        assert time.monotonic() - t0 >= CLAIM_WAIT - 1.0
