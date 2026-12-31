"""
PV names with fields and channel filters. To the gateway, both are just part of the name: the
routes are matched against all of it, and it is passed to the IOC, which does the filtering.

(A malformed filter: test_invalid_filter.py.)
"""

import re
import struct
import time
from typing import List, Tuple

import pytest
from epics import ca

from . import config, conftest
from .test_as_test import run_script
from .test_error_replies import DBR_DOUBLE, RawCaClient

CA_PROTO_EVENT_ADD = 1

DBE_VALUE = 1
DBE_ALARM = 4

LONG_RECORD = "ioc:" + "long" * 12
DBND_NAME = 'ioc:flt:ai.{"dbnd":{"abs":5}}'

DB = f"""
record(ai, "ioc:flt:ai") {{
  field(PINI, "YES")
}}
record(waveform, "{LONG_RECORD}") {{
  field(FTVL, "LONG")
  field(NELM, "5")
}}
"""

PVLIST = """
EVALUATION ORDER ALLOW, DENY
.*      ALLOW
"""

ACCESS = """\
ASG(DEFAULT) {
   RULE(1,READ)
   RULE(1,WRITE,TRAPWRITE)
}
"""


def test_long_name(tmp_path, caputlog_supported: bool):
    """A name longer than a record name can be: works, and is reported in full."""
    name = LONG_RECORD + '.{"arr":{"s":1,"e":3}}'
    assert len(name) > 64
    log = tmp_path / "put.log"
    with conftest.custom_environment(ACCESS, PVLIST, db_contents=DB,
                                     put_log_file=str(log) if caputlog_supported else None):
        # The IOC too is in the address list: leave only the gateway.
        with conftest.gateway_channel_access_env():
            # The filtered channel's element count is that of the array when it is created.
            chid = ca.create_channel(LONG_RECORD)
            assert ca.connect_channel(chid, timeout=5.0)
            ca.put(chid, [0, 1, 2, 3, 4], wait=True, timeout=5.0)
            ca.clear_channel(chid)
            chid = ca.create_channel(name)
            assert ca.connect_channel(chid, timeout=5.0)
            ca.put(chid, [10, 11, 12], wait=True, timeout=5.0)  # written unfiltered
            assert list(ca.get(chid, timeout=5.0)) == [11, 12]
            ca.clear_channel(chid)
        if caputlog_supported:
            assert f" {name} [10, 11, 12] old=" in log.read_text()


class Monitor:
    """A client of its own, with one monitor."""

    def __init__(self, port: int, name: str, mask: int):
        self.client = RawCaClient(port)
        sid = self.client.create_channel(name)
        self.client.send(CA_PROTO_EVENT_ADD, struct.pack(">fffHxx", 0.0, 0.0, 0.0, mask),
                         dtype=DBR_DOUBLE, count=1, p1=sid, p2=1)

    def values(self, quiet: float = 1.0) -> List[float]:
        """The updates received until none has come for ``quiet`` seconds."""
        received = []
        while True:
            try:
                _, payload = self.client.receive(CA_PROTO_EVENT_ADD, timeout=quiet)
            except TimeoutError:
                return received
            received.append(struct.unpack(">d", payload[:8])[0])


def put(chid, value: float):
    assert ca.connect_channel(chid, timeout=5.0)
    ca.put(chid, value, wait=True, timeout=5.0)
    time.sleep(0.1)


def updates(port: int, masks: Tuple[int, ...]) -> List[List[float]]:
    """What clients with these masks get for changes beyond and within the deadband."""
    chid = ca.create_channel("ioc:flt:ai")
    assert ca.connect_channel(chid, timeout=10.0)  # the server is up
    monitors = [Monitor(port, DBND_NAME, mask) for mask in masks]
    try:
        for monitor in monitors:
            monitor.values()  # the initial update
        for value in (10.0, 12.0, 20.0, 30.0, 0.0):
            put(chid, value)
        return [monitor.values() for monitor in monitors]
    finally:
        for monitor in monitors:
            monitor.client.close()


@pytest.mark.parametrize("masks", [
    # The mask the gateway itself uses to fill its cache (getcache).
    pytest.param((DBE_VALUE | DBE_ALARM, DBE_VALUE | DBE_ALARM), id="same-mask"),
    # The IOC keeps the filter's state (here, the last value sent) per channel, and the gateway
    # has one channel per name, with a subscription per mask: the first one uses up the change.
    pytest.param((DBE_VALUE | DBE_ALARM, DBE_VALUE), id="different-masks",
                 marks=pytest.mark.xfail(strict=True, reason="known limitation, see "
                                         "documentation/reference/pvlist.rst")),
])
def test_deadband_filter_with_two_clients(masks: Tuple[int, ...]):
    """Two clients monitoring the same name with a "dbnd" filter each get what the IOC sends."""
    with conftest.custom_environment(ACCESS, PVLIST, db_contents=DB):
        with conftest.ioc_channel_access_env():
            direct = updates(config.default_ioc_port, masks)
            assert direct == [[10.0, 20.0, 30.0, 0.0]] * 2
            assert updates(config.default_gateway_port, masks) == direct


# The patterns recommended in the documentation (how-to/restrict-access, reference/pvlist).
ROUTES = r"""
gateAddPV gw ".*" "" DEFAULT 0 ""
gateAddDeny gw "exact:pv" ""
gateAddDeny gw "secret:pv(?:\..*)?" ""
gateAddPV gw "old:pv(\..*)?" "" DEFAULT 0 "new:pv$1"
"""


@pytest.mark.parametrize("pv, expected", [
    ("exact:pv", None),
    # What the documentation warns of: other names of the same PV aren't denied.
    ("exact:pv.VAL", "exact:pv.VAL"),
    ("exact:pv.{}", "exact:pv.{}"),
    ("secret:pv", None),
    ("secret:pv.VAL", None),
    ("secret:pv.{}", None),
    ("secret:pv.VAL{'arr':{'s':1}}", None),
    ("secret:pv2", "secret:pv2"),
    ("old:pv", "new:pv"),
    ("old:pv.EGU", "new:pv.EGU"),
    ("old:pv.VAL{'arr':{'s':1}}", "new:pv.VAL{'arr':{'s':1}}"),
])
def test_patterns_match_fields_and_filters(pv: str, expected):
    """``expected``: the upstream name, None if denied."""
    out = run_script(
        'gateCreateClient default 127.0.0.1 0 0\n'
        'gateCreateServer gw 127.0.0.1 default "" 0 0\n'
        + ROUTES + f'gateAsTest gw "{pv}" user 127.0.0.1 ""\n')
    route = re.search(r"route: (.*)", out)
    assert route, out
    if expected is None:
        assert "denied" in route.group(1), out
    else:
        assert f"allowed, upstream '{expected}'" in route.group(1), out
