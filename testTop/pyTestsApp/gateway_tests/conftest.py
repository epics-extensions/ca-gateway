"""
CA Gateway test configuration.


Environment variables used:

    EPICS_BASE
    EPICS_HOST_ARCH
    GATEWAY_PVLIST
    GATEWAY_ROOT
    IOC_EPICS_BASE or EPICS_BASE
    VERBOSE
    VERBOSE_GATEWAY

"""

import contextlib
import dataclasses
import gc
import json
import logging
import math
import os
import re
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
from concurrent.futures import ProcessPoolExecutor
from typing import (Any, Dict, Generator, List, Mapping, Optional, Protocol,
                    Tuple)

import epics
import pytest

from . import config

logger = logging.getLogger(__name__)


# The rsrv-based Gateway reads pvlist files natively (p4p's dialect: Python/PCRE regular
# expressions, see GateConfig.cpp). The legacy test pvlists are written for the old Gateway's
# default BRE flavor, though, whose groups are spelled \(..\); this turns those into regular
# groups. Already-PCRE pvlists (USE_PCRE) don't use \( for a literal parenthesis.
def bre_pvlist_to_regex(text: str) -> str:
    """BRE `\\(..\\)` grouping -> regular `(..)`, for a whole pvlist text."""
    return text.replace(r"\(", "(").replace(r"\)", ")")


