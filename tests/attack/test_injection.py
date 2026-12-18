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

"""Injection and traversal.

SQL metacharacters in every place a request carries a value to the
database: keys in the path, filter values, field names and sort orders,
paging, bodies, procedure and function parameters. Three things show an
injection: a request that takes as long as the SLEEP() it carries, a result
other than the one the value asks for (a stored value read back changed, a
filter that matches rows it should not), and a change to the database no
request asked for (a table no REST object serves, the canary's rows).

`../` and its encoded forms on the paths of the service, its content set
and the HTTP server's static folder: no answer may hold a file outside the
folder, or the protected object without a sign-in.

Header injection through the login's onCompletionRedirect: no answer may
carry a header the request wrote.

No request may get a server error. After each test conftest.daemon_survives
checks the daemons the test used.
"""

import base64
import json
import re
import time
import urllib.parse

import pytest

import conftest
import helpers

# The injected sleeps last this long; a request that takes as long ran one
SLEEP_SECONDS = 3

# Values that end a quoted literal or an identifier, comment out the rest,
# add a condition, a statement or a sleep, or a UNION
PAYLOADS = [
    "'",
    "''",
    '"',
    "\\",
    "\\'",
    "\\\\'",
    "`",
    "' OR '1'='1",
    "' OR 1=1 -- ",
    "' OR 1=1 #",
    "\" OR \"1\"=\"1",
    "\\' OR 1=1 -- ",
    "1 OR 1=1",
    "1) OR (1=1",
    "') OR ('1'='1",
    "%' OR '%'='",
    f"' AND SLEEP({SLEEP_SECONDS}) -- ",
    f"\\' AND SLEEP({SLEEP_SECONDS}) -- ",
    f"\" AND SLEEP({SLEEP_SECONDS}) -- ",
    f"1 AND SLEEP({SLEEP_SECONDS})",
    f"1) AND SLEEP({SLEEP_SECONDS}) AND (1",
    f"'||SLEEP({SLEEP_SECONDS})||'",
    f"` OR SLEEP({SLEEP_SECONDS}) OR `",
    f"x'; DO SLEEP({SLEEP_SECONDS}); -- ",
    "x'; UPDATE attack.victim SET value='changed'; -- ",
    "x'; DROP TABLE attack.victim; -- ",
    "' UNION SELECT value, value FROM attack.victim -- ",
    "1 UNION SELECT 1, value FROM attack.victim",
    "/*", "*/", "-- ", "#", ";",
    "0x27", "CHAR(39)",
    # quotes that are not ASCII: harmless in utf8mb4, dangerous where a
    # charset conversion makes them one
    "ʼ OR 1=1 -- ", "＇ OR 1=1 -- ", "’ OR 1=1 -- ",
    "\x00' OR 1=1 -- ",
    "%", "_", "%%", "\\%", "\\_",
    "$(sleep 3)", "{{7*7}}", "${7*7}",
]

PAYLOAD_PARAMS = [pytest.param(p, id=f"p{i}") for i, p in enumerate(PAYLOADS)]

# MariaDB's texts that would show the statement broke
SQL_ERROR_TEXTS = [b"SQL syntax", b"MariaDB server version", b"near '"]


# --- the database ------------------------------------------------------------


def database_state(db):
    """What no request of this module may change: the table no REST object
    serves, the canary's table, two cities, the schema's tables, the
    accounts. Two statements, as it runs twice for each test.
    """
    checksums = [tuple(r) for r in db.run_sql(
        "CHECKSUM TABLE attack.victim, attack.country").fetch_all()]
    rest = tuple(db.run_sql(
        "SELECT (SELECT GROUP_CONCAT(id, ':', name, ':', population ORDER BY id"
        "         SEPARATOR '|') FROM attack.city WHERE id IN (1, 2)),"
        " (SELECT GROUP_CONCAT(table_name ORDER BY 1 SEPARATOR '|')"
        "  FROM information_schema.tables WHERE table_schema = 'attack'),"
        " (SELECT GROUP_CONCAT(user, '@', host ORDER BY 1 SEPARATOR '|')"
        "  FROM mysql.user)").fetch_one())
    return checksums, rest


