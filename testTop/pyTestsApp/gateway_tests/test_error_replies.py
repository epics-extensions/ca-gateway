"""
Error replies to downstream requests, sent with a raw CA client (libca wouldn't send these
requests, or would report the replies only asynchronously):

- rsrv names the channel in its error replies, through RECORD_NAME(), and there is no record
  behind a gateway channel: such a reply used to crash the gateway. Some of them use the name
  as their format string, and a downstream name is chosen by the client, so '%' must not
  reach it.
- a plain put that fails upstream is reported to the client (ECA_PUTFAIL), not passed off as
  a success.
"""

import contextlib
import socket
import struct
import tempfile
import time
from typing import Generator, Tuple

import pytest

from . import config, conftest

CA_PROTO_VERSION = 0
CA_PROTO_READ = 3  # the old plain read; for an invalid type, rsrv replies (not so for READ_NOTIFY)
CA_PROTO_WRITE = 4
CA_PROTO_ERROR = 11
CA_PROTO_READ_NOTIFY = 15
CA_PROTO_CREATE_CHAN = 18
CA_PROTO_CLIENT_NAME = 20
CA_PROTO_HOST_NAME = 21
CA_PROTO_CREATE_CH_FAIL = 26
CA_MINOR_VERSION = 13

DBR_DOUBLE = 6

# caerr.h: DEFMSG(severity, number) = number << 3 | severity
ECA_BADTYPE = 14 << 3 | 2
ECA_PUTFAIL = 20 << 3 | 0
ECA_NOWTACCESS = 47 << 3 | 0

PVLIST = r"""
EVALUATION ORDER ALLOW, DENY
gateway:\(.*\)  ALIAS ioc:\1
fmt:.*          ALIAS ioc:passive0
gwtest:.*       ALLOW
"""

ACCESS = """\
ASG(DEFAULT) {
   RULE(1,WRITE)
}
"""

# For the IOC: no writes, also not from the gateway.
IOC_READ_ONLY_ACCESS = """\
ASG(DEFAULT) {
   RULE(1,READ)
}
"""


def pad(payload: bytes) -> bytes:
    return payload + b"\0" * (-len(payload) % 8)


class RawCaClient:
    """Just enough of the CA protocol (TCP) to send arbitrary requests."""

    def __init__(self, port: int = config.default_gateway_port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10.0)
        self.send(CA_PROTO_VERSION, count=CA_MINOR_VERSION)
        self.send(CA_PROTO_HOST_NAME, pad(b"localhost\0"))
        self.send(CA_PROTO_CLIENT_NAME, pad(b"test\0"))
        self.next_id = 1

    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def send(self, cmd: int, payload: bytes = b"", dtype: int = 0, count: int = 0,
             p1: int = 0, p2: int = 0):
        self.sock.sendall(struct.pack(">HHHHII", cmd, len(payload), dtype, count, p1, p2) + payload)

    def _recv_exactly(self, n: int) -> bytes:
        data = b""
        while len(data) < n:
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise ConnectionError("the gateway closed the circuit")
            data += chunk
        return data

    def receive_any(self) -> Tuple[Tuple[int, ...], bytes]:
        """The next message (header fields, payload), within the socket's timeout."""
        header = struct.unpack(">HHHHII", self._recv_exactly(16))
        return header, self._recv_exactly(header[1])

    def receive(self, cmd: int, timeout: float = 10.0) -> Tuple[Tuple[int, ...], bytes]:
        """The next message with command ``cmd`` (header fields, payload); skips others."""
        deadline = time.monotonic() + timeout
        while True:
            self.sock.settimeout(max(0.1, deadline - time.monotonic()))
            header = struct.unpack(">HHHHII", self._recv_exactly(16))
            payload = self._recv_exactly(header[1])
            if header[0] == cmd:
                return header, payload
            if header[0] in (CA_PROTO_ERROR, CA_PROTO_CREATE_CH_FAIL) and cmd != header[0]:
                raise AssertionError(f"unexpected reply {header}: {payload!r}")
            if time.monotonic() > deadline:
                raise TimeoutError(f"no reply {cmd}")

    def create_channel(self, name: str) -> int:
        """Creates a channel; returns its server ID."""
        cid = self.next_id
        self.next_id += 1
        self.send(CA_PROTO_CREATE_CHAN, pad(name.encode() + b"\0"), p1=cid, p2=CA_MINOR_VERSION)
        header, _ = self.receive(CA_PROTO_CREATE_CHAN)
        assert header[4] == cid
        return header[5]

    def read(self, sid: int, dtype: int = DBR_DOUBLE) -> Tuple[Tuple[int, ...], bytes]:
        ioid = self.next_id
        self.next_id += 1
        self.send(CA_PROTO_READ_NOTIFY, dtype=dtype, count=1, p1=sid, p2=ioid)
        return self.receive(CA_PROTO_READ_NOTIFY if dtype == DBR_DOUBLE else CA_PROTO_ERROR)

    def error_reply(self) -> Tuple[int, str]:
        """The next error reply: (ECA status, message)."""
        header, payload = self.receive(CA_PROTO_ERROR)
        return header[5], payload[16:].split(b"\0")[0].decode(errors="replace")


