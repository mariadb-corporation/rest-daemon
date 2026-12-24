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

"""The daemon under test, the service it serves, and HTTP clients."""

import concurrent.futures
import http.client
import os
import re
import signal
import socket
import ssl
import subprocess
import time
import urllib.parse
from pathlib import Path

# The MRS auth apps of the service and their users with their passwords
AUTH_USERS = {
    "MRS": {"alice": "Alice-pw-1", "bob": "Bob-pw-12"},
    "Other": {"carol": "Carol-pw-1"},
}

# The service the tests attack. Statements run one by one in a shell session
# (REST SQL is the shell's), so procedure bodies need no delimiter.
SEED_SQL = [
    "CREATE SCHEMA attack",
    "CREATE TABLE attack.country (id INT PRIMARY KEY, name VARCHAR(64) NOT NULL)",
    "CREATE TABLE attack.city (id INT AUTO_INCREMENT PRIMARY KEY,"
    " name VARCHAR(64) NOT NULL, population BIGINT, founded DATE, info JSON,"
    " country_id INT, FOREIGN KEY (country_id) REFERENCES attack.country(id),"
    " UNIQUE (name), CHECK (population IS NULL OR population >= 0))",
    "INSERT INTO attack.country VALUES (1, 'Portugal'), (2, 'Finland')",
    "INSERT INTO attack.city (name, population, founded, info, country_id) VALUES"
    " ('Lisbon', 545000, '1179-01-01', '{\"port\": true}', 1),"
    " ('Helsinki', 664000, '1550-06-12', '{\"port\": true}', 2)",
    # Injection (test_injection.py): a table with a text key, and one no REST
    # object serves, which injected SQL would try to change
    "CREATE TABLE attack.tag (name VARCHAR(255) PRIMARY KEY, note VARCHAR(255))",
    "INSERT INTO attack.tag VALUES ('plain', 'a tag')",
    "CREATE TABLE attack.victim (id INT PRIMARY KEY, value VARCHAR(64))",
    "INSERT INTO attack.victim VALUES (1, 'untouched')",
    "CREATE VIEW attack.big_city AS"
    " SELECT id, name FROM attack.city WHERE population > 600000",
    "CREATE PROCEDURE attack.echo(IN v VARCHAR(255), OUT r VARCHAR(255))"
    " BEGIN SET r = v; SELECT v AS value; END",
    # at most two seconds, whatever the request asks for
    "CREATE PROCEDURE attack.slow(IN seconds DOUBLE)"
    " BEGIN DO SLEEP(LEAST(GREATEST(seconds, 0), 2)); END",
    # the same with the caller's rights: the daemon's account can KILL a call
    # of it on a timeout, not one of a DEFINER routine, which runs as root
    "CREATE PROCEDURE attack.slow_invoker(IN seconds DOUBLE) SQL SECURITY INVOKER"
    " BEGIN DO SLEEP(LEAST(GREATEST(seconds, 0), 2)); END",
    "CREATE FUNCTION attack.add_one(v INT) RETURNS INT DETERMINISTIC RETURN v + 1",
    # a text of the length asked for, at most 4 MB
    "CREATE PROCEDURE attack.big(IN n INT)"
    " BEGIN SELECT REPEAT('x', LEAST(GREATEST(n, 0), 4194304)) AS value; END",
    "CONFIGURE REST METADATA",
    # the exception behind an error answer goes to the debug log
    "CREATE OR REPLACE REST SERVICE /svc PUBLISHED"
    " OPTIONS {\"logging\": {\"exceptions\": true}}",
    "CREATE OR REPLACE REST SCHEMA /attack ON SERVICE /svc FROM `attack`"
    " AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST VIEW /city ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`city` @INSERT @UPDATE @DELETE {"
    " id: id @KEY, name: name, population: population, founded: founded,"
    " info: info, country: attack.country { id: id @KEY, name: name } }"
    " AUTHENTICATION NOT REQUIRED",
    # no @INSERT: a PUT of a row that does not exist cannot create it
    "CREATE OR REPLACE REST VIEW /cityUpdate ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`city` @UPDATE @DELETE {"
    " id: id @KEY, name: name, population: population }"
    " AUTHENTICATION NOT REQUIRED",
    # read-only: the canary, which no generated request can change
    "CREATE OR REPLACE REST VIEW /country ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`country` { id: id @KEY, name: name }"
    " AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST VIEW /tag ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`tag` @INSERT @UPDATE @DELETE { name: name @KEY, note: note }"
    " AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST VIEW /bigCity ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`big_city` { id: id @KEY, name: name }"
    " AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST PROCEDURE /echo ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`echo` AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST PROCEDURE /slow ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`slow` AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST PROCEDURE /slowInvoker ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`slow_invoker` AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST PROCEDURE /slowShort ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`slow_invoker` AUTHENTICATION NOT REQUIRED"
    " OPTIONS {\"sqlQuery\": {\"timeout\": 500}}",
    "CREATE OR REPLACE REST FUNCTION /addOne ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`add_one` AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST PROCEDURE /big ON SERVICE /svc SCHEMA /attack"
    " AS `attack`.`big` AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST CONTENT SET /static ON SERVICE /svc"
    " AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST CONTENT FILE `/index.html` ON SERVICE /svc"
    " CONTENT SET /static CONTENT '<p>attack</p>' AUTHENTICATION NOT REQUIRED",
    "CREATE OR REPLACE REST CONTENT FILE `/sub/a.txt` ON SERVICE /svc"
    " CONTENT SET /static CONTENT 'inner' AUTHENTICATION NOT REQUIRED",
    # Resource exhaustion (test_exhaustion.py): a million rows, made by the
    # SEQUENCE engine, on a service of their own, so that the OpenAPI tests
    # of /svc never page through them. Its queries get 30 s, not the default
    # 2 s: several reads of every row at once take longer than that on a
    # sanitizer build, and their timeout is not what the tests are about.
    "CREATE VIEW attack.many AS SELECT seq AS id, CONCAT('row-', seq) AS label"
    " FROM attack.seq_1_to_1000000",
    "CREATE OR REPLACE REST SERVICE /heavy PUBLISHED",
    "CREATE OR REPLACE REST SCHEMA /attack ON SERVICE /heavy FROM `attack`"
    " AUTHENTICATION NOT REQUIRED"
    " OPTIONS {\"sqlQuery\": {\"timeout\": 30000}}",
    "CREATE OR REPLACE REST VIEW /many ON SERVICE /heavy SCHEMA /attack"
    " AS `attack`.`many` { id: id @KEY, label: label }"
    " AUTHENTICATION NOT REQUIRED",
    # Authentication (test_auth.py): two MRS apps, users of each, and an
    # object only signed-in users may read. The apps need HTTPS: the plain
    # daemon disables them, the auth_daemon serves them.
    "CREATE SCHEMA attack_secure",
    "CREATE TABLE attack_secure.secret (id INT PRIMARY KEY, value VARCHAR(64))",
    "INSERT INTO attack_secure.secret VALUES (1, 'hidden')",
    "CREATE OR REPLACE REST SCHEMA /secure ON SERVICE /svc FROM `attack_secure`"
    " AUTHENTICATION REQUIRED",
    "CREATE OR REPLACE REST VIEW /secret ON SERVICE /svc SCHEMA /secure"
    " AS `attack_secure`.`secret` { id: id @KEY, value: value }"
    " AUTHENTICATION REQUIRED",
    # Injection (test_injection.py): a MariaDB Internal app, whose sign-in
    # with the password in an Authorization header redirects to the login's
    # onCompletionRedirect
    "CREATE REST AUTH APP IF NOT EXISTS 'Internal' VENDOR MARIADB",
    "ALTER REST SERVICE /svc ADD AUTH APP 'Internal'",
] + [
    statement
    for app, users in AUTH_USERS.items()
    for statement in [
        f"CREATE REST AUTH APP IF NOT EXISTS '{app}' VENDOR MRS",
        f"ALTER REST SERVICE /svc ADD AUTH APP '{app}'",
    ] + [
        s
        for user, password in users.items()
        for s in (
            f"CREATE REST USER \"{user}\"@\"{app}\" IDENTIFIED BY \"{password}\"",
            f"GRANT REST ROLE \"Full Access\" ON ANY SERVICE TO \"{user}\"@\"{app}\"",
        )
    ]
]

