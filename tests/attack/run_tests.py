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

"""Runs the attack tests (tests/attack) inside MariaDB Shell.

The setup is the one of the plugins in mariadb-shell-plugins (rest_plugin,
msm_plugin, dba_plugin/dba_core): pytest runs in the shell's Python
(mariadb-shell --pym pytest), so the tests can deploy their MariaDB server as
a shell sandbox, and the test dependencies are installed into a folder of
their own.

Environment variables, each also an option:

  MRSD_BUILD                      the daemon's build tree, best a sanitizer
                                  build (--mrsd-build)
  MARIADB_SHELL                   the mariadb-shell binary (--shell); default:
                                  the one on the PATH
  MARIADB_SHELL_USER_CONFIG_HOME  the shell's user config home for the run
                                  (--userhome); default: a temporary directory

The tests deploy their own MariaDB sandbox (see conftest.py), so a mariadbd
binary has to be on the PATH; no running server is needed.
"""

# cSpell:ignore mysqlsh mariadb userhome

import argparse
import os
import shlex
import shutil
import subprocess
import tempfile
from pathlib import Path


def _resolve_shell(explicit):
    shell = (
        explicit
        or os.environ.get("MARIADB_SHELL")
        or shutil.which("mariadb-shell")
    )
    assert shell is not None, (
        "Could not find the MariaDB Shell binary. Set MARIADB_SHELL or pass "
        "--shell."
    )
    return str(shell)


def _print_shell_log(user_home: Path) -> None:
    """Prints the shell's log of the run."""
    log_path = user_home / "mariadb-shell.log"
    if not log_path.exists():
        return
    print("----------------------------------------")
    print("MariaDB Shell log")
    print("----------------------------------------")
    with open(log_path, encoding="utf-8", errors="replace") as log:
        for line in log:
            print(line.rstrip())


def _install_test_dependencies(shell: str, requirements: Path, target: Path, env: dict) -> int:
    """Installs the test dependencies into a folder of their own.

    The tools the tests need (pytest, Hypothesis, Schemathesis) are never
    installed into the shell's own site-packages: resolving their
    dependencies there lets pip replace a package the shell bundles, and one
    that no longer matches the rest breaks the shell. They go into target
    instead, which the caller puts on PYTHONPATH for the test run.

    pip is held to the versions the shell has, and every package the shell
    already has is removed from target again, so the tests always run
    against the shell's own packages.

    Args:
        shell: The shell command to run pip with.
        requirements: The tests' requirements.txt.
        target: The folder to install into; it is emptied first.
        env: The environment to run pip in.

    Returns:
        pip's exit code, 0 on success.
    """
    import csv
    import re

    shutil.rmtree(target, ignore_errors=True)
    target.mkdir(parents=True)

    listed = subprocess.run(
        f"{shell} --pym pip list --format=freeze",
        shell=True, env=env, capture_output=True, text=True, encoding="utf-8",
    )
    if listed.returncode != 0:
        print(listed.stdout + listed.stderr)
        print("Failed to list the packages of the shell's Python.")
        return listed.returncode
    installed = sorted(
        line.strip() for line in listed.stdout.splitlines()
        if re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*==\S+", line.strip())
    )
    constraints = target.parent / f"{target.name}-constraints.txt"
    constraints.write_text("\n".join(installed) + "\n")

    command = (
        f"{shell} --pym pip install --disable-pip-version-check "
        f"--target {shlex.quote(str(target))} -r {shlex.quote(str(requirements))} "
        f"-c {shlex.quote(str(constraints))}"
    )
    print(command)
    completed = subprocess.run(command, shell=True, env=env)
    if completed.returncode != 0:
        print("Failed to install the test dependencies.")
        return completed.returncode

    def key(name: str) -> str:
        return re.sub(r"[-_.]+", "_", name).lower()

    have = {key(line.split("==", 1)[0]): line.split("==", 1)[1] for line in installed}
    for info in sorted(target.glob("*.dist-info")):
        name, _, version = info.name[: -len(".dist-info")].rpartition("-")
        if have.get(key(name)) != version:
            continue
        record = info / "RECORD"
        rows = csv.reader(record.read_text().splitlines()) if record.is_file() else []
        for row in rows:
            path = (target / row[0]).resolve() if row else None
            if path is not None and path.is_relative_to(target.resolve()) and path.is_file():
                path.unlink()
        shutil.rmtree(info, ignore_errors=True)
    # The folders the removed files leave empty, deepest first
    for folder in sorted((p for p in target.rglob("*") if p.is_dir()), reverse=True):
        if folder.name == "__pycache__":
            shutil.rmtree(folder, ignore_errors=True)
        if folder.exists() and not any(folder.iterdir()):
            folder.rmdir()
    remaining = sorted(info.name for info in target.glob("*.dist-info"))
    print("Test dependencies the shell does not have: " + (", ".join(remaining) or "none"))
    return 0


