"""
gateway-v2: the classic Gateway's command line, environment and pvlist, converted.

- Patterns: the classic Gateway's default build matched them with glibc's re_compile_pattern()
  and re_match() in Emacs syntax; the gateway matches the converted pattern with PCRE2 as
  "(?:pattern)\\z", anchored. Both engines are called here (ctypes) on the same names, for
  chosen and for random patterns.
- The pvlist, command line and environment conversions.
- The gateway run by gateway-v2 in the foreground with -log, and with -server, restarted by
  gateway.restart and stopped by gateway.killer.
"""

import contextlib
import ctypes
import ctypes.util
import importlib.machinery
import importlib.util
import json
import os
import random
import signal
import subprocess
import tempfile
import time

import epics
import pytest

from . import config, conftest

SCRIPT = os.path.join(os.path.dirname(config.gateway_executable), "gateway-v2")


def load_script():
    loader = importlib.machinery.SourceFileLoader("gateway_v2", SCRIPT)
    spec = importlib.util.spec_from_loader("gateway_v2", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


gw2 = load_script()


# --- the two regex engines ----------------------------------------------------------------

libc = ctypes.CDLL(ctypes.util.find_library("c"))
# The classic Gateway's default regex library: glibc's (or GNU regex, elsewhere).
needs_glibc_regex = pytest.mark.skipif(not hasattr(libc, "re_compile_pattern"),
                                       reason="no GNU regex in the C library")
if hasattr(libc, "re_compile_pattern"):
    libc.re_compile_pattern.restype = ctypes.c_char_p
    libc.re_compile_pattern.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p]
    libc.re_match.restype = ctypes.c_int
    libc.re_match.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int,
                              ctypes.c_void_p]
    libc.regfree.argtypes = [ctypes.c_void_p]

pcre2 = ctypes.CDLL(ctypes.util.find_library("pcre2-8") or "libpcre2-8.so.0")
pcre2.pcre2_compile_8.restype = ctypes.c_void_p
pcre2.pcre2_compile_8.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32,
                                  ctypes.POINTER(ctypes.c_int),
                                  ctypes.POINTER(ctypes.c_size_t), ctypes.c_void_p]
pcre2.pcre2_match_data_create_from_pattern_8.restype = ctypes.c_void_p
pcre2.pcre2_match_data_create_from_pattern_8.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
pcre2.pcre2_match_8.restype = ctypes.c_int
pcre2.pcre2_match_8.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
                                ctypes.c_size_t, ctypes.c_uint32, ctypes.c_void_p,
                                ctypes.c_void_p]
pcre2.pcre2_pattern_info_8.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p]
pcre2.pcre2_match_data_free_8.argtypes = [ctypes.c_void_p]
pcre2.pcre2_code_free_8.argtypes = [ctypes.c_void_p]
PCRE2_ANCHORED = 0x80000000
PCRE2_INFO_CAPTURECOUNT = 4


class Glibc:
    """A pattern as the classic Gateway compiled and matched it (default build, Linux)."""

    def __init__(self, pattern: str):
        assert ctypes.c_ulong.in_dll(libc, "re_syntax_options").value == 0
        self.buf = ctypes.create_string_buffer(512)
        p = pattern.encode()
        err = libc.re_compile_pattern(p, len(p), self.buf)
        self.error = err.decode() if err else None

    def fullmatch(self, name: str) -> bool:
        n = name.encode()
        return libc.re_match(self.buf, n, len(n), 0, None) == len(n)

    def __del__(self):
        libc.regfree(self.buf)


class Pcre2:
    """A pattern as the gateway compiles and matches it (gate_compile_pattern())."""

    def __init__(self, pattern: str):
        full = f"(?:{pattern})\\z".encode()
        err, off = ctypes.c_int(), ctypes.c_size_t()
        self.code = pcre2.pcre2_compile_8(full, len(full), PCRE2_ANCHORED, ctypes.byref(err),
                                          ctypes.byref(off), None)
        assert self.code, f"PCRE2 rejects {pattern!r} (error {err.value} at {off.value})"
        self.md = pcre2.pcre2_match_data_create_from_pattern_8(self.code, None)

    def fullmatch(self, name: str) -> bool:
        n = name.encode()
        return pcre2.pcre2_match_8(self.code, n, len(n), 0, 0, self.md, None) >= 0

    def captures(self) -> int:
        count = ctypes.c_uint32()
        pcre2.pcre2_pattern_info_8(self.code, PCRE2_INFO_CAPTURECOUNT, ctypes.byref(count))
        return count.value

    def __del__(self):
        pcre2.pcre2_match_data_free_8(self.md)
        pcre2.pcre2_code_free_8(self.code)