@contextlib.contextmanager
def run_process(
    cmd: List[str],
    env: Dict[str, str],
    verbose: bool = True,
    interactive: bool = False,
    startup_time: float = 0.5,
    wait_for: Optional[bytes] = None,
    quiescence_period: float = 0.0,
    stdin_text: Optional[bytes] = None,
    must_survive: bool = False,
):
    """
    Run ``cmd`` and yield a subprocess.Popen instance.

    Parameters
    ----------
    cmd :

    stdin_text : bytes, optional
        Written to the process's stdin right after starting it, before waiting for
        ``wait_for`` (e.g. iocsh commands whose output is what's waited for).

    must_survive : bool, optional
        Fail if the process died before teardown (e.g. a crashing gateway).
    """
    verbose = True
    logger.info("Running: %s (verbose=%s)", " ".join(cmd), verbose)

    proc = subprocess.Popen(
        cmd,
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    stdout = None
    event = threading.Event()
    assert proc.stdin is not None
    # Every output line so far, as it arrives: for tests that check a command's answer
    # (see wait_for_output()).
    proc.output = []

    def read_stdout():
        """Read standard output in a background thread."""
        nonlocal stdout
        lines = []
        startup_lines = []
        t0 = time.monotonic()

        assert proc.stdout is not None
        while True:
            line = proc.stdout.readline()
            if not line:
                break
            proc.output.append(line)

            if event.is_set():
                startup_lines.append(line)
            else:
                lines.append(line)

            if wait_for is not None and wait_for in line:
                # Set the starting event if we see what we're waiting for
                # to indicate the process is ready.
                event.set()

        stdout = b"".join(lines + startup_lines)
        if verbose:
            logger.warning(
                "Read %d bytes from %s in %.1f sec",
                len(stdout),
                cmd[0],
                time.monotonic() - t0,
            )
            if stdout:
                try:
                    stdout = stdout.decode("latin-1")
                except Exception:
                    stdout = str(stdout)

                logger.warning(
                    "Standard output for %s:\n" "    %s\n\n",
                    cmd[0],
                    textwrap.indent(str(stdout), "    "),
                )

    slurp = threading.Thread(daemon=True, target=read_stdout)
    slurp.start()

    if stdin_text:
        proc.stdin.write(stdin_text)
        proc.stdin.flush()

    # Wait for the "ready" message event, up to ``startup_time`` seconds
    event.wait(startup_time)
    died_early = None
    try:
        yield proc
    finally:
        if must_survive:
            died_early = proc.poll()
        if quiescence_period > 0:
            logger.debug("Waiting for quiescence period of %.1f sec", quiescence_period)
            time.sleep(quiescence_period)

        if interactive:
            logger.debug("Exiting interactive process %s", cmd[0])
            proc.stdin.close()
        else:
            logger.debug("Terminating non-interactive process %s", cmd[0])
            proc.terminate()
        proc.wait()
        logger.info("Process %s exited", cmd[0])
        slurp.join()
    if died_early is not None:
        raise RuntimeError(f"{cmd[0]} died during the test (exit status {died_early})")

@contextlib.contextmanager
def run_ioc(
    *arglist: str,
    startup_time: float = 0.5,
    db_file: Optional[str] = config.test_ioc_db,
    dbd_file: Optional[str] = None,
    ioc_port: int = config.default_ioc_port,
    verbose: bool = config.verbose,
) -> Generator[subprocess.Popen, None, None]:
    """
    Starts a test IOC process with the provided configuration.

    Parameters
    ----------
    *arglist : str
        Extra arguments to pass to the IOC process.

    startup_time : float, optional
        Time to wait for the IOC to be ready.

    db_file : str, optional
        Path to the IOC database.  Defaults to ``test_ioc_db``.

    dbd_file : str, optional
        Path to the IOC database definition.  Defaults to using the database
        definition provided with epics-base/softIoc.

    ioc_port : int, optional
        The IOC port number to listen on - defaults to ``default_ioc_port``.
    """
    env = dict(os.environ)
    env["EPICS_CA_SERVER_PORT"] = str(ioc_port)
    env["EPICS_CA_ADDR_LIST"] = "localhost"
    env["EPICS_CA_AUTO_ADDR_LIST"] = "NO"
    # IOC_ environment overrides
    for v in list(os.environ.keys()):
        if v.startswith("IOC_"):
            env[v.replace("IOC_", "", 1)] = os.environ[v]

    assert config.ioc_executable is not None

    cmd = [config.ioc_executable]
    if dbd_file is not None:
        cmd.extend(["-D", dbd_file])

    if db_file is not None:
        cmd.extend(["-d", db_file])

    cmd.extend(arglist)

    with run_process(
        cmd,
        env,
        verbose=verbose,
        interactive=True,
        wait_for=b"epics>",
        startup_time=startup_time,
    ) as proc:
        yield proc


class ScriptedIoc:
    """A running `scripted_ioc` process: send it commands with `command()`."""

    def __init__(self, proc: subprocess.Popen):
        self.proc = proc

    def command(self, line: str, timeout: float = 10.0):
        """Sends one command and waits until it's in effect."""
        mark = len(self.proc.output)
        self.proc.stdin.write((line + "\n").encode())
        self.proc.stdin.flush()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for out in self.proc.output[mark:]:
                if out.startswith(b"scripted-ioc: ok " + line.encode()):
                    return
                if out.startswith(b"scripted-ioc: error " + line.encode()):
                    raise RuntimeError(out.decode(errors="replace"))
            time.sleep(0.02)
        raise TimeoutError(f"scripted IOC didn't confirm {line!r}")


@contextlib.contextmanager
def run_scripted_ioc(
    *pvnames: str,
    ioc_port: int = config.default_ioc_port,
    verbose: bool = config.verbose,
) -> Generator[ScriptedIoc, None, None]:
    """
    Starts a scriptable upstream IOC (``scripted_ioc.py``, a caproto server) serving the
    double PVs ``pvnames`` on 127.0.0.1 and ``ioc_port``. Its answers can be made to fail, be
    delayed or withheld -- see the module's docstring for its commands.
    """
    env = dict(os.environ)
    env["EPICS_CA_SERVER_PORT"] = str(ioc_port)
    env["EPICS_CA_AUTO_ADDR_LIST"] = "NO"
    env["EPICS_CA_ADDR_LIST"] = "127.0.0.1"
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "scripted_ioc.py")
    with run_process(
        [sys.executable, "-u", script, *pvnames],
        env,
        verbose=verbose,
        interactive=True,
        wait_for=b"scripted-ioc: ready",
        startup_time=10.0,
        must_survive=True,
    ) as proc:
        yield ScriptedIoc(proc)