# A path only a signed-in user may read
SECRET_PATH = "/svc/secure/secret/1"

# The daemons' JWT signing secret: the tests sign tokens of their own with it
JWT_SECRET = "0123456789abcdef0123456789abcdef"

# The request every test must still get a 200 for when it is done; a
# read-only view, so that no test can change what it answers
CANARY_PATH = "/svc/attack/country/1"

# The daemon's limits for the run: small, so that the tests that go past
# them are cheap
MAX_HTTP_CONNECTIONS = 64
MAX_REQUEST_BODY_SIZE = 1024 * 1024

# How far the daemon's resident memory may grow past what it uses once the
# service is loaded; on a ThreadSanitizer build that many times more, as its
# shadow memory grows with every byte the daemon touches (900 MB after the
# first tests that read large results)
MEMORY_GROWTH_LIMIT_KB = 512 * 1024
TSAN_MEMORY_FACTOR = 4

SANITIZER_OPTIONS = ("ASAN_OPTIONS", "UBSAN_OPTIONS", "TSAN_OPTIONS")

# The daemons' ASan quarantine of freed memory, unless ASAN_OPTIONS sets one:
# small enough that the memory bound measures the daemon, not the quarantine
ASAN_QUARANTINE_MB = 32


def find_free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Daemon:
    """One mariadb-restd of the build tree MRSD_BUILD, on the sandbox.

    It writes its sanitizer reports into a folder of its own, which the
    tests check after each test. With tls, it serves HTTPS with the
    certificate --setup creates: authentication apps work only over HTTPS.
    """

    def __init__(self, build: Path, work: Path, mysql_port: int, password: str,
                 tls: bool = False, options=()):
        self.build = build
        self.tls = tls
        # more "section.key=value" options for --setup
        self.options = list(options)
        self.work = work
        self.mysql_port = mysql_port
        self.password = password
        self.port = find_free_port()
        self.process = None
        config_h = (build / "router_config.h").read_text()
        self.program = re.search(
            r'^#define MRSD_PROGRAM_NAME "(.*)"$', config_h, re.M
        ).group(1)
        self.binary = build / "runtime_output_directory" / self.program
        cache = (build / "CMakeCache.txt").read_text(errors="replace")
        self.memory_growth_limit_kb = MEMORY_GROWTH_LIMIT_KB * (
            TSAN_MEMORY_FACTOR if re.search(r"^WITH_TSAN:BOOL=(ON|1|TRUE)$", cache, re.M) else 1)
        self.deploy_dir = work / "mrsd"
        self.report_dir = work / "sanitizer"
        self.stdout_path = work / "mrsd.stdout"
        self.baseline_rss_kb = None
        # the sanitizer reports a test already failed for
        self.reported = set()

    @property
    def log_path(self) -> Path:
        return self.deploy_dir / "log" / f"{self.program}.log"

    def _env(self) -> dict:
        env = os.environ.copy()
        self.report_dir.mkdir(parents=True, exist_ok=True)
        for name in SANITIZER_OPTIONS:
            options = [env.get(name), f"log_path={self.report_dir / 'report'}"]
            # ASan keeps up to 256 MB of freed memory in its quarantine by
            # default, which the memory bound would count as growth
            if name == "ASAN_OPTIONS" and "quarantine_size_mb" not in (env.get(name) or ""):
                options.append(f"quarantine_size_mb={ASAN_QUARANTINE_MB}")
            env[name] = ":".join(o for o in options if o)
        return env

    def setup(self) -> None:
        """Writes the configuration with --setup; the password on stdin."""
        command = [
            str(self.binary),
            "--setup", f"root@127.0.0.1:{self.mysql_port}",
            "-d", str(self.deploy_dir),
            "--jwt-secret", JWT_SECRET,
            "--conf-set-option=DEFAULT.plugin_folder="
            f"{self.build / 'plugin_output_directory'}",
            f"--conf-set-option=http_server.port={self.port}",
            "--conf-set-option=http_server.bind_address=127.0.0.1",
            "--conf-set-option=http_server.ssl=" + ("1" if self.tls else "0"),
            "--conf-set-option=http_server.max_http_connections="
            f"{MAX_HTTP_CONNECTIONS}",
            "--conf-set-option=http_server.max_request_body_size="
            f"{MAX_REQUEST_BODY_SIZE}",
            # debug shows the exception behind each error answer
            "--conf-set-option=logger.level="
            + os.environ.get("MRSD_LOG_LEVEL", "info"),
        ] + [f"--conf-set-option={option}" for option in self.options]
        completed = subprocess.run(
            command, input=self.password + "\n", text=True,
            capture_output=True, env=self._env(), timeout=120,
        )
        assert completed.returncode == 0, (
            f"--setup failed:\n{completed.stdout}\n{completed.stderr}"
        )

    def start(self) -> None:
        with open(self.stdout_path, "wb") as out:
            self.process = subprocess.Popen(
                [str(self.binary), "-c", str(self.deploy_dir / f"{self.program}.conf")],
                stdout=out, stderr=subprocess.STDOUT, env=self._env(),
            )

    def canary_status(self, timeout: float):
        """Asks for the canary until it is answered 200, the daemon exits or
        timeout seconds pass.

        Returns:
            The last status, or the last error as text.
        """
        deadline = time.monotonic() + timeout
        while True:
            try:
                status = request(self.port, "GET", CANARY_PATH, timeout=5,
                                 tls=self.tls)[0]
            except OSError as e:
                status = repr(e)
            if status == 200 or not self.alive() or time.monotonic() >= deadline:
                return status
            time.sleep(0.5)

    def start_ready(self) -> None:
        """Starts the daemon, waits until it serves the service, and takes the
        memory baseline.
        """
        self.start()
        status = self.canary_status(60)
        assert status == 200, f"the service did not come up ({status}):\n{self.output_tail()}"
        self.baseline_rss_kb = self.rss_kb()

    def alive(self) -> bool:
        return self.process is not None and self.process.poll() is None

    def rss_kb(self) -> int:
        out = subprocess.run(
            ["ps", "-o", "rss=", "-p", str(self.process.pid)],
            capture_output=True, text=True,
        ).stdout.strip()
        return int(out or 0)

    def stop(self) -> None:
        if not self.alive():
            return
        self.process.send_signal(signal.SIGTERM)
        try:
            self.process.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()

    def sanitizer_reports(self) -> list:
        return sorted(self.report_dir.glob("report.*"))

    def output_tail(self, lines: int = 60) -> str:
        parts = []
        for path in (self.stdout_path, self.log_path):
            if path.exists():
                text = path.read_text(encoding="utf-8", errors="replace").splitlines()
                parts.append(f"--- {path.name}\n" + "\n".join(text[-lines:]))
        return "\n".join(parts)