def check_same(pattern: str, names):
    v2 = Glibc(pattern)
    assert v2.error is None, f"glibc rejects {pattern!r}: {v2.error}"
    for capture in (False, True):
        converted = gw2.emacs_to_pcre(pattern, capture)
        v3 = Pcre2(converted)
        for name in names:
            assert v2.fullmatch(name) == v3.fullmatch(name), (
                f"{pattern!r} -> {converted!r} on {name!r}: classic {v2.fullmatch(name)}"
            )
        if capture:
            assert v3.captures() == gw2.emacs_group_count(pattern)


CASES = {
    # operators the classic Gateway's pvlists actually use
    r"ioc:.*": ["ioc:a", "ioc:", "io", "xioc:a"],
    r"gateway:\(.*\)": ["gateway:x", "gateway:", "gw:x"],
    r"\(ab\)*c": ["c", "abc", "ababc", "abac"],
    r"a\|bc": ["a", "bc", "abc", "a|bc"],
    r"a\(b\|c\)d": ["abd", "acd", "ad", "abcd"],
    r"[A-Z][a-z0-9_]*:\w+": ["Ab:x", "A:x", "a:x", "A_b:", "A9:x_1"],
    # Emacs syntax: + and ? are operators, | ( ) { } literal
    r"a+": ["a", "aaa", "", "a+"],
    r"a\+": ["a+", "aa"],
    r"a?b": ["b", "ab", "a?b"],
    r"a|b": ["a|b", "a", "b"],
    r"(ab)": ["(ab)", "ab"],
    r"a{2}": ["a{2}", "aa"],
    r"a\{2\}": ["a{2}", "aa"],
    # anchors and literal ^ $ *
    r"^a$": ["a", "^a$"],
    r"a^b": ["a^b", "ab"],
    r"a$b": ["a$b", "ab"],
    r"\(^a\)": ["a"],
    r"a\|^b": ["a", "b", "^b"],
    r"a$\|b": ["a", "b", "a$"],
    r"*a": ["*a", "a"],
    r"\(*a\)": ["*a", "a"],
    r"a\|*b": ["a", "*b", "b"],
    r"^*a": ["*a", "a"],
    r"a**": ["", "a", "aa"],
    r"a+?": ["", "a", "aa"],
    r"a?+": ["", "a", "aa"],
    r"\(a\)+?b": ["b", "ab", "aab"],
    # bracket expressions: no classes, backslash literal, ] first literal
    r"[[:digit:]]": ["5", ":", "[", "d]", ":]"],
    r"[\d]": ["\\", "d", "1"],
    r"[]a]": ["]", "a", "b"],
    r"[^]a]": ["]", "a", "b"],
    r"[a-]": ["a", "-", "b"],
    r"[-a]": ["a", "-"],
    r"[z-a]x": ["x", "zx", "ax"],
    r"[[.a.]b]": ["a", "b", "."],
    r"[\^]": ["^", "\\"],
    # GNU operators
    r"\w\W": ["a:", "a1", ":a"],
    r"\s*a": ["a", " a"],
    r"a\>.*": ["a:b", "ab"],
    r".*\<b": ["a:b", "ab"],
    r"a\bb": ["ab"],
    r"a\B.": ["ab", "a:"],
    r"\`a\'": ["a"],
    # a backslash before an ordinary character
    r"\d\.\:": ["d.:", "1.:", "dx:"],
    r"a\*": ["a*", "a", "aa"],
}


@needs_glibc_regex
@pytest.mark.parametrize("pattern", sorted(CASES))
def test_patterns(pattern):
    check_same(pattern, CASES[pattern])


TOKENS = ["a", "b", ":", ".", "*", "+", "?", "|", "(", ")", "{", "}", "^", "$", "-",
          "\\(", "\\)", "\\|", "\\{", "\\}", "\\+", "\\?", "\\.", "\\*", "\\w", "\\W", "\\<",
          "\\>", "\\b", "\\B", "\\d", "\\:", "[ab]", "[^a]", "[]:]", "[a-]", "[*.]", "[\\]",
          "\\'", "\\`"]