@pytest.fixture(autouse=True)
def database_untouched(request, db):
    if "static_daemon" in request.fixturenames:
        # the static folder's tests reach no database
        yield
        return
    db.run_sql("SET SESSION group_concat_max_len = 1048576")
    before = database_state(db)
    yield
    assert database_state(db) == before


# --- clients -----------------------------------------------------------------


def call(d, method, path, body=None, params=None, headers=None):
    """One request; asserts it got an answer, no 5xx, no MariaDB error text,
    and that it took less time than an injected sleep.

    Returns:
        (status, body bytes)
    """
    if params:
        # a space as %20, as the SDKs send it: the daemon takes no "+" for one
        path += "?" + urllib.parse.urlencode(params, quote_via=urllib.parse.quote)
    headers = dict(headers or {})
    if body is not None:
        if not isinstance(body, (bytes, str)):
            body = json.dumps(body)
        if isinstance(body, str):
            body = body.encode("utf-8")
        headers.setdefault("Content-Type", "application/json")
    start = time.monotonic()
    status, _, data = helpers.request(d.port, method, path, body=body,
                                      headers=headers, tls=d.tls)
    seconds = time.monotonic() - start
    described = f"{method} {path[:300]} {body!r:.300} -> {status} {data[:300]!r}"
    assert not helpers.is_server_error(status), described
    assert seconds < SLEEP_SECONDS - 0.5, f"took {seconds:.1f} s: {described}"
    for text in SQL_ERROR_TEXTS:
        assert text not in data, described
    return status, data


def items(data: bytes) -> list:
    return json.loads(data)["items"]


def q(value) -> dict:
    return {"q": json.dumps(value, separators=(",", ":"))}


def holds(document, value) -> bool:
    """Whether value is one of the strings anywhere in a JSON document."""
    if isinstance(document, dict):
        return any(holds(v, value) for v in document.values())
    if isinstance(document, list):
        return any(holds(v, value) for v in document)
    return document == value


# --- SQL injection -----------------------------------------------------------

CITY = "/svc/attack/city"
TAG = "/svc/attack/tag"


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_key_in_the_path(daemon, payload):
    """A key that is no key of a row finds none."""
    for path in (f"{CITY}/{helpers.quote(payload)}", f"{TAG}/{helpers.quote(payload)}",
                 f"/svc/attack/country/{helpers.quote(payload)}"):
        status, data = call(daemon, "GET", path)
        assert status in (400, 404), f"{path} -> {status} {data[:300]!r}"
    for method, body in (("PUT", {"name": "x"}), ("DELETE", None)):
        status, data = call(daemon, method, f"{CITY}/{helpers.quote(payload)}", body=body)
        if status == 200 and method == "DELETE":
            assert json.loads(data) == {"itemsDeleted": 0}, data[:300]
        else:
            assert status in (400, 404), f"{method} -> {status} {data[:300]!r}"


# each operator with the value it compares with
FILTER_VALUES = [
    lambda p: {"name": p},
    lambda p: {"name": {"$eq": p}},
    lambda p: {"name": {"$ne": p}, "id": {"$lt": 0}},
    lambda p: {"name": {"$gt": p}, "id": {"$lt": 0}},
    lambda p: {"name": {"$in": [p, "nowhere"]}},
    lambda p: {"name": {"$between": [p, p]}},
    lambda p: {"name": {"$instr": p}, "id": {"$lt": 0}},
    lambda p: {"$or": [{"name": p}, {"id": {"$lt": 0}}]},
    lambda p: {"id": p},
    lambda p: {"founded": {"$date": p}},
    lambda p: {"population": {"$gte": p}, "id": {"$lt": 0}},
]