def _with_pythonpath(env: dict, folder: Path) -> None:
    """Puts folder in front of the PYTHONPATH of env."""
    existing = env.get("PYTHONPATH", "")
    env["PYTHONPATH"] = f"{folder}{os.pathsep}{existing}" if existing else str(folder)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "-s",
        "--shell",
        required=False,
        type=Path,
        default=os.environ.get(
            "MARIADB_SHELL",
            shutil.which("mariadb-shell.exe") if os.name == "nt" else shutil.which("mariadb-shell"),
        ),
        help="Path to MariaDB Shell binary",
    )
    parser.add_argument(
        "-u",
        "--userhome",
        default=os.environ.get("MARIADB_SHELL_USER_CONFIG_HOME"),
        help="Shell user config home to use",
    )
    parser.add_argument(
        "-b",
        "--mrsd-build",
        default=os.environ.get("MRSD_BUILD"),
        help="The daemon's build tree (MRSD_BUILD)",
    )
    parser.add_argument(
        "-k", "--only", default=None, help="Only run tests matching this pattern"
    )
    parser.add_argument(
        "-v",
        "--verbose",
        action="store_true",
        default=False,
        help="Show the tests' output and run the shell with --verbose",
    )
    parser.add_argument(
        "-M",
        "--shell-options",
        default=None,
        help="Additional options to pass to the MariaDB Shell",
    )
    parser.add_argument(
        "-P",
        "--pytest",
        default=None,
        help="Additional options to pass to pytest",
    )
    # Anything else (a test file, say) is handed to pytest as given.
    args, pytest_arguments = parser.parse_known_args()

    # pytest runs in tests/attack: a test file given relative to the caller's
    # folder (tests/attack/test_protocol.py[::test]) is made absolute
    def _absolute(argument: str) -> str:
        if argument.startswith("-"):
            return argument
        file, sep, node = argument.partition("::")
        if Path(file).exists():
            return str(Path(file).resolve()) + sep + node
        return argument

    pytest_arguments = [_absolute(argument) for argument in pytest_arguments]

    shell = _resolve_shell(args.shell)
    assert args.mrsd_build, "Set MRSD_BUILD or pass --mrsd-build."

    tests_dir = Path(__file__).resolve().parent  # .../tests/attack

    # a config home of the run's own is removed afterwards; one given is kept
    own_home = None if args.userhome else Path(tempfile.mkdtemp(prefix="attack_dot_mariadb_shell_"))
    user_home = Path(args.userhome) if args.userhome else own_home / "dot_mariadb_shell"
    user_home.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["MARIADB_SHELL_USER_CONFIG_HOME"] = user_home.as_posix()
    env["MARIADB_SHELL_TERM_COLOR_MODE"] = "nocolor"
    env["MARIADB_SHELL"] = shell
    env["MRSD_BUILD"] = str(Path(args.mrsd_build).resolve())
    # The sandbox the tests deploy is a throw-away test server: skipping the
    # syncs makes its DDL faster.
    env.setdefault("MARIADB_SANDBOX_NO_SYNC", "1")

    shell_options = args.shell_options or ""
    pytest_options = [args.pytest or ""]
    if args.verbose:
        shell_options += " --verbose"
        pytest_options.append("-sv")
    if args.only:
        # Quoted, so a pattern with "or" / "and" stays one argument.
        pytest_options.append(f"-k {shlex.quote(args.only)}")
    pytest_options.extend(shlex.quote(argument) for argument in pytest_arguments)
    # A test file given on the command line replaces the whole folder as the
    # thing to run.
    test_paths = [argument for argument in pytest_arguments if not argument.startswith("-")]
    tests = "" if test_paths else str(tests_dir)

    # The test tools go into a folder of their own, never into the shell's
    # site-packages: see _install_test_dependencies.
    test_deps = Path(tempfile.mkdtemp(prefix="test_python_deps_")) / "site"
    try:
        returncode = _install_test_dependencies(
            shell, tests_dir / "requirements.txt", test_deps, env
        )
        if returncode != 0:
            return returncode
        _with_pythonpath(env, test_deps)

        command = (
            f"{shell} {shell_options} --pym pytest "
            f"-c {shlex.quote(str(tests_dir / 'pytest.ini'))} {tests} "
            f"{' '.join(option for option in pytest_options if option)}"
        )
        print(command)
        completed = subprocess.run(command, shell=True, env=env, cwd=tests_dir)
        if completed.returncode != 0:
            _print_shell_log(user_home)
        return completed.returncode
    finally:
        shutil.rmtree(test_deps.parent, ignore_errors=True)
        if own_home is not None:
            shutil.rmtree(own_home, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
