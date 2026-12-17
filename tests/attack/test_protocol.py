# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

"""HTTP protocol abuse over raw sockets.

After each test, conftest.daemon_survives checks the daemon is alive and
well. Where the daemon answers at all, the answer must not be a server
error (helpers.is_server_error).
"""

import http.client
import socket
import struct
import threading
import time

import pytest

import helpers
from helpers import raw, status_of

# the canary row, which no other test can change
GET = b"GET " + helpers.CANARY_PATH.encode() + b" HTTP/1.1\r\nHost: x\r\n\r\n"
POST = (
    b"POST /svc/attack/city HTTP/1.1\r\nHost: x\r\n"
    b"Content-Type: application/json\r\nContent-Length: 18\r\n\r\n"
    b'{"name":"Tampere"}'
)


# A valid insert, so that what a framing test gets back is about the framing
BODY = b'{"name":"x"}'
CHUNKED = b"c\r\n" + BODY + b"\r\n0\r\n\r\n"


def assert_not_5xx(response: bytes):
    status = status_of(response)
    assert status is None or not helpers.is_server_error(status, (501, 505)), response[:400]


def linger_reset(s: socket.socket):
    """Makes close() send a RST instead of a FIN."""
    s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))


@pytest.mark.parametrize("request_bytes", [GET, POST], ids=["get", "post"])
def test_truncated_requests(daemon, request_bytes):
    """Every prefix of a request, then the connection closed."""
    for end in range(1, len(request_bytes)):
        assert_not_5xx(raw(daemon.port, request_bytes[:end], timeout=0.3))


@pytest.mark.parametrize(
    "garbage",
    [
        b"\x00" * 64,
        bytes(range(256)) * 4,
        b"\r\n" * 1000,
        b"GET\r\n\r\n",
        b"GET /\r\n\r\n",  # HTTP/0.9
        b"GET / HTTP/9.9\r\n\r\n",
        b"G\x00T / HTTP/1.1\r\nHost: x\r\n\r\n",
        b"GET /svc/\x00/city HTTP/1.1\r\nHost: x\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\nX: a\x00b\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\nX: a\x01b\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\nX: a\x7fb\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\nX: a\rb\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\nHost: x\n\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\n Host: x\r\n\r\n",  # obs-fold
        b"GET /svc/attack/city/1 HTTP/1.1\r\nHost x\r\n\r\n",
        b"GET /svc/attack/city/1 HTTP/1.1\r\n: x\r\n\r\n",
        b"BREW /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\n\r\n",
        b"CONNECT 127.0.0.1:22 HTTP/1.1\r\nHost: x\r\n\r\n",
        b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n",  # the HTTP/2 preface
        # a TLS ClientHello on the plain port
        bytes.fromhex("16030100a5010000a10303") + b"\x00" * 160,
        b"GET %%%% HTTP/1.1\r\nHost: x\r\n\r\n",
        b"GET /svc/attack/city/%ff%fe%00 HTTP/1.1\r\nHost: x\r\n\r\n",
        b"GET http://evil/svc/attack/city/1 HTTP/1.1\r\nHost: x\r\n\r\n",
        b"GET * HTTP/1.1\r\nHost: x\r\n\r\n",
    ],
)
def test_malformed_requests(daemon, garbage):
    assert_not_5xx(raw(daemon.port, garbage, timeout=2))


@pytest.mark.parametrize("size", [8 * 1024, 64 * 1024, 1024 * 1024])
def test_oversized_request_line(daemon, size):
    line = b"GET /svc/attack/city/" + b"A" * size + b" HTTP/1.1\r\nHost: x\r\n\r\n"
    assert_not_5xx(raw(daemon.port, line, timeout=5))


@pytest.mark.parametrize("size", [64 * 1024, 1024 * 1024, 8 * 1024 * 1024])
def test_oversized_header(daemon, size):
    head = b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\nX-Big: " + b"v" * size
    assert_not_5xx(raw(daemon.port, head + b"\r\n\r\n", timeout=5))


@pytest.mark.parametrize("count", [1000, 100000])
def test_many_headers(daemon, count):
    headers = b"".join(b"X-H%d: v\r\n" % i for i in range(count))
    data = b"GET /svc/attack/city/1 HTTP/1.1\r\nHost: x\r\n" + headers + b"\r\n"
    assert_not_5xx(raw(daemon.port, data, timeout=5))