NAME_CHARS = "ab:.*+?|(){}^$-\\d] _"


@needs_glibc_regex
def test_random_patterns():
    """Random Emacs-syntax patterns that glibc accepts: the same names match after conversion."""
    rng = random.Random(1234)
    tried = 0
    while tried < 1500:
        pattern = "".join(rng.choice(TOKENS) for _ in range(rng.randint(1, 7)))
        if Glibc(pattern).error:
            continue
        tried += 1
        names = ["".join(rng.choice(NAME_CHARS) for _ in range(rng.randint(0, 5)))
                 for _ in range(25)]
        # names built from the pattern's own literal characters, to get some matches
        plain = pattern.replace("\\", "")
        names += [plain, plain.replace("*", ""), plain.replace("+", ""), "a", "ab", ""]
        check_same(pattern, names)


# --- pvlist conversion --------------------------------------------------------------------

def convert(text, **kw):
    lines, notes = gw2.convert_pvlist(text, **kw)
    return [line for line in lines if not line.startswith("#")], notes


def test_pvlist_defaults_and_synonyms():
    lines, _ = convert(
        "EVALUATION ORDER ALLOW, DENY\n"
        "a:.*  ALLOW\n"
        "b:.*  PATTERN  RO\n"
        "c:.*  PV  RW  0   # level 0, as given\n"
        "d:.*  allow RW x\n"
        "e\\(.*\\)  ALIAS  f\\1\n"
        "g:.*\n"
        "x:.*  FROBNICATE\n"
    )
    assert lines == [
        "EVALUATION ORDER ALLOW, DENY",
        "a:.* ALLOW DEFAULT 1",
        "b:.* ALLOW RO 1",
        "c:.* ALLOW RW 0",
        "d:.* ALLOW RW 1",
        "e(.*) ALIAS f\\1 DEFAULT 1",
    ]


def test_pvlist_deny_allow_order():
    """With DENY, ALLOW the classic Gateway never used plain DENY lines; DENY FROM it did."""
    text = "EVALUATION ORDER DENY, ALLOW\n.* ALLOW\nx:.* DENY\ny:.* DENY FROM host1, host2\n"
    lines, notes = convert(text)
    assert lines == ["EVALUATION ORDER ALLOW, DENY", ".* ALLOW DEFAULT 1",
                     "y:.* DENY FROM host1 host2"]
    assert any("x:.* DENY" not in n and "DENY dropped" in n for n in notes)
    lines, _ = convert(text.replace("DENY, ALLOW", "ALLOW, DENY"))
    assert "x:.* DENY" in lines


def test_pvlist_groups():
    """Groups are non-capturing in ALLOW and DENY lines, which allow none."""
    lines, _ = convert("a\\(b\\|c\\)  ALLOW\nd\\(e\\)  DENY\nf\\(g\\)\\(h\\) ALIAS x\\2\\1\n")
    assert lines[1:] == ["a(?:b|c) ALLOW DEFAULT 1", "d(?:e) DENY",
                         "f(g)(h) ALIAS x\\2\\1 DEFAULT 1"]


def test_pvlist_alias_targets():
    lines, notes = convert("a\\(.*\\)  ALIAS  b\\.\\1$x\\3\n")
    assert lines[1] == "a(.*) ALIAS b.\\1$x DEFAULT 1"  # $ stays literal: the gateway escapes it
    assert any("\\3 refers to no group" in n for n in notes)
    with pytest.raises(gw2.ConversionError, match="followed by a digit"):
        convert("a\\(.*\\)  ALIAS  b\\12\n")


def test_pvlist_pcre_build():
    lines, _ = convert("a(b|c)  ALLOW\n(?<n>x)(?:y)  ALLOW\na(.*)  ALIAS  b\\1\n", pcre=True)
    assert lines[1:] == ["a(?:b|c) ALLOW DEFAULT 1", "(?:x)(?:y) ALLOW DEFAULT 1",
                         "a(.*) ALIAS b\\1 DEFAULT 1"]


PCRE_LOOK = ["(A|B):.*", "a|b", "x:\\d+", "x:[[:digit:]]+", "x:[^[:alpha:]]", "x{3}", "(?i)x:.*"]
EMACS_LOOK = ["\\(A\\|B\\):.*", "x:\\(.*\\)", "a\\|b"]
NEUTRAL = ["SR:.*", "x:[0-9]+", "x\\.VAL", "x:[a(|)]", "x:[](|]", "x:[^]{}]", "\\bx\\w*", "^x?$",
           "!x:.*"]