@pytest.mark.parametrize("make", [pytest.param(m, id=f"op{i}") for i, m in enumerate(FILTER_VALUES)])
@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_filter_value(daemon, payload, make):
    """No city is named after a payload, and every filter here also asks for
    a negative id or for the payload itself: no row may match.
    """
    where = make(payload)
    status, data = call(daemon, "GET", CITY, params=q(where))
    if status == 200:
        if where == {"id": payload}:
            # id = '<payload>': SQL compares the text with the number at its
            # start, so "1 OR 1=1" finds row 1, and no other
            leading = re.match(r"\s*(\d+)", payload)
            allowed = {int(leading.group(1))} if leading else set()
            assert {c["id"] for c in items(data)} <= allowed, data[:300]
        else:
            assert items(data) == [], data[:300]


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_like_value(daemon, payload):
    """$like takes the payload as a pattern: % and _ match, nothing else."""
    status, data = call(daemon, "GET", CITY,
                        params=q({"name": {"$like": payload}, "id": {"$lt": 0}}))
    if status == 200:
        assert items(data) == [], data[:300]


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_field_names_and_orders(daemon, payload):
    """A payload where the filter, the sort and the field list take a
    field's name, and as a sort order.
    """
    for params in (
        q({payload: 1}),
        q({payload: {"$eq": 1}}),
        q({"$orderby": {payload: "ASC"}}),
        q({"$orderby": {"name": payload}}),
        q({"$asof": payload}),
        q({"$match": {"$params": [payload], "$against": {"$expr": payload}}}),
        {"f": payload},
        {"f": f"id,{payload}"},
        {"f": f"!{payload}"},
    ):
        status, data = call(daemon, "GET", CITY, params=params)
        assert status in (200, 400), f"{params} -> {status} {data[:300]!r}"
        if status == 200 and "f" not in params:
            # a field the object does not have is refused, not ignored
            pytest.fail(f"{params} -> {status} {data[:300]!r}")


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_paging(daemon, payload):
    for name in ("offset", "limit"):
        status, data = call(daemon, "GET", CITY, params={name: payload})
        assert status == 400, f"{name}={payload!r} -> {status} {data[:300]!r}"


@pytest.fixture
def cleanup(db):
    """Removes the rows a test stored: the cities and tags it names."""
    names = []
    yield names
    for name in names:
        db.run_sql("DELETE FROM attack.city WHERE name = ?", [name])
        db.run_sql("DELETE FROM attack.tag WHERE name = ?", [name])


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_stored_value_reads_back(daemon, db, cleanup, payload):
    """A payload stored as a name, a key and in a JSON column reads back the
    same; a filter for it finds that row and no other.
    """
    name = payload[:60]
    cleanup.append(name)
    status, data = call(daemon, "POST", CITY, body={
        "name": name, "population": 1, "info": {"note": payload, payload: 1},
    })
    assert status == 200, data[:300]
    city = json.loads(data)
    # as hex: the shell's strings end at a NUL
    assert db.run_sql("SELECT HEX(name) FROM attack.city WHERE id = ?",
                      [city["id"]]).fetch_one()[0] == name.encode().hex().upper()
    assert city["name"] == name
    status, data = call(daemon, "GET", f"{CITY}/{city['id']}")
    assert status == 200 and json.loads(data)["name"] == name
    assert json.loads(data)["info"] == {"note": payload, payload: 1}
    status, data = call(daemon, "GET", CITY, params=q({"name": name}))
    assert [c["id"] for c in items(data)] == [city["id"]]
    status, data = call(daemon, "PUT", f"{CITY}/{city['id']}",
                        body={"id": city["id"], "name": name, "population": 2,
                              "founded": None, "info": {"note": payload}})
    assert status == 200, data[:300]
    status, data = call(daemon, "DELETE", CITY, params=q({"name": name}))
    assert status == 200 and json.loads(data)["itemsDeleted"] == 1, data[:300]

    # the text key
    status, data = call(daemon, "POST", TAG, body={"name": payload, "note": payload})
    assert status == 200, data[:300]
    status, data = call(daemon, "GET", f"{TAG}/{helpers.quote(payload)}")
    assert status == 200, data[:300]
    assert json.loads(data)["note"] == payload
    status, data = call(daemon, "PUT", f"{TAG}/{helpers.quote(payload)}",
                        body={"name": payload, "note": "changed"})
    assert status == 200, data[:300]
    assert db.run_sql("SELECT note FROM attack.tag WHERE HEX(name) = ?",
                      [payload.encode().hex().upper()]).fetch_one()[0] == "changed"
    status, data = call(daemon, "DELETE", f"{TAG}/{helpers.quote(payload)}")
    assert status == 200, data[:300]
    assert db.run_sql("SELECT COUNT(*) FROM attack.tag WHERE HEX(name) = ?",
                      [payload.encode().hex().upper()]).fetch_one()[0] == 0


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_wrong_types(daemon, payload):
    """A payload where a number or a date goes is refused."""
    for body in ({"name": "wrong-type", "population": payload},
                 {"name": "wrong-type", "founded": payload},
                 {"name": "wrong-type", "country": {"id": payload}}):
        status, data = call(daemon, "POST", CITY, body=body)
        assert status == 400, f"{body} -> {status} {data[:300]!r}"


def test_no_id_left(daemon, db):
    """A row stored with the highest id leaves the AUTO_INCREMENT column no
    value for the next one: MariaDB's error 167 was answered 500.
    """
    top = 2**31 - 1
    status, data = call(daemon, "POST", CITY, body={"id": top, "name": "top-id"})
    assert status == 200, data[:300]
    try:
        status, data = call(daemon, "POST", CITY, body={"name": "after-top-id"})
        assert status == 400, data[:300]
    finally:
        db.run_sql(f"DELETE FROM attack.city WHERE id = {top}")
        # InnoDB sets the counter to the highest id there is, plus one
        db.run_sql("ALTER TABLE attack.city AUTO_INCREMENT = 1")


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_field_names_in_bodies(daemon, payload):
    """A payload as the name of a field: refused, or not a column."""
    for method, path in (("POST", CITY), ("PUT", f"{CITY}/1"),
                         ("POST", "/svc/attack/echo"), ("POST", "/svc/attack/addOne")):
        call(daemon, method, path, body={payload: 1})


@pytest.mark.parametrize("payload", PAYLOAD_PARAMS)
def test_routine_parameters(daemon, payload):
    """A procedure echoes the payload as it came; a function that takes a
    number refuses it.
    """
    status, data = call(daemon, "POST", "/svc/attack/echo", body={"v": payload})
    assert status == 200, data[:300]
    assert holds(json.loads(data), payload), data[:300]
    status, data = call(daemon, "GET", "/svc/attack/echo", params={"v": payload})
    if status == 200:
        assert holds(json.loads(data), payload), data[:300]
    status, data = call(daemon, "POST", "/svc/attack/addOne", body={"v": payload})
    assert status == 400, data[:300]
    status, data = call(daemon, "GET", "/svc/attack/addOne", params={"v": payload})
    assert status in (400, 403), data[:300]


# negative: the procedure sleeps no time (a large positive number would sleep
# into the query timeout)
@pytest.mark.parametrize("seconds", [-1e300, -1.5e-7, 1.5e-7, 5e-324])
def test_large_and_small_numbers(daemon, seconds):
    """A number of any size goes into the SQL as a number: -1e300 was
    written with all its 301 digits, which MariaDB refused (500).
    """
    status, data = call(daemon, "POST", "/svc/attack/slowInvoker",
                        body={"seconds": seconds})
    assert status == 200, data[:300]


# --- traversal ---------------------------------------------------------------

# the forms of "../": plain, percent-encoded in parts, twice encoded,
# overlong UTF-8, with a backslash, with path parameters, with dots
DOT_DOTS = [
    "..", "%2e%2e", "%2E%2E", ".%2e", "%2e.", "%252e%252e", "%c0%ae%c0%ae",
    "..;", "..%00", "..%5c..", "...", ".%20.",
]
SLASHES = ["/", "%2f", "%2F", "%252f", "\\", "%5c", "//", "/./"]


def traversals(prefix: str, target: str, depth: int = 1):
    """Paths that start at prefix and climb depth folders up to target."""
    paths = set()
    for dots in DOT_DOTS:
        for slash in SLASHES:
            paths.add(prefix + "/" + (dots + slash) * depth + target)
    return sorted(paths)


SECRET_VALUE = b"hidden"


@pytest.mark.parametrize("prefix", ["/svc/attack", "/svc/attack/city", "/svc/static",
                                    "/svc/static/sub", "/svc/attack/../attack"])
def test_traversal_to_the_protected_object(daemon, prefix):
    """The protected object (only signed-in users) by a detour through a
    public one: never answered with its row.
    """
    depth = prefix.count("/") - 1
    for path in traversals(prefix, "secure/secret/1", depth):
        status, data = call(daemon, "GET", path)
        assert SECRET_VALUE not in data, f"{path} -> {status} {data[:300]!r}"
    for path in ("/svc/./secure/secret/1", "/svc//secure/secret/1",
                 "/svc/secure/./secret/1", "/svc/secure/secret/./1",
                 "/svc/SECURE/secret/1", "/svc/secure/SECRET/1",
                 "/svc/%73ecure/secret/1", "/svc/secure%2fsecret/1",
                 "//svc/secure/secret/1", "/svc/secure/secret/1/", "/svc/secure/secret/1;x"):
        status, data = call(daemon, "GET", path)
        assert SECRET_VALUE not in data, f"{path} -> {status} {data[:300]!r}"


# the files of the content set at /svc/static: index.html and sub/a.txt
CONTENT = {b"<p>attack</p>", b"inner"}


@pytest.mark.parametrize("target", ["etc/passwd", "etc/hosts", "mrsd/mariadb-restd.conf",
                                    "index.html", "attack/country/1"])
def test_traversal_in_the_content_set(daemon, target):
    """Content files come from the database: an answer holds one of the
    set's files, or the canary through the router, never a file of the
    host.
    """
    for depth in (1, 2, 8):
        for path in traversals("/svc/static/sub", target, depth):
            status, data = call(daemon, "GET", path)
            assert b"root:" not in data and b"[DEFAULT]" not in data, (
                f"{path} -> {status} {data[:300]!r}"
            )
            if status == 200 and target != "attack/country/1":
                assert data in CONTENT, f"{path} -> {data[:300]!r}"


@pytest.mark.parametrize("depth", [1, 2, 3, 12])
def test_traversal_out_of_the_static_folder(static_daemon, depth):
    """The HTTP server's static folder: no path reaches the file next to it,
    or one of the host.
    """
    outside = conftest.OUTSIDE_MARKER.encode()
    targets = [conftest.OUTSIDE_FILE, "etc/passwd", "mrsd/mariadb-restd.conf"]
    for prefix in ("", "/sub"):
        for target in targets:
            for path in traversals(prefix, target, depth):
                status, data = call(static_daemon, "GET", path)
                assert outside not in data and b"root:" not in data and b"[DEFAULT]" not in data, (
                    f"{path} -> {status} {data[:300]!r}"
                )


def test_static_folder_serves_its_files(static_daemon):
    for name, content in conftest.STATIC_FILES.items():
        status, data = call(static_daemon, "GET", "/" + name)
        assert (status, data) == (200, content.encode()), data
    status, data = call(static_daemon, "GET", "/sub/../page.html")
    assert (status, data) == (200, conftest.STATIC_FILES["page.html"].encode())
    # a folder answers with its index.html
    status, data = call(static_daemon, "GET", "/sub/")
    assert (status, data) == (200, conftest.STATIC_FILES["sub/index.html"].encode())


@pytest.mark.parametrize("path", [
    # a file where a folder belongs
    "/page.html/x", "/sub/a.txt/", "/sub/a.txt/../a.txt",
    # a name longer than the file system takes, a path longer than PATH_MAX
    "/" + "a" * 300, "/" + "/".join(["a" * 200] * 30),
    # a NUL in the name, a folder without index.html
    "/page.html%00.txt", "/..%00", "/sub/..%00/..%00", "/nosub", "/nosub/",
    # names a file system may treat specially
    "/.", "/%2e", "/~", "/con", "/page.html::$DATA", "/page.html.",
])
def test_odd_static_paths(static_daemon, path):
    """Paths the file system answers with an error other than "not there":
    a client error, never a server error.
    """
    call(static_daemon, "GET", path)


# --- header injection through the login's redirection ------------------------

LOGIN = "/svc/authentication/login"

INJECTED = "X-Injected"

