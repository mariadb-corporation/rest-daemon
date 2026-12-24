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

"""Changes under load.

While clients send requests without pause: REST objects, schemas and
services dropped, recreated, disabled, renamed and changed in the metadata;
MariaDB killed in the middle of requests and started again; SIGTERM.

A change may make a request fail with a client error (404 for an object
that is gone, 401 for one that now wants a sign-in), but no request may get
a server error while the metadata changes, and none may go unanswered. While
MariaDB is down, requests may fail with a server error; they must still be
answered, and once it is back the daemon must answer as before without a
restart. SIGTERM ends the daemon within a bound, with exit code 0 and no
sanitizer report, also while requests run and while MariaDB is down.

The metadata changes use the session's daemon on a service of their own
(/churn). MariaDB killed and SIGTERM use a sandbox and a daemon of their own
(own_sandbox, own_daemon), so that the other tests' daemons see neither.
"""

import collections
import http.client
import json
import threading
import time
import urllib.parse

import pytest

from mysqlsh.globals import sandbox

import conftest
import helpers

# How long the daemon may take to show a change of the metadata, or to
# answer again once MariaDB is back
CHANGE_TIMEOUT = 90

# How long a request may take before it counts as hanging: longer than the
# slowest request of the load, a two-second procedure call
REQUEST_TIMEOUT = 30

# How long the daemon may take to exit on SIGTERM
SIGTERM_TIMEOUT = 30

# 412: a PUT whose row another request of the load changed in between
CLIENT_ERRORS = {400, 401, 403, 404, 412}


# --- the load ----------------------------------------------------------------


class Load:
    """Threads that send requests without pause until stopped, each on a
    kept-alive connection of its own.

    It counts the answers by status and keeps the requests that got a
    server error, none (the connection closed or reset) or none in time.
    """

    def __init__(self, d, requests, threads=8):
        self.d = d
        self.requests = requests
        self.threads = threads
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.statuses = collections.Counter()
        self.server_errors = []
        self.unanswered = []
        self.hung = []
        self.refused = 0
        self._pool = []

    def __enter__(self):
        for i in range(self.threads):
            t = threading.Thread(target=self._run, args=(i,), daemon=True)
            t.start()
            self._pool.append(t)
        return self

    def __exit__(self, *_):
        self.stop()

    def stop(self):
        self.stop_event.set()
        for t in self._pool:
            t.join(REQUEST_TIMEOUT + 10)
        self._pool = []

    def _run(self, i):
        connection = None
        n = i
        while not self.stop_event.is_set():
            method, path, body = self.requests[n % len(self.requests)]
            n += 1
            try:
                if connection is None:
                    connection = http.client.HTTPConnection(
                        "127.0.0.1", self.d.port, timeout=REQUEST_TIMEOUT)
                headers = {}
                if body is not None:
                    headers["Content-Type"] = "application/json"
                    body = json.dumps(body)
                connection.request(method, path, body=body, headers=headers)
                response = connection.getresponse()
                data = response.read()
                with self.lock:
                    self.statuses[response.status] += 1
                    if response.status >= 500:
                        self.server_errors.append(
                            (method, path, response.status, data[:200]))
                if response.will_close:
                    connection.close()
                    connection = None
            except ConnectionRefusedError:
                # the daemon is not listening (SIGTERM)
                with self.lock:
                    self.refused += 1
                connection = None
                time.sleep(0.05)
            except TimeoutError as e:
                with self.lock:
                    self.hung.append((method, path, repr(e)))
                connection.close()
                connection = None
            except (http.client.HTTPException, OSError) as e:
                with self.lock:
                    self.unanswered.append((method, path, repr(e)))
                if connection is not None:
                    connection.close()
                connection = None
            time.sleep(0.005)
        if connection is not None:
            connection.close()

    def summary(self) -> str:
        with self.lock:
            return (f"statuses {dict(self.statuses)}, refused {self.refused}, "
                    f"server errors {self.server_errors[:5]}, "
                    f"unanswered {self.unanswered[:5]}, hung {self.hung[:5]}")