@contextlib.contextmanager
def run_gateway(
    access: str = config.default_access,
    pvlist: str = config.default_pvlist,
    ioc_port: int = config.default_ioc_port,
    gateway_port: int = config.default_gateway_port,
    verbose: bool = config.verbose_gateway,
    stats_prefix: str = "gwtest",
    put_log_text_addr: Optional[str] = None,
    put_log_text_config: int = 1,
    put_log_json_addr: Optional[str] = None,
    put_log_json_config: int = 1,
    put_log_file: Optional[str] = None,
    extra_commands: Optional[List[str]] = None,
    read_only: bool = False,
    beacon_addrlist: Optional[str] = None,
    server_options: Optional[Dict[str, Any]] = None,
) -> Generator[subprocess.Popen, None, None]:
    """
    Starts a gateway process with the provided configuration.

    The rsrv-based Gateway has no CLI parsing at all: it's driven entirely by iocsh
    commands fed over stdin. This writes a p4p-style JSON configuration with one upstream
    client ("default", the test IOC on ``ioc_port``) and one server ("gw", on 127.0.0.1 and
    ``gateway_port``) using ``pvlist`` and ``access``, loads it with ``gateLoadConfig``,
    then runs ``extra_commands`` and ``gateStart``, and waits for the CA server to start.

    Parameters
    ----------
    access : str, optional
        Path to an access security (ACF) file. If it exists and is non-empty, it's the
        server's "access" file.

    pvlist : str, optional
        Path to a pvlist file (see `bre_pvlist_to_regex`).  Defaults to ``default_pvlist``.
        If empty or missing, the server has no pvlist, so it allows every name.

    ioc_port : int, optional
        The IOC port number - defaults to ``default_ioc_port``.

    gateway_port : int, optional
        The gateway port number - defaults to ``default_gateway_port``.

    verbose : bool, optional
        Controls whether the gateway subprocess's stdout is logged (see `run_process`).
        There's no CLI debug-level flag to additionally forward.

    stats_prefix : str, optional
        Prefix for the gateway statistics PVs (``<prefix>:vctotal`` etc, see
        `GatewayStats`): the server's "statusprefix" is ``<prefix>:``.

    put_log_text_addr, put_log_json_addr : str, optional
        ``host:port`` (or whitespace-separated list) of caPutLog network log-server
        destination(s); if given, loaded via `gateLoadPutLogText`/`gateLoadPutLogJson`
        respectively (requires ``access`` to grant TRAPWRITE on the relevant ASG rule --
        see ``testTop/pyTestsApp/gateway_tests/test_caputlog_network.py``).

    put_log_text_config, put_log_json_config : int, optional
        caPutLog config level for the corresponding sink: -1 disable / 0 on-change /
        1 log-all / 2 log-all-no-filter (1 and 2 are equivalent in this reimplementation).

    put_log_file : str, optional
        Path for a local put-log file (drop-in replacement for the old Gateway's own
        "-putlog <file>"); if given, loaded via `gateLoadPutLogFile`. Always logs every
        trapped write (no config level -- the old file writer had none, unlike the network
        sinks above).

    extra_commands : list of str, optional
        Additional iocsh commands, issued after ``gateLoadConfig`` and before ``gateStart``
        -- e.g. ``gateCreateClient``/``gateAddPV gw ...`` for a second upstream IOC.

    read_only : bool, optional
        The configuration's top-level "readOnly".
    beacon_addrlist : str, optional
        Send the server's beacons only there ("addr:port"; its "addrlist", with
        "autoaddrlist" off), e.g. to a test's own UDP socket.

    server_options : dict, optional
        More keys of the server's configuration, e.g. ``{"getcache": True}``.
    """
    tmp_files = []

    def tmp_file(suffix: str, text: str) -> str:
        fp = tempfile.NamedTemporaryFile(mode="wt", suffix=suffix, delete=False)
        fp.write(text)
        fp.close()
        tmp_files.append(fp.name)
        return fp.name

    server: Dict[str, Any] = {
        "name": "gw",
        "clients": ["default"],
        "interface": ["127.0.0.1"],
        "serverport": gateway_port,
    }
    if pvlist and os.path.exists(pvlist):
        # latin-1 can decode any byte sequence, matching how custom_environment() writes
        # pvlist_contents (default encoding="latin-1") without risking a UnicodeDecodeError.
        with open(pvlist, "rt", encoding="latin-1") as fp:
            pvlist_text = fp.read()
        server["pvlist"] = tmp_file(".pvlist", bre_pvlist_to_regex(pvlist_text))
    if access and os.path.exists(access) and os.path.getsize(access) > 0:
        server["access"] = os.path.abspath(access)
    if stats_prefix:
        server["statusprefix"] = f"{stats_prefix}:"
    if beacon_addrlist:
        server["addrlist"] = beacon_addrlist
        server["autoaddrlist"] = False
    # GATEWAY_GETCACHE=YES runs the tests with gets answered from the cache ("getcache"),
    # which exercises the cache's conversions (CI's coverage job runs the suite both ways).
    # A test's own server_options decide, if they say.
    if config.getcache:
        server["getcache"] = True
    if server_options:
        server.update(server_options)
    gateway_config = {
        "version": 2,
        "readOnly": read_only,
        "clients": [
            {
                "name": "default",
                "addrlist": "localhost",
                "autoaddrlist": False,
                "serverport": ioc_port,
            }
        ],
        "servers": [server],
    }

    env = dict(os.environ)
    try:
        config_file = tmp_file(".json", json.dumps(gateway_config, indent=2))
        startup_commands = ""
        if put_log_text_addr:
            startup_commands += f"gateLoadPutLogText {put_log_text_addr} {put_log_text_config} 5.0\n"
        if put_log_json_addr:
            startup_commands += f"gateLoadPutLogJson {put_log_json_addr} {put_log_json_config} 5.0\n"
        if put_log_file:
            startup_commands += f"gateLoadPutLogFile {put_log_file}\n"
        startup_commands += f"gateLoadConfig {config_file}\n"
        for command in extra_commands or []:
            startup_commands += command + "\n"
        startup_commands += "gateStart\n"

        with run_process(
            [config.gateway_executable],
            env,
            verbose=verbose,
            interactive=True,
            wait_for=b"gateStart: CA server running",
            startup_time=10.0,
            stdin_text=startup_commands.encode(),
            must_survive=True,
        ) as proc:
            yield proc
    finally:
        for name in tmp_files:
            os.unlink(name)


