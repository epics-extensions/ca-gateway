"""
The console commands editing routes, get modes and put-logs: what gateRouteReport lists, and
that wrong arguments are refused with a message, changing nothing. No IOC needed: a gateway on
a startup script.
"""

import re
from typing import Dict, List, Optional

import pytest

from .test_config_errors import cfg, run, server

NO_ROUTES = ["(no routes configured: .* ALLOW DEFAULT 0)"]


def console(commands: List[str], files: Optional[Dict[str, str]] = None,
            config: Optional[str] = None) -> str:
    """The output of `commands` after loading a configuration (default: one server, "gw")."""
    return run(["gateLoadConfig {dir}/gw.json", *commands],
               {"gw.json": config or cfg(), **(files or {})})


def routes(out: str, name: str = "gw") -> List[str]:
    """What the last gateRouteReport in `out` lists as the server's routes."""
    lines = out.splitlines()
    start = max(i for i, line in enumerate(lines) if line.startswith(f"server '{name}'"))
    found = []
    for line in lines[start + 1:]:
        if not line.startswith("  "):
            break
        if not line.startswith("  gets:"):
            found.append(line.strip())
    return found


def test_report_lists_routes():
    """Every kind of route, from a pvlist file, "pvs" and the commands, in order."""
    config = cfg(servers=[server(pvlist="gw.pvlist", pvs=[
        {"pattern": "json:.*", "client": "up", "as_group": "OPS", "asl": 1},
        {"pattern": "bad:.*", "action": "deny", "hosts": ["192.0.2.1", "192.0.2.2"]},
    ])])
    out = console([
        "gateAddPV gw 'cmd:(.*)' up GRP 1 'ioc:$1'",
        "gateAddPV gw 'plain:.*' '' '' 0 ''",
        "gateAddDeny gw 'secret:.*' ''",
        "gateAddDeny gw 'some:.*' '192.0.2.3, 192.0.2.4'",
        "gateLoadPVList gw {dir}/more.pvlist",
        "gateRouteReport gw",
    ], {
        "gw.pvlist": "file:(.*) ALIAS ioc:\\1 GRP 1\n",
        "more.pvlist": "# more\nlast:.* ALLOW\n",
    }, config)
    listed = routes(out)
    assert [line.split(": ", 1)[0] for line in listed] == [str(n) for n in range(1, 9)], out
    assert [line.split(": ", 1)[1] for line in listed] == [
        "file:(.*) ALIAS ioc:${1} GRP 1",
        "json:.* ALLOW OPS 1 (client up)",
        "bad:.* DENY FROM 192.0.2.1 192.0.2.2",
        "cmd:(.*) ALIAS ioc:$1 GRP 1 (client up)",
        "plain:.* ALLOW DEFAULT 0",
        "secret:.* DENY",
        "some:.* DENY FROM 192.0.2.3 192.0.2.4",
        "last:.* ALLOW DEFAULT 0",
    ], out


def test_report_without_routes():
    out = console(["gateRouteReport"])
    assert routes(out) == NO_ROUTES, out
    out = console(["gateAddPV gw 'a:.*'", "gateClearRoutes gw", "gateRouteReport"])
    assert routes(out) == ["(no routes: everything denied)"], out
    assert "no server 'nope'" in console(["gateRouteReport nope"])


def test_report_get_modes():
    for command, expected in [
        ("gateSetGetMode gw cache", "  gets: from the cache"),
        ("gateSetGetMode gw upstream 0.5", "  gets: from the IOCs, at most one per PV and 0.5 s"),
        ("gateSetGetMode gw upstream", "  gets: from the IOCs"),
    ]:
        out = console([command, "gateRouteReport"])
        assert expected in out.splitlines(), out


