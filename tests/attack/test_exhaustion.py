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

"""Requests that ask the daemon for more than it should give.

Deeply nested JSON, in bodies and in filters; huge limits and offsets on a
view of a million rows; bodies at the size limit; expensive filters; more
slow procedure calls at once than the daemon has database connections.

No request may get a server error. After each test conftest.daemon_survives
checks the daemon is alive, answers the canary, wrote no sanitizer report
and stayed within the memory bound.
"""

import json
import time
import urllib.parse

import pytest

import helpers

MANY = "/heavy/attack/many"
MANY_ROWS = 1_000_000


def call(daemon, method, path, body=None, params=None, timeout=120, allowed=()):
    """One request; asserts it got an answer and that it is no 5xx but
    those allowed.

    Returns:
        (status, body bytes)
    """
    if params:
        path += "?" + urllib.parse.urlencode(params)
    headers = {}
    if body is not None:
        if not isinstance(body, (bytes, str)):
            body = json.dumps(body)
        headers["Content-Type"] = "application/json"
    status, _, data = helpers.request(daemon.port, method, path, body=body,
                                      headers=headers, timeout=timeout)
    assert not helpers.is_server_error(status, allowed), (
        f"{method} {path[:200]} -> {status} {data[:300]!r}"
    )
    return status, data


# ---------------------------------------------------------------------------
# Deeply nested JSON


def nested_arrays(depth: int) -> str:
    return "[" * depth + "]" * depth


def nested_objects(depth: int) -> str:
    return '{"a":' * depth + "1" + "}" * depth


# The deepest the daemon reads a client's JSON (helper::json::
# k_max_nesting_depth): deeper, the answer is 400
MAX_NESTING = 100

# the deepest documents that fit in max_request_body_size with room to spare
BODY_ROOM = helpers.MAX_REQUEST_BODY_SIZE - 1024
DEPTHS = [64, MAX_NESTING, MAX_NESTING + 1]

