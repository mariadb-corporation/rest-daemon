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

"""Session fixtures of the attack tests: the sandbox, the service, the daemon.

Run through run_tests.py, which runs pytest inside MariaDB Shell. Every
MariaDB server the tests use is a shell sandbox this file deploys and
removes; no test starts mariadbd itself.
"""

# cSpell:ignore mysqlsh mariadb

import contextlib
import errno
import os
import shutil
import socket
import tempfile
import time
from pathlib import Path

import pytest
import urllib3.util.connection

import mysqlsh
from mysqlsh.globals import sandbox

import helpers

SANDBOX_PASSWORD = "attack_root"


def _waiting_for_a_local_port(create_connection):
    """create_connection() that waits while the client has no local port
    left. macOS keeps a closed connection's port for 30 s (Linux reuses it on
    loopback): a long run (ATTACK_EXAMPLES) opens connections faster than
    that, and connect() fails with EADDRNOTAVAIL. Any other error is raised.
    """
    def create(*args, **kwargs):
        deadline = time.monotonic() + 60
        while True:
            try:
                return create_connection(*args, **kwargs)
            except OSError as e:
                if e.errno != errno.EADDRNOTAVAIL or time.monotonic() > deadline:
                    raise
                time.sleep(0.5)
    return create


# http.client calls socket.create_connection; Schemathesis's requests use
# urllib3's copy of it
socket.create_connection = _waiting_for_a_local_port(socket.create_connection)
urllib3.util.connection.create_connection = _waiting_for_a_local_port(
    urllib3.util.connection.create_connection)


@pytest.fixture(scope="session", autouse=True)
def non_interactive_shell():
    """Runs the shell non-interactively for the duration of the test session."""
    mysqlsh.globals.shell.options.set("useWizards", False)
    yield


def _remove_sandbox(port: int, sandbox_dir: str) -> None:
    """Stops and deletes a sandbox, then removes its directory.

    Every step is best-effort: a sandbox that never started, or one a test
    already stopped, must not keep the next step from running.
    """
    for operation in (sandbox.stop, sandbox.kill, sandbox.delete):
        try:
            operation(port, {"sandboxDir": sandbox_dir})
        except Exception:  # noqa: BLE001 - best-effort cleanup
            pass
    shutil.rmtree(sandbox_dir, ignore_errors=True)


@pytest.fixture(scope="session")
def mariadb():
    """Deploys the session's sandbox and the attacked service on it.

    Yields:
        (port, root password)
    """
    with deployed_sandbox() as (port, password, _):
        yield port, password


@pytest.fixture(scope="module")
def db(mariadb):
    """A shell session on the session's sandbox as root."""
    port, password = mariadb
    session = mysqlsh.globals.shell.open_session(f"root:{password}@127.0.0.1:{port}")
    try:
        yield session
    finally:
        session.close()


@contextlib.contextmanager
def deployed_sandbox():
    """A sandbox with the attacked service on it (helpers.SEED_SQL).

    The sandbox listens on a free port under a temporary directory, with SSL
    off so the run does not depend on openssl. It is stopped and deleted
    afterwards, also when the setup fails half-way.

    Yields:
        (port, root password, sandbox directory)
    """
    if not (shutil.which("mariadbd") or shutil.which("mysqld")):
        pytest.exit(
            "No mariadbd binary on the PATH: the tests deploy a sandbox and "
            "cannot run without one.",
            returncode=1,
        )
    port = helpers.find_free_port()
    sandbox_dir = tempfile.mkdtemp(prefix="attack_sandbox_")
    session = None
    try:
        sandbox.deploy(
            port,
            {"password": SANDBOX_PASSWORD, "sandboxDir": sandbox_dir, "ssl": False},
        )
        session = mysqlsh.globals.shell.open_session(
            f"root:{SANDBOX_PASSWORD}@127.0.0.1:{port}"
        )
        for statement in helpers.SEED_SQL:
            session.run_sql(statement)
        session.close()
        session = None
        yield port, SANDBOX_PASSWORD, sandbox_dir
    finally:
        if session is not None:
            session.close()
        _remove_sandbox(port, sandbox_dir)


# The daemon fixtures: daemon_survives checks each of them a test uses
# (own_daemon: test_changes.py's, on a sandbox of its own)
DAEMON_FIXTURES = ("daemon", "auth_daemon", "static_daemon", "own_daemon")

# The static_daemon's folder, its files with their contents, and a file
# next to the folder that no request may read
# (the daemon serves a page of its own at /index.html, before the folder;
# /nosub is a folder without an index.html)
STATIC_FILES = {
    "page.html": "<p>static page</p>",
    "sub/a.txt": "static inner",
    "sub/index.html": "<p>static sub index</p>",
    "nosub/b.txt": "static nosub",
}
OUTSIDE_FILE = "outside.txt"
OUTSIDE_MARKER = "outside-the-static-folder"


@pytest.fixture(scope="session")
def daemon(mariadb):
    """The daemon of MRSD_BUILD, serving the service over HTTP; stopped
    afterwards.
    """
    with running_daemon(mariadb, tls=False) as d:
        yield d


@pytest.fixture(scope="session")
def auth_daemon(mariadb):
    """A second daemon of MRSD_BUILD on the same metadata, over HTTPS, which
    serves the authentication apps.
    """
    with running_daemon(mariadb, tls=True) as d:
        yield d


@pytest.fixture(scope="session")
def static_daemon(mariadb):
    """A third daemon of MRSD_BUILD on the same metadata, over HTTP, which
    also serves a folder of files (http_server.static_folder).

    The folder is <work>/static; <work>/outside.txt lies next to it.
    """

    def prepare(work: Path) -> list:
        folder = work / "static"
        for name, content in STATIC_FILES.items():
            (folder / name).parent.mkdir(parents=True, exist_ok=True)
            (folder / name).write_text(content)
        (work / OUTSIDE_FILE).write_text(OUTSIDE_MARKER)
        return [f"http_server.static_folder={folder}"]

    with running_daemon(mariadb, tls=False, prepare=prepare) as d:
        yield d


@contextlib.contextmanager
def running_daemon(mariadb, tls: bool, prepare=None):
    """A daemon of MRSD_BUILD on the sandbox mariadb names, (port, password).

    prepare(work folder), when given, returns more options for --setup. The
    daemon is stopped afterwards; a sanitizer report no test failed for
    fails the run.
    """
    build = Path(os.environ["MRSD_BUILD"])
    work = Path(tempfile.mkdtemp(prefix="attack_mrsd_"))
    port, password = mariadb
    options = prepare(work) if prepare else []
    d = helpers.Daemon(build, work, port, password, tls=tls, options=options)
    try:
        d.setup()
        d.start_ready()
        yield d
    finally:
        d.stop()
        reports = d.sanitizer_reports()
        if not reports:
            shutil.rmtree(work, ignore_errors=True)
        else:
            print(f"sanitizer reports kept in {work}")
        # the reports no test failed for: those of --setup, and those the
        # daemon writes when it exits (LeakSanitizer)
        unreported = [r for r in reports if r not in d.reported]
        if unreported:
            pytest.fail(
                "\n".join(
                    f"sanitizer report {r.name}:\n"
                    + "\n".join(r.read_text(encoding="utf-8", errors="replace").splitlines()[:120])
                    for r in unreported
                ),
                pytrace=False,
            )


@pytest.fixture(autouse=True)
def daemon_survives(request):
    """Fails a test that used a daemon unless each daemon it used is still
    well.

    Alive, a canary request answers 200, no sanitizer report, and its memory
    has not grown past its bound (helpers.MEMORY_GROWTH_LIMIT_KB, more under
    ThreadSanitizer).
    """
    daemons = [
        request.getfixturevalue(name)
        for name in DAEMON_FIXTURES
        if name in request.fixturenames
    ]
    known = {d: set(d.sanitizer_reports()) for d in daemons}
    yield
    problems = []
    for d in daemons:
        problems += _daemon_problems(d, known[d])
    if problems:
        pytest.fail("\n".join(problems), pytrace=False)


def _daemon_problems(d: helpers.Daemon, known: set) -> list:
    """What is wrong with the daemon after a test, with its output's tail."""
    problems = []
    output = None
    if not d.alive():
        problems.append(f"the daemon exited with {d.process.returncode}")
        output = d.output_tail()
        # a new one for the tests that follow, so that they do not all fail
        d.start_ready()
    else:
        # a flood may still be draining: a few seconds to answer again
        status = d.canary_status(15)
        if status != 200:
            problems.append(f"the canary request got {status}")
        growth = d.rss_kb() - d.baseline_rss_kb
        if growth > d.memory_growth_limit_kb:
            problems.append(f"resident memory grew by {growth} KB")
    new_reports = [r for r in d.sanitizer_reports() if r not in known]
    d.reported.update(new_reports)
    for report in new_reports:
        text = report.read_text(encoding="utf-8", errors="replace")
        problems.append(f"sanitizer report {report.name}:\n" + "\n".join(text.splitlines()[:120]))
    if problems:
        problems.append(output or d.output_tail())
    return problems