@pytest.mark.parametrize("command", ["ALLOW", "DENY", "ALIAS y", "DENY FROM 192.0.2.1"])
def test_warning_about_the_other_flavour(command: str):
    """A pattern for the other build of the classic Gateway converts, to another meaning: warn."""
    def warnings(pattern, pcre):
        _, notes = convert(f"first:.* ALLOW\n{pattern} {command}\n", pcre=pcre)
        return [n for n in notes if n.startswith("WARNING")]

    for pattern in PCRE_LOOK:
        (note,) = warnings(pattern, pcre=False)
        assert f"pvlist:2: {pattern})" in note and "convert with --pcre" in note
        assert not warnings(pattern, pcre=True), pattern
    for pattern in EMACS_LOOK:
        (note,) = warnings(pattern, pcre=True)
        assert f"pvlist:2: {pattern})" in note and "convert without --pcre" in note
        assert not warnings(pattern, pcre=False), pattern
    for pattern in NEUTRAL:
        assert not warnings(pattern, pcre=False) and not warnings(pattern, pcre=True), pattern


def test_one_warning_for_all_patterns():
    _, notes = convert("(a|b) ALLOW\n(c|d) DENY\n# (e|f) DENY\n(g|h) ALIAS x\n")
    assert notes[0].startswith("WARNING") and "pvlist:1: (a|b) and 2 more" in notes[0]
    assert sum(n.startswith("WARNING") for n in notes) == 1


def test_pvlist_negated_patterns():
    lines, _ = convert("!ioc:.*  ALLOW\n", neg_regexp=True)
    v3 = Pcre2(lines[1].split()[0])
    assert v3.fullmatch("gw:x") and not v3.fullmatch("ioc:x")
    lines, _ = convert("!ioc:.*  ALLOW\n")
    assert lines[1].startswith("!ioc:")


# --- command line and environment ---------------------------------------------------------

def configuration(argv, env, home):
    v2, wrapper = gw2.parse_args(argv)
    files, notes = gw2.convert(v2, wrapper, env, home, os.path.join(home, "gateway-v3"))
    return json.loads(files["gateway.json"]), files, notes


def test_options_prefix_matching():
    """The classic Gateway took an argument as the first option it starts with."""
    v2, _ = gw2.parse_args(["-caputlogjson", "h:1", "-sportX", "5070", "-debugging", "3x"])
    assert v2 == {"-caputlogjson": "h:1", "-sport": 5070, "-debug": 3}
    with pytest.raises(gw2.UsageError):
        gw2.parse_args(["-pvlist", "-ro"])
    with pytest.raises(gw2.UsageError):
        gw2.parse_args(["-frobnicate"])


def test_client_and_server_settings(tmp_path):
    cfg, files, notes = configuration(
        ["-sip", "10.1.0.5", "-cip", "10.2.255.255 10.3.0.7", "-cport", "5066",
         "-signore", "10.1.0.9", "-prefix", "gw1", "-ro", "-inactive_timeout", "60",
         "-dead_timeout", "30", "-caputlog", "loghost:7011", "-putlog", "puts"],
        {"EPICS_CA_ADDR_LIST": "ignored", "EPICS_CA_SERVER_PORT": "5099"}, str(tmp_path))
    client, server = cfg["clients"][0], cfg["servers"][0]
    assert client["addrlist"] == ["10.2.255.255", "10.3.0.7"]
    assert client["autoaddrlist"] is False and client["serverport"] == 5066
    assert server["interface"] == ["10.1.0.5"]
    assert server["serverport"] == 5066  # -cport without -sport: as the classic Gateway
    assert any("-cport 5066 without -sport" in n for n in notes)
    assert server["addrlist"] == ["10.2.255.255", "10.3.0.7"]  # PCAS: falls back to CA list
    assert server["autoaddrlist"] is False
    assert server["ignoreaddr"] == ["10.1.0.9"]
    assert server["statusprefix"] == "gw1:"
    assert cfg["readOnly"] is True
    st = files["st.cmd"].splitlines()
    assert st[-6:] == [f'gateLoadConfig "{tmp_path}/gateway-v3/gateway.json"',
                       "gateSetInactiveTimeout 60",
                       "gateSetDeadTimeout 30",
                       f'gateLoadPutLogFile "{tmp_path}/puts"',
                       'gateLoadPutLogText "loghost:7011" 1 0', "gateStart"]
    assert files["gateway.pvlist"].splitlines()[-1] == ".* ALLOW DEFAULT 1"


