"""
A channel whose name has a malformed channel filter (V2 issue #70).

The IOC answers the search for such a name, as the record exists, but then refuses to create
the channel, as it can't parse the filter. With a Base 7.0 IOC, this repeats every 10 s for as
long as the channel exists, and the IOC prints an error each time (a 3.15 IOC doesn't: there,
only the check that the gateway's channel is gone can fail). The
gateway must not find the PV for its client, and must give up its own channel once no client
searches for the name any more (the classic Gateway kept trying).
"""

import contextlib
import re
import tempfile
import time

from epics import ca

from . import config, conftest

FILTER_DB = """
record(waveform, "flt:wave") {
  field(FTVL, "LONG")
  field(NELM, "5")
}
"""
# From the issue; an error for every supported Base: 7.0 accepts unquoted keys (JSON5), and 3.15
# prints nothing about a filter that just isn't complete.
BAD_NAME = "flt:wave.{arr:s:2000}"
GOOD_NAME = 'flt:wave.{"arr":{"s":1,"e":3}}'

DEAD_TIMEOUT = 3  # s
# Longer than the interval between the attempts to create the refused channel (10 s).
RETRY_INTERVAL = 13.0  # s


@contextlib.contextmanager
def ioc_and_gateway(*commands: str):
    with tempfile.NamedTemporaryFile(mode="wt", suffix=".db") as db:
        db.write(FILTER_DB)
        db.flush()
        with (
            conftest.run_ioc(db_file=db.name) as ioc,
            conftest.run_gateway(pvlist="", extra_commands=list(commands)),
            conftest.gateway_channel_access_env(),
        ):
            yield ioc


def refusals(ioc) -> int:
    """
    How many times the IOC has complained about the malformed filter.

    It prints that to its stdout, which is a pipe here, so buffered: a console command makes
    it flush everything printed before.
    """
    mark = f"sync-{time.monotonic_ns()}".encode()
    ioc.stdin.write(b"echo " + mark + b"\n")
    ioc.stdin.flush()
    deadline = time.monotonic() + 5.0
    # The command's own output, not the console's echo of the command. An IOC without readline
    # (as in CI) echoes nothing, and its prompt (coloured in newer versions), without a
    # newline, comes before the output.
    answer = re.compile(rb"^(\x1b\[[0-9;]*m|epics> |\s)*" + mark + rb"\s*$")
    while not any(answer.match(line) for line in list(ioc.output)):
        assert time.monotonic() < deadline, "the IOC's console doesn't answer"
        time.sleep(0.05)
    return sum(b"dbChannelCreate" in line for line in list(ioc.output))


def test_malformed_filter_is_given_up():
    with ioc_and_gateway(f"gateSetDeadTimeout {DEAD_TIMEOUT}") as ioc:
        chid = ca.create_channel(BAD_NAME)
        assert not ca.connect_channel(chid, timeout=5.0)
        # The IOC was asked for the channel, and refused it.
        assert refusals(ioc) > 0
        stats = conftest.GatewayStats()
        assert stats.connected == 0
        ca.clear_channel(chid)
        ca.flush_io()

        # Nobody searches for it now: the gateway drops its channel ...
        deadline = time.monotonic() + DEAD_TIMEOUT + 5.0
        while stats.pvtotal and time.monotonic() < deadline:
            time.sleep(0.5)
            stats.update()
        assert stats.pvtotal == 0

        # ... and leaves the IOC alone.
        before = refusals(ioc)
        time.sleep(RETRY_INTERVAL)
        assert refusals(ioc) == before

        # A well-formed filter on the same record works.
        chid = ca.create_channel("flt:wave")
        assert ca.connect_channel(chid, timeout=5.0)
        ca.put(chid, [10, 11, 12, 13, 14], wait=True, timeout=5.0)
        ca.clear_channel(chid)
        chid = ca.create_channel(GOOD_NAME)
        assert ca.connect_channel(chid, timeout=5.0)
        assert list(ca.get(chid, timeout=5.0)) == [11, 12, 13]
        ca.clear_channel(chid)
