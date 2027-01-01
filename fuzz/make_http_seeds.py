#!/usr/bin/env python3
# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
"""Writes the hand-made seeds of the HTTP fuzz targets.

  fuzz/make_http_seeds.py

HTTP/2 conversations (and a few HTTP/1.1 ones) as a client would send them,
into fuzz/corpus/http_request_fuzz (one leading byte: the read size) and
fuzz/corpus/http_streams_fuzz (three leading bytes, see http_streams_fuzz.cc;
each conversation in several scenes). The names start with "h2-" and "h1-";
the fuzzer's own finds keep their hash names.
"""
import pathlib
import struct

PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
DATA, HEADERS, PRIORITY, RST, SETTINGS, PING, GOAWAY, WINDOW, CONT = \
    0, 1, 2, 3, 4, 6, 7, 8, 9
END_STREAM, END_HEADERS, ACK = 1, 4, 1


def frame(kind, flags, stream, payload=b""):
    return struct.pack(">I", len(payload))[1:] + bytes([kind, flags]) + \
        struct.pack(">I", stream) + payload


def literal(index, value):
    # a field of the static table with a value of its own, not indexed
    return bytes([index, len(value)]) + value


def field(name, value):
    return b"\x00" + bytes([len(name)]) + name + bytes([len(value)]) + value


def head(method, path, extra=b""):
    block = (b"\x82" if method == "GET" else b"\x83") + b"\x86"
    block += b"\x84" if path == b"/" else literal(4, path)
    return block + literal(1, b"h") + extra


def get(stream, path=b"/"):
    return frame(HEADERS, END_STREAM | END_HEADERS, stream, head("GET", path))


def post(stream, path, body, end=True):
    out = frame(HEADERS, END_HEADERS, stream, head("POST", path))
    return out + frame(DATA, END_STREAM if end else 0, stream, body)


def settings(*pairs, flags=0):
    return frame(SETTINGS, flags,
                 0, b"".join(struct.pack(">HI", k, v) for k, v in pairs))


def rst(stream, code=8):
    return frame(RST, 0, stream, struct.pack(">I", code))


def window(stream, increment):
    return frame(WINDOW, 0, stream, struct.pack(">I", increment))


START = PREFACE + settings()
H2 = {
    "get": START + get(1),
    "three-streams": START + get(1, b"/a") + get(3, b"/b") + get(5, b"/c"),
    "post": START + post(1, b"/svc/t", b'{"a":1}'),
    "post-content-length": START + frame(
        HEADERS, END_HEADERS, 1,
        head("POST", b"/p", field(b"content-length", b"3"))) +
    frame(DATA, END_STREAM, 1, b"abc"),
    "post-too-large": START + post(1, b"/p", b"x" * 5000),
    "upload-open-and-others": START + post(1, b"/up", b"part", end=False) +
    get(3, b"/a") + frame(DATA, END_STREAM, 1, b"rest"),
    "big-then-window": START + get(1, b"/big") + get(3, b"/big") +
    window(0, 200000) + window(1, 100000) + window(3, 100000),
    "big-small-window": PREFACE + settings((4, 100)) + get(1, b"/big") +
    settings((4, 65535)) + window(0, 100000),
    "reset": START + get(1, b"/a") + rst(1) +
    get(3, b"/b"),
    "reset-open-upload": START + post(1, b"/up", b"part", end=False) +
    rst(1) + frame(DATA, 0, 1, b"late"),
    "window-for-ended": START + get(1) + window(1, 10) +
    rst(1, 0),
    "ping-settings-ack": START + frame(PING, 0, 0, b"12345678") +
    settings(flags=ACK) + get(1),
    "goaway": START + get(1) + frame(GOAWAY, 0, 0, struct.pack(">II", 1, 0)) +
    get(3),
    "priority": START + frame(PRIORITY, 0, 3, struct.pack(">IB", 1, 16)) +
    get(3),
    "continuation": START + frame(HEADERS, END_STREAM, 1, b"\x82\x86") +
    frame(CONT, END_HEADERS, 1, b"\x84" + literal(1, b"h")),
    "none-throw-quick": START + get(1, b"/none") + get(3, b"/throw") +
    get(5, b"/quick") + get(7, b"/a"),
    "max-streams": PREFACE + settings((3, 1)) + b"".join(
        get(1 + 2 * i, b"/s") for i in range(12)),
    "bad-path": START + get(1, b"/%zz"),
    "connect": START + frame(HEADERS, END_STREAM | END_HEADERS, 1,
                             field(b":method", b"CONNECT") + literal(1, b"h")),
    "even-stream": START + get(2),
    "zero-window-update": START + get(1) + window(0, 0),
    "preface-only": PREFACE,
    "half-preface": PREFACE[:10],
}
H1 = {
    "get": b"GET /a HTTP/1.1\r\nHost: h\r\n\r\n",
    "pipelined": b"GET /a HTTP/1.1\r\nHost: h\r\n\r\n" * 3,
    "post-then-get": b"POST /p HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\n"
                     b"abcGET /quick HTTP/1.1\r\nHost: h\r\n\r\n",
    "none-throw": b"GET /none HTTP/1.1\r\nHost: h\r\n\r\n"
                  b"GET /throw HTTP/1.1\r\nHost: h\r\n\r\n",
    "close": b"GET /big HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"
             b"GET /a HTTP/1.1\r\nHost: h\r\n\r\n",
    "chunked": b"POST /p HTTP/1.1\r\nHost: h\r\n"
               b"Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n",
    "upgrade": b"GET / HTTP/1.1\r\nHost: h\r\nConnection: Upgrade, "
               b"HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: \r\n\r\n",
}
# read size - 1, order and pace of the handlers, the step of the stop
SCENES = {
    "whole": bytes([255, 0, 0]),
    "last-first": bytes([255, 1 | (3 << 1), 0]),
    "small-reads-slow-handlers": bytes([8, 7 << 1, 0]),
    "stopped-early": bytes([255, 1 << 1, 3]),
    "stopped-late": bytes([30, 1 | (2 << 1), 12]),
    "answered-while-open": bytes([255, 16 | (7 << 1), 0]),
}


def main():
    corpus = pathlib.Path(__file__).parent / "corpus"
    requests = corpus / "http_request_fuzz"
    streams = corpus / "http_streams_fuzz"
    streams.mkdir(exist_ok=True)
    for prefix, conversations in (("h2-", H2), ("h1-", H1)):
        for name, data in conversations.items():
            # http_request_fuzz has its own HTTP/1 seeds
            if conversations is H2:
                for read_size in (255, 8):
                    (requests / f"{prefix}{name}-{read_size + 1}").write_bytes(
                        bytes([read_size]) + data)
            for scene, lead in SCENES.items():
                (streams / f"{prefix}{name}-{scene}").write_bytes(lead + data)


if __name__ == "__main__":
    main()