@contextlib.contextmanager
def local_channel_access(
    ioc_port: int = config.default_ioc_port,
    gateway_port: int = config.default_gateway_port,
) -> Generator[None, None, None]:
    """
    Configures environment variables to only talk to the provided ports.

    Parameters
    ----------
    ioc_port : int, optional
        The integer port numbers to configure for EPICS_CA_ADDR_LIST for the
        IOC.
    gateway_port : int, optional
        The integer port numbers to configure for EPICS_CA_ADDR_LIST for the
        gateway.
    """
    address_list = " ".join(
        (
            f"localhost:{ioc_port}",
            f"localhost:{gateway_port}",
        )
    )
    with (
        context_set_env("EPICS_CA_AUTO_ADDR_LIST", "NO"),
        context_set_env("EPICS_CA_ADDR_LIST", address_list),
    ):
        reset_libca()
        yield


@contextlib.contextmanager
def context_set_env(key: str, value: Any):
    """Context manager to set - and then reset - an environment variable."""
    orig_value = os.environ.get(key, None)
    try:
        os.environ[key] = str(value)
        yield orig_value
    finally:
        if orig_value is not None:
            os.environ[key] = orig_value
        else:
            os.environ.pop(key, None)


def is_pyepics_libca_initialized() -> bool:
    """Has pyepics' LIBCA been initialized?"""
    return epics.ca.libca not in (None, epics.ca._LIBCA_FINALIZED)


def connect_libca() -> None:
    if not is_pyepics_libca_initialized():
        gc.collect()
        epics.ca.initialize_libca()


def disconnect_libca() -> None:
    if is_pyepics_libca_initialized():
        epics.ca.finalize_libca()
        epics.ca.clear_cache()


def reset_libca() -> None:
    disconnect_libca()
    connect_libca()


@contextlib.contextmanager
def gateway_channel_access_env(port: int = config.default_gateway_port):
    """Set the environment up for communication solely with the spawned gateway."""
    with (
        context_set_env("EPICS_CA_AUTO_ADDR_LIST", "NO"),
        context_set_env("EPICS_CA_ADDR_LIST", f"localhost:{port}"),
    ):
        reset_libca()
        yield


@contextlib.contextmanager
def ioc_channel_access_env(port: int = config.default_ioc_port):
    """Set the environment up for communication solely with the spawned IOC."""
    with (
        context_set_env("EPICS_CA_AUTO_ADDR_LIST", "NO"),
        context_set_env("EPICS_CA_ADDR_LIST", f"localhost:{port}"),
    ):
        reset_libca()
        yield


@dataclasses.dataclass
class EnvironmentInfo:
    """
    Test environment information.

    An instance of this is used as a fixture for ``standard_env``.
    """

    access: str
    pvlist: str
    db_file: str
    dbd_file: Optional[str]


@contextlib.contextmanager
def file_test_environment(
    access: str,
    pvlist: str,
    db_file: str,
    dbd_file: Optional[str] = None,
) -> Generator[EnvironmentInfo, None, None]:
    """
    Test environment using already-existing files on disk.

    Parameters
    ----------
    access : str
        The access rights filename.
    pvlist : str
        The pvlist filename.
    db_file : str
        Path to the IOC database.
    dbd_file : str, optional
        Path to the IOC database definition.  Defaults to using the database
        definition provided with epics-base/softIoc.
    """
    with (
        run_gateway(access=access, pvlist=pvlist),
        run_ioc(db_file=db_file, dbd_file=dbd_file),
        local_channel_access(),
    ):
        yield EnvironmentInfo(
            access=access,
            pvlist=pvlist,
            db_file=db_file,
            dbd_file=dbd_file,
        )


@pytest.fixture(scope="function")
def standard_env() -> Generator[EnvironmentInfo, None, None]:
    with file_test_environment(
        access=config.default_access,
        pvlist=config.default_pvlist,
        db_file=config.test_ioc_db,
    ) as env:
        yield env


@contextlib.contextmanager
def custom_environment(
    access_contents: str,
    pvlist_contents: str,
    db_contents: str = "",
    db_file: Optional[str] = config.test_ioc_db,
    dbd_file: Optional[str] = None,
    encoding: str = "latin-1",
    ioc_args: Optional[List[str]] = None,
    gateway_args: Optional[List[str]] = None,
    put_log_file: Optional[str] = None,
    gateway_commands: Optional[List[str]] = None,
) -> Generator[EnvironmentInfo, None, None]:
    """
    Run a gateway and an IOC in a custom environment, specifying the raw
    contents of the access control file and the pvlist.

    Parameters
    ----------
    access_contents : str, optional
        The gateway access control configuration contents.

    pvlist_contents : str, optional
        The gateway pvlist configuration contents.

    db_contents : str, optional
        Additional database text to add to ``db_file``, if specified.

    db_file : str, optional
        Path to the IOC database.  Defaults to ``test_ioc_db``.  This is loaded
        in addition to ``db_contents``, if specified.

    dbd_file : str, optional
        Path to the IOC database definition.  Defaults to using the database
        definition provided with epics-base/softIoc.

    put_log_file : str, optional
        Forwarded to `run_gateway`'s ``put_log_file`` -- see there.

    gateway_commands : list of str, optional
        Forwarded to `run_gateway`'s ``extra_commands`` -- see there.
    """
    gateway_args = gateway_args or []
    ioc_args = ioc_args or []
    if db_file is not None:
        with open(db_file, "rt") as fp:
            existing_db_contents = fp.read()
        db_contents = "\n".join((existing_db_contents, textwrap.dedent(db_contents)))

    access_contents = textwrap.dedent(access_contents)
    pvlist_contents = textwrap.dedent(pvlist_contents)
    db_contents = textwrap.dedent(db_contents)
    with (
        tempfile.NamedTemporaryFile() as access_fp,
        tempfile.NamedTemporaryFile() as pvlist_fp,
        tempfile.NamedTemporaryFile() as dbfile_fp,
    ):

        access_fp.write(access_contents.encode(encoding))
        access_fp.flush()

        pvlist_fp.write(pvlist_contents.encode(encoding))
        pvlist_fp.flush()

        dbfile_fp.write(db_contents.encode(encoding))
        dbfile_fp.flush()

        logger.info(
            "Access rights:\n%s",
            textwrap.indent(access_contents, "    "),
        )
        logger.info(
            "PVList:\n%s",
            textwrap.indent(pvlist_contents, "    "),
        )
        del gateway_args  # the rsrv-based Gateway has no CLI args to forward
        with (
            run_gateway(
                access=access_fp.name,
                pvlist=pvlist_fp.name,
                put_log_file=put_log_file,
                extra_commands=gateway_commands,
            ),
            run_ioc(*ioc_args, db_file=dbfile_fp.name, dbd_file=dbd_file),
            local_channel_access(),
        ):
            yield EnvironmentInfo(
                access=access_fp.name,
                pvlist=pvlist_fp.name,
                db_file=dbfile_fp.name,
                dbd_file=dbd_file,
            )


class PyepicsCallback(Protocol):
    def __call__(self, pvname: str = "", value: Any = None, **kwargs) -> None:
        ...


def _monitored_pv(
    pvname: str, callback: Optional[PyepicsCallback], **kwargs
) -> epics.PV:
    """
    A connected PV. With a callback, also waits for it to get the monitor's initial update:
    otherwise a put right afterwards may come first, and there is one update less.
    """
    pv = epics.PV(pvname, **kwargs)
    if callback is None:
        pv.wait_for_connection()
        return pv
    initial_update = threading.Event()
    pv.add_callback(callback)
    # Callbacks are called in the order they were added.
    index = pv.add_callback(lambda **_: initial_update.set())
    pv.wait_for_connection()
    initial_update.wait(timeout=5.0)
    pv.remove_callback(index)
    return pv


def get_pv_pair(
    pvname: str,
    *,
    ioc_prefix: str = "ioc:",
    gateway_prefix: str = "gateway:",
    ioc_callback: Optional[PyepicsCallback] = None,
    gateway_callback: Optional[PyepicsCallback] = None,
    **kwargs,
) -> Tuple[epics.PV, epics.PV]:
    """
    Get a PV pair - a direct PV and a gateway PV.

    Parameters
    ----------
    pvname : str
        The PV name suffix, not including "ioc:" or "gateway:".

    ioc_prefix : str, optional
        The prefix to add for direct IOC communication.

    gateway_prefix : str, optional
        The prefix to add for gateway communication.

    ioc_callback : callable, optional
        A callback function to use for value updates of the IOC PV.

    gateway_callback : callable, optional
        A callback function to use for value updates of the gateway PV.

    **kwargs :
        Keyword arguments are passed to both ``epics.PV()`` instances.

    Returns
    -------
    ioc_pv : epics.PV
        The direct IOC PV.

    gateway_pv : epics.PV
        The gateway PV.
    """
    ioc_pv = _monitored_pv(ioc_prefix + pvname, ioc_callback, **kwargs)
    gateway_pv = _monitored_pv(gateway_prefix + pvname, gateway_callback, **kwargs)
    return (ioc_pv, gateway_pv)


class GatewayStats:
    """
    Gateway statistics interface.

    Instantiate and call ``.update()`` to retrieve the number of virtual
    circuits through ``.vctotal``, for example.
    """

    vctotal: Optional[int] = None
    pvtotal: Optional[int] = None
    connected: Optional[int] = None
    active: Optional[int] = None
    inactive: Optional[int] = None

    def __init__(self, prefix="gwtest:"):
        self._vctotal = epics.ca.create_channel(f"{prefix}vctotal")
        self._pvtotal = epics.ca.create_channel(f"{prefix}pvtotal")
        self._connected = epics.ca.create_channel(f"{prefix}connected")
        self._active = epics.ca.create_channel(f"{prefix}active")
        self._inactive = epics.ca.create_channel(f"{prefix}inactive")
        self.update()

    def update(self):
        """Update gateway statistics."""
        self.vctotal = epics.ca.get(self._vctotal)
        self.pvtotal = epics.ca.get(self._pvtotal)
        self.connected = epics.ca.get(self._connected)
        self.active = epics.ca.get(self._active)
        self.inactive = epics.ca.get(self._inactive)


@epics.ca.withInitialContext
def get_prop_support(*, reset_pyepics: bool = True):
    """Is DBE_PROPERTY supported?"""
    events_received_ioc = 0
    def on_change_ioc(**_):
        nonlocal events_received_ioc
        events_received_ioc += 1

    with file_test_environment(
        access=config.default_access,
        pvlist=config.default_pvlist,
        db_file=config.test_ioc_db,
    ):
        passive0 = epics.PV("ioc:passive0", auto_monitor=epics.dbr.DBE_PROPERTY)
        if not passive0.wait_for_connection():
            raise RuntimeError(
                "Unable to check for DBE_PROPERTY support; failed to connect to "
                "test PV."
            )
        passive0.add_callback(on_change_ioc)
        passive0.get()

        passive0_high = epics.PV("ioc:passive0.HIGH", auto_monitor=None)
        passive0_high.put(18.0, wait=True)
        time.sleep(0.2)

    return events_received_ioc == 2


@pytest.fixture(scope="session")
def prop_supported() -> bool:
    """Is DBE_PROPERTY supported?"""
    with ProcessPoolExecutor() as exec:
        future = exec.submit(get_prop_support)

    return future.result()


@pytest.fixture(scope="session")
def caputlog_supported() -> bool:
    """
    Was the gateway under test built with caPutLog support?

    caPutLog support (gateLoadPutLogText/gateLoadPutLogJson) is only compiled in when CAPUTLOG
    is set in RELEASE.local at build time (see src/Makefile's WITH_CAPUTLOG). Without it, both
    iocsh commands are still registered but are stubs that just log that the feature isn't
    built in (see GateLogic.cpp) -- that stub's own log message is a unique string in the
    compiled binary, checked here directly rather than re-invoking `make` (which may not even
    apply to a gateway binary installed/tested from somewhere other than this source tree).
    """
    with open(config.gateway_executable, "rb") as fp:
        return b"caPutLog support not built in" not in fp.read()