def request(port, method, path, body=None, headers=None, timeout=15, tls=False):
    """One request on a connection of its own; with tls over HTTPS, without
    checking the daemon's self-signed certificate.

    Returns:
        (status, headers as a dict with lower-case names, body bytes)
    """
    if tls:
        connection = http.client.HTTPSConnection(
            "127.0.0.1", port, timeout=timeout,
            context=ssl._create_unverified_context(),
        )
    else:
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        connection.request(method, path, body=body, headers=headers or {})
        response = connection.getresponse()
        data = response.read()
        return response.status, {k.lower(): v for k, v in response.getheaders()}, data
    finally:
        connection.close()


def raw(port, data: bytes, timeout: float = 10, tls: bool = False) -> bytes:
    """Sends bytes as they are and closes the sending side, then reads until
    the daemon closes or stops sending for timeout seconds. The daemon may
    close before it has read everything (a request over a limit): that is no
    error. With tls over HTTPS, without checking the daemon's certificate and
    without closing the sending side (the request must ask for the close).
    """
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        if tls:
            s = ssl._create_unverified_context().wrap_socket(s)
        try:
            s.sendall(data)
            # the end of the request: the daemon answers what it has and
            # closes, rather than waiting for more until the timeout
            if not tls:
                s.shutdown(socket.SHUT_WR)
        except (BrokenPipeError, ConnectionResetError):
            pass  # the daemon closed early; read what it answered before
        chunks = []
        try:
            while chunk := s.recv(65536):
                chunks.append(chunk)
        except (TimeoutError, ssl.SSLError, ConnectionResetError):
            pass
        return b"".join(chunks)


def quote(value: str) -> str:
    """A value as one part of a path: every character but letters, digits
    and "_.-~" percent-encoded, "/" too.
    """
    return urllib.parse.quote(value, safe="")


def is_server_error(status: int, allowed=()) -> bool:
    """A 5xx, except those in allowed: 501 (a method the daemon does not
    implement) and 505 (an HTTP version it does not support) are the right
    answers to requests that use one, and only those tests allow them.
    """
    return status >= 500 and status not in allowed


def status_of(response: bytes):
    """The status code of the first response in raw bytes, or None."""
    match = re.match(rb"HTTP/1\.[01] (\d{3})", response)
    return int(match.group(1)) if match else None


def run_parallel(count, fn, during=None):
    """Calls fn count times at once, each call in a thread of its own; with
    during, calls that too while they run.

    A call a connection limit refuses (OSError) is no error; one that timed
    out is.

    Returns:
        (the other exceptions the calls raised, as text; what during returned)
    """
    with concurrent.futures.ThreadPoolExecutor(max_workers=count) as pool:
        futures = [pool.submit(fn) for _ in range(count)]
        result = during() if during else None
    errors = []
    for future in futures:
        try:
            future.result()
        except (AssertionError, http.client.HTTPException, TimeoutError) as e:
            errors.append(repr(e)[:300])
        except OSError:
            pass
    return errors, result