def status(d, method, path, body=None):
    """One request; its status, or the error as text."""
    try:
        return helpers.request(
            d.port, method, path, body=json.dumps(body) if body is not None else None,
            headers={"Content-Type": "application/json"} if body is not None else None,
            timeout=REQUEST_TIMEOUT)[0]
    except OSError as e:
        return repr(e)


def print_errors(d, load):
    """With server errors, the daemon's log lines on them (MRSD_LOG_LEVEL=debug
    logs the exception behind each)."""
    if not load.server_errors or not d.log_path.exists():
        return
    lines = [line for line in d.log_path.read_text(errors="replace").splitlines()
             if "Catch:" in line or "handle_error" in line or " ERROR " in line]
    counts = collections.Counter(line.split("] ", 1)[-1][:200] for line in lines)
    for line, count in counts.most_common(15):
        print(f"{count:6} {line}")


def print_timeout_log(d, start=0):
    """The daemon's log lines on the query timeout since offset start: the
    timeout it configured, the KILLs it sent or failed to send, and errors
    (with MRSD_LOG_LEVEL=debug also each configure)."""
    if not d.log_path.exists():
        return
    with open(d.log_path, encoding="utf-8", errors="replace") as log:
        log.seek(start)
        lines = [line.rstrip() for line in log
                 if "sqlQueryTimeout" in line or "killing" in line
                 or "Error killing" in line or "query killed" in line
                 or "route turn" in line or " ERROR " in line
                 or "WARNING" in line]
    kills = [line for line in lines if "SQL time out, killing" in line]
    others = [line for line in lines if line not in kills]
    print(f"{len(kills)} KILLs sent, the last: {kills[-3:]}")
    for line in others[-40:]:
        print(line)


def wait_until(predicate, message, timeout=CHANGE_TIMEOUT):
    deadline = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < deadline, f"timed out waiting for {message}"
        time.sleep(0.25)


# --- metadata changes --------------------------------------------------------

M = "`mariadb_rest_service`"

CHURN = "/churn/attack/item"

# The service the changes work on, a REST view of a table of its own
CHURN_SETUP = [
    "CREATE TABLE IF NOT EXISTS attack.churn"
    " (id INT AUTO_INCREMENT PRIMARY KEY, label VARCHAR(64))",
    "DELETE FROM attack.churn",
    "INSERT INTO attack.churn (id, label) VALUES (1, 'one'), (2, 'two'), (3, 'three')",
    "CREATE OR REPLACE REST SERVICE /churn PUBLISHED",
    "CREATE OR REPLACE REST SCHEMA /attack ON SERVICE /churn FROM `attack`"
    " AUTHENTICATION NOT REQUIRED",
]
CHURN_VIEW = (
    "CREATE OR REPLACE REST VIEW /item ON SERVICE /churn SCHEMA /attack"
    " AS `attack`.`churn` @INSERT @UPDATE @DELETE {{ {fields} }}"
    " AUTHENTICATION NOT REQUIRED"
)
ALL_FIELDS = "id: id @KEY, label: label"


CHURN_STATE = (
    f"SELECT v.enabled, v.published, s.enabled, s.request_path, s.requires_auth,"
    f" o.enabled, o.request_path, o.requires_auth, o.crud_operations, o.items_per_page"
    f" FROM {M}.service v JOIN {M}.rest_schema s ON s.service_id = v.id"
    f" JOIN {M}.rest_object o ON o.rest_schema_id = s.id"
    " WHERE v.url_context_root = '/churn'"
)


def churn_state(daemon, db):
    """The metadata the changes alter, and the fields GET /churn/attack/item/1
    answers with (the "fields" change leaves the metadata above as it was).
    """
    rows = [tuple(r) for r in db.run_sql(CHURN_STATE).fetch_all()]
    try:
        code, _, data = helpers.request(daemon.port, "GET", f"{CHURN}/1",
                                        timeout=REQUEST_TIMEOUT)
        fields = sorted(json.loads(data)) if code == 200 else code
    except (OSError, ValueError) as e:
        fields = repr(e)
    return rows, fields