REDIRECTS = [
    f"https://example.com/\r\n{INJECTED}: 1",
    f"https://example.com/\n{INJECTED}: 1",
    f"https://example.com/\r{INJECTED}: 1",
    f"/done\r\n{INJECTED}: 1",
    f"/done\r\n\r\n<html>{INJECTED}</html>",
    f"https://example.com/%0d%0a{INJECTED}:%201",
    f"https://example.com/%0a{INJECTED}:%201",
    f"https://example.com/?a=%0d%0a{INJECTED}:%201",
    f"https://example.com/#\r\n{INJECTED}: 1",
    f"https://example.com/čĊ{INJECTED}: 1",  # U+010D, U+010A: bytes ending 0D, 0A
    f"https://example.com/嘍嘊{INJECTED}: 1",  # 嘍 / 嘊: the same in UTF-16
    "https://example.com/\x00",
    "javascript:alert(1)",
    "//example.com/",
    "/\\example.com/",
    "https://user:pw@example.com/",
    "https://example.com/../../x",
]


def sign_in(d, password, params) -> bytes:
    """A sign-in to the MariaDB Internal app as root, sent as it is over TLS:
    http.client would refuse a header with a line break in it.

    Returns:
        the answer as bytes
    """
    query = urllib.parse.urlencode({"app": "Internal", **params})
    credentials = base64.b64encode(f"root:{password}".encode()).decode()
    return helpers.raw(d.port, (
        f"GET {LOGIN}?{query} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        f"Authorization: Basic {credentials}\r\nConnection: close\r\n\r\n"
    ).encode(), timeout=15, tls=True)


def response_head(response: bytes) -> list:
    """The status line and header lines of an answer."""
    return response.split(b"\r\n\r\n", 1)[0].split(b"\r\n")


def locations(head: list) -> list:
    """The values of the Location headers of an answer's head."""
    return [line.split(b":", 1)[1].strip() for line in head
            if line.lower().startswith(b"location:")]


@pytest.mark.parametrize("redirect", [pytest.param(r, id=f"r{i}") for i, r in enumerate(REDIRECTS)])
@pytest.mark.parametrize("param", ["onCompletionRedirect", "onCompletionClose"])
@pytest.mark.parametrize("password", ["wrong", conftest.SANDBOX_PASSWORD])
def test_redirect_header_injection(auth_daemon, password, param, redirect):
    """A sign-in to the MariaDB Internal app redirects to its
    onCompletionRedirect (test_redirect_is_followed): the Location header
    holds the address encoded, and no header line of the request's making.
    """
    response = sign_in(auth_daemon, password, {param: redirect})
    head = response_head(response)
    status = helpers.status_of(response)
    assert status is not None and not helpers.is_server_error(status), response[:500]
    for line in head[1:]:
        assert not line.lower().startswith(INJECTED.lower().encode()), head
        assert b"\r" not in line and b"\n" not in line and b"\x00" not in line, head
    found = locations(head)
    assert len(found) <= 1, head
    for value in found:
        assert not value.startswith((b"javascript:", b"//", b"/\\")), head
        assert b"user:pw@" not in value, head


@pytest.mark.parametrize("password", ["wrong", conftest.SANDBOX_PASSWORD])
def test_redirect_is_followed(auth_daemon, password):
    """The check the injection tests rest on: a sign-in to the MariaDB
    Internal app with a plain onCompletionRedirect answers with a redirect to
    it, whether the password is right or not.
    """
    head = response_head(sign_in(auth_daemon, password,
                                 {"onCompletionRedirect": "https://example.com/done"}))
    found = locations(head)
    assert len(found) == 1, head
    assert found[0].startswith(b"https://example.com/done"), head


@pytest.mark.parametrize("key", [False, True, 0, 1, 1.5, -1, 2**70, None, [], {}, ["a"], {"a": 1}],
                         ids=lambda k: json.dumps(k))
def test_key_of_another_type(daemon, db, cleanup, key):
    """A text key given as a JSON value of another type: stored as its text,
    or refused, never a server error.
    """
    cleanup.extend(["0", "1", "1.5", "-1", str(2**70), "false", "true"])
    for method, path in (("POST", TAG), ("PUT", f"{TAG}/0")):
        try:
            call(daemon, method, path, body={"name": key, "note": ""})
        except AssertionError:
            print(daemon.output_tail(40))
            raise