@pytest.mark.parametrize("command, message", [
    ("gateAddPV nope 'a:.*'", "gateAddPV: unknown server 'nope'"),
    ("gateAddPV gw ''", "gateAddPV: empty pattern"),
    ("gateAddPV gw 'a:['", "gateAddPV: bad pattern 'a:['"),
    ("gateAddPV gw 'a:(.*)' '' '' 0 'b:$3'", "gateAddPV: bad target 'b:$3' for pattern 'a:(.*)'"),
    ("gateAddPV gw 'a:(.*)' '' '' 0 'b:$'", "gateAddPV: bad target 'b:$' for pattern 'a:(.*)'"),
    ("gateAddPV gw 'a:.*' '' '' 0 'b:$name'", "gateAddPV: bad target 'b:$name' for pattern 'a:.*'"),
    ("gateAddDeny nope 'a:.*'", "gateAddDeny: unknown server 'nope'"),
    ("gateAddDeny gw ''", "gateAddDeny: empty pattern"),
    ("gateAddDeny gw 'a:('", "gateAddDeny: bad pattern 'a:('"),
    # ".invalid" never resolves (RFC 2606). The good address before it isn't used either.
    ("gateAddDeny gw 'a:.*' '192.0.2.1 no-such-host.invalid'",
     "gateAddDeny: DENY FROM: can't resolve host 'no-such-host.invalid'"),
    ("gateLoadPVList gw {dir}/nothing.pvlist", "gateLoadPVList: can't read '"),
    ("gateLoadPVList gw", "gateLoadPVList: can't read ''"),
    ("gateLoadPVList gw {dir}/bad.pvlist", "bad.pvlist:2: unknown command 'PERMIT'"),
    ("gateLoadPVList gw {dir}/empty.pvlist", "is empty, nothing loaded"),
    ("gateLoadPVList nope {dir}/good.pvlist", "gateLoadPVList: unknown server 'nope'; '"),
    ("gateClearRoutes nope", "gateClearRoutes: unknown server 'nope'"),
    ("gateSetGetMode nope cache", "gateSetGetMode: unknown server 'nope'"),
    ("gateSetGetMode gw", 'gateSetGetMode: mode must be "upstream" or "cache"'),
    ("gateSetGetMode gw both", 'gateSetGetMode: mode must be "upstream" or "cache"'),
    ("gateSetGetMode gw cache -1", "gateSetGetMode: holdoff can't be negative"),
])
def test_refused(command: str, message: str):
    """Refused, and the server is as before: no routes configured, gets from the IOCs."""
    out = console([command, "gateRouteReport"], {
        "good.pvlist": "a:.* ALLOW\n",
        "bad.pvlist": "a:.* ALLOW\nb:.* PERMIT\n",
        "empty.pvlist": "",
    })
    assert message in out, out
    assert routes(out) == NO_ROUTES, out
    assert "  gets: from the IOCs" in out.splitlines(), out


@pytest.mark.parametrize("pattern, target, name, upstream", [
    ("a:(.*)", "b:$1", "a:x", "b:x"),
    ("a:(.*)", "b:$$1", "a:x", "b:$1"),
    ("a:(?<n>.*)", "b:$n", "a:x", "b:x"),
    ("a:(x)?(y)?", "b:$1$2", "a:y", "b:y"),  # a group that isn't set is empty
    ("a:(x)|c:(y)", "b:$1$2", "c:y", "b:y"),
    ("a:.*", "b:$0", "a:x", "b:a:x"),
    ("^a:(.+)$", "b", "a:x", "b"),
])
def test_valid_targets(pattern: str, target: str, name: str, upstream: str):
    """Valid targets pass the check, and give the expected upstream name."""
    out = console([f"gateAddPV gw '{pattern}' '' '' 0 '{target}'",
                   f"gateAsTest gw {name} user 127.0.0.1"])
    assert "bad target" not in out, out
    assert f"'{upstream}'" in out, out


@pytest.mark.parametrize("command", ["gateSetUnsubscribeDelay", "gateSetDeadTimeout",
                                     "gateSetInactiveTimeout", "gateSetDisconnectTimeout",
                                     "gateSetReconnectInhibit"])
def test_negative_time_refused(command: str):
    assert "must be >= 0 (got -1), ignoring" in console([f"{command} -1"])


def test_unknown_client_warned():
    """A route may name a client that is created later: added, with a warning."""
    out = console(["gateAddPV gw 'a:.*' later", "gateRouteReport"])
    assert ("warning: route 'a:.*' on server 'gw' uses client 'later', which doesn't exist (yet)"
            in out), out
    assert routes(out) == ["1: a:.* ALLOW DEFAULT 0 (client later)"], out


@pytest.mark.parametrize("command, message", [
    ("gateLoadPutLogText", "gate_load_put_log_text_cmd: no address given"),
    ("gateLoadPutLogJson ''", "gate_load_put_log_json_cmd: no address given"),
    ("gateLoadPutLogText 127.0.0.1:port 1", "gate_load_put_log_text_cmd: bad address '127.0.0.1:port'"),
    ("gateLoadPutLogJson no-such-host.invalid 1",
     "gate_load_put_log_json_cmd: no valid addresses configured"),
    ("gateLoadPutLogFile", "gate_load_put_log_file_cmd: no filename given"),
    ("gateLoadPutLogFile {dir}/no/such/dir/put.log", "gate_load_put_log_file_cmd: fopen('"),
])
def test_put_log_refused(caputlog_supported: bool, command: str, message: str):
    if not caputlog_supported:
        pytest.skip("caPutLog support not built in (CAPUTLOG not set in RELEASE.local)")
    out = console([command])
    assert message in out, out
    assert ": configured (" not in out and "put-log file configured" not in out, out


def test_version():
    """The start-up message and gateVersion name the version, always with three numbers."""
    out = console(["gateVersion"])
    banner = re.search(r"^CA Gateway (\d+\.\d+\.\d+\S*): configure, then gateStart$", out, re.M)
    assert banner, out
    assert re.search(rf"^CA Gateway {re.escape(banner.group(1))}, EPICS \S+", out, re.M), out