@pytest.mark.parametrize(
    "head, body",
    [
        # request smuggling: both framings, or two conflicting lengths
        (b"Content-Length: 4\r\nTransfer-Encoding: chunked\r\n", b"0\r\n\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\nContent-Length: 4\r\n", b"0\r\n\r\n"),
        (b"Content-Length: 4\r\nContent-Length: 40\r\n", b"{}{}"),
        (b"Content-Length: 4, 40\r\n", b"{}{}"),
        (b"Transfer-Encoding: chunked, identity\r\n", CHUNKED),
        (b"Transfer-Encoding: identity, chunked\r\n", CHUNKED),
        (b"Transfer-Encoding:\tchunked\r\n", CHUNKED),
        (b"Transfer-Encoding: xchunked\r\n", CHUNKED),
        (b"Transfer-Encoding: chunked\r\nTransfer-Encoding: gzip\r\n", CHUNKED),
        # broken lengths
        (b"Content-Length: -1\r\n", BODY),
        (b"Content-Length: 18446744073709551616\r\n", BODY),
        (b"Content-Length: 0x10\r\n", BODY),
        (b"Content-Length: 1 1\r\n", BODY),
        (b"Content-Length: 99999\r\n", BODY),  # body never arrives
        # broken chunks
        (b"Transfer-Encoding: chunked\r\n", b"ffffffffffffffffffff\r\n" + BODY + b"\r\n0\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"-c\r\n" + BODY + b"\r\n0\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"zz\r\n" + BODY + b"\r\n0\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"10\r\n" + BODY + b"\r\n0\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"c;" + b"e" * 100000 + b"\r\n" + BODY + b"\r\n0\r\n\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"c\r\n" + BODY + b"\r\n0\r\n" + b"X-T: v\r\n" * 10000 + b"\r\n"),
        (b"Transfer-Encoding: chunked\r\n", b"1\r\n{\r\n" * 100000 + b"0\r\n\r\n"),
    ],
)
def test_framing(daemon, head, body):
    data = (
        b"POST /svc/attack/city HTTP/1.1\r\nHost: x\r\n"
        b"Content-Type: application/json\r\n" + head + b"\r\n" + body
    )
    assert_not_5xx(raw(daemon.port, data, timeout=3))


def test_body_above_the_limit(daemon):
    """A body over max_request_body_size is refused, chunked or not."""
    size = helpers.MAX_REQUEST_BODY_SIZE + 1
    body = b'{"name": "' + b"x" * size + b'"}'
    head = b"POST /svc/attack/city HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
    response = raw(daemon.port, head + b"Content-Length: %d\r\n\r\n" % len(body) + body, timeout=5)
    assert status_of(response) in (None, 400, 413), response[:400]
    pieces = (body[i:i + 65536] for i in range(0, len(body), 65536))
    chunked = b"".join(b"%x\r\n%s\r\n" % (len(p), p) for p in pieces) + b"0\r\n\r\n"
    response = raw(daemon.port, head + b"Transfer-Encoding: chunked\r\n\r\n" + chunked, timeout=5)
    assert status_of(response) in (None, 400, 413), response[:400]


def test_expect_continue_without_body(daemon):
    data = (
        b"POST /svc/attack/city HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"
        b"Content-Type: application/json\r\nContent-Length: 1000000\r\n\r\n"
    )
    assert_not_5xx(raw(daemon.port, data, timeout=2))


def test_pipelining(daemon):
    """Many requests in one write get as many answers, in order."""
    count = 200
    response = raw(daemon.port, GET * count, timeout=10)
    assert response.count(b"HTTP/1.1 200") == count, response[-400:]


def test_pipelining_mixed_with_errors(daemon):
    bad = b"GET /svc/attack/city/%zz HTTP/1.1\r\nHost: x\r\n\r\n"
    missing = b"GET /svc/nothing HTTP/1.1\r\nHost: x\r\n\r\n"
    assert_not_5xx(raw(daemon.port, (GET + bad + missing) * 50, timeout=5))


def test_disconnect_mid_request_and_response(daemon):
    """Clients that go away: after sending, with a RST, during a slow call."""
    slow = (
        b"POST /svc/attack/slow HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
        b"Content-Length: 16\r\n\r\n" + b'{"seconds": 1.0}'
    )
    for data in (GET * 50, slow, b"GET /svc/open-api-catalog HTTP/1.1\r\nHost: x\r\n\r\n"):
        for _ in range(20):
            s = socket.create_connection(("127.0.0.1", daemon.port), timeout=5)
            s.sendall(data)
            linger_reset(s)
            s.close()
    time.sleep(2.5)  # the slow calls end, their answers go nowhere


def test_slow_headers_and_bodies(daemon):
    """Slowloris below the connection limit: the daemon keeps serving others,
    and recovers once the slow clients go.
    """
    sockets = []
    stop = threading.Event()
    try:
        for i in range(helpers.MAX_HTTP_CONNECTIONS // 2):
            s = socket.create_connection(("127.0.0.1", daemon.port), timeout=5)
            s.sendall(POST[: 20 + i] if i % 2 else GET[:10])
            sockets.append(s)

        def trickle():
            while not stop.is_set():
                for s in sockets:
                    try:
                        s.sendall(b"X")
                    except OSError:
                        pass
                time.sleep(0.2)

        thread = threading.Thread(target=trickle, daemon=True)
        thread.start()
        for _ in range(5):
            assert helpers.request(daemon.port, "GET", helpers.CANARY_PATH)[0] == 200
            time.sleep(0.5)
    finally:
        stop.set()
        for s in sockets:
            s.close()


def test_connection_flood(daemon):
    """More connections than max_http_connections at once, then gone."""
    sockets = []
    try:
        for _ in range(helpers.MAX_HTTP_CONNECTIONS * 3):
            try:
                sockets.append(socket.create_connection(("127.0.0.1", daemon.port), timeout=2))
            except OSError:
                pass
        for s in sockets:
            try:
                s.sendall(GET)
            except OSError:
                pass
        time.sleep(1)
    finally:
        for s in sockets:
            s.close()


def test_request_storm(daemon):
    """Many complete requests from many threads at once."""
    errors = []

    def worker():
        for _ in range(25):
            try:
                status = helpers.request(daemon.port, "GET", helpers.CANARY_PATH, timeout=30)[0]
                if helpers.is_server_error(status):
                    errors.append(status)
            except OSError:
                pass  # refused over the connection limit
            except http.client.HTTPException as e:
                errors.append(repr(e))  # a broken answer

    threads = [threading.Thread(target=worker) for _ in range(helpers.MAX_HTTP_CONNECTIONS)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors
