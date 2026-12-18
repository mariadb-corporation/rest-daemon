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

"""Structure-aware request fuzzing with Hypothesis.

Each test generates requests for one kind of endpoint of the seeded service:
methods, paths and keys, the query parameters (q, offset, limit, f), bodies
and headers, valid and broken. No request may be answered with a 5xx (501 to
a method of test_any_path's own invention aside) or not at all.

A failure prints the request (Hypothesis' note()) and the seed to run again
with (pytest --hypothesis-seed=N reproduces it). ATTACK_EXAMPLES sets the
number of requests per test, 300 by default.
"""

import json
import os
import urllib.parse

from hypothesis import HealthCheck, given, note, settings
from hypothesis import strategies as st

import helpers

SETTINGS = settings(
    max_examples=int(os.environ.get("ATTACK_EXAMPLES", "300")),
    deadline=None,
    # no example database in the source tree; the seed reproduces a failure
    database=None,
    print_blob=True,
    suppress_health_check=[
        HealthCheck.too_slow,
        HealthCheck.data_too_large,
        HealthCheck.function_scoped_fixture,
    ],
)

CITY_FIELDS = ["id", "name", "population", "founded", "info", "country", "countryId"]

# Values that have broken parsers, quoting or SQL before
SPECIAL = [
    "", " ", "'", '"', "\\", "\\'", "`", "%", "_", "%_", "*", ";", "--", "/*",
    "' OR 1=1 -- ", "\" OR \"\"=\"", "\\' OR 1=1 -- ", "1; DROP TABLE attack.city",
    "../", "..%2f", "%2e%2e/", "..\\", "\x00", "%00", "\u2028", "\ufeff",
    "\U0001f600", "null", "true", "NaN", "-0", "1e309", "-1",
    "9223372036854775808", "-9223372036854775809", "18446744073709551616",
    "0x7fffffff", "1.0e-400", "2026-02-30", "0000-00-00", "9999-12-31 23:59:60",
    "{}", "[]", "{\"$ne\": null}", "$or", "$orderby", "a" * 300, "é" * 100,
]

texts = st.one_of(
    st.sampled_from(SPECIAL),
    st.text(max_size=40),
    st.text(alphabet="'\"\\%_`;-*/ \x00", max_size=12),
)
numbers = st.one_of(
    st.integers(),
    st.integers(min_value=-(2**70), max_value=2**70),
    st.floats(allow_nan=False, allow_infinity=False),
)
scalars = st.one_of(st.none(), st.booleans(), numbers, texts)
json_values = st.recursive(
    scalars,
    lambda inner: st.one_of(
        st.lists(inner, max_size=5),
        st.dictionaries(st.one_of(st.sampled_from(CITY_FIELDS), texts), inner, max_size=5),
    ),
    max_leaves=25,
)

# Each part of a request is mostly valid, with a broken variant mixed in:
# one broken part is enough for the daemon to refuse the request early, so
# requests that are broken everywhere never reach the deeper code.
# st.one_of() picks its branches about evenly, so a branch listed twice is
# drawn twice as often.


def mostly(valid, broken):
    return st.one_of(valid, valid, broken)


def encode_json(value) -> str:
    return json.dumps(value, ensure_ascii=False)


# The filter language of the q parameter
OPERATORS = [
    "$eq", "$ne", "$lt", "$lte", "$gt", "$gte", "$instr", "$ninstr", "$like",
    "$null", "$notnull", "$between", "$in", "$match", "$params", "$against",
    "$skip", "$asof", "$bogus",
]
FILTER_FIELDS = ["id", "name", "population", "founded", "info"]
fields = mostly(st.sampled_from(FILTER_FIELDS), texts)
filter_values = mostly(st.one_of(st.integers(-5, 700000), st.sampled_from(["Lisbon", "%on", "2000-01-01"])), scalars)
filters = st.recursive(
    st.one_of(
        st.dictionaries(fields, filter_values, min_size=1, max_size=3),
        st.dictionaries(
            fields,
            st.dictionaries(st.sampled_from(OPERATORS), mostly(filter_values, json_values), min_size=1, max_size=2),
            min_size=1, max_size=2,
        ),
        st.builds(lambda v: {"$asof": v}, texts),
        st.builds(
            lambda d: {"$orderby": d},
            st.dictionaries(fields, mostly(st.sampled_from([1, -1, "ASC", "DESC"]), scalars), max_size=3),
        ),
    ),
    lambda inner: st.one_of(
        st.builds(lambda l: {"$or": l}, st.lists(inner, max_size=4)),
        st.builds(lambda l: {"$and": l}, st.lists(inner, max_size=4)),
        st.builds(lambda a, b: {**a, **b}, inner, inner),
    ),
    max_leaves=12,
)
query_values = st.one_of(texts, numbers.map(str), json_values.map(encode_json))
small_numbers = st.integers(min_value=0, max_value=25).map(str)
field_lists = st.lists(st.one_of(fields, fields.map(lambda f: "!" + f)), min_size=1, max_size=5).map(",".join)
query_params = st.fixed_dictionaries(
    {},
    optional={
        "q": mostly(filters.map(encode_json), query_values),
        "offset": mostly(small_numbers, query_values),
        "limit": mostly(small_numbers, query_values),
        "f": mostly(field_lists, texts),
        "raw": texts,
    },
)
keys = mostly(st.integers(min_value=-1, max_value=5).map(str), st.one_of(numbers.map(str), texts))

# No control characters: the daemon closes the connection on a field value
# with one, a rejection RFC 9110 allows (test_protocol sends them).
header_values = st.one_of(
    st.sampled_from([v for v in SPECIAL if v.isprintable()]),
    st.text(alphabet=st.characters(blacklist_categories=("Cs", "Cc")), max_size=60),
).map(lambda v: v.encode("utf-8"))
broken_headers = st.fixed_dictionaries(
    {},
    optional={
        "Content-Type": st.one_of(
            st.sampled_from([
                "application/json; charset=utf-16", "text/plain",
                "multipart/form-data; boundary=x",
                "application/x-www-form-urlencoded", "application/octet-stream",
            ]),
            header_values,
        ),
        "Accept": header_values,
        "If-Match": header_values,
        "If-None-Match": header_values,
        "Authorization": st.one_of(
            st.sampled_from([b"Bearer ", b"Bearer x.y.z", b"Basic Og==", b"Basic ==="]),
            header_values.map(lambda v: b"Bearer " + v),
            header_values,
        ),
        "Cookie": header_values.map(lambda v: b"session=" + v),
        "Origin": header_values,
        "Accept-Encoding": header_values,
        "Range": header_values,
    },
)
headers = mostly(
    st.sampled_from([{}, {"Content-Type": "application/json"}, {"Accept": "application/json"}]),
    broken_headers,
)

dates = mostly(st.dates().map(str), texts)
city_objects = st.fixed_dictionaries(
    {"name": mostly(st.text(min_size=1, max_size=64), scalars)},
    optional={
        "id": mostly(st.integers(min_value=1, max_value=50), scalars),
        "population": mostly(st.integers(min_value=0, max_value=2**40), scalars),
        "founded": dates,
        "info": json_values,
        "country": mostly(st.fixed_dictionaries({"id": st.integers(min_value=0, max_value=3)}), json_values),
        "countryId": mostly(st.integers(min_value=0, max_value=3), scalars),
        "_metadata": json_values,
        "links": json_values,
    },
)


def as_body(value) -> bytes:
    return encode_json(value).encode("utf-8")


bodies = mostly(
    city_objects.map(as_body),
    st.one_of(
        st.none(),
        json_values.map(as_body),
        st.lists(city_objects, max_size=3).map(as_body),
        st.binary(max_size=200),
    ),
)
routine_bodies = mostly(
    st.one_of(
        st.fixed_dictionaries({"v": mostly(texts, scalars)}),
        st.fixed_dictionaries({"seconds": mostly(st.floats(min_value=0, max_value=0.2), scalars)}),
        st.fixed_dictionaries({"v": mostly(st.integers(-(2**31), 2**31), scalars)}),
    ).map(as_body),
    bodies,
)


def object_path(obj, key) -> str:
    return f"/svc/attack/{obj}" + ("" if key is None else "/" + helpers.quote(key))


def send(daemon, method, path, params=None, body=None, request_headers=None, allowed=()):
    if params:
        path += "?" + urllib.parse.urlencode(params, quote_via=urllib.parse.quote)
    note(f"{method} {path}\nheaders: {request_headers}\nbody: {body!r}")
    status, _, data = helpers.request(
        daemon.port, method, path, body=body, headers=request_headers, timeout=30
    )
    note(f"-> {status} {data[:300]!r}")
    assert not helpers.is_server_error(status, allowed), f"{status} {data[:300]!r}"


@SETTINGS
@given(
    obj=st.sampled_from(["city", "cityUpdate", "bigCity", "country"]),
    key=st.one_of(st.none(), keys),
    params=query_params,
    request_headers=headers,
)
def test_table_reads(daemon, obj, key, params, request_headers):
    send(daemon, "GET", object_path(obj, key), params, request_headers=request_headers)


@SETTINGS
@given(
    method=st.sampled_from(["POST", "PUT", "PATCH", "DELETE"]),
    obj=st.sampled_from(["city", "cityUpdate", "bigCity", "country"]),
    key=st.one_of(st.none(), keys),
    params=query_params,
    body=bodies,
    request_headers=headers,
)
def test_table_writes(daemon, method, obj, key, params, body, request_headers):
    send(daemon, method, object_path(obj, key), params, body, request_headers)


def test_put_of_a_missing_row(daemon):
    """On an object without @INSERT: 404, not a server error. Hypothesis
    rarely builds a body with exactly the object's fields.
    """
    # a generated POST or PUT on /city may have created the row
    helpers.request(daemon.port, "DELETE", "/svc/attack/city/999")
    status, _, data = helpers.request(
        daemon.port, "PUT", "/svc/attack/cityUpdate/999",
        body=b'{"id": 999, "name": "Nowhere", "population": 1}',
        headers={"Content-Type": "application/json"},
    )
    assert status == 404, f"{status} {data[:300]!r}"


@SETTINGS
@given(
    method=st.sampled_from(["GET", "POST", "PUT", "DELETE"]),
    routine=st.sampled_from(["echo", "slow", "addOne"]),
    params=st.one_of(query_params, st.dictionaries(st.sampled_from(["v", "r", "seconds"]), query_values, max_size=3)),
    body=routine_bodies,
    request_headers=headers,
)
def test_routines(daemon, method, routine, params, body, request_headers):
    # /slow sleeps up to the default two-second timeout: at it, 504
    send(daemon, method, f"/svc/attack/{routine}", params, body, request_headers,
         allowed=(504,) if routine == "slow" else ())


segments = st.one_of(
    st.sampled_from([
        "svc", "attack", "city", "country", "echo", "static", "index.html",
        "open-api-catalog", "authentication", "login", "logout", "user",
        "status", "metadata-catalog", "_metadata", "..", ".", "", "%2e%2e",
        "%2f", "%00", "%", "%zz",
    ]),
    texts.map(helpers.quote),
)


@SETTINGS
@given(
    method=st.one_of(
        st.sampled_from(["GET", "HEAD", "OPTIONS", "POST", "PUT", "PATCH", "DELETE", "TRACE"]),
        st.text(alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZ", min_size=1, max_size=10),
    ),
    path=st.lists(segments, min_size=1, max_size=7).map(lambda s: "/" + "/".join(s)),
    params=query_params,
    body=bodies,
    request_headers=headers,
)
def test_any_path(daemon, method, path, params, body, request_headers):
    # 501: a method the daemon does not implement
    send(daemon, method, path, params, body, request_headers, allowed=(501,))