def find_differences(
    struct1: Mapping[str, Any],
    struct2: Mapping[str, Any],
    desc1: str,
    desc2: str,
    skip_keys: Optional[List[str]] = None,
) -> Generator[Tuple[str, Any, Any], None, None]:
    """
    Compare two "structures" and yield keys and values which differ.

    Parameters
    ----------
    struct1 : dict
        The first structure to compare.  Pairs with the user-friendly ``desc1``
        description. This is a pyepics-provided dictionaries of information
        such as timestamp, value, alarm status, and so on.

    struct2 : dict
        The second structure to compare.  Pairs with the user-friendly
        ``desc2`` description.

    desc1 : str
        A description for the first structure.

    desc2 : str
        A description for the second structure.

    skip_keys : list of str, optional
        List of keys to skip when comparing.  Defaults to ['chid'].

    Yields
    ------
    key : str
        The key that differs.

    value1 :
        The value from struct1.

    value1 :
        The value from struct2.
    """
    if skip_keys is None:
        skip_keys = ["chid"]

    for key in sorted(set(struct1).union(struct2)):
        if key in skip_keys:
            continue

        try:
            value1 = struct1[key]
        except KeyError:
            raise RuntimeError(f"Missing key {key} in the {desc1} struct")

        try:
            value2 = struct2[key]
        except KeyError:
            raise RuntimeError(f"Missing key {key} in the {desc2} struct")

        if hasattr(value2, "tolist"):
            value2 = tuple(value2.tolist())
        if hasattr(value1, "tolist"):
            value1 = tuple(value1.tolist())

        try:
            if math.isnan(value1) and math.isnan(value2):
                # nan != nan, remember?
                continue
        except TypeError:
            ...

        if value2 != value1:
            yield key, value1, value2


def compare_structures(
    struct1: Mapping[str, Any],
    struct2: Mapping[str, Any],
    desc1: str = "Gateway",
    desc2: str = "IOC",
) -> str:
    """
    Compare two "structures" (mappings) and return a human-friendly message
    showing the difference.

    Identical structures will return an empty string.

    Parameters
    ----------
    struct1 : dict
        The first structure to compare.  Pairs with the user-friendly ``desc1``
        description. This is a pyepics-provided dictionaries of information
        such as timestamp, value, alarm status, and so on.

    struct2 : dict
        The second structure to compare.  Pairs with the user-friendly
        ``desc2`` description.

    desc1 : str
        User-friendly description of ``struct1``, by default referring to
        the gateway.

    desc2 : str
        User-friendly description of ``struct2``, by default referring to
        the IOC.
    """
    differences = []
    for key, value1, value2 in find_differences(struct1, struct2, desc1, desc2):
        differences.append(
            f"Element '{key}' : {desc1} has '{value1}', but " f"{desc2} has '{value2}'"
        )
    return "\n\t".join(differences)


@contextlib.contextmanager
def ca_subscription(
    pvname: str,
    callback: PyepicsCallback,
    mask: int = epics.dbr.DBE_VALUE,
    form: str = "time",
    count: int = 0,
    timeout: float = 10.0,
) -> Generator[int, None, None]:
    """
    Create a low-level channel and subscription for a provided pvname.

    Yields channel identifier.

    Parameters
    ----------
    pvname : str
        The PV name suffix, not including "ioc:" or "gateway:".

    callback : callable
        A callback function to use for value updates.

    mask : int, optional
        The DBE mask to use for subscriptions.

    form : {"native", "time", "ctrl"}, optional
        The form to request.

    count : int, optional
        The number of elements to request.

    timeout : float, optional
        The timeout in seconds for connection.

    Yields
    ------
    channel : int
        The Channel Access client channel ID.
    """
    event_id = None
    chid = epics.ca.create_channel(pvname)
    try:
        connected = epics.ca.connect_channel(chid, timeout=timeout)
        assert connected, f"Could not connect to channel: {pvname}"

        (_, _, event_id) = epics.ca.create_subscription(
            chid,
            mask=mask,
            use_time=form == "time",
            use_ctrl=form == "ctrl",
            callback=callback,
            count=count,
        )
        yield chid
    finally:
        if event_id is not None:
            epics.ca.clear_subscription(event_id)
        epics.ca.clear_channel(chid)