def churn_setup(daemon, db):
    """Sets /churn up and waits until it is served.

    Returns:
        its state (churn_state)
    """
    for statement in CHURN_SETUP + [CHURN_VIEW.format(fields=ALL_FIELDS)]:
        db.run_sql(statement)
    wait_until(lambda: status(daemon, "GET", f"{CHURN}/1") == 200, "/churn to be served")
    return churn_state(daemon, db)


@pytest.fixture(scope="module")
def churn_service(daemon, db):
    """The /churn service, set up once for the module; removed afterwards.

    Yields:
        a list holding its state as set up
    """
    state = [churn_setup(daemon, db)]
    try:
        yield state
    finally:
        db.run_sql("DROP REST SERVICE IF EXISTS /churn")
        db.run_sql("DROP TABLE IF EXISTS attack.churn")


@pytest.fixture
def churn(daemon, db, churn_service):
    """The /churn service as set up, with its three rows: each test undoes
    its change, and only when one did not (it failed half-way) is the
    service set up again, as that waits for the daemon's next read of the
    metadata.
    """
    db.run_sql("DELETE FROM attack.churn WHERE id > 3")
    db.run_sql("UPDATE attack.churn SET label = 'two' WHERE id = 2")
    if churn_state(daemon, db) != churn_service[0]:
        churn_service[0] = churn_setup(daemon, db)


# Every kind of request on /churn, and the canary of /svc
LIKE_LOAD = urllib.parse.quote(json.dumps({"label": {"$like": "load%"}}))
CHURN_LOAD = [
    ("GET", f"{CHURN}/1", None),
    ("GET", CHURN, None),
    ("GET", f"{CHURN}?q={LIKE_LOAD}", None),
    ("POST", CHURN, {"label": "load"}),
    ("PUT", f"{CHURN}/2", {"id": 2, "label": "two"}),
    ("DELETE", f"{CHURN}?q={LIKE_LOAD}", None),
    ("GET", "/churn/attack/item2/1", None),
    ("GET", "/churn/attack/open-api-catalog/item", None),
    ("GET", "/churn/attack/metadata-catalog/item", None),
    ("GET", "/churn/attack/metadata-catalog", None),
    ("GET", helpers.CANARY_PATH, None),
]

OBJECT_WHERE = (f"rest_schema_id IN (SELECT s.id FROM {M}.rest_schema s"
                f" JOIN {M}.service v ON v.id = s.service_id"
                " WHERE v.url_context_root = '/churn')")

SCHEMA_WHERE = (f"service_id IN (SELECT id FROM {M}.service"
                " WHERE url_context_root = '/churn')")


