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

"""pytest harness for the MRS functional tests (tests/mrs/t/*.test).

Starts one mariadbd from a MariaDB server build tree or package per session
and one mrsd per test, provides the environment mtr provided (MRS_CLIENT,
HTTP_SERVER_PORT, MYSQLROUTER_LOGFILE, ...) and runs the .test scripts with
the mysqltest interpreter in mrstest/mysqltest.py.

Options (or environment variables):
  --mrsd-build       MRSD_BUILD         mrsd build directory (built with
                                        -DWITH_UNIT_TESTS=ON for mrs_client)
  --mariadb-build    MARIADB_BUILD_DIR  a MariaDB server build tree
                                        (sql/mariadbd, scripts/mariadb-install-db)
  --mariadb-source   MARIADB_SOURCE_DIR its source tree (mariadb-install-db)
  --mariadb-package  MARIADB_PACKAGE_DIR or a MariaDB server package
                                        (bin/mariadbd, bin/mariadb-install-db.exe
                                        on Windows, scripts/mariadb-install-db)
  --record                              write the output as the new .result

The tests are the MySQL REST Service suite of mysql-server (mysql-test/suite/
router), with their MySQL-only SQL rewritten for MariaDB in the files (a
one-off conversion, 2026-10-13: JSON arrows, SRID attributes, VECTOR
dimensions, FROM_BASE64 guards, ...), the metadata schema the MariaDB shell
plugins' deployment script (include/schema/*-mariadb.sql), and the results
recorded on MariaDB.
"""

from __future__ import annotations

import configparser
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

import pymysql
import pytest

SUITE_DIR = Path(__file__).resolve().parent
PROJECT_DIR = SUITE_DIR.parent.parent
IS_WINDOWS = sys.platform == "win32"
EXE = ".exe" if IS_WINDOWS else ""


def pytest_addoption(parser):
    parser.addoption("--mrsd-build", default=os.environ.get("MRSD_BUILD"))
    parser.addoption("--mariadb-build", default=os.environ.get("MARIADB_BUILD_DIR"))
    parser.addoption("--mariadb-source", default=os.environ.get("MARIADB_SOURCE_DIR"))
    parser.addoption("--mariadb-package", default=os.environ.get("MARIADB_PACKAGE_DIR"))
    parser.addoption("--record", action="store_true",
                     help="write the test output as the new .result file")


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port: int, timeout: float, proc: subprocess.Popen | None = None) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if proc is not None and proc.poll() is not None:
            return False
        with socket.socket() as s:
            s.settimeout(0.5)
            if s.connect_ex(("127.0.0.1", port)) == 0:
                return True
        time.sleep(0.1)
    return False


class Paths:
    def __init__(self, config):
        build = config.getoption("--mrsd-build")
        mariadb = config.getoption("--mariadb-build")
        mariadb_pkg = config.getoption("--mariadb-package")
        if not build or not (mariadb or mariadb_pkg):
            pytest.exit("need --mrsd-build and --mariadb-build or --mariadb-package "
                        "(or MRSD_BUILD / MARIADB_BUILD_DIR / MARIADB_PACKAGE_DIR)",
                        returncode=4)
        self.build = Path(build).resolve()
        # a MariaDB server package rather than a build tree
        self.mariadb_package = bool(mariadb_pkg) and not mariadb
        if mariadb:
            source = config.getoption("--mariadb-source")
            if not source:
                pytest.exit("need --mariadb-source (or MARIADB_SOURCE_DIR) with "
                            "--mariadb-build", returncode=4)
            self.package = Path(mariadb).resolve()
            self.mariadb_source = Path(source).resolve()
        else:
            self.package = Path(mariadb_pkg).resolve()
        self.bin = self.build / "runtime_output_directory"
        self.plugins = self.build / "plugin_output_directory"
        # the program name is set in cmake/settings.cmake
        m = re.search(r'#define MRSD_PROGRAM_NAME "([^"]+)"',
                      (self.build / "router_config.h").read_text(encoding="utf-8"))
        self.program = m.group(1)
        self.mrsd = self.bin / f"{self.program}{EXE}"
        self.keyring = self.bin / f"{self.program}-keyring{EXE}"
        self.mrs_client = self.bin / f"mariadb-restd-mrs-client{EXE}"
        if self.mariadb_package:
            self.mysqld = self.package / "bin" / f"mariadbd{EXE}"
            # Windows' installer is a program; Unix packages have the script
            self.install_db = (self.package / "bin" / "mariadb-install-db.exe"
                               if IS_WINDOWS else
                               self.package / "scripts" / "mariadb-install-db")
        else:
            self.mysqld = self.package / "sql" / f"mariadbd{EXE}"
            self.install_db = self.package / "scripts" / "mariadb-install-db"
        for p in (self.mrsd, self.keyring, self.mrs_client, self.mysqld):
            if not p.exists():
                pytest.exit(f"missing {p}", returncode=4)

    @property
    def has_jit(self) -> bool:
        return any(self.plugins.glob("jit_executor.*"))