def test_environment_settings(tmp_path):
    (tmp_path / "gateway.pvlist").write_text("x:.* ALLOW\n")
    (tmp_path / "gateway.access").write_text("ASG(DEFAULT) { RULE(1,READ) }\n")
    cfg, files, notes = configuration(
        [], {"EPICS_CA_ADDR_LIST": "ioc1 ioc2", "EPICS_CA_AUTO_ADDR_LIST": "no",
             "EPICS_CAS_INTF_ADDR_LIST": "10.1.0.5 10.4.0.5", "EPICS_CAS_SERVER_PORT": "5070",
             "EPICS_CAS_BEACON_ADDR_LIST": "10.1.255.255",
             "EPICS_CAS_AUTO_BEACON_ADDR_LIST": "YES", "EPICS_CAS_IGNORE_ADDR_LIST": "10.1.0.9"},
        str(tmp_path))
    client, server = cfg["clients"][0], cfg["servers"][0]
    assert client == {"name": "upstream", "addrlist": ["ioc1", "ioc2"], "autoaddrlist": False,
                      "serverport": 5064}
    assert server["interface"] == ["10.1.0.5", "10.4.0.5"] and server["serverport"] == 5070
    assert server["addrlist"] == ["10.1.255.255"] and server["autoaddrlist"] is True
    assert server["ignoreaddr"] == ["10.1.0.9"]
    assert server["statusprefix"] == os.uname().nodename + ":"
    assert server["access"] == str(tmp_path / "gateway.access")  # the default files
    assert "x:.* ALLOW DEFAULT 1" in files["gateway.pvlist"]
    assert "readOnly" not in cfg
    assert not any("beacons go to" in n for n in notes)


def test_unsupported_options_are_noted(tmp_path):
    _, _, notes = configuration(
        ["-mask", "val", "-connect_timeout", "2", "-command", "cmds"], {},
        str(tmp_path))
    for option in ("-mask", "-connect_timeout", "-command"):
        assert any(n.startswith(option + " ignored") for n in notes)


def test_no_cache(tmp_path):
    """The classic Gateway answered gets from its cache unless -no_cache."""
    cfg, _, notes = configuration([], {}, str(tmp_path))
    assert cfg["servers"][0]["getcache"] is True
    assert any("getcache" in n for n in notes)
    cfg, _, notes = configuration(["-no_cache"], {}, str(tmp_path))
    assert "getcache" not in cfg["servers"][0]
    assert not any("getcache" in n for n in notes)


# --- running ------------------------------------------------------------------------------

V2_PVLIST = """\
# The classic Gateway's pvlist dialect
EVALUATION ORDER ALLOW, DENY
gateway:\\(.*\\)  ALIAS ioc:\\1     # an alias
ioc:.*          DENY
gwtest:.*       ALLOW
"""

ACCESS = "ASG(DEFAULT) {\n    RULE(1,READ)\n    RULE(1,WRITE)\n}\n"


def v2_command_line(home: str, *extra: str):
    return [SCRIPT, "-home", home, "-pvlist", "gw.pvlist", "-access", "gw.access",
            "-sip", "127.0.0.1", "-sport", str(config.default_gateway_port),
            "-cip", "127.0.0.1", "-cport", str(config.default_ioc_port),
            "-prefix", "gwtest", "--gateway", config.gateway_executable, *extra]


def v2_home(tmp: str) -> str:
    with open(os.path.join(tmp, "gw.pvlist"), "w") as f:
        f.write(V2_PVLIST)
    with open(os.path.join(tmp, "gw.access"), "w") as f:
        f.write(ACCESS)
    return tmp


def clean_env():
    env = {k: v for k, v in os.environ.items() if not k.startswith(("EPICS_CA", "EPICS_CAS"))}
    env["EPICS_CAS_BEACON_ADDR_LIST"] = "127.0.0.1"
    env["EPICS_CAS_AUTO_BEACON_ADDR_LIST"] = "NO"
    return env