# Each change of the metadata: (name, statements that make it, the status
# GET /churn/attack/item/1 then gets, statements that undo it)
CHANGES = [
    ("object disabled", [f"UPDATE {M}.rest_object SET enabled = 0 WHERE {OBJECT_WHERE}"], 404,
     [f"UPDATE {M}.rest_object SET enabled = 1 WHERE {OBJECT_WHERE}"]),
    ("object renamed", [f"UPDATE {M}.rest_object SET request_path = '/item2' WHERE {OBJECT_WHERE}"], 404,
     [f"UPDATE {M}.rest_object SET request_path = '/item' WHERE {OBJECT_WHERE}"]),
    ("object wants a sign-in", [f"UPDATE {M}.rest_object SET requires_auth = 1 WHERE {OBJECT_WHERE}"], 401,
     [f"UPDATE {M}.rest_object SET requires_auth = 0 WHERE {OBJECT_WHERE}"]),
    ("object read-only", [f"UPDATE {M}.rest_object SET crud_operations = 'READ' WHERE {OBJECT_WHERE}"], 200,
     [f"UPDATE {M}.rest_object SET crud_operations = 'CREATE,READ,UPDATE,DELETE' WHERE {OBJECT_WHERE}"]),
    ("page size", [f"UPDATE {M}.rest_object SET items_per_page = 1 WHERE {OBJECT_WHERE}"], 200,
     [f"UPDATE {M}.rest_object SET items_per_page = NULL WHERE {OBJECT_WHERE}"]),
    ("fields", [CHURN_VIEW.format(fields="id: id @KEY")], 200,
     [CHURN_VIEW.format(fields=ALL_FIELDS)]),
    ("object dropped", ["USE REST SERVICE /churn", "USE REST SCHEMA /attack", "DROP REST VIEW /item"], 404,
     [CHURN_VIEW.format(fields=ALL_FIELDS)]),
    ("schema disabled", [f"UPDATE {M}.rest_schema SET enabled = 0 WHERE {SCHEMA_WHERE}"], 404,
     [f"UPDATE {M}.rest_schema SET enabled = 1 WHERE {SCHEMA_WHERE}"]),
    ("schema renamed", [f"UPDATE {M}.rest_schema SET request_path = '/attack2' WHERE {SCHEMA_WHERE}"], 404,
     [f"UPDATE {M}.rest_schema SET request_path = '/attack' WHERE {SCHEMA_WHERE}"]),
    ("schema wants a sign-in", [f"UPDATE {M}.rest_schema SET requires_auth = 1 WHERE {SCHEMA_WHERE}"], 401,
     [f"UPDATE {M}.rest_schema SET requires_auth = 0 WHERE {SCHEMA_WHERE}"]),
    ("service disabled",
     [f"UPDATE {M}.service SET enabled = 0 WHERE url_context_root = '/churn'"], 404,
     [f"UPDATE {M}.service SET enabled = 1 WHERE url_context_root = '/churn'"]),
    ("service unpublished",
     [f"UPDATE {M}.service SET published = 0 WHERE url_context_root = '/churn'"], 404,
     [f"UPDATE {M}.service SET published = 1 WHERE url_context_root = '/churn'"]),
    ("service dropped", ["DROP REST SERVICE /churn"], 404,
     CHURN_SETUP[3:] + [CHURN_VIEW.format(fields=ALL_FIELDS)]),
]


# The changes that make the shell revoke the data account's grants on the
# table at once (DROP REST VIEW, DROP REST SERVICE, and CREATE OR REPLACE REST
# VIEW, which grants them again), while the daemon serves the object until
# its next read of the metadata: requests in between get MariaDB's "command
# denied" (1142), answered 500 (docs/fuzzing-plan.md, noted)
REVOKING = {"object dropped", "service dropped", "fields"}


def assert_no_server_errors(load, allow_500=False):
    summary = load.summary()
    errors = [e for e in load.server_errors
              if not (allow_500 and e[2] == 500 and e[1].startswith("/churn/"))]
    assert not errors, summary
    assert not load.unanswered and not load.hung, summary
    allowed = {200} | CLIENT_ERRORS | ({500} if allow_500 else set())
    assert set(load.statuses) <= allowed, summary


def apply_change(d, db, statements, expected):
    for statement in statements:
        db.run_sql(statement)
    wait_until(lambda: status(d, "GET", f"{CHURN}/1") == expected,
               f"GET {CHURN}/1 to get {expected} after {statements}")


@pytest.mark.parametrize("name, make, expected, undo",
                         [pytest.param(*c, id=c[0].replace(" ", "-")) for c in CHANGES])
def test_change_under_load(daemon, db, churn, name, make, expected, undo):
    """One change and its undoing, twice, while the load runs."""
    with Load(daemon, CHURN_LOAD) as load:
        for _ in range(2):
            apply_change(daemon, db, make, expected)
            time.sleep(0.5)
            apply_change(daemon, db, undo, 200)
            time.sleep(0.5)
    print(load.summary())
    print_errors(daemon, load)
    assert_no_server_errors(load, allow_500=name in REVOKING)