@pytest.fixture(scope="session")
def paths(pytestconfig) -> Paths:
    return Paths(pytestconfig)


# ---------------------------------------------------------------------------
# mysqld (one per session)
# ---------------------------------------------------------------------------

class Mysqld:
    def __init__(self, paths: Paths, base: Path):
        self.paths = paths
        self.base = base
        self.datadir = base / "data"
        self.socket = self.datadir / "m.sock"
        self.port = free_port()
        self.proc: subprocess.Popen | None = None
        self.extra: list[str] = []
        self.keep_dir: Path | None = None

    def ensure_options(self, extra: list[str]) -> None:
        """(re)start with a test's extra options (t/<name>.cnf, like mtr)"""
        if extra != self.extra:
            self.stop()
            self.start(extra)

    def is_running(self) -> bool:
        if not self.proc or self.proc.poll() is not None:
            return False
        try:
            pymysql.connect(host="127.0.0.1", port=self.port, user="root",
                            connect_timeout=10).close()
            return True
        except pymysql.err.OperationalError as e:
            # client errors (2000+: can't connect, lost connection) mean it
            # is gone; a server error (e.g. 1040 too many connections) means
            # it answered
            return bool(e.args) and isinstance(e.args[0], int) and e.args[0] < 2000

    def error_log_tail(self, lines: int = 40) -> str:
        try:
            text = (self.base / "mysqld.err").read_text(errors="replace")
        except OSError:
            return "(no error log)"
        return "\n".join(text.splitlines()[-lines:])

    def keep_error_log(self) -> Path | None:
        """a copy of the error log, kept with pytest's tmp dirs: the server's
        base dir is removed at the end of the session (on macOS), and with it
        the stack trace of a crash"""
        if self.keep_dir is None:
            return None
        target = self.keep_dir / f"mysqld-{self.port}-{time.strftime('%H%M%S')}.err"
        try:
            shutil.copyfile(self.base / "mysqld.err", target)
        except OSError:
            return None
        return target

    def ensure_running(self) -> str | None:
        """restart a server that died (a crash, or a hang it was killed for),
        so that one test can't fail all the following ones of this worker.

        Returns None when it was running, else what its error log ended
        with."""
        if self.is_running():
            return None
        log = self.error_log_tail()
        kept = self.keep_error_log()
        if kept:
            log += f"\n(whole error log: {kept})"
        print(f"mysqld is not running (exit code "
              f"{self.proc.poll() if self.proc else None}), restarting")
        self.stop()  # one that hangs: terminate, kill
        try:
            self.start(self.extra)
        except RuntimeError:
            # a crash can leave the system tables unusable: start afresh
            print(f"mysqld didn't restart, recreating {self.datadir}")
            self.stop()
            shutil.rmtree(self.datadir, ignore_errors=True)
            self.start(self.extra)
        return log

    def initialize(self) -> None:
        """create the datadir; MariaDB's bootstrap is retried once (it failed
        sporadically when several workers initialise at the same time) and
        its output is shown when it fails"""
        for attempt in (1, 2):
            try:
                if self.paths.mariadb_package and IS_WINDOWS:
                    # root reachable over TCP (-R), no anonymous accounts
                    subprocess.run([str(self.paths.install_db), "-d", str(self.datadir), "-R"],
                                   check=True, capture_output=True)
                elif self.paths.mariadb_package:
                    subprocess.run([str(self.paths.install_db), "--no-defaults",
                                    f"--basedir={self.paths.package}",
                                    f"--datadir={self.datadir}",
                                    "--auth-root-authentication-method=normal"],
                                   check=True, capture_output=True)
                else:
                    subprocess.run([str(self.paths.install_db), "--no-defaults",
                                    f"--srcdir={self.paths.mariadb_source}",
                                    f"--builddir={self.paths.package}",
                                    f"--datadir={self.datadir}",
                                    "--auth-root-authentication-method=normal"],
                                   check=True, capture_output=True)
                return
            except subprocess.CalledProcessError as e:
                out = (e.stdout or b"").decode(errors="replace") + \
                      (e.stderr or b"").decode(errors="replace")
                if attempt == 2:
                    raise RuntimeError(f"initialising {self.datadir} failed:\n"
                                       + out[-3000:]) from e
                print(f"initialising {self.datadir} failed, retrying:\n{out[-1500:]}")
                shutil.rmtree(self.datadir, ignore_errors=True)

    def start(self, extra: list[str] | None = None) -> None:
        first_start = not self.datadir.exists()
        if first_start:
            self.initialize()
        args = [str(self.paths.mysqld),
                f"--defaults-file={SUITE_DIR / 'mysqld.cnf'}",
                f"--datadir={self.datadir}",
                f"--port={self.port}", "--bind-address=127.0.0.1",
                # relative: the absolute path may exceed the socket path limit
                "--socket=m.sock",
                f"--log-error={self.base / 'mysqld.err'}",
                "--secure-file-priv="]
        if self.paths.mariadb_package:
            args += [f"--basedir={self.paths.package}"]
        else:
            args += [f"--lc-messages-dir={self.paths.package / 'sql' / 'share'}"]
        if os.environ.get("MRS_TEST_GENERAL_LOG"):
            # debugging aid: the server's general log, written to that path
            # (the base dir is removed at the end of the session)
            args += ["--general-log=1",
                     f"--general-log-file={os.environ['MRS_TEST_GENERAL_LOG']}"]
        args += extra or []
        self.extra = list(extra or [])
        self.proc = subprocess.Popen(args, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        end = time.monotonic() + 120
        while time.monotonic() < end:
            try:
                c = pymysql.connect(host="127.0.0.1", port=self.port, user="root")
                with c.cursor() as cur:
                    if first_start:
                        # mariadb-install-db's anonymous accounts (''@localhost,
                        # ''@<host>) shadow every '%' account for local
                        # connections, so they go. root@localhost matches TCP
                        # connections from 127.0.0.1 (name resolution).
                        cur.execute("DELETE FROM mysql.global_priv WHERE user=''")
                        cur.execute("FLUSH PRIVILEGES")
                    cur.execute("CREATE DATABASE IF NOT EXISTS test")
                c.close()
                if not hasattr(self, "baseline"):
                    self.baseline = self.global_variables()
                    self.baseline_schemas, self.baseline_accounts = self.schemas_and_accounts()
                return
            except pymysql.err.OperationalError:
                if self.proc.poll() is not None:
                    raise RuntimeError(f"mysqld exited, see {self.base / 'mysqld.err'}")
                time.sleep(0.3)
        raise RuntimeError("mysqld didn't start")

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            # MariaDB's system tables are Aria: a killed server (on Windows
            # terminate() is TerminateProcess) leaves them corrupted, and
            # the role and grant tables break every following test
            try:
                c = pymysql.connect(host="127.0.0.1", port=self.port, user="root")
                with c.cursor() as cur:
                    cur.execute("SHUTDOWN")
                c.close()
                self.proc.wait(60)
                return
            except (pymysql.err.MySQLError, subprocess.TimeoutExpired):
                pass
            self.proc.terminate()
            try:
                self.proc.wait(60)
            except subprocess.TimeoutExpired:
                self.proc.kill()

    # globals that change on their own; everything else must be as at startup
    VOLATILE_GLOBALS = {"innodb_buffer_pool_size",
                        "gtid_binlog_pos", "gtid_binlog_state", "gtid_current_pos",
                        "gtid_slave_pos", "gtid_cleanup_batch_size"}

    def global_variables(self) -> dict[str, str]:
        c = pymysql.connect(host="127.0.0.1", port=self.port, user="root")
        with c.cursor() as cur:
            cur.execute("SHOW GLOBAL VARIABLES")
            result = {k: v for k, v in cur.fetchall() if k not in self.VOLATILE_GLOBALS}
        c.close()
        return result

    def schemas_and_accounts(self) -> tuple[set[str], set[tuple[str, str]]]:
        """what a fresh server has; reset() drops everything else"""
        c = pymysql.connect(host="127.0.0.1", port=self.port, user="root")
        with c.cursor() as cur:
            cur.execute("SELECT schema_name FROM information_schema.schemata")
            schemas = {name.lower() for (name,) in cur.fetchall()} - {"test"}
            cur.execute("SELECT user, host FROM mysql.user")
            accounts = set(cur.fetchall())
        c.close()
        return schemas, accounts

    def reset(self) -> None:
        """undo what a test (especially a failed one) left behind.

        Like mtr's check-testcase: if global variables differ from startup
        (e.g. a test turned gtid_mode OFF), restart the server. A server
        that died during the test is restarted, and the test fails with the
        end of its error log."""
        died_log = self.ensure_running()
        if self.global_variables() != self.baseline:
            changed = {k for k, v in self.global_variables().items()
                       if self.baseline.get(k) != v}
            print(f"mysqld globals changed ({', '.join(sorted(changed))}), restarting")
            self.stop()
            self.start(self.extra)
        c = pymysql.connect(host="127.0.0.1", port=self.port, user="root",
                            autocommit=True)
        with c.cursor() as cur:
            schemas, accounts = self.schemas_and_accounts()
            for name in schemas - self.baseline_schemas:
                cur.execute(f"DROP DATABASE IF EXISTS `{name}`")
            cur.execute("DROP DATABASE IF EXISTS test")
            cur.execute("CREATE DATABASE test")
            for user, host in accounts - self.baseline_accounts:
                if host == "":
                    cur.execute("DROP ROLE IF EXISTS %s", (user,))  # MariaDB roles
                else:
                    cur.execute("DROP USER IF EXISTS %s@%s", (user, host))
            cur.execute("SELECT @@log_bin")
            if cur.fetchone()[0]:
                cur.execute("RESET MASTER")
        c.close()
        if died_log is not None:
            raise RuntimeError("mysqld died during the test and was restarted; "
                               "its error log ended with:\n" + died_log)


@pytest.fixture(scope="session")
def mysqld(paths, tmp_path_factory):
    if sys.platform == "darwin":
        # the socket path must fit into 104 bytes; pytest's tmp dir is long
        import tempfile
        base = Path(tempfile.mkdtemp(prefix="mrsd-", dir="/tmp"))
    else:
        base = tmp_path_factory.mktemp("mysqld")
    m = Mysqld(paths, base)
    m.keep_dir = tmp_path_factory.getbasetemp()
    m.start()
    yield m
    m.stop()
    if sys.platform == "darwin":
        shutil.rmtree(base, ignore_errors=True)


def server_options_for(cnf: Path) -> list[str]:
    """mysqld options from a test's t/<name>.cnf ([mysqld.1] and [mysqld])"""
    if not cnf.exists():
        return []
    opts = []
    section = None
    for line in cnf.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith(("#", "!")):
            continue
        if line.startswith("["):
            section = line.strip("[]")
            continue
        if section in ("mysqld", "mysqld.1"):
            opts.append("--" + line.replace(" ", ""))
    return opts


# ---------------------------------------------------------------------------
# mrsd (one per test)
# ---------------------------------------------------------------------------

class Mrsd:
    """mrsd configured like mtr configures the router for the MRS suite"""

    def __init__(self, paths: Paths, mysqld: Mysqld, base: Path, test_cnf: Path | None):
        self.paths = paths
        self.mysqld = mysqld
        self.base = base
        for d in ("log", "run", "data", "tmp"):
            (base / d).mkdir(parents=True, exist_ok=True)
        self.http_port = free_port()
        program = paths.program
        self.logfile = base / "log" / f"{program}.log"
        self.pidfile = base / "run" / f"{program}.pid"
        self.conf = base / f"{program}.conf"
        self.expect_file = base / "tmp" / "mysqlrouter.expect"
        self.proc: subprocess.Popen | None = None
        self._init_keyring()
        self._write_config(test_cnf)

    def _init_keyring(self) -> None:
        kr = str(self.base / "data" / "keyring")
        mk = f"--master-key-file={self.base / (self.paths.program + '.key')}"
        run = lambda *a: subprocess.run([str(self.paths.keyring), *a],
                                        check=True, capture_output=True)
        run("init", kr, mk)
        # the same entries mtr creates (mysql-test-run.pl, router_create_keyring)
        for user, attr, value in (("mysqlrouter", "password", "mysqlrouter"),
                                  ("root", "password", ""),
                                  ("mrs_user", "password", ""),
                                  ("rest-user", "jwt_secret", "secret12345"),
                                  ("account_with_auth_socket", "password", ""),
                                  ("account1", "password", "pwd1"),
                                  ("account2", "password", "pwd2")):
            run("set", kr, user, attr, value, mk)

    def _write_config(self, test_cnf: Path | None) -> None:
        cfg = configparser.ConfigParser(interpolation=None, strict=False,
                                        default_section="__none__")
        cfg.optionxform = str
        ssl = PROJECT_DIR / "tests" / "data" / "ssl"
        cfg["DEFAULT"] = {
            "logging_folder": str(self.base / "log"),
            "plugin_folder": str(self.paths.plugins),
            "runtime_folder": str(self.base / "run"),
            "data_folder": str(self.base / "data"),
            "keyring_path": str(self.base / "data" / "keyring"),
            "master_key_path": str(self.base / f"{self.paths.program}.key"),
            "pid_file": str(self.pidfile),
        }
        cfg["logger"] = {"level": "DEBUG"}
        cfg["http_server"] = {
            "port": str(self.http_port),
            "ssl": "1",
            "ssl_cert": str(ssl / "server-cert.pem"),
            "ssl_key": str(ssl / "server-key.pem"),
        }
        cfg["mariadb_rest_service"] = {
            "metadata_user": "root",
            "data_user": "root",
            # the fixed id the tests use ($extra_mrs_router_id)
            "rest_daemon_id": "10000000-0000-7000-8000-000000000001",
            "read_write_destinations": f"127.0.0.1:{self.mysqld.port}",
            "metadata_refresh_interval": "1",
            # from mtr's include/default_my-router.cnf
            "wait_for_metadata_schema_access": "320",
        }
        if test_cnf is not None:
            extra = configparser.ConfigParser(interpolation=None, strict=False,
                                              default_section="__none__")
            extra.optionxform = str
            extra.read(test_cnf)
            extra.remove_option("mariadb_rest_service", "mysql_read_write_route") \
                if extra.has_section("mariadb_rest_service") else None
            extra.remove_option("mariadb_rest_service", "mysql_read_only_route") \
                if extra.has_section("mariadb_rest_service") else None
            for section in extra.sections():
                if section.startswith("routing"):
                    # restd: no routing plugin; a route to the server's socket
                    # becomes a local: destination
                    if extra[section].get("use_socket_as_destination") == "1":
                        cfg["mariadb_rest_service"]["read_write_destinations"] = \
                            f"local:{self.mysqld.socket}"
                    continue
                if section not in cfg or section == "logger":
                    # mtr uses the test's file instead of the default router
                    # config: its [logger] replaces ours (e.g. no level=DEBUG)
                    cfg[section] = {}
                for k, v in extra[section].items():
                    cfg[section][k] = v
        # like mtr: tests read HTTP_SERVER_SSL to pick http:// or https://
        ssl_value = cfg["http_server"].get("ssl", "0").strip()
        self.http_ssl = "1" if ssl_value in ("1", "true", "yes", "on") else "0"
        with open(self.conf, "w", encoding="utf-8") as f:
            cfg.write(f)

    def start(self, extra_args: list[str] | None = None) -> None:
        env = dict(os.environ)
        env["_MRS_CONTROL_START"] = "1"   # tests start MRS via /debug?do=start
        self.proc = subprocess.Popen(
            [str(self.paths.mrsd), "-c", str(self.conf)] + (extra_args or []),
            stdout=open(self.base / "log" / "mrsd.stdout", "ab"),
            stderr=subprocess.STDOUT, env=env)
        if not wait_port(self.http_port, 60, self.proc):
            self.stop()  # one that hangs would outlive the test run
            raise RuntimeError(f"mrsd didn't start, see {self.logfile}")

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            if IS_WINDOWS:
                self.proc.terminate()
            else:
                self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(60)
            except subprocess.TimeoutExpired:
                print(f"mrsd didn't stop within 60 s, killing it; its stacks: "
                      f"{self.dump_stacks()}")
                self.proc.kill()
                self.proc.wait()
            # a killed mrsd (TerminateProcess() on Windows, SIGKILL) had no
            # chance to remove it, and the next start would refuse to run
            self.pidfile.unlink(missing_ok=True)

    def dump_stacks(self) -> str:
        """the threads' stacks of a hung mrsd, into the router log dir"""
        out = self.base / "log" / "mrsd-hung.stacks"
        if sys.platform == "darwin":
            cmd = ["sample", str(self.proc.pid), "1", "-file", str(out)]
        elif shutil.which("gdb"):
            cmd = ["gdb", "-p", str(self.proc.pid), "-batch",
                   "-ex", "thread apply all bt"]
        else:
            return "(no stack sampler)"
        try:
            r = subprocess.run(cmd, capture_output=True, timeout=60)
            if not out.exists():
                out.write_bytes(r.stdout + r.stderr)
        except (OSError, subprocess.TimeoutExpired) as e:
            return f"(sampling failed: {e})"
        return str(out)

    # hooks for the harness' versions of mtr's restart includes
    def hook_stop(self, _arg: str) -> None:
        self.stop()

    def hook_wait_stopped(self, _arg: str) -> None:
        if self.proc:
            self.proc.wait(60)

    def hook_restart(self, _arg: str) -> None:
        req = self.expect_file.read_text(encoding="utf-8").strip() if self.expect_file.exists() else ""
        if not req.startswith("restart"):
            raise RuntimeError(f"expected 'restart' in {self.expect_file}, got {req!r}")
        extra = req.split(":", 1)[1].split() if ":" in req else []
        self.start(extra)