@contextlib.contextmanager
def raw_client() -> Generator[RawCaClient, None, None]:
    client = RawCaClient()
    try:
        yield client
    finally:
        client.close()


def assert_gateway_serves():
    """The gateway is still alive, and answers a new client."""
    with raw_client() as other:
        header, payload = other.read(other.create_channel("gwtest:pvtotal"))
        assert header[0] == CA_PROTO_READ_NOTIFY and len(payload) == 8


def assert_circuit_up(client: RawCaClient, sid: int):
    header, payload = client.read(sid)
    assert header[0] == CA_PROTO_READ_NOTIFY and len(payload) == 8


@pytest.mark.parametrize(
    "name, reported",
    [
        ("gateway:passive0", "gateway:passive0"),
        # '%' must not reach a format string
        ("fmt:%s%s%s%n%n", "fmt:_s_s_s_n_n"),
        # longer than rsrv's buffer for the whole message
        ("fmt:" + "x" * 1000, "fmt:" + "x" * 251),
    ],
)
def test_bad_request_type_gets_error_reply(name: str, reported: str):
    """A read with an invalid type gets ECA_BADTYPE naming the channel; nothing crashes."""
    with conftest.custom_environment(ACCESS, PVLIST), raw_client() as client:
        sid = client.create_channel(name)
        client.send(CA_PROTO_READ, dtype=99, count=1, p1=sid, p2=1000)
        status, message = client.error_reply()
        assert status == ECA_BADTYPE
        assert reported in message
        # rsrv then closes the circuit, as an IOC does.
        assert_gateway_serves()


def test_failed_put_is_reported():
    """A plain put the IOC doesn't accept gets ECA_PUTFAIL instead of passing as a success."""
    with tempfile.NamedTemporaryFile(mode="wt", suffix=".acf") as ioc_acf:
        ioc_acf.write(IOC_READ_ONLY_ACCESS)
        ioc_acf.flush()
        with (
            conftest.custom_environment(ACCESS, PVLIST, ioc_args=["-a", ioc_acf.name]),
            raw_client() as client,
        ):
            sid = client.create_channel("gateway:passive0")
            client.send(CA_PROTO_WRITE, struct.pack(">d", 21.0), dtype=DBR_DOUBLE, count=1, p1=sid)
            status, message = client.error_reply()
            assert status == ECA_PUTFAIL
            assert "gateway:passive0" in message
            assert_circuit_up(client, sid)
            assert_gateway_serves()


def test_put_without_write_access_gets_error_reply():
    """
    A put on a read-only gateway, sent although the client was told it has no write access,
    gets ECA_NOWTACCESS naming the channel.
    """
    with tempfile.NamedTemporaryFile(mode="wt", suffix=".acf") as acf:
        acf.write(ACCESS)
        acf.flush()
        with (
            conftest.run_ioc(db_file=config.test_ioc_db),
            conftest.run_gateway(access=acf.name, read_only=True),
            raw_client() as client,
        ):
            sid = client.create_channel("gateway:passive0")
            client.send(CA_PROTO_WRITE, struct.pack(">d", 21.0), dtype=DBR_DOUBLE, count=1, p1=sid)
            status, message = client.error_reply()
            assert status == ECA_NOWTACCESS
            assert "gateway:passive0" in message
            assert_circuit_up(client, sid)
            assert_gateway_serves()