def test_every_change_at_once_under_load(daemon, db, churn):
    """All changes one after the other, without waiting for the daemon to
    show each: it reads several in one cycle, some undone before it sees
    them.
    """
    with Load(daemon, CHURN_LOAD, threads=12) as load:
        for _ in range(3):
            for _, make, _, undo in CHANGES:
                for statement in make + undo:
                    db.run_sql(statement)
                time.sleep(0.1)
        wait_until(lambda: status(daemon, "GET", f"{CHURN}/1") == 200,
                   "/churn to be served again")
        time.sleep(1)
    print(load.summary())
    print_errors(daemon, load)
    assert_no_server_errors(load, allow_500=True)


# The global options, which the schema monitor hands to the daemon's parts
# while request threads use them: the slow query timeout (seen by a client:
# a call longer than it gets 504), the sign-in's limits and the connection
# cache's sizes
GLOBAL_OPTIONS = (
    f"UPDATE {M}.config SET data = JSON_SET(COALESCE(data, '{{}}'),"
    " '$.sqlQuery', JSON_OBJECT('timeout', 500),"
    " '$.jwt', JSON_OBJECT('expiration', 30),"
    " '$.passthroughDbUser', JSON_OBJECT('poolSize', 2),"
    " '$.mysql', JSON_OBJECT('cache', JSON_OBJECT("
    "   'userdata', JSON_OBJECT('ro_instances', 3, 'rw_instances', 3),"
    "   'metadata', JSON_OBJECT('ro_instances', 3, 'rw_instances', 3))))"
    " WHERE id = 1"
)

# A call longer than the short timeout, of a procedure with the caller's
# rights: the daemon's account cannot KILL a DEFINER routine's call, which
# runs as its definer (docs/fuzzing-plan.md)
SLOW_CALL = ("POST", "/svc/attack/slowInvoker", {"seconds": 1})


def test_global_options_under_load(daemon, db):
    """The global options changed and changed back, twice, while requests
    run: each change is seen (a one-second call gets 504 under the short
    timeout), and no request gets another server error.
    """
    original = db.run_sql(f"SELECT data FROM {M}.config WHERE id = 1").fetch_one()[0]
    load_requests = [r for r in CHURN_LOAD if not r[1].startswith("/churn/")]
    load_requests += [SLOW_CALL, ("POST", "/svc/attack/echo", {"v": "x"})]
    log_start = daemon.log_path.stat().st_size if daemon.log_path.exists() else 0

    def slow_call_gets(want, message):
        """Waits until the slow call gets want; on a time out, says what it
        got and what the daemon logged on the timeout meanwhile."""
        seen = collections.Counter()

        def probe():
            got = status(daemon, *SLOW_CALL)
            seen[got] += 1
            return got == want

        try:
            wait_until(probe, message)
        except AssertionError:
            print_timeout_log(daemon, log_start)
            raise AssertionError(f"timed out waiting for {message}: the slow call got "
                                 f"{dict(seen)}; load {load.summary()}") from None

    try:
        with Load(daemon, load_requests) as load:
            for round_ in range(2):
                db.run_sql(GLOBAL_OPTIONS)
                slow_call_gets(504, f"the short timeout to be applied (round {round_ + 1})")
                time.sleep(0.5)
                db.run_sql(f"UPDATE {M}.config SET data = ? WHERE id = 1", [original])
                slow_call_gets(200, f"the timeout to be reset (round {round_ + 1})")
                time.sleep(0.5)
    finally:
        db.run_sql(f"UPDATE {M}.config SET data = ? WHERE id = 1", [original])
    print(load.summary())
    print_errors(daemon, load)
    errors = [e for e in load.server_errors
              if not (e[2] == 504 and (e[0], e[1]) == SLOW_CALL[:2])]
    assert not errors, load.summary()
    assert not load.unanswered and not load.hung, load.summary()


# --- MariaDB killed, SIGTERM -------------------------------------------------


@pytest.fixture(scope="module")
def own_sandbox():
    """A sandbox of this module's own, which its tests kill and start.

    Yields:
        (port, root password, sandbox directory)
    """
    with conftest.deployed_sandbox() as deployed:
        yield deployed