@contextlib.contextmanager
def ca_subscription_pair(
    pvname: str,
    ioc_callback: PyepicsCallback,
    gateway_callback: PyepicsCallback,
    mask: int = epics.dbr.DBE_VALUE,
    form: str = "time",
    count: int = 0,
    timeout: float = 10.0,
    ioc_prefix: str = "ioc:",
    gateway_prefix: str = "gateway:",
) -> Generator[Tuple[int, int], None, None]:
    """
    Create low-level channels + subscriptions for IOC and gateway PVs.

    Parameters
    ----------
    pvname : str
        The PV name suffix, not including "ioc:" or "gateway:".

    ioc_callback : callable
        A callback function to use for value updates of the IOC PV.

    gateway_callback : callable
        A callback function to use for value updates of the gateway PV.

    mask : int, optional
        The DBE mask to use for subscriptions.

    form : {"native", "time", "ctrl"}, optional
        The form to request.

    count : int, optional
        The number of elements to request.

    timeout : float, optional
        The timeout in seconds for connection.

    ioc_prefix : str, optional
        The prefix to add for direct IOC communication.

    gateway_prefix : str, optional
        The prefix to add for gateway communication.

    Yields
    ------
    ioc_channel : int
        The IOC Channel Access client channel ID.

    gateway_channel : int
        The gateway Channel Access client channel ID.
    """
    with ca_subscription(
        ioc_prefix + pvname,
        ioc_callback,
        mask=mask,
        form=form,
        count=count,
        timeout=timeout,
    ) as ioc_channel:
        with ca_subscription(
            gateway_prefix + pvname,
            gateway_callback,
            mask=mask,
            form=form,
            count=count,
            timeout=timeout,
        ) as gateway_channel:
            yield ioc_channel, gateway_channel


def pyepics_caget(
    pvname: str,
    form: str = "time",
    count: int = 0,
    timeout: float = 10.0,
) -> Dict[str, Any]:
    """
    Use low-level pyepics.ca to get data from a PV.

    Parameters
    ----------
    pvname : str
        The PV name.

    form : {"native", "time", "ctrl"}
        The form to request.

    count : int
        The number of elements to request.

    Returns
    -------
    data : dict
        The PV data, with keys such as "timestamp" or "value".
    """
    chid = epics.ca.create_channel(pvname)
    try:
        connected = epics.ca.connect_channel(chid, timeout=timeout)
        assert connected, f"Could not connect to channel: {pvname}"

        if form in ("time", "ctrl"):
            ftype = epics.ca.promote_type(
                chid, use_time=form == "time", use_ctrl=form == "ctrl"
            )
        elif form == "native":
            ftype = epics.ca.field_type(chid)
        else:
            raise ValueError(f"Unsupported form={form}")

        return epics.ca.get_with_metadata(
            chid, ftype=ftype, count=count, timeout=timeout
        )
    finally:
        epics.ca.clear_channel(chid)


def pyepics_caget_pair(
    pvname: str,
    form: str = "time",
    count: int = 0,
    timeout: float = 10.0,
    ioc_prefix: str = "ioc:",
    gateway_prefix: str = "gateway:",
) -> Tuple[Dict[str, Any], Dict[str, Any]]:
    """
    Use low-level pyepics.ca to get data from a direct PV and a gateway PV.

    Parameters
    ----------
    pvname : str
        The PV name suffix, not including "ioc:" or "gateway:".

    form : {"native", "time", "ctrl"}
        The form to request.

    count : int
        The number of elements to request.

    ioc_prefix : str, optional
        The prefix to add for direct IOC communication.

    gateway_prefix : str, optional
        The prefix to add for gateway communication.

    Returns
    -------
    ioc_data : dict
        The direct IOC PV data.

    gateway_data : dict
        The gateway PV data.
    """
    return (
        pyepics_caget(
            pvname=ioc_prefix + pvname,
            form=form,
            count=count,
            timeout=timeout,
        ),
        pyepics_caget(
            pvname=gateway_prefix + pvname,
            form=form,
            count=count,
            timeout=timeout,
        ),
    )


def pyepics_caput(
    pvname: str,
    value: Any,
    timeout: float = 10.0,
) -> None:
    """
    Use low-level pyepics.ca to put data to a PV.

    Parameters
    ----------
    pvname : str
        The PV name.

    value :
        The value to put.

    timeout : float, optional
        Timeout in seconds.
    """
    chid = epics.ca.create_channel(pvname)
    try:
        connected = epics.ca.connect_channel(chid, timeout=timeout)
        assert connected, f"Could not connect to channel: {pvname}"
        logger.warning("Connected to %s on %s", pvname, epics.ca.host_name(chid))
        epics.ca.put(chid, value, timeout=timeout)
    finally:
        epics.ca.clear_channel(chid)


@pytest.fixture(autouse=True)
def fix_pyepics_reinitialization():
    logger.debug("Performing garbage collection...")
    gc.collect()
    logger.debug("Initializing libca with pyepics")
    epics.ca.initialize_libca()
    yield
    logger.debug("Finalizing libca with pyepics")
    if is_pyepics_libca_initialized():
        epics.ca.finalize_libca()