NESTED = (
    [pytest.param(nested_arrays, d, id=f"arrays-{d}") for d in DEPTHS + [BODY_ROOM // 2]]
    + [pytest.param(nested_objects, d, id=f"objects-{d}") for d in DEPTHS + [BODY_ROOM // 6]]
)

# Where the daemon reads a JSON body: a row, a changed row, a procedure's and
# a function's parameters; with a field each takes
TARGETS = [
    pytest.param("POST", "/svc/attack/city", "info", id="city"),
    pytest.param("PUT", "/svc/attack/cityUpdate/1", "info", id="cityUpdate"),
    pytest.param("POST", "/svc/attack/echo", "v", id="echo"),
    pytest.param("POST", "/svc/attack/addOne", "v", id="addOne"),
]


def assert_status(expected, status, data):
    assert status == expected, f"{status} {data[:300]!r}"


@pytest.mark.parametrize("make, depth", NESTED)
@pytest.mark.parametrize("method, path, field", TARGETS)
def test_nested_body(daemon, method, path, field, make, depth):
    """The whole body one nested document."""
    status, data = call(daemon, method, path, body=make(depth))
    if depth > MAX_NESTING:
        assert_status(400, status, data)


@pytest.mark.parametrize("make, depth", NESTED)
@pytest.mark.parametrize("method, path, field", TARGETS)
def test_nested_value(daemon, method, path, field, make, depth):
    """A nested document as the value of a field the object has: one level
    deeper.
    """
    status, data = call(daemon, method, path, body=f'{{"{field}":{make(depth)}}}')
    if depth + 1 > MAX_NESTING:
        assert_status(400, status, data)


def nested_and(depth: int) -> str:
    return '{"$and":[' * depth + '{"id":1}' + "]}" * depth


def nested_field(depth: int) -> str:
    return '{"name":' * depth + '"x"' + "}" * depth


# A filter travels in the request line. libcno closes the connection without
# an answer when the head of a request is larger than about 64 KB (see
# test_protocol.test_oversized_request_line): the filters here stay below that
FILTER_DEPTHS = [64, MAX_NESTING, MAX_NESTING + 1, 1_000, 2_000]

# each filter maker, with the levels it nests per depth
FILTERS = [
    pytest.param(nested_and, 2, id="and"),
    pytest.param(nested_field, 1, id="field"),
    pytest.param(nested_arrays, 1, id="arrays"),
    pytest.param(nested_objects, 1, id="objects"),
]


@pytest.mark.parametrize("depth", FILTER_DEPTHS)
@pytest.mark.parametrize("make, levels", FILTERS)
def test_nested_filter(daemon, make, levels, depth):
    status, data = call(daemon, "GET", "/svc/attack/city", params={"q": make(depth)})
    if depth * levels > MAX_NESTING:
        assert_status(400, status, data)


# ---------------------------------------------------------------------------
# Huge limits and offsets

# none, negative, not a number, the largest, past 64 bits, past any integer
PAGING = ["0", "-1", "abc", "", str(2**63 - 1), str(2**64), "1" + "0" * 40]


@pytest.mark.parametrize("value", PAGING)
@pytest.mark.parametrize("name", ["offset", "limit"])
def test_huge_paging(daemon, name, value):
    """A limit far past the view's rows is answered without the response
    ever holding them all: within the memory bound, or refused.
    """
    call(daemon, "GET", MANY, params={name: value})


def test_huge_limit_and_offset_together(daemon):
    call(daemon, "GET", MANY, params={"offset": str(2**63 - 1), "limit": str(2**63 - 1)})
    call(daemon, "GET", MANY, params={"offset": str(MANY_ROWS - 10), "limit": str(2**63 - 1)})


def every_row(daemon):
    """Every row of the view: a response larger than max_response_body_size,
    refused with 400, not dropped with a 500.
    """
    assert_status(400, *call(daemon, "GET", MANY, params={"limit": str(MANY_ROWS)}, timeout=300))


def test_every_row_is_refused(daemon):
    every_row(daemon)


def test_parallel_huge_limits(daemon):
    """Several clients asking for every row at once."""
    errors, _ = helpers.run_parallel(8, lambda: every_row(daemon))
    assert not errors


# ---------------------------------------------------------------------------
# Bodies at the size limit


def body_of_size(size: int) -> bytes:
    prefix, suffix = b'{"name": "', b'"}'
    return prefix + b"x" * (size - len(prefix) - len(suffix)) + suffix


@pytest.mark.parametrize("size", [helpers.MAX_REQUEST_BODY_SIZE - 1, helpers.MAX_REQUEST_BODY_SIZE])
@pytest.mark.parametrize("method, path, field", TARGETS[:3])
def test_body_at_the_limit(daemon, method, path, field, size):
    """A body the daemon must read whole: any answer but a server error."""
    call(daemon, method, path, body=body_of_size(size))


def test_parallel_bodies_at_the_limit(daemon):
    """As many limit-sized bodies at once as the daemon takes connections."""
    body = body_of_size(helpers.MAX_REQUEST_BODY_SIZE)
    errors, _ = helpers.run_parallel(
        helpers.MAX_HTTP_CONNECTIONS, lambda: call(daemon, "POST", "/svc/attack/echo", body=body)
    )
    assert not errors


# ---------------------------------------------------------------------------
# Expensive filters

# each below the head size limit of the filter tests
EXPENSIVE = {
    "many-ors": {"$or": [{"label": {"$like": f"%{i}%"}} for i in range(600)]},
    "many-ands": {"$and": [{"id": {"$gt": i}} for i in range(800)]},
    "like-wildcards": {"label": {"$like": "%" * 200 + "x"}},
    "long-like": {"label": {"$like": "%" + "_" * 5_000 + "%"}},
    "in-list": {"id": {"$in": list(range(5_000))}},
    "order-by-everything": {"$orderby": {"label": "DESC", "id": "ASC"}},
    "not-null-everything": {"$or": [{"label": {"$notnull": None}}, {"id": {"$notnull": None}}]},
}


@pytest.mark.parametrize("name", EXPENSIVE)
def test_expensive_filter(daemon, name):
    """Filters that make the query or its text expensive; over the million
    rows, with the default page size.
    """
    call(daemon, "GET", MANY, params={"q": json.dumps(EXPENSIVE[name], separators=(",", ":"))})


# ---------------------------------------------------------------------------
# Slow procedure calls against the connection cache


def test_slow_calls_past_the_connection_cache(daemon):
    """More two-second calls at once than the daemon keeps database
    connections for; every one answered, and the canary still answered while
    they run.
    """

    def slow():
        # under the default two-second timeout
        assert_status(200, *call(daemon, "POST", "/svc/attack/slow", body={"seconds": 1.5}))

    def canary():
        time.sleep(0.5)
        start = time.monotonic()
        status = helpers.request(daemon.port, "GET", helpers.CANARY_PATH, timeout=120)[0]
        return status, time.monotonic() - start

    errors, (status, seconds) = helpers.run_parallel(
        helpers.MAX_HTTP_CONNECTIONS - 4, slow, during=canary
    )
    assert status == 200, status
    assert not errors
    print(f"canary under load: {seconds:.1f} s")


# A procedure result larger than the daemon's first buffer for a value


@pytest.mark.parametrize("length", [999_999, 1_000_000, 1_000_001, 3_000_000])
def test_large_procedure_value(daemon, length):
    """A procedure's text value around and past the million bytes the daemon
    first reads a value into: answered whole, or refused as too large.
    """
    status, data = call(daemon, "POST", "/svc/attack/big", body={"n": length})
    assert status in (200, 400), data[:300]
    if status == 200:
        # the whole value, and not a byte more, between its quotes
        assert b'"' + b"x" * length + b'"' in data, data[:300]


@pytest.mark.parametrize("offset, limit", [
    (0, 2**64 - 1), (2**64 - 1, 2), (2**64 - 1, 2**64 - 1), (1, 2**64 - 1), (1, 1), (100, 1),
])
def test_metadata_catalog_paging(daemon, offset, limit):
    """The schema's metadata catalog pages its objects: from the offset, at
    most limit of them, also where offset + limit passes 64 bits.
    """
    path = "/svc/attack/metadata-catalog"
    status, data = call(daemon, "GET", path)
    assert status == 200, data[:300]
    names = [item["name"] for item in json.loads(data)["items"]]
    status, data = call(daemon, "GET", path, params={"offset": offset, "limit": limit})
    assert status == 200, data[:300]
    paged = [item["name"] for item in json.loads(data)["items"]]
    assert paged == names[offset:offset + limit], data[:300]


def test_shorter_timeout_while_a_longer_one_runs(daemon):
    """A call on an object with a 500 ms timeout, started while a call under
    the default 2 s timeout runs: killed at its own timeout (504), not after
    the other one's.
    """
    def long_call():
        # sleeps the two seconds of the default timeout: 200 or 504
        call(daemon, "POST", "/svc/attack/slowInvoker", body={"seconds": 2},
             timeout=30, allowed=(504,))

    def short_call():
        time.sleep(0.3)
        start = time.monotonic()
        status, data = call(daemon, "POST", "/svc/attack/slowShort",
                            body={"seconds": 1.5}, timeout=30, allowed=(504,))
        return status, data, time.monotonic() - start

    errors, (status, data, seconds) = helpers.run_parallel(1, long_call, during=short_call)
    assert not errors
    assert status == 504, f"{status} after {seconds:.1f} s: {data[:300]!r}"
    assert seconds < 1.2, f"504 after {seconds:.1f} s"


def test_queries_ending_at_their_timeout(daemon):
    """Calls that end just as their timeout kills them: the KILL sent as one
    ended reached the connection after it was back in the pool, and failed
    the next request on it (500). Each call gets 200 or 504.
    """
    def calls():
        for _ in range(4):
            # sleeps the two seconds the procedure allows: the default timeout
            status, data = call(daemon, "POST", "/svc/attack/slowInvoker",
                                body={"seconds": 2}, timeout=30, allowed=(504,))
            assert status in (200, 504), data[:300]

    errors, _ = helpers.run_parallel(16, calls)
    assert not errors, errors[:3]