@pytest.fixture(scope="module")
def own_daemon(own_sandbox):
    """A daemon on own_sandbox, which its tests stop and start."""
    port, password, _ = own_sandbox
    with conftest.running_daemon((port, password), tls=False) as d:
        yield d


def own_load():
    """Reads, writes and procedure calls, the slow ones still running when
    MariaDB is killed or SIGTERM comes.
    """
    return [
        ("GET", helpers.CANARY_PATH, None),
        # under the default two-second timeout: a call that ends as its
        # timeout comes is killed (504)
        ("POST", "/svc/attack/slow", {"seconds": 1.5}),
        ("GET", "/svc/attack/city", None),
        ("POST", "/svc/attack/echo", {"v": "x"}),
        ("PUT", "/svc/attack/city/1", {"id": 1, "name": "Lisbon", "population": 545000,
                                         "founded": "1179-01-01", "info": {"port": True}}),
        ("POST", "/svc/attack/addOne", {"v": 1}),
        ("POST", "/svc/attack/slow", {"seconds": 1}),
    ]


def kill_mariadb(own_sandbox):
    port, _, sandbox_dir = own_sandbox
    sandbox.kill(port, {"sandboxDir": sandbox_dir})


def start_mariadb(own_sandbox):
    port, _, sandbox_dir = own_sandbox
    sandbox.start(port, {"sandboxDir": sandbox_dir})


def answers_as_before(d):
    """Every kind of request of the load answered 200 (the slow calls 200
    too: their sleep is over)."""
    for method, path, body in own_load():
        got = status(d, method, path, body)
        assert got == 200, f"{method} {path} -> {got}"


def test_mariadb_killed_under_load(own_sandbox, own_daemon):
    """MariaDB killed three times in the middle of requests and started
    again: every request answered, and the daemon serves again without a
    restart.
    """
    d = own_daemon
    with Load(d, own_load()) as load:
        for _ in range(3):
            time.sleep(2)
            kill_mariadb(own_sandbox)
            # requests while MariaDB is down: answered with an error
            time.sleep(3)
            start_mariadb(own_sandbox)
            started = time.monotonic()
            wait_until(lambda: d.canary_status(5) == 200, "the canary after MariaDB is back")
            print(f"answering again {time.monotonic() - started:.1f} s after MariaDB started")
        time.sleep(2)
    summary = load.summary()
    print(summary)
    assert not load.unanswered and not load.hung, summary
    answers_as_before(d)


def sigterm(d):
    """Sends SIGTERM and waits for the daemon to exit.

    Returns:
        (its exit code, the seconds it took)
    """
    start = time.monotonic()
    d.process.terminate()
    try:
        code = d.process.wait(SIGTERM_TIMEOUT)
    except Exception:  # noqa: BLE001 - reported as a hang below
        d.process.kill()
        d.process.wait()
        code = None
    return code, time.monotonic() - start


def test_sigterm_under_load(own_sandbox, own_daemon):
    """SIGTERM while requests run, slow procedure calls among them."""
    d = own_daemon
    with Load(d, own_load(), threads=16) as load:
        time.sleep(3)
        code, seconds = sigterm(d)
        time.sleep(1)
    print(f"exit {code} after {seconds:.1f} s; {load.summary()}")
    output = d.output_tail()
    print_errors(d, load)
    d.start_ready()
    assert code == 0, f"exit code {code} after {seconds:.1f} s\n{output}"
    assert not load.hung, load.summary()


def test_sigterm_while_mariadb_is_down(own_sandbox, own_daemon):
    """SIGTERM while MariaDB is down and requests wait for it."""
    d = own_daemon
    try:
        with Load(d, own_load()) as load:
            time.sleep(1)
            kill_mariadb(own_sandbox)
            time.sleep(2)
            code, seconds = sigterm(d)
        print(f"exit {code} after {seconds:.1f} s; {load.summary()}")
        output = d.output_tail()
    finally:
        start_mariadb(own_sandbox)
    d.start_ready()
    assert code == 0, f"exit code {code} after {seconds:.1f} s\n{output}"
    assert not load.hung, load.summary()
    answers_as_before(d)