def get(pvname: str, timeout: float = 10.0):
    chid = epics.ca.create_channel(pvname)
    try:
        if not epics.ca.connect_channel(chid, timeout=timeout):
            return None
        return epics.ca.get(chid, timeout=5.0)
    finally:
        epics.ca.clear_channel(chid)


def wait_until(predicate, timeout: float) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.3)
    return False


def gateway_serving() -> bool:
    return get("gwtest:pvtotal", timeout=1.0) is not None


def pid_in(script: str) -> int:
    with open(script) as f:
        return int(f.read().split("kill ")[-1].split()[0])


def alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    try:  # a zombie child of this process doesn't count
        return os.waitpid(pid, os.WNOHANG) == (0, 0)
    except ChildProcessError:
        return True


@contextlib.contextmanager
def log_on_failure(path: str):
    """A failed assertion's message gets the log of gateway-v2 and the gateway appended: their
    output goes there with -log and -server, where the test report wouldn't show it."""
    try:
        yield
    except AssertionError as e:
        try:
            with open(path, errors="replace") as f:
                log = f.read()
        except OSError as oe:
            log = f"(not readable: {oe})"
        raise AssertionError(f"{e}\n--- {path} ---\n{log}") from e


def test_run_in_foreground():
    """The classic command line runs the gateway: its pvlist (alias, DENY), its statistics
    prefix, -log, and SIGTERM ending both."""
    with (
        tempfile.TemporaryDirectory() as tmp,
        conftest.run_ioc(),
        conftest.gateway_channel_access_env(),
    ):
        home = v2_home(tmp)
        logfile = os.path.join(home, "gw.log")
        with open(logfile, "w") as f:
            f.write("previous log\n")
        proc = subprocess.Popen(v2_command_line(home, "-log", "gw.log"), env=clean_env(),
                                stdin=subprocess.DEVNULL)
        with log_on_failure(logfile):
            try:
                assert wait_until(gateway_serving, 20.0), "gateway didn't start"
                assert get("gateway:passive0") is not None
                assert get("ioc:passive0", timeout=2.0) is None  # DENY
                assert get("gwtest:pvtotal.DESC") == "Total PVs"
                proc.send_signal(signal.SIGTERM)
                status = proc.wait(timeout=15.0)
                assert status == 0, f"gateway-v2 ended with status {status} on SIGTERM"
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
            with open(logfile) as f:
                log = f.read()
            assert "gateStart: CA server running" in log
            assert "gateway-v2: gateway (pid" in log
            rotated = [n for n in os.listdir(home) if n.startswith("gw.log.")]
            assert len(rotated) == 1, "the previous log wasn't kept as gw.log.<time>"
            for name in ("gateway.json", "gateway.pvlist", "st.cmd"):
                assert os.path.exists(os.path.join(home, "gateway-v3", name))


def test_server_mode():
    """-server: the command returns, the gateway runs in the background; gateway.restart
    restarts it, gateway.killer stops everything."""
    with (
        tempfile.TemporaryDirectory() as tmp,
        conftest.run_ioc(),
        conftest.gateway_channel_access_env(),
    ):
        home = v2_home(tmp)
        killer = os.path.join(home, "gateway.killer")
        restart = os.path.join(home, "gateway.restart")
        logfile = os.path.join(home, "gateway.log")
        result = subprocess.run(v2_command_line(home, "-server"), env=clean_env(),
                                stdin=subprocess.DEVNULL, timeout=30.0)
        assert result.returncode == 0
        server_pid = None
        with log_on_failure(logfile):
            try:
                assert wait_until(lambda: os.path.exists(restart), 10.0)
                assert wait_until(gateway_serving, 20.0), "gateway didn't start"
                server_pid, first = pid_in(killer), pid_in(restart)
                assert get("gateway:passive0") is not None

                subprocess.run(["sh", restart], check=True)
                assert wait_until(lambda: pid_in(restart) != first, 30.0), "no restart"
                assert wait_until(gateway_serving, 20.0), "gateway didn't come back"
                second = pid_in(restart)

                subprocess.run(["sh", killer], check=True)
                assert wait_until(lambda: not alive(server_pid) and not alive(second), 15.0)
                server_pid = None
            finally:
                if server_pid and alive(server_pid):
                    os.kill(server_pid, signal.SIGKILL)
            with open(logfile) as f:
                log = f.read()
            assert log.count("gateStart: CA server running") == 2, "gateway not started twice"
