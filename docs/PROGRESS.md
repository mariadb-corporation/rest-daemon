# Progress log

Plan: [PLAN.md](PLAN.md). Current state and next steps: `.claude/PROJECT_CONTEXT.md`
(`/checkpoint`). This file keeps the build/test how-to and a session log entry per session.

Paths of the development machines are written with placeholders: `<dev>` (the development
directory of the machine at hand), `<home>`, `<downloads>`; on the Windows VM `<win-home>`
(the user profile) and `<win-dev>` (the build drive); the VMs as `<windows-vm>`,
`<ubuntu-vm>`, `<fedora-vm>` (ssh targets), the Mac as `<host-ip>` / `<hostname>`. Their
values are kept outside the repository (a local `CLAUDE.local.md`). The Windows VM helper
scripts (`tools/vm/win.sh`, `win_sync.sh`, `win_wip.sh`) are local tooling, not in the
repository.

## Status

| Phase | Status |
|---|---|
| 0: dependency inventory | ✅ done 2026-09-30, verdict GO ([phase0-inventory.md](phase0-inventory.md)) |
| 1: new repo that builds | ✅ done 2026-09-30: macOS, Linux, Windows (x64), with JIT; smoke test incl. MRS scripts passes on all three |
| 2: tests and ecosystem validation | ✅ done 2026-10-05: unit + component tests (116/116) and MRS functional suite pass on Linux, macOS, Windows; CI moved to the end (Phase 4) |
| 3: MRS setup and cleanup | ✅ done 2026-10-05: branding (`mariadb-restd`), `--setup`, routing/cluster cleanup; tests pass on all three platforms |
| 4: packaging and CI | ⏸ moved to Milestone 4 (2026-10-07): tar.gz (Linux, macOS), deb, rpm, Windows ZIP done and verified (unpacked); real deb/rpm installs need root; MSI deferred; CI last |

**Milestone 1 (standalone daemon) is complete (2026-10-07). Milestone 2 (MariaDB) is complete (2026-10-13).** **Milestone 3 (schema 5.0.0) is complete (2026-10-14).** Milestone 5's release pipeline (builds, verification, publishing) is in place (2026-10-15). Next: the JSON-columns open point, then Milestone 4.

| Milestone 2 phase | Status |
|---|---|
| M2.0: MariaDB dependency inventory | ✅ done 2026-10-07, verdict GO in stages ([milestone2-inventory.md](milestone2-inventory.md)) |
| M2.1: build against MariaDB Connector/C | ✅ done 2026-10-09: build + ctest 113/113 on macOS (3.4.11), Linux (3.4.9) and Windows (3.4.8, vcpkg); the MySQL build was kept as the safety net until 2026-10-13 |
| M2.2: run against a MariaDB server | ✅ done 2026-10-12: smoke test incl. MRS scripts passes on macOS (MariaDB 13.2), Windows and Ubuntu (11.8.9 LTS) |
| M2.3: test suites on MariaDB | ✅ done 2026-10-13: MRS suite on macOS (13.2) and Windows (11.8.9) 100 passed, 0 failed, 14 skipped, 7 xfailed (known differences), 1 xpassed; Ubuntu (11.8.9) 101 passed, 0 failed (2026-10-12); unit + component 113/113 on all three; MySQL mode unchanged (116/5/1). Live-DB unit tests: MySQL 104/104 (macOS); MariaDB 102/104 on macOS, Ubuntu and Windows (the JSON-columns open point). M2.3 exit criteria met |
| M2.4: cleanup | ✅ done 2026-10-13: async tasks removed; MySQL build and server support dropped; follow-ups (pass-through role, SET STATEMENT timeouts, VECTOR coverage + 3 daemon fixes, 2026 kill mapping); `restd:` markers. Suite on Ubuntu 110 passed, 0 failed, 6 skipped, 5 xfailed, 1 xpassed |

## How to build and test (macOS)

Since 2026-10-13 the project is MariaDB-only: one build (`build-mariadb`, MariaDB
Connector/C), one server flavor. The MySQL build (`build-test`/`build-jit`,
`-DMYSQL_PACKAGE_DIR`) and the MySQL modes of the suites are gone; the state before that
is tag `m2-pre-build-decision`.

### Build (`build-mariadb`)

```sh
brew install mariadb-connector-c   # 3.4.x, OpenSSL; keg-only
cmake -S . -B build-mariadb -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DMARIADB_CONNECTOR_DIR=/opt/homebrew/opt/mariadb-connector-c \
  -DMRS_JIT_EXECUTOR_LIB=$PWD/ext/polyglot/polyglot-nativeapi-native-library/target \
  -DWITH_UNIT_TESTS=ON -DWITH_COMPONENT_TESTS=ON
ninja -C build-mariadb
```
What Connector/C lacks of the client API the code was written for is evened out in
`compat/include/mrsd/compat_client.h` (ssl-mode enum, type codes, `effective_field_type()`).

Connector/C on the VMs (the finder accepts a Connector/C package, Homebrew, a Debian
`libmariadb-dev` tree and vcpkg's layout):
- Ubuntu (no root): `apt-get download libmariadb-dev libmariadb3 libmariadb-dev-compat`
  unpacked with `dpkg -x` into `<dev>/mysql/deps/mariadb-connector/root`, then
  `-DMARIADB_CONNECTOR_DIR=$D/deps/mariadb-connector/root/usr` (Connector/C 3.4.9 from
  the 11.8.6 packages; multiarch `lib/aarch64-linux-gnu`, plugins in `libmariadb3/plugin`).
  Build dir `build-mariadb`, JIT from `<dev>/mariadb-shell/ext/polyglot/.../target`.
- Windows: vcpkg port `libmariadb[openssl]:x64-windows` (3.4.8) into the existing
  `<win-home>\mrsd-deps\vcpkg` roots; headers in `include/mysql`, plugins in
  `plugins/libmariadb`. `<win-home>\mrsd-win-mariadb.cmd configure|build|ctest`
  (build dir `<win-dev>\mrsd-build-mariadb`, tests on; C: is nearly full, F: was enlarged to
  40 GB with `Resize-Partition`. C: can't grow past the recovery partition behind it).
- Older Connector/C headers (3.4.8, 3.4.9) lack `MYSQL_TYPE_VECTOR`; `compat_client.h`
  supplies it. The Linux `libmariadb.so.3` doesn't export the `client_errors` tables, so
  `client_error_message()` keeps its own table.

### MRS functional suite (pytest, `tests/mrs`)

See the docstring of `tests/mrs/conftest.py`.
```sh
python3 -m venv build-mariadb/mrs-venv && build-mariadb/mrs-venv/bin/pip install -r tests/mrs/requirements.txt
MRSD_BUILD=$PWD/build-mariadb MARIADB_BUILD_DIR=<dev>/mariadb-server/light-build \
MARIADB_SOURCE_DIR=<dev>/mariadb-server \
  build-mariadb/mrs-venv/bin/python -m pytest tests/mrs -q -n 4 [-k <test>] [--record]
```
- `include/schema/mariadb_rest_service-5.0.0.sql` is MariaDB Shell's 5.0.0 deployment
  script, generated by `tools/analysis/make_test_schema.py` from the shell repo's `main`
  (`git show`; markers removed, `--` comments turned into `#`, the seeded `MariaDB` auth
  app left out). Regenerate it when the shell's script changes.
- The daemon the suite starts has the fixed id `10000000-0000-7000-8000-000000000001`
  (`$extra_mrs_router_id`, `conftest.py`). A value starting with `0` reads as false in
  mysqltest's `if`, and every UUID v7 does: test id-valued variables with `== ''` or
  `` `SELECT $v IS NOT NULL` ``.
- The scripts and fixtures carry MariaDB's SQL: upstream's MySQL-only constructs (JSON
  arrows, SRID attributes, `VECTOR` without a dimension, `FROM_BASE64` of placeholders,
  `super_read_only`, `role_edges`, `performance_schema.processlist`, `auth_socket`, `SET
  PASSWORD`, `RESET BINARY LOGS AND GTIDS`, `CAST AS JSON`) were rewritten in the files
  (M3.1, 2026-10-13, statement-aware through the suite's own parser); the results are
  recorded on MariaDB and compared as they are. The interpreter keeps two MariaDB-isms:
  `DROP USER` of a role is retried as `DROP ROLE`, and MariaDB's timing-dependent note
  4227 on `DROP USER` is not printed.
- Smoke test: `MARIADB_BUILD_DIR=... MARIADB_SOURCE_DIR=... (or MARIADB_PACKAGE_DIR=...)
  MYSQLSH=<dev>/shell/bld/bin/mariadb-shell SHELL_PLUGINS=<dev>/mariadb-shell-plugins
  tools/smoke/run_smoke.sh` (plus `MRS_SCRIPTS_DIR` for the scripts step). The shell must be
  26.10.2 or later (built-in REST SQL, `CONFIGURE REST METADATA` with the bundled 5.0.0);
  `SHELL_PLUGINS` is optional (msm `deploySchema`; needed for the scripts step).
- needs a build with `-DWITH_UNIT_TESTS=ON` (for `mysqlrouter_mrs_client`)
- `t/*.test` + `r/*.result` are upstream's `mysql-test/suite/router`, unchanged except
  `include/mysqlrouter_shutdown.inc` (router stop via harness hook) and the copyright lines
- `mrstest/mysqltest.py`: interpreter for the mysqltest subset (follows client/mysqltest.cc);
  `mtr_include/`: the mtr-level includes the suite sources, some replaced by harness hooks
- `disabled.def`: disabled tests with reasons; bootstrap/InnoDB Cluster tests weren't copied
- a failing test leaves `<name>.reject` in its pytest tmp dir (path in the failure message)
- `known_failures.def`: expected failures (xfail) with reasons
- `mysqltest` from the server build (`ninja mysqltest` in mysql-server/build) is useful to
  check what the real interpreter does with a construct

### Live-DB unit tests (`routertest_mrs_plugin`)
`DatabaseQuery*` and `JsonMapping*` start their own server when `RUN_WITH_LIVE_MYSQLD=1`
(`tests/helpers/shared_server.cc`); otherwise they are skipped.
```sh
# MARIADB_BUILD_DIR + MARIADB_SOURCE_DIR, or MARIADB_PACKAGE_DIR=<package>
RUN_WITH_LIVE_MYSQLD=1 MARIADB_BUILD_DIR=<dev>/mariadb-server/light-build \
MARIADB_SOURCE_DIR=<dev>/mariadb-server \
  build-mariadb/runtime_output_directory/routertest_mrs_plugin \
  --gtest_filter='DatabaseQuery*.*:JsonMapping*.*'
```
- 102/104; the 2 `special_types` failures are the JSON-string write limitation
  (docs/mariadb-differences.md, the JSON-columns open point)
- Ubuntu: same command in `<dev>/mrsd/build-mariadb` with
  `MARIADB_PACKAGE_DIR=<downloads>/mariadb-11.8.9-linux-glibc2.34-arm-64bit-sandbox`.
  Windows: `<win-home>\mrsd-live-mariadb.cmd [gtest args]` (vcvars, the build's
  `runtime_output_directory` and `plugin_output_directory` on PATH, the shell's `bin` last
  for the ARM64 server's OpenSSL DLLs; without them: exit 0xC0000135, DLL not found)

### MRS scripts (JIT) step of the smoke test

Set `MRS_SCRIPTS_DIR` to a built copy of `mariadb-shell-plugins/mrs_plugin/examples/mrs_scripts`
(built on the Mac, since the VM has no Node.js); it is uploaded with the plugin's
`mrs.load.content_set()`:
```sh
rsync -a --exclude node_modules --exclude build \
  <dev>/mariadb-shell-plugins/mrs_plugin/examples/mrs_scripts/ <dir>/
# the example still grants on the 4.x schema (2026-10-13): fix the copy
sed -i '' 's/mysql_rest_service_metadata/mariadb_rest_service/g' <dir>/src/MrsScriptModule.ts
cd <dir> && npm install && npm install --save-dev typescript@5 && npm run build
```
The example's `package.json` lacks the `typescript` peer dependency of
`@rollup/plugin-typescript`, hence the extra install. A built copy is on the
VM at `<dev>/mysql/mrs_scripts` (no `node_modules`; the upload doesn't need it).

### Windows (VM `ssh <windows-vm>`, Windows 11 **ARM64**, VS 2022 Professional 17.14)

x64 binaries run under Windows' built-in emulation. The GraalVM CE 23.0.1 on the VM is the
**x64** Windows build (GraalVM has no Windows ARM64 release), so `libjitexecutor.dll` is x64,
which fits an x64 `mrsd` linked against the x64 Connector/C (vcpkg).

JIT library build (~25 min under emulation), `<win-home>\mrsd-polyglot-build.cmd`:
```bat
call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
set JAVA_HOME=<win-dev>\graalvm-community-openjdk-23.0.1+11.1
set GRAALJDK_ROOT=<win-dev>\graal-jdk-23.0.1
set PATH=%JAVA_HOME%\bin;<win-dev>\apache-maven-3.9.16\bin;%PATH%;C:\Program Files\Git\usr\bin
cd /d <win-dev>\shell\ext\polyglot
mvn -B package
```
`vcvars64.bat` is required. Without it native-image sets up MSVC itself, and the
environment it passes to its build process has both `PATH` (with MSVC) and `Path`
(without). Only one takes effect on Windows, and the build fails at step 1/8 with
"Default native-compiler executable 'cl.exe' not found".

Two things are required, and the first failure hides the second:
- Git's `usr\bin` on PATH: `maven-patch-plugin` runs GNU `patch`. Without it,
  `enhancements.patch` isn't applied, and because the `prepare-sources` profile only runs
  while `polyglot-nativeapi/src/main/java/org` doesn't exist, **later runs silently build
  the unpatched API**. The result is missing `poly_value_is_exception`, `poly_context_eval_source`
  and others, and `jit_executor` doesn't compile. Check that `polyglot-nativeapi/target/patches-applied.txt`
  lists `enhancements.patch`. To recover, delete `polyglot-nativeapi/src/main/java/org`,
  `polyglot-nativeapi/src/main/resources` and both `target` dirs (or `mvn -Ddev clean`).
- `vcvars64.bat` (MSVC PATH/Path clash, see below).

mrsd build (`<win-home>\mrsd-win-mariadb.cmd configure|build|ctest`; source
`<win-home>\mrsd`, build dir `<win-dev>\mrsd-build-mariadb`; the old `mrsd-win.cmd` built
against the MySQL package and is obsolete):
```bat
call "...\VC\Auxiliary\Build\vcvarsall.bat" arm64_amd64   & rem native ARM64-hosted compiler, x64 target
cmake -S . -B <win-dev>\mrsd-build-mariadb -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DMARIADB_CONNECTOR_DIR=<win-home>\mrsd-deps\vcpkg\installed\x64-windows ^
  -DOPENSSL_ROOT_DIR=<win-home>\mrsd-deps\vcpkg\installed\x64-windows ^
  -DICU_ROOT=<win-home>\mrsd-deps\icu ^
  -DMRS_JIT_EXECUTOR_LIB=<win-dev>\shell\ext\polyglot\polyglot-nativeapi-native-library\target
ninja -C <win-dev>\mrsd-build-mariadb
```
- OpenSSL 3.6.3 x64: `<win-dev>\vcpkg\vcpkg.exe install openssl:x64-windows --classic` with
  `--x-install-root/--x-buildtrees-root/--x-packages-root/--downloads-root` under `<win-home>\mrsd-deps\vcpkg` (F: is full)
- ICU 78.3 x64: official `icu4c-78.3-Win64-MSVC2022.zip` in `<win-home>\mrsd-deps\icu`
- RelWithDebInfo so everything uses the release C runtime, like the prebuilt deps
- Smoke test: Git Bash script `<win-home>\mrsd-smoke-mariadb.sh` (DLL dirs on PATH; the
  MariaDB 11.8.9 sandbox server and mariadb-shell 26.10.2 packages in Downloads, the shell's
  `lib/mariadb-shell/plugins` as SHELL_PLUGINS; built mrs_scripts (5.0 copy) in
  `<win-home>\mrsd-deps\mrs_scripts-5`). `mrsd-smoke.sh` (MySQL) is obsolete.
- Source sync from the Mac: `tools/vm/win_sync.sh` (`BRANCH=<branch>` to sync another branch than `main`; commits since `refs/win/synced`, via
  `git format-patch`, served briefly over HTTP on <host-ip>, applied with `git am`: the
  VM's sshd has no SFTP and stdin streaming to PowerShell never sees EOF);
  `tools/vm/win_wip.sh` copies uncommitted changes. `refs/win/synced` is local to the Mac
  clone: if it's missing, set it to the commit the Windows clone has (`git log -1` there).
  If `win_sync.sh` reports the old commit with `dirty: 0`, an earlier run's `git am`
  failed (dirty clone) and left `.git\rebase-apply` behind: `git am --abort` on the VM,
  `git update-ref refs/win/synced <Mac commit matching the clone's HEAD>`, run it again.
- Run PowerShell on the VM: `tools/vm/win.sh <<'PS' ... PS` (quoted heredoc).

- MRS functional suite: `powershell -File <win-home>\mrsd-pytest-mariadb.ps1 -q -n 4 [-k <test>]`
  (venv `<win-home>\mrsd-venv` from the ARM64 Python 3.14; puts the DLL dirs and Git's
  `usr\bin` on PATH, for the perl the tests' `--perl` blocks need; ~11 min with 4 workers;
  `mrsd-pytest.ps1` (MySQL) is obsolete). Like mysqltest
  on Windows, `exec` runs through `cmd.exe /c`, with `echo` replaced by a quote-stripping
  echo (`mrstest/echo.py` in place of mysqltest's `echo.exe`) and `/dev/null` by `NUL`.
  Redirect pytest's output to a file on the VM and read it back: long runs over SSH lose the
  end of the output.

Notes for driving the VM over SSH:
- Processes started with `Start-Process` die when the SSH session ends; run long builds in the foreground.
- Send PowerShell as `-EncodedCommand` from a quoted heredoc (zsh's `echo` mangles `\U`, `\e` in paths).
- Drive F: is nearly full (0.55 GB free after the JIT build); C: has ~12 GB.

### Linux (Ubuntu VM `<ubuntu-vm>`, `ssh <ubuntu-vm>`, aarch64)

Source: `<dev>/mrsd`, a git repo that accepts pushes (`receive.denyCurrentBranch=updateInstead`).
On the Mac: `git push vm main` (remote `vm`). Assets: the MariaDB 11.8.9 sandbox server
and mariadb-shell 26.10.2 packages in `<downloads>` (the smoke wrapper uses 26.10.2 and
`<dev>/mrs_scripts-5`), Connector/C in
`<dev>/mysql/deps/mariadb-connector/root/usr` (see "Connector/C on the VMs" above),
`<dev>/mysql/deps/`: no-root workarounds (see below). The old MySQL assets in `<dev>/mysql/`
(server package, MySQL Shell, mysql-shell-plugins) are unused now.

```sh
cd <dev>/mrsd; L=/usr/lib/aarch64-linux-gnu; D=<dev>/mysql
cmake -S . -B build-mariadb -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Debug \
  -DMARIADB_CONNECTOR_DIR=$D/deps/mariadb-connector/root/usr \
  -DMRS_JIT_EXECUTOR_LIB=<dev>/mariadb-shell/ext/polyglot/polyglot-nativeapi-native-library/target \
  -DWITH_UNIT_TESTS=ON -DWITH_COMPONENT_TESTS=ON \
  -DICU_INCLUDE_DIR=$D/deps/icu/usr/include \
  -DICU_UC_LIBRARY_RELEASE=$L/libicuuc.so.78 \
  -DICU_I18N_LIBRARY_RELEASE=$L/libicui18n.so.78 \
  -DICU_DATA_LIBRARY_RELEASE=$L/libicudata.so.78
make -C build-mariadb -j8
<dev>/mrsd-smoke-mariadb.sh      # wrappers: smoke test and <dev>/mrsd-pytest-mariadb.sh
```
The VM has no passwordless sudo, so there are two workarounds, neither needed if
`sudo apt install libicu-dev ninja-build` is run once:
- ICU headers: `apt-get download libicu-dev` unpacked into `deps/icu` (78.2, matches the installed runtime)
- no ninja: Makefiles generator
From the build tree, restd finds `<build>/plugin_output_directory` without a `plugin_folder` option.

### Fedora (VM `ssh <fedora-vm>`, Fedora 44, aarch64): rpm packages

Source: `<dev>/mrsd`, accepts pushes (`git push fedora main`, remote `fedora`). The JIT
library + headers are in `<dev>/jit/target` (built on Ubuntu, same glibc 2.43). GCC 16,
CMake 4.3, openssl-devel and libicu-devel are installed; no ninja. Not rebuilt since the
switch to Connector/C (2026-10-13): it needs a Connector/C (`mariadb-connector-c-devel`
or an unpacked package) and `-DMARIADB_CONNECTOR_DIR` in place of the MySQL package:
```sh
cd <dev>/mrsd
cmake -S . -B build-sys -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DINSTALL_LAYOUT=SYSTEM -DCMAKE_INSTALL_PREFIX=/usr \
  -DMARIADB_CONNECTOR_DIR=<connector prefix> -DMRS_JIT_EXECUTOR_LIB=<dev>/jit/target
make -C build-sys -j8 && (cd build-sys && cpack -G RPM)
```
`rpm-build` is installed (a user-local copy doesn't work, its macros hard-code
`/usr/lib/rpm` helpers). No passwordless sudo, so no real `dnf install` test yet.

### Packages (Phase 4)
- STANDALONE: `cpack -G TGZ` (Linux, macOS), `cpack -G ZIP` (Windows, `<win-home>\mrsd-cpack.cmd`
  in the `build` dir). SYSTEM (`-DINSTALL_LAYOUT=SYSTEM -DCMAKE_INSTALL_PREFIX=/usr`):
  `cpack -G DEB` (Ubuntu VM, `build-sys`), `cpack -G RPM` (Fedora VM).
- Verify an unpacked package with the smoke test: `MRSD_INSTALL=<unpacked prefix>`
  (`MRSD_PLUGIN_FOLDER=<prefix>/lib/mariadb-restd` for deb/rpm contents, whose defaults are
  absolute; `MRSD_SETUP_DEFAULT_FOLDERS=1` for `--setup` without `-d`). Windows ZIP:
  `<win-home>\mrsd-smoke-zip.sh` (no build-time DLL dirs on PATH).

## Phase 1 checklist
- [x] 1.1 skeleton: layout, top-level CMake, `cmake/compat/` macro replacements
- [x] 1.2 third-party: OpenSSL (system), rapidjson + libcno (vendored), ICU (system); MYSQL_PACKAGE_DIR client finder. GTest is deferred to Phase 2 (WITH_UNIT_TESTS=OFF for now)
- [x] 1.3 copy module set; vendor `extra/mysql-internals`; slim `my_config.h`
- [x] 1.4 `compat/` library (10 symbols + `build_version` + dtoa)
- [x] 1.5 MRS static destination provider, routing dependency removed
- [x] 1.6 `router_lib` split from `router_cluster`; bootstrap removed from the front end (still `router_app.cc`, trimmed)
- [ ] 1.7 mock_server without X, **moved to Phase 2** (needs duktape)
- [x] 1.8 JIT build on (macOS)
- [x] macOS: Debug build with and without JIT; `tools/smoke/run_smoke.sh` passes (MySQL 26.7.0 server and client, MRS metadata 4.1.5, REST view GET)
- [x] Linux build + smoke test (Ubuntu 26.04 aarch64, GCC 15.2, Debug, no JIT; `ldd -r` finds no unresolved symbols)
- [x] Linux with JIT (`-DMRS_JIT_EXECUTOR_LIB=<dev>/mariadb-shell/ext/polyglot/polyglot-nativeapi-native-library/target`, build dir `build-jit`)
- [x] JIT exercised end to end on macOS and Linux: smoke test with `MRS_SCRIPTS_DIR` deploys the
  mrs_scripts example with `LOAD SCRIPTS`; `GET /smoke/testScripts/helloWorld` →
  `{"status":"ok","result":"Hello world!"}`
- [x] Windows build + smoke test (x64, RelWithDebInfo, JIT; REST view + MRS script OK)

## Phase 2 checklist
- [x] GoogleTest 1.17.0 + duktape 2.7.0 vendored; TLS test data; benchmark helper
- [x] mock server without X (step 1.7)
- [x] unit tests (99 executables) pass on macOS; MRS DB tests run against package mysqld
- [x] component tests: 17 suites pass on macOS (`-DWITH_COMPONENT_TESTS=ON`), 105 cases excluded
- [x] Windows: 116/116 (duktape shared, plugin dir on test PATH, ws2_32, signal_me→compat,
      crash-handler symbols, eventlog routing case excluded, id_mismatch waits for exit)
- [x] Linux: unit + component tests (116/116)
- [x] MTR suite → pytest harness (`tests/mrs`) on macOS: 113 passed, 1 known failure, 7 skipped
      (2 disabled bootstrap tests, 3 for metadata schema v2/v3, 1 needs mysql_no_login, 1 not on macOS)
- [x] MRS functional suite on Linux: 114 passed, 6 skipped, 1 xpassed
- [x] MRS functional suite on Windows: 113 passed, 7 skipped, 1 xpassed
- [x] integration tests (tests/integration): triaged, all routing tests, removed
- [x] CI: moved to the end of the work (Phase 4), waits for the final remote

## Phase 3 checklist
- [x] branding: `mariadb-restd`, "MariaDB REST Service Daemon" (names in `cmake/settings.cmake`)
- [x] `--setup` (directory deployment), tests `setup_mrs_*`, smoke test uses it
- [x] `--setup` verified on all three platforms (MRS suite, smoke test incl. MRS scripts):
      macOS 116 passed/5 skipped, Linux 117/4, Windows 116/5 (each + 1 xpassed); unit +
      component 116/116 everywhere
- [x] cleanup of routing/cluster leftovers (stages 1, 2a, 2b)

## Open questions
See `.claude/PROJECT_CONTEXT.md` (`/read-checkpoint`).

## Resolved questions
- JIT: `-DMRS_JIT_EXECUTOR_LIB=<dir>` (lib + headers), built from `ext/polyglot` in this repo
  (copied from the MySQL Shell sources 2026-10-07; GraalVM 23.0.1 in `<dev>/graalvm-community-openjdk-23.0.1+11.1`,
  sources in `<dev>/graal-jdk-23.0.1`). The VMs still build it in their shell checkouts.
- Client library: from a MySQL server package, `-DMYSQL_PACKAGE_DIR=<path>`. Local: `<dev>/mysql/mysql-26.7.0-macos15-arm64`.
- ICU: keep it (performance, Bug#36797250).
- Copyright notices: mariadb-shell recipe, `.githooks/pre-commit` linked by the configure step.
- Repository: `github.com/mariadb-corporation/rest-daemon` (private), local clone
  `<dev>/rest-daemon` (moved there 2026-10-07 from `<dev>/mysql/mrsd`).

## Next steps
See `.claude/PROJECT_CONTEXT.md` (`/read-checkpoint`), kept up to date by `/checkpoint`.

## Session log

### 2026-09-30: session 1 (planning + Phase 0)
- Agreed scope and plan (see PLAN.md decision log).
- Created the repo skeleton `<dev>/mysql/mrsd` (git init, docs, tools).
- Built router in the server tree (`build/`, Debug) for symbol analysis.
- Phase 0 done: 46 public API + 10 internal client symbols; header, generated and
  third-party inventory; routing/metadata_cache/connection_pool cut points identified;
  JIT library sourcing is the main open item.
- Follow-up: resolved the JIT SDK path, client library source (server package) and ICU (keep).

### 2026-09-30: session 1, continued (Phase 1 on macOS)
- Copied the module set (15 modules + tests) and vendored rapidjson, libcno and the
  header-only server headers; generated a slim `my_config.h`.
- `cmake/compat/`: build_env (server macros, layout), mysql_package (MySQL::client
  from MYSQL_PACKAGE_DIR), third_party, configure_checks; `fileutils.cmake` copied from the server.
- `compat/`: thread names, aligned malloc, crash stack traces, client error texts
  (copied from libmysql/errmsg.cc), collation → mbmaxlen table (generated from
  MySQL 26.7.0 information_schema), `build_version`, vendored dtoa.
- Source changes (behaviour changes marked `restd:` in comments; mechanical ones not):
  - `mysql_session.cc`: `my_get_err_msg` → `mrsd::client_error_message`;
    `vio_io_wait` → `poll()` on `NET::fd`; no more `violite.h`/`my_sys.h`
  - MRS `mysql_column_types.cc`: `get_charset()` → `mrsd::charset_mbmaxlen()`
  - MRS plugin: `my_init()` → `mysql_library_init()`; routing wait removed
  - MRS plugin config: static destinations + `mysql_ssl_*` options; supported-options list updated
  - http: `metadata_cache` auth backend removed; `router_protobuf` requirement removed from http plugins
  - router: `router_cluster`, `router_conf`, `config_generator` and routing-guidelines
    code deleted; bootstrap stripped from `router_app`; `silent_exception` handlers removed
  - jit_executor: `include/my_thread.h` → `my_thread.h`; `mysql.h` before `mysql_com.h`
  - includes relative to the server root (`router/src/...`) rewritten
- Results: full Debug build with and without JIT. MRS plugin links nothing from
  routing, metadata_cache, X protocol or protobuf. End-to-end: MySQL Shell 26.7
  created and published a REST view and `mrsd` served
  `GET /smoke/smoke/city` → 200 with the rows. Captured in `tools/smoke/run_smoke.sh`.
- Pitfalls found: putting the project root on the include path makes `<version>`
  resolve to `VERSION` (case-insensitive filesystem), so don't; the macOS
  socket path limit (104 bytes) needs a relative `--socket` for mysqld in the
  scratchpad; MRS services created by Shell are unpublished by default.

### 2026-09-30: session 1, continued (repository + copyright hook)
- Copied `.githooks/` (MariaDB copyright pre-commit hook) and `cmake/git_hooks.cmake`
  from the mariadb-shell project; configure links the hook into `.git/hooks`.
  Exceptions: `extra/rapidjson/`, `extra/libcno/`.
- Initial commit `79dd52f` in the local repo; the hook added the MariaDB notice
  to ~1,425 files. Rebuilt with JIT and reran the smoke test afterwards: OK.
- Pitfall: the hook treats every `*.cmake` file as `#`-commented, so C header
  templates must not end in `.cmake`. `my_config.h.cmake` was renamed to
  `my_config.h.in` (the hook leaves `.in` files alone; notice added by hand).

### 2026-09-30: session 1, continued (Linux)
- Ubuntu 26.04 aarch64 VM (UTM, <ubuntu-vm-ip>). Downloaded MySQL 26.7.0 server
  and Shell for Linux arm64; copied the MRS schema scripts from the Mac.
- The build succeeded without source changes. `ldd -r` then showed
  `mysql_rest_service.so` missing `MySQLSession` symbols: upstream got
  `router_mysql` through the routing plugin. Fixed in `f23c35e` (on macOS it only
  worked because the JIT plugin, or flat symbol lookup, pulled the library in).
- Smoke test passes on Linux.

### 2026-09-30: session 1, continued (JIT on Linux, JIT end to end)
- Linux JIT build against the VM's polyglot build: clean, no unresolved symbols.
- The smoke test got an optional MRS scripts step (`MRS_SCRIPTS_DIR`); it passes on
  macOS and Linux, so the JIT executor runs TypeScript MRS scripts on both.

### 2026-09-30: session 1, continued (Windows JIT library)
- The Windows polyglot build failure was the MSVC PATH/Path clash described in the
  Windows section, not the source (`ext/polyglot` is identical across the three checkouts).
  Built with `vcvars64.bat`: `libjitexecutor.dll` (x64, 176 MB) + `.lib` + headers.

### 2026-09-30: session 1, continued (Windows, Phase 1 complete)
- Found why the shell project's Windows polyglot build failed: (1) MSVC PATH/Path clash
  → fixed with `vcvars64.bat`; (2) GNU `patch` not on PATH, so `enhancements.patch` was
  never applied and later runs built the unpatched API → Git's `usr\bin` on PATH plus a
  source reset. The rebuilt `libjitexecutor.dll` has the patched API.
- mrsd on Windows (x64, cross-compiled by the ARM64-hosted MSVC): fixes were
  the server's Windows compile definitions (`NOGDI` etc.), a Windows-only
  `using` guard in `router_app.cc`, the target architecture in `--version`, and
  the stale-DLL copy in `ROUTER_COPY_CUSTOM_DLL`.
- Smoke test (REST view + MRS script) passes on Windows under Git Bash.

### 2026-09-30: session 1, continued (Phase 2: unit + component tests)
- Test build: `-DWITH_UNIT_TESTS=ON [-DWITH_COMPONENT_TESTS=ON]`, build dir `build-test`.
- Fixes: `WITH_ROUTER` set in build_env (gates harness tests), harness
  `get_tests_data_dir()` path, `shared_server` uses the package mysqld
  (`MRSD_MYSQL_PACKAGE_DIR`), helpers split, `cluster_metadata_types.h` for the
  component helpers, `test_mrs_config` rewritten for `mysql_read_write_destinations`.
- macOS: 116/116 test executables pass (99 unit, 17 component).
- Windows (unit): 98/99; fixes for the mock server (duktape → shared lib) and
  `routertest_mrs_plugin` (plugin dir on test PATH) pending verification.
- Decided: MTR suite → pytest + golden files.

### 2026-09-30: session 1, continued (MRS functional suite → pytest)
- Unit + component tests pass on Windows too (116/116).
- `tests/mrs`: pytest harness + mysqltest-subset interpreter; mrs_client copied from
  upstream. First full run on macOS: 25 passed, 89 failed, 7 skipped (7 min).
- Next: work through the failure groups (REST calls failing, `$$` usage in
  add_named_resultset.inc/modify_fields.inc, result mismatches).

### 2026-09-30: session 1, continued (MRS functional suite passing on macOS)
- Interpreter matched to mysqltest in detail (checked against the real binary for
  statement echo/indentation), harness matched to mtr (server options, reset/restart,
  keyring, router config replacement semantics).
- Result: 113 passed, 1 known failure, 7 skipped (~18 min).
- Known issue: `scripting_base_tests` is intermittent (see `tests/mrs/known_failures.def`):
  after the `defaultTimeOut` request times out while its script keeps running, a later
  request can get the previous endpoint's result. Most likely a race in reusing
  JavaScript contexts after a timeout (upstream MRS code); not the JIT library build
  (macOS and Linux builds come from the same sources). Not being handled now.

### 2026-10-05: session 2 (Linux tests, README)
- Linux VM back: unit + component tests 116/116; MRS functional suite 114 passed,
  6 skipped, 1 xpassed. Fixes on the way: per-test server options (`t/<name>.cnf`),
  replace_regex semantics (echoed statement; variable only for the whole argument),
  `__pycache__` no longer tracked. Linux venv: `python3 -m venv --without-pip` +
  get-pip.py (no python3-venv package on the VM).
- macOS rerun: 113 passed, 7 skipped, 1 xpassed.
- `scripting_base_tests` re-diagnosed as an intermittent race after a request
  timeout, not a JIT library difference.
- README.md for mrsd (build, configuration, tests, layout); README.router and
  MRS_README.router marked as upstream docs.

### 2026-10-05: session 2, continued (MRS functional suite on Windows)
- MRS functional suite on Windows: 113 passed, 7 skipped (the macOS set: `destination_socket`
  is not_windows), 1 xpassed. Harness fixes: `exec` through `cmd.exe` with mysqltest's
  Windows replacements (builtin echo, `/dev/null`, `>&-`); `MYSQLTEST_FILE` with forward
  slashes (MSYS perl's `dirname`); stale pid file removed after TerminateProcess; all harness
  file I/O as UTF-8 with LF (the locale code page broke binary results on Windows).
- macOS rerun with these changes: 113 passed, 7 skipped, 1 xpassed.

### 2026-10-05: session 2, continued (integration tests triage)
- `tests/integration` removed: all 11 suites test routing/connection pooling over
  `[routing:...]` sections (plus X protocol client libraries); no MRS coverage.
  `WITH_INTEGRATION_TESTS` option dropped. See the PLAN decision log.
- CI deferred to the end of the work (waits for the final remote). Phase 2 closed.

### 2026-10-05: session 2, continued (Phase 3: branding)
- Program `mariadb-mrsd` (`-keyring`, `-passwd`, `-plugin-info`), product name
  "MariaDB REST Service Daemon", default `mariadb-mrsd.conf`/`.log`, Windows service
  `mariadb-mrsd`; set in `cmake/settings.cmake` (`MRSD_PROGRAM_NAME`,
  `MYSQL_ROUTER_NAME`), exported as `MRSD_PROGRAM_NAME` / `MYSQL_ROUTER_PACKAGE_NAME`
  in `router_config.h`. Tests use the macros; `tests/mrs` and the smoke test read
  the name from `router_config.h`. `--help` examples no longer show `--bootstrap`.
- Stale `mysqlrouter*` binaries in old build trees must be deleted by hand (ninja
  doesn't remove them).

### 2026-10-05: session 2, continued (Phase 3: --setup)
- `mariadb-mrsd --setup <uri> -d <dir>`: `MrsdSetup` in `src/router/src/mrsd_setup.cc`,
  dispatched from `main.cc`; upstream `bootstrap_mysql_account.cc` copied unchanged.
  Writes config (HTTPS 8443, self-signed cert in `data/`), keyring + master key,
  start/stop scripts; registers the instance with the name the MRS plugin computes at
  runtime (verified by the smoke test: one `router` row after start). Rollback via
  AutoCleaner/MySQLAccountsCleaner; `--force` reuses accounts and JWT secret.
- `Vt100Filter::sync()` forwards flushes (std::flush on the filtered stdout was a no-op).
- `tests/mrs`: `exec` gets an empty stdin; bootstrap tests replaced by `setup_mrs_*`.
- Verified on Linux (117 passed, 4 skipped, 1 xpassed; smoke incl. MRS scripts) and
  Windows (116 passed, 5 skipped, 1 xpassed; smoke incl. MRS scripts); unit + component
  116/116 on both. Phase 3 exit criterion (fresh install via `--setup`) met; cleanup remains.

### 2026-10-05: session 2, continued (Phase 3 cleanup, stage 1)
- Removed: `src/destination_status` (routing quarantine plugin, no users); the
  metadata_cache/bootstrap/dynamic_state paths of `router_app.cc` (router id from
  `[metadata_cache]`, single-metadata_cache check, `--bootstrap` usage section, bootstrap
  overwrite rules); 77 component test data files only used by the removed cluster and
  bootstrap tests. "bootstrap" in user messages now says `--setup`.
- `KeyringHandler` takes ROUTER_ID for a master key reader from `[mysql_rest_service]`.
- Tests: `metadata_cache_must_be_single` excluded; `test_bug24909259` uses
  `[mysql_rest_service] mysql_user` to check when the keyring is opened.
- Stage 2 (next): the config-exposure machinery (DynamicConfig, SectionConfigExposer,
  plugins' `expose_configuration`, dynamic_state, configuration schemas): only consumed
  by the router's cluster metadata code, dead in mrsd.
- Stage 2a: removed `DynamicState` (the router's cluster state file, `dynamic_state=`
  option, DIM accessor), the JSON schemas `dynamic_state_schema`,
  `configuration_update_schema` and the unused `configuration_schema.json`, and their
  harness tests (114 unit + component test executables now). `test_mrs_config` no longer
  writes a state file.
- Stage 2b: removed the config-exposure machinery (`DynamicConfig`,
  `SectionConfigExposer`, `Loader::expose_config_all()`, the app-level exposure
  callback, the plugins' `expose_configuration` hook and the last `Plugin` field): it
  published the configuration for the router's cluster metadata and nothing in mrsd read
  it. 113 unit + component test executables.
- After the cleanup: macOS 116 passed/5 skipped, Linux 117/4, Windows 116/5 (each + 1
  xpassed); unit + component 113/113 and smoke test (incl. MRS scripts) on all three.
  Phase 3 done.

### 2026-10-05: session 2, continued (Phase 4: layouts, bundling, macOS tarball)
- Decisions: CPack for all formats; deb + rpm, Linux tar.gz, Windows MSI + ZIP, macOS
  tar.gz; libmysqlclient + JIT always bundled, OpenSSL/ICU bundled except in deb/rpm;
  vendor MariaDB plc (maintainer address still a placeholder, `MRSD_PACKAGE_CONTACT`);
  `VERSION` file with `VERSION = 26.10.0`.
- `cmake/install_layout.cmake`: STANDALONE and SYSTEM layouts from the program name;
  `cmake/paths.cmake` defaults are plain variables (no stale cache), no `mysqlrouter`.
- `cmake/bundle_runtime_libraries.cmake` (last install rule): copies the bundled libs
  (found with file(GET_RUNTIME_DEPENDENCIES); the MySQL package's private OpenSSL loses
  to the build's), on macOS rewrites references to @rpath, drops absolute rpaths and
  re-signs. `CMAKE_INSTALL_RPATH_USE_LINK_PATH` off.
- Docs installed to the doc dir (README.md, MRS_README.router, LICENSE, sample config).
- macOS tar.gz verified: unpacked elsewhere, the smoke test (`MRSD_INSTALL=`) passes and
  the process loads only the bundled OpenSSL/ICU/libmysqlclient.

### 2026-10-05: session 2, continued (Phase 4: Linux and Windows packages)
- Linux tar.gz: bundled ELF libs get RUNPATH `$ORIGIN` (patchelf), otherwise their own
  dependencies came from the system; smoke test incl. MRS scripts passes unpacked.
- deb (SYSTEM layout): systemd unit, sysusers.d/tmpfiles.d, postinst/prerm/postrm;
  Depends from dpkg-shlibdeps (libssl3t64, libicu78, ...); unpacked contents pass the smoke
  test incl. MRS scripts. Not installed for real yet (no root on the VM).
- `--setup` without `-d` (default folders) + `--user`; tested in an unpacked tarball.
- Windows ZIP (with MSVC runtime, libmysql, OpenSSL, ICU): smoke test incl. MRS scripts
  passes with no build-time DLL directories on PATH. MSI deferred.
- Fedora VM added for rpm; build works, `cpack -G RPM` waits for `rpm-build`.
- rpm (Fedora 44): Requires only system libraries (bundled ones excluded), rpm turns the
  sysusers.d file into user()/group() provides; unpacked contents pass the smoke test incl.
  MRS scripts.

### 2026-10-07: session 3 (rename to mariadb-restd)
- `MRSD_PROGRAM_NAME` = `mariadb-restd` (cmake/settings.cmake); tests, README, sample config
  and docs updated; entries above dated before 2026-10-07 keep the old name.
- Code moved to the final repository: `github.com/mariadb-corporation/rest-daemon`
  (private, was empty), clone `<dev>/rest-daemon` with the full local
  history; remotes `vm`/`fedora` for the VM clones, copyright hook linked.
- `ext/polyglot` (JIT executor library build) copied verbatim from the MySQL Shell
  sources (7 files, unchanged since 2025-03); build outputs ignored, excluded from the
  copyright hook. The macOS library is rebuilt from it (the old build dir was removed).
- macOS: rest-daemon built against it (`build-test`), smoke test incl. MRS scripts passes
  (first macOS run with scripts; mrs_scripts copied from the Ubuntu VM to
  `<dev>/mysql/mrs_scripts`).

### 2026-10-07: session 4 (Milestone 1 closed, Milestone 2 inventory)
- Milestone 1 declared complete; Phase 4 (packaging, CI) moved to a final Milestone 3.
- Phase M2.0: four surveys (client API vs Connector/C 3.4.10, SQL emitted by the daemon,
  MRS metadata schema on MariaDB, tests/tools) written up in `docs/milestone2-inventory.md`;
  phases M2.1-M2.4 added to PLAN.md. Key findings: schema 4.1.6 in the MariaDB shell plugins
  already runs on MariaDB (same name and objects, accepted by the daemon's major-only check);
  8 client functions and 9 option enumerators missing in Connector/C; the server-side work is
  JSON document generation, GTID tracking (`session_track_gtids` SET fails on every RW pool
  connection), `mysql_tasks` (not deployed on MariaDB), account setup syntax, and the version
  gate that rejects MariaDB outright.
- 2026-10-08: Milestone 2 decisions recorded (PLAN.md decision log); async tasks and
  GTID/"asof" moved to a new Milestone 3, packaging and CI to Milestone 4.

### 2026-10-08: session 4, continued (Phase M2.1 on macOS)
- `cmake/compat/mariadb_connector.cmake`: `-DMARIADB_CONNECTOR_DIR` (Homebrew
  `mariadb-connector-c` 3.4.11, OpenSSL) defines the same `MySQL::client` target and
  `MYSQL_CLIENT_*` names as the MySQL finder, plus the global `MRSD_CLIENT_MARIADB`.
  The MySQL build is unchanged (decision: keep it).
- `compat/include/mrsd/compat_client.h` carries the differences: `mysql_ssl_mode` enum,
  MySQL-only `MYSQL_TYPE_*` codes, MySQL-only `ER_*` codes mapped to MariaDB's,
  `bind_bool_t` (`MYSQL_BIND::is_null` is `my_bool*` in libmariadb), `is_client_error()`
  (libmariadb has a second client error range, 5000+). `client_errors.cc` uses libmariadb's
  exported tables, `charset.cc` its `mariadb_get_charset_by_nr()`.
- `MySQLSession`: ssl modes emulated with `MYSQL_OPT_SSL_ENFORCE` +
  `MYSQL_OPT_SSL_VERIFY_SERVER_CERT` (VERIFY_CA = VERIFY_IDENTITY; REQUIRED checked after
  connect, since libmariadb silently drops TLS when verification is off and the server has
  none; libmariadb 3.4 defaults to TLS + verification, so the constructor applies
  PREFERRED); nonblocking API on `mysql_*_start()/_cont()` with `MYSQL_OPT_NONBLOCK` set
  lazily and a zero-timeout poll between calls (removed with the async tasks on
  2026-10-13); TLS session cache, `mysql_real_escape_string_quote`, query attributes
  (`mysql_bind_param`), `CR_NO_RESULT_SET`, `CLIENT_LONG_PASSWORD` and the missing option
  aliases behind `#ifdef`.
- Tests: `tests/helpers/mysql_client.h` and `test_mysql_session.cc` adapted (options
  libmariadb can't read back, or reads back differently; `InitCommand` is in no get list,
  its libmariadb get writes to a second out-parameter). macOS: ctest 113/113 on the
  Connector/C build and on the MySQL build from the same sources.
- Linux (Ubuntu VM, Connector/C 3.4.9 from the `libmariadb-dev` packages, unpacked):
  build and ctest 113/113. Needed: `MYSQL_TYPE_VECTOR`/`ER_QUERY_TIMEOUT` for older
  headers, own client error texts (the .so doesn't export the tables), explicit
  `<cstdint>`, and the client plugin directory: libmariadb's auth plugins are dynamic
  and its compiled-in directory is the installed package's, so `MySQLSession` sets
  `MYSQL_PLUGIN_DIR` to the Connector/C's plugin dir recorded at configure time
  (`MRSD_CLIENT_PLUGIN_DIR` in `router_config.h`; `MARIADB_PLUGIN_DIR` in the
  environment wins). Packaging (Milestone 4) must bundle the plugins and point there.
- Windows: Connector/C from vcpkg (`libmariadb[openssl]:x64-windows`, 3.4.8); the first
  build attempt took the VM down (C: and F: had 1.7 GB free). After the user enlarged the
  disks, F: was extended (`Resize-Partition`; C: is blocked by the recovery partition) and
  the build moved to `<win-dev>\mrsd-build-mariadb`. The VM came back with its clock 8 hours
  behind, which makes ninja loop on a "still dirty" manifest: fixed with `Set-Date`.
  Build and ctest 113/113 (2026-10-09; `sd_notify` flaked once, passed on retry);
  `MYSQL_SHARED_MEMORY_BASE_NAME` left out of the option get test on libmariadb.
  **Phase M2.1 done on all three platforms.**

### 2026-10-09: session 5 (Phase M2.2 and M2.3 on macOS)
- `MySQLSession::is_mariadb()` (handshake version string) and
  `helper::is_mariadb_server()` (set at plugin start, for the SQL generators without a
  session) drive the server-specific SQL. Ported: version gate (MariaDB 10.11+), `--setup`
  accounts (`IDENTIFIED BY`, one default role), RW pools without `session_track_gtids`,
  no `SET ROLE ALL`, `read_only` (ON/OFF), `->`/`->>` → `JSON_EXTRACT` (both servers),
  UUID generation, `VALUES()` upserts, no JSON cast, `VEC_FromText`/`VEC_ToText`,
  `ST_GeomFromGeoJSON` without SRID, `JSON_EXTRACT(...,'$')` around `ST_AsGeoJSON`/
  `VEC_ToText` so they nest as JSON. Measured on 13.2: JSON columns, subqueries,
  `COALESCE` and booleans nest correctly in `JSON_OBJECT`; only those two functions needed
  the wrapper. The GTID helpers of `asof` refuse MariaDB (Milestone 3).
- Prepared `CALL`s on libmariadb: no metadata/bind/fetch on a result without fields,
  `-1` from `mysql_stmt_next_result()` is the end.
- Smoke test in MariaDB mode (mariadbd from the server build, mariadb-shell with the
  MariaDB plugins; `mariadb-install-db`'s anonymous accounts shadow every `'%'` account
  for local connections and are dropped) passes incl. MRS scripts; the MySQL mode still
  passes. Ad-hoc CRUD on a table with JSON, GEOMETRY, VECTOR, BOOLEAN columns OK.
- `tests/mrs` MariaDB mode (above). First full run in progress.
- The upstream-change comment marker is `restd:` now (was `mrsd:`).

### 2026-10-09: session 5, continued (Phase M2.3: the MRS suite on MariaDB)
- Full MariaDB-mode runs went 55 → 80 → 94 → 97 passed (0 failed in the end) with:
  - daemon: JSON/VECTOR from Connector/C's extended column metadata
    (`mrsd::effective_field_type()`), DATETIME/TIMESTAMP/TIME with microseconds like
    MySQL's JSON_OBJECT, integer display widths stripped from the OpenAPI output,
    geometry equality filters with the column's SRID (`ST_GeomFromWKB(ST_AsBinary(v),
    ST_SRID(col))`: MariaDB compares SRIDs and has no column SRID attribute), prepared
    CALLs without metadata/bind/fetch on field-less results, best-effort default role.
  - harness: `mrstest/mariadb_sql.py` rewrites (SRID attribute, VECTOR→BLOB in DDL only,
    vector functions, CAST AS JSON, SRS_ID, JSON arrows, FROM_BASE64 guard with
    whitespace, RESET BINARY LOGS AND GTIDS, super_read_only, role_edges→roles_mapping,
    performance_schema.processlist, mysql.user column aliases) and output normalisation
    (sorted keys, etags, lengths, integral floats, gtid lines); MariaDB result files for
    13 tests; failure messages made printable (binary responses crashed xdist workers).
  - `docs/mariadb-differences.md`: what behaves differently on MariaDB, for users.
- MariaDB reports `RETURNS JSON` routine results and JSON parameters as LONGTEXT
  everywhere: JSON function results stay strings (documented).
- MySQL mode of the suite after the harness changes: 116 passed, 5 skipped, 1 xpassed.

### 2026-10-12: session 6 (Windows against MariaDB 11.8.9 LTS; plan changes; checkpoint)
- Windows VM: MariaDB 11.8.9 ARM64 "sandbox" server package and mariadb-shell 26.10.1 ARM64
  (`<win-home>\Downloads\...`). The server package has no `mariadb.exe` and needs the
  ARM64 OpenSSL DLLs from the shell's `bin`. Smoke test and suite got a MariaDB package mode
  (`MARIADB_PACKAGE_DIR`, SQL through `mariadb-shell --sql`, Windows `mariadb-install-db.exe
  -d <dir> -R`). Smoke test incl. MRS scripts passes; MRS suite 97 passed, 0 failed, the
  same as macOS, after two fixes: MariaDB test servers are stopped with SQL `SHUTDOWN` (a
  killed server corrupts the Aria grant/role tables: 54 failures in a cascade), and the
  timing-dependent "Dropped users ... have active connections" note is ignored.
- MariaDB 13 accepts `->`/`->>`, 11.8 does not: the suite's arrow rewrite covers
  double-quoted paths now; the daemon's own SQL has no arrows left.
- Plan: Milestone 2 stays on schema 4.1.6 (main branches of the MariaDB shell and plugins);
  schema 5.0.0 is Milestone 3; REST async tasks are removed from the product (code removal
  in M2.4); GTID asof is an open point shared with the shell and plugins; packaging and CI
  are Milestone 4.
- `/checkpoint` and `/read-checkpoint` brought over from the shell repo;
  `.claude/PROJECT_CONTEXT.md` holds the state and next steps now.
- Ubuntu VM: MariaDB 11.8.9 and mariadb-shell 26.10.1 ARM64 packages in `<downloads>`
  (wrappers `<dev>/mrsd-smoke-mariadb.sh`, `<dev>/mrsd-pytest-mariadb.sh`). Smoke test incl.
  MRS scripts passes; MRS suite 98 passed, 0 failed, 13 skipped, 10 xfailed, 1 xpassed:
  `destination_socket` (skipped on macOS and Windows) runs with MySQL's `auth_socket`
  accounts mapped to MariaDB's built-in `unix_socket`. Phase M2.2 done.
- `json_view`, `json_view_access` pass on MariaDB: same data as MySQL in another member order;
  the normaliser now parses output with the tests' bare placeholders (`"etag":ETAG`,
  `TIMESTAMP`, `GTID` lines, eaten commas) and drops the empty `_metadata` MySQL leaves once
  its gtid is filtered. macOS: 99 passed, 0 failed, 14 skipped, 8 xfailed, 1 xpassed.
- `role_privileges` on MariaDB: a cycle in the role/user/group hierarchy is refused as on
  MySQL. MySQL aborts the recursive CTEs (cte_max_recursion_depth); MariaDB truncates them
  with warning 1931, which `QueryRaw::query()` now raises as an error (checked only when a
  query ends with warnings; `is_mariadb()` first, for the strict unit-test mocks).
- Harness: a MariaDB datadir bootstrap is retried once and reports its output (one of three
  workers' `mariadb-install-db` stopped half-way on Ubuntu once).
- Results: macOS MariaDB mode 100 passed, 0 failed, 7 xfailed; Ubuntu 101 passed, 0 failed,
  7 xfailed; MySQL mode 116/5/1; ctest 113/113 on both builds.

### 2026-10-13: session 7 (M2.3 closed, M2.4 started)
- Windows against 11.8.9 rerun at the latest commit: MRS suite 100 passed, 0 failed, 14
  skipped, 7 xfailed, 1 xpassed (same as macOS); ctest 113/113.
- Live-DB unit tests on Ubuntu and Windows: 102/104 like macOS (the 2 `special_types`
  failures are the JSON-columns open point). Windows needs the build's output dirs on PATH
  (`<win-home>\mrsd-live-mariadb.cmd`).
- Running them on Ubuntu (GCC 15) exposed an upstream bug: `ObjectRowOwnership` kept its
  row groups and user groups as references to the constructors' default temporaries;
  `build_where()` then read garbage and grew the WHERE clause until the OOM killer hit.
  Both members are values now. The `fetch_any_owner` path builds such an object in
  production too.
- M2.3 closed: every suite passes on the three platforms against MariaDB.
- M2.4: REST async tasks removed (`mysql_task_monitor`, `query_rest_task*`, the handlers'
  202/`{taskId}` paths, `mysqlTask.*` options, the async OpenAPI variant, the
  `mysqlTask.userVariables` field flag, `MySQLSession::execute_nb()` and the `*_nb`
  functions in both client variants); the smoke test no longer loads `mysql_tasks`.
- Open point recorded: JSON columns on MariaDB (metadata says `longtext`; JSON-string
  writes fail), to review after Milestone 3.
- Decision: MariaDB only. The MySQL build (libmysqlclient, `-DMYSQL_PACKAGE_DIR`) and MySQL
  server support are gone: `cmake/compat/mysql_package.cmake`, the `MRSD_CLIENT_MARIADB`
  ifdefs (TLS session cache, `SslMode`, query attributes, ...), `helper/server_flavor`
  and the MySQL branch at every `is_mariadb()` site (SQL generation, roles, read-only,
  offline mode, `--setup`), the `ER_*` maps (call sites use MariaDB's codes), the gate
  accepts MariaDB 10.11+ only (the component tests' mock greets as MariaDB), the MySQL
  modes of `tests/mrs`, `shared_server.cc` and the smoke test. `$asof` is refused at parse
  time on every path. GTID/`asof` is parked as Milestone 4 (shared with the shell and
  plugins); packaging and CI are Milestone 5. Restore point: tag `m2-pre-build-decision`
  + a bundle in `<dev>/rest-daemon-backups/`. The GitHub `origin` is still empty.
- The mock-based unit tests had only ever run the MySQL SQL text (the flavor defaulted to
  MySQL); their expectations are MariaDB's now.
- Verified after the removal on the three platforms, all unchanged from before it: ctest
  113/113, unit 389/389, live-DB 102/104; MRS suite macOS and Windows 100 passed, 0 failed,
  14 skipped, 7 xfailed, 1 xpassed, Ubuntu 101/0/13/7/1. (Windows ctest: one 30 s timeout
  in `routertest_component_http_server`, `GET__empty_static_folder_with_trailing_spaces_404`,
  passes when rerun; seen twice now under load, unrelated to MariaDB.)
- Follow-ups: the pass-through pool activates an account's single role
  (`passthrough_db_user` passes); `sqlQuery.timeout` through `SET STATEMENT
  max_statement_time` (the `MAX_EXECUTION_TIME` hint only exists from MariaDB 12.0, so the
  timeout did nothing on 11.8); a killed session reported as 2026 (TLS, 11.8) maps to 504
  (`timeout` passes); the VECTOR tests ported to fixed dimensions and re-enabled, which
  found INOUT VECTOR parameters failing (1292, now bound as BLOB), OUT ones rendered as
  base64 and malformed base64 giving 500 (now NULL, as MRS); upstream's `" INTEGER"` typo.
  Suite on Ubuntu: 110 passed, 0 failed, 6 skipped, 5 xfailed, 1 xpassed.
- `restd:` marker pass; Milestone 2 closed. The final smoke tests were skipped by decision.

### 2026-10-13: session 7, continued (Milestone 3 starts)
- Inventory for schema 5.0.0 in `docs/milestone3-inventory.md`; plan reviewed: UUID spike
  before the id work, the suite's SQL rewrites baked in before the switch, `rest_daemon_id`
  (UUID), user ids on the wire as UUID text, gate 5.0.x only; the 5.0.0 schema needs
  MariaDB 11.7 (`UUID_v7()`).
- M3.0: the v2/v3 schema support deleted (query variants, factories,
  `SupportedMrsMetadataVersion`, the `schema_version` fallback, `ApplyToV3` privileges,
  the version-specific tests and schema dumps); `WHEREa.id` fixed in the row-ownership
  SQL. Unit 389/389, ctest 113/113, live 102/104, suite 107 passed (one transient failure
  of `openapi_db_object_basic` under `-n 4`, passes alone).
- A MariaDB 11.8.9 macOS server package is available on the Mac:
  `MARIADB_PACKAGE_DIR=<downloads>/mariadb-11.8.9-macos26-arm-64bit-sandbox` (the
  5.0.0 floor; the live tests and the suite can run against it with that variable).
- M3.1: the suite's MySQL-only SQL rewritten in the files (29 statements + 18 commands in
  36 files, statement-aware), `mariadb_sql.py` and the output normaliser gone, all results
  recorded on MariaDB (36 of 118 differ from upstream's: float rendering, etags, gtid
  placeholders), the 22 `.mariadb.result` overlays gone.
- M3.2: the metadata schema name is configured (`metadata_schema` option, `--metadata-schema`
  in `--setup`; `<prefix>mysql_rest_service_metadata<postfix>`, validated) and the role
  names derive from it (`mrs/database/metadata_schema.{h,cc}`: `metadata_schema()`,
  `metadata_role()`, `metadata_sql()`/`metadata_query()`); the 54 statement literals go
  through `metadata_sql()`. Default unchanged (4.1.6). End-to-end with a prefixed name
  comes with the 5.0.0 script (M3.4), which supports it.
- M3.3: UUID spike on 11.8.9 (Ubuntu, macOS package) and 13.2 (findings in PLAN.md,
  phase M3.3; `X'…'` literals keep working against `UUID` columns, so binding is
  unchanged). Ids are now read by type: `UniversalId::from_cstr()` takes 16 raw bytes,
  dashed text or 32 hex digits, `helper::MySQLRow::convert(UniversalId*)` picks by the
  field's charset (63 = raw; no metadata = raw, which keeps the mocks), the 32 converter
  sites are plain `unserialize(&id)`; `QueryUuid`, `QueryUserGroups` and the object
  loader's `query_one` row go by the data size. 2 unit tests (`UniversalID.from_text`,
  `UniversalID.mysql_row_by_field_charset`). Still on 4.1.6, so the suite exercises the
  raw path only; the text path is covered by the unit tests until M3.4.
- Verification after M3.3: macOS (13.2) unit 395/395, ctest 113/113, live 102/104, suite
  108 passed / 0 failed / 4 skipped / 5 xfailed / 1 xpassed; Ubuntu (11.8.9) ctest
  113/113, live 102/104, suite 109 / 0 / 3 / 5 / 1. Windows not run for M3.2/M3.3.

### 2026-10-13: session 8 (M3.4: the switch to metadata 5.0.0)
- Branch `m3.4`, one commit per step:
  1. Daemon SQL on 5.0.0 (renamed tables/columns, audit dispatch, default schema and role
     base `mariadb_rest_service`); gate 5.0.x only (major and minor; one message naming the
     daemon version for the monitor, `--setup` and the metadata logger); MariaDB 11.7+.
     `--setup`'s `rest_daemon` statements now go through `metadata_sql()` (missed in M3.2).
  2. `rest_daemon_id` (UUID text, validated and normalised, `UniversalId::to_uuid_string()`):
     config, startup identity check, monitor, statistics, JWT `instance_id`; `--setup`
     reads back the generated UUID, accounts `mariadb_restd_<random>`; keyring
     `REST_DAEMON_ID`.
  3. The suite's schema asset `mariadb_rest_service-5.0.0.sql` (`make_test_schema.py`),
     `is_mrs_schema_v5.inc` (the v3_or_v4 guard would have skipped ten tests).
  4. The suite converted (`tools/analysis/convert_suite_5.py`, one-off) and re-recorded on
     13.2. Traps: the fixed daemon UUID must not start with `0` (mysqltest `if`); the host
     id's `HEX`/`UNHEX` round trip gives a 36-byte binary string a `UUID` column rejects;
     `test_table_note.inc` inserted integer ids. The passthroughDbUser message says
     "MariaDB Internal" (planned for M3.5).
  5. Unit/component/live tests: mocks and expected SQL, `test_mrs_config` with UUIDs, the
     master-key helpers with `REST_DAEMON_ID`; `prepare_user_metadata` builds `UUID`
     metadata, so `row_owner_root` checks `BINARY(16)` owners against `UUID` users.
  6. Smoke test on shell 26.10.2 (`CONFIGURE REST METADATA`, msm `deploySchema`, scripts
     via `mrs.load.content_set()`); README and mariadb-differences.md.
- macOS, 13.2: unit 395/395, ctest 113/113, live 102/104, suite 108 passed / 0 failed /
  4 skipped / 5 xfailed / 1 xpassed (as before the switch); smoke test incl. MRS script
  with the local shell build (main `b32550232`) and plugins `main` (`424a768f`).
- The shell and plugins checkouts may be used again (their 5.0.0 work is merged).
  Plugins-side leftovers found: `mrs_notes` keeps `BINARY(16)` owner columns, the
  `mrs_scripts` example grants on `mysql_rest_service_metadata` and looks users up with
  `UNHEX(?)` (open point in PLAN.md; the user will confirm on the plugins' side).
- Ubuntu (11.8.9): ctest 113/113, live 102/104, suite 109 / 0 / 3 / 5 / 1, smoke test incl.
  MRS script OK. Windows (11.8.9): ctest 113/113, live 102/104, suite 108 / 0 / 4 / 5 / 1,
  smoke test incl. MRS script OK. Both with the mariadb-shell 26.10.2 packages (their
  bundled 5.0.0 script is identical to the shell's `main`) and a 5.0 copy of `mrs_scripts`
  (`<dev>/mrs_scripts-5`, `<win-home>\mrsd-deps\mrs_scripts-5`); the smoke wrappers on
  both VMs point at them (the 26.10.1 versions kept as `*.26101`). `win_sync.sh` takes
  `BRANCH=`. `m3.4` fast-forwarded to `main`.

### 2026-10-13: session 8, continued (M3.5: wire formats, status variables, texts)
- Surveyed the shell's and plugins' `main` first (ids in JSON are UUID text there; the SDKs
  read only `status`/`user.name`/`user.email` from `/authentication/status` and compare
  `vendorId` with `0x3000…`; the schema's `rest_daemon_status_do_cleanup()` reads
  `statusVariables` `{name, column, nonResettable}` per daemon version, fallback names
  `mariadb…`). Decisions (user): UUID text for the user id, role ids and the script user
  id; `vendorId` stays `0x…`; routine ownership binds `X'…'` (tested: the 32-hex text fails
  with 1406 on `BINARY(16)` parameters, `X'…'` fills both types); product name later.
- Done on branch `m3.5`: the formats above; counters `mariadb…`; `statusVariables`
  published at start and with the self-insert (`Entity::is_resettable()`,
  `EntitiesManager::describe()`, `QueryStatistics::status_variables()`, one column table);
  texts. Tests: unit test for the list; `authentication_session` shows the status document
  (user UUID masked, Full Access role `31000000-…`), `mrs_schema_monitor` checks the
  published list and runs `rest_daemon_status_do_cleanup()`; `scripting_base_tests`'
  `helloUser` uses `WHERE id = ?` (its `UNHEX(?)` failure had been hidden by the xfail).
- Verified: Mac 13.2 unit 396/396, ctest 113/113, live 102/104, suite 108/0/4/5/1, smoke incl.
  MRS script; Ubuntu 113/113, 102/104, 109/0/3/5/1, smoke; Windows 113/113, 102/104,
  108/0/4/5/1, smoke. `m3.5` fast-forwarded to `main`.
- MRS Notes example: `mrs_notes.sql` fails on MariaDB at the view `notes_all` (MySQL's
  six-argument `REGEXP_REPLACE`, ICU's nested set); the MariaDB form deploys on 13.2 and
  was applied, uncommitted, to the user's plugins clone at their request. The example's
  4.0 REST schema dump can't be loaded in 5.0 (the shell's docs say so): its objects have
  to be created with REST SQL. Review-later list in PLAN.md.

### 2026-10-14: session 8, continued (publication, M3.6)
- History rewritten for publication and `main` pushed to GitHub: status-only commits folded
  into the change they record, chains squashed; `CLAUDE.md` and the Windows VM helpers
  removed from the history (local only), machine paths replaced by placeholders (see the
  top of this file).
- Live tests: the shared server's once-initialized data directory is removed at the end of
  a run (a global test environment calls `SharedServer::destroy_statics()`).
- M3.6: Galera-safe audit-log polling (overlap window by `changed_at`, ids already returned
  skipped, `wsrep_sync_wait` on Galera nodes); unit tests and the suite test
  `audit_log_late_commit`. Milestone 3 complete.

### 2026-10-14: session 9 (configure without options: dependencies from vcpkg)

- Configure failed on a Mac without Homebrew's `mariadb-connector-c`. Aligned with MariaDB
  Shell's `-DWITH_VCPKG_TRIPLET`: `vcpkg.json` (`libmariadb[openssl]`, `openssl` 3.6.3, the
  shell's `builtin-baseline`) and `cmake/bootstrap_vcpkg.cmake`, which takes vcpkg from
  `VCPKG_ROOT` or `../vcpkg` (cloned at the baseline if missing) and sets the toolchain.
  Without `MARIADB_CONNECTOR_DIR`, the host's dynamic triplet is chosen (restd links the
  shared `libmariadb`), so `cmake -S . -B build` needs no options; with it, nothing changes.
- The default build type is now set before `PROJECT()`: with none set there, the vcpkg
  toolchain links its `debug/lib` OpenSSL, next to the release `libmariadb`.
- Verified on macOS: configure without options, build, `mariadb-restd --version`; explicit
  `MARIADB_CONNECTOR_DIR` configures without vcpkg; `WITH_VCPKG_TRIPLET=OFF` without a
  connector stops with a message. Linux and Windows not yet run.

### 2026-10-14: session 9, continued (the JIT executor library, opt-in at configure time)

- Built `ext/polyglot` by hand on the Mac (GraalVM CE 23.0.1 macos-aarch64, Maven 3.9.9,
  a sparse clone of `oracle/graal` at `jdk-23.0.1` with only
  `substratevm/src/org.graalvm.polyglot.nativeapi`): `mvn package` 1:15 min, patch applied.
  Maven tried the poms' Oracle-internal repository (`artifactory.oci.oraclecorp.com`) first
  and fell back to Maven Central; the `<repositories>`/`<pluginRepositories>` entries are
  removed from the three poms, and a build with an empty local Maven repository resolves
  everything (450 artifacts) from Maven Central.
- `cmake/bootstrap_jit_executor.cmake`, `-DWITH_JIT_EXECUTOR=ON` (off by default): downloads
  GraalVM (SHA-256 per platform pinned) and Maven (SHA-512) and clones the Graal sources into
  `RESTD_DEPS_DIR` (`../restd-deps`), checks the clone's commit, builds from scratch (removing
  the copied sources, so the patch can't be skipped), checks `patches-applied.txt` and writes
  a stamp of the inputs; sets `MRS_JIT_EXECUTOR_LIB` as a normal variable.
- Verified on macOS: from an empty deps dir, configure 3:07 min; reconfigure 1.3 s (stamp);
  build; smoke test with MRS script against Homebrew MariaDB 12.3.2. With the hand-built
  library also ctest 96/96 (unit tests) and the same smoke test. Linux and Windows not yet
  run.

### 2026-10-14: session 9, continued (the macOS package with vcpkg's Connector/C)

- The tarball of a vcpkg build failed to start: `libmariadb.3.dylib` needs
  `@rpath/libz.1.3.2.dylib` (vcpkg's zlib), which wasn't bundled. Fixed in three places:
  - `CMakeLists.txt`: with Connector/C from vcpkg (`MARIADB_CONNECTOR_FROM_VCPKG`), zlib and
    OpenSSL are bundled in every layout.
  - `cmake/bundle_runtime_libraries.cmake`: the dependency scan is repeated over the libraries
    found in the previous pass; a library looked up by name (macOS `@rpath`) wasn't scanned
    for its own dependencies. Executables are recognised by the file name, not the path: the
    CPack staging prefix (`…/mariadb-restd-26.10.0-macos-arm64`) has dots, so no executable
    had been rewritten, and their ICU references still pointed at `/opt/homebrew` (the
    earlier macOS tarballs only worked on machines with Homebrew's ICU).
  - `cmake/compat/mariadb_connector.cmake`: vcpkg's release OpenSSL (`lib/`) also in a Debug
    build, where the toolchain picked `debug/lib` next to the release `libmariadb`.
- Verified: Debug build with `WITH_JIT_EXECUTOR`, `--target package`; no absolute references
  in the unpacked tarball; smoke test with `MRSD_INSTALL` incl. MRS script.
- Connector/C's client auth plugins are now in the packages: installed into
  `mariadb-client-plugins/` next to the bundled `libmariadb` (every layout), with the
  bundled OpenSSL (`@loader_path/..`, `$ORIGIN/..`). restd looks there first (the directory
  of the loaded `libmariadb`, `dladdr`/`GetModuleHandleEx`) and falls back to the build's
  `MRSD_CLIENT_PLUGIN_DIR` (the build tree). Before, the packages used the build machine's
  plugin directory, so an account with `ed25519`/`caching_sha2_password` couldn't log in
  from a package elsewhere. Verified: `--setup` as an `ed25519` account from the unpacked
  Release tarball, with the build's plugin directory hidden, loads the package's
  `client_ed25519.so`; from the build tree, the vcpkg one; ctest 96/96; smoke test with
  `MRSD_INSTALL`.

### 2026-10-15: session 10 (release packages on GitHub-hosted runners, verification, publishing)

- Build fixes for the hosted runners (`27aebcc`): ICU from vcpkg (`vcpkg.json` feature
  `icu`; Rocky 9 has ICU 67, restd needs 69); `cmake/bootstrap_vcpkg.cmake` takes
  `VCPKG_ROOT` only when it is a vcpkg git checkout and never replaces a directory that
  isn't one (a Visual Studio developer environment points it at VS's bundled vcpkg under
  "Program Files"); plugin PDBs installed `OPTIONAL`; the bundler sets
  `CMAKE_POLICY(VERSION 3.24)` (CMake 3.x on `windows-2022`); the `-W` prefix regex; vcpkg's
  `z.dll` bundled; RUNPATH `$ORIGIN` for `libjitexecutor.so`.
- `rest-daemon-release.yml` (`866ae32`): STANDALONE packages for macOS, Windows and Linux
  (Rocky 9 container), x64 and arm64, on a push to `release/candidate`; the JIT executor
  library is cached per platform. GraalVM CE has no Windows ARM64 build (checked up to
  `graal-25.4.4.1.1` and the 25.5 dev builds), so the `windows-arm64` leg builds the x64
  package on an ARM64 runner and only the x64 leg's copy is published.
  `verify-packages.yml` checks each package on a pristine runner
  (`tools/release/verify_package.sh`) and leaves `verified-build-<run id>`.
- `publish-release.yml` (`fbb5913`): creates the GitHub release from a verified run.
  Release run `38669748749` and its verification `38671210624` passed on all six legs;
  published `v26.10.0` as a pre-release (5 packages + `SHA256SUMS`). Its notes said MariaDB
  Server 10.11 or later; corrected to 11.7 in the workflow (`2b4c73c`), the release itself
  is fixed by running Publish Release for the same run again.
- The self-hosted CI workflow (all suites) is drafted but parked until the CI
  infrastructure (cloud access and runners for this repository) is in place.
- `/checkpoint` and `/read-checkpoint` follow MariaDB Shell's: the context keeps only what
  stays true (no git state, session history or machine details); `/read-checkpoint` reads
  open PRs and dangling branches live.

### 2026-10-15: session 10, continued (rebranding round, PLAN.md "Rebranding round")

- Decisions (user): product name **MariaDB REST Daemon** (as the shell, the schema
  comments and the landing page); help banner as the shell's welcome banner; the
  configuration section and its `mysql_*` keys renamed; package vendor/contact as the
  shell's; no "Router" term in anything user-visible, internals (namespaces, directories,
  include paths, CMake target names) untouched; changes touching the shell or the plugins
  made in sync with those repositories.
- R1 (`43e89ce`): product name, banner (`compat/include/mrsd/copyright_notice.h`),
  `--help` wording, the client session's and other messages, certificate CNs, the HTTP
  client's User-Agent, `LICENSE` (was `LICENSE.router`), upstream READMEs dropped.
- R2 (`8d9a490`): `[mariadb_rest_service]` with `metadata_user`, `data_user`,
  `read_write_destinations`, `read_only_destinations`, `ssl_*`, `tls_version`;
  `MARIADB_RESTD_PID`; `restd-key.pem`/`restd-cert.pem`; `[rest_daemon]` /
  `/daemon/status`. The old section, keys and variable are read with deprecation
  warnings (`MySQLRouter::rename_deprecated_sections`, `PluginConfig`); `--setup --force`
  reads an old deployment. Plugins (`restd.py`, its unit test, `rest.md`) read both
  names and set both variables (uncommitted in that clone).
- R3: shared libraries `librestd_*` (`librestd`, `_harness`, `_harness_stdx`,
  `_harness_tls`, `_http*`, `_io_component`, `_client`, `_utils`), plugin `restd_openssl`,
  the suite's client `mariadb-restd-mrs-client` (no longer installed: it was in the
  package's component). Verified with ctest, the suite, an old-style configuration
  (four deprecation warnings), the package and the smoke test on the unpacked package.
- Kept on purpose: "MRS scripts", the `mrs_*` log domains, the OpenAPI scheme
  `mrs_login`, the `rest_daemon.attributes` keys (the shell's own terms).

### 2026-10-15: session 10, continued (verification fix, LICENSE)

- The first verification of the rebranded packages failed on every platform on one check:
  `tools/release/verify_package.sh` still required a plugin `mysql_rest_service`
  (`29f96a9`); the other 29 checks passed. The verification job checks out the release
  run's commit, so a fix needs a new push to `release/candidate`.
- `LICENSE` reviewed against what the product contains and ships, and rewritten in
  MariaDB Shell's form (`c58e3a9`): MySQL Router's manual listed Duktape, Google Test
  (test-only here), Protocol Buffers (gone with the X protocol), Kerberos5, libevent and
  LZ4 (not linked), and nothing of what the packages bundle. Sections now: MariaDB
  Connector/C (LGPL 2.1), GraalVM Community Edition for the JIT executor library (GPLv2
  with the Classpath Exception; SDK, Polyglot API and GraalJS under the UPL 1.0), ICU,
  libcno and picohttpparser (MIT), OpenSSL 3.6, RapidJSON, zlib; the standard licenses
  they reference; MariaDB's "Availability of Source Code". Judgment calls to confirm
  with licensing: the GraalVM section's wording, "MariaDB plc gratefully acknowledges"
  in the zlib section, no section for the MSVC runtime (as the shell's manual).
- The plugins' matching change (`restd.py` reads both name sets, sets both pid-file
  variables) is mariadb-shell-plugins commit `c74cbdfc`.

### 2026-10-16: session 11 (a REST role of a service applies to that service only)

- Decision (user, from the review of the shell's PR #85, `CLONE REST SERVICE` copying the
  roles): a clone must have no relation with its source, so the root cause is fixed here
  rather than worked around in the shell. `do_privilege_check()` matched every privilege
  of every role of the user by path alone, so a service role with a privilege on `*` or on
  another service's path reached that service, and a cloned role widened access outside
  the clone.
- `AuthPrivilege::service_id` (the role's `specific_to_service_id`, read by
  `QueryEntriesAuthPrivilegesImpl` with a join on `mrs_role`, part of the `GROUP BY`);
  `do_privilege_check()` skips a privilege whose role belongs to another service than the
  request's. No schema change. Suite test `role_service_scope` (service role on `*`, on
  another service's path, a derived role, a global role); `docs/mariadb-differences.md`
  "REST service behaviour"; the shell's `rest-daemon-5.0.md` §2a records the dependency.

### 2026-10-27: session 12 (restd runs from the build tree)

- A build-tree `mariadb-restd` exited for lack of plugins: the default plugin folder is
  the package's `{origin}/../lib/mariadb-restd` (Windows `{origin}/../lib`). Switching the
  build tree to the package layout was considered and declined: about 15 files hard-code
  upstream's `*_output_directory` names (CMake, the C++ test helpers, the MRS suite and
  its recorded results, the smoke test), the test executables would land next to the
  daemon, and multi-config generators would still miss `../lib`. The release workflows
  would not have been affected (they only run `cmake --build` and `cpack`).
- `get_default_paths()` (`default_paths.cc`) falls back to the build's
  `plugin_output_directory` when the package's plugin folder does not exist and the
  binary sits in `runtime_output_directory` (or a configuration folder below it); the
  lookup is the harness's `get_plugin_dir()`. `--setup` writes no `plugin_folder`, so its
  configurations work from the build tree too. Verified on macOS: `--help` shows the build
  tree's folder, a daemon without `plugin_folder` serves `rest_api`, ctest passes.

### 2026-10-30: session 13 (legal review of the LICENSE)

- Legal's review of `LICENSE` against the upstream `LICENSE.router`; to be public the
  repository needs points A (LICENSE) and C (confirmations), the first binary release
  points B (GraalVM notices, source availability, zlib years).
- `LICENSE`: title "MariaDB REST Daemon 26"; one wording of the origin ("a fork of MySQL
  Router, including its MySQL REST Service, by Oracle"); the linking permission is
  granted by the authors of MySQL and, for its modifications and additions, MariaDB plc;
  Duktape (with its 4th-party code) and Google Test listed again as test-only sources not
  in the binaries; the dtoa notice (Connector/C and `extra/mysql-internals/src/dtoa.cc`);
  zlib 1995-2026 (1.3.2 from vcpkg). Protocol Buffers, abseil-cpp and Kerberos5 are not
  in the tree; RapidJSON is headers only (no `bin/jsonchecker`).
- GraalVM entry, from what the released `libjitexecutor` contains (class names in the
  image) and the 24.1.1 Maven closure of `ext/polyglot`: Substrate VM, the Graal compiler
  and the inspector/DAP/profiler tools are GPLv2 with the Classpath Exception, Truffle,
  the SDK, GraalJS and TRegex UPL; OpenJDK's notices for `java.base`, `jdk.localedata`
  and `jdk.dynalink` (no `java.xml` or desktop classes in the image), GraalJS's
  third-party file, ICU4J, the Unicode data files, Java-WebSocket and org.json (public
  domain since 20231013). The Linux image links the system `libz`.
- Written offer for source code (GPLv2 3(b)) in place of the pointer to the GitHub
  organisations; requests go by post to MariaDB's Redwood City address (no email).
- The linking permission in the source headers changed like the LICENSE's (not in the
  unused `ORACLE_*` text macros of `welcome_copyright_notice.h`). The Windows password
  vault moved to `C:\ProgramData\MariaDB\MariaDB REST Daemon\mariadb_restd_user_data.dat`
  (an existing vault is not migrated); the event log source already was the product
  name. README: trademark notice, link to `CONTRIBUTING.md`.

### 2026-12-02: session 14 (signed-in users, startup window, flaky suite, one-step MRS login)

- REST role and privilege changes now reach signed-in users (#20): the auth-user monitor
  watches the role, group and privilege tables, and a flagged session reloads its user on
  the next request. Suite test `authentication_invalidate_user_role`.
- After a start, the change monitors skip the audit-log window entries that the initial
  full load already saw (#22, `AuditLogPosition`); re-applying them reset the caches and
  made `static_file_cache` flaky.
- Flaky suite under `-n 8` (#21, #24): a restd that didn't start is stopped; the plugin's
  `stop()`/`run()` race that hung restd on a SIGTERM during startup (reproduced: 6 of 100
  SIGTERMs in the first 0.25 s hung, none after the fix); `last_check_in` no longer bumped
  by the startup `attributes` update (`register_name`); check-in and statistics in one
  transaction (`response_cache`, `static_file_cache`); the harness removes the pid file
  after a SIGKILL, samples a hung restd's stacks and keeps a crashed mysqld's error log.
  MariaDB 13.1.1 segfaulted in the `rest_object` trigger; the suite runs clean on 13.2.1.
- MRS auth apps accept the password in one step (#23): JSON POST or Basic, checked
  against SCRAM's stored key; SDK `mechanism` option in mariadb-shell-plugins; the
  `mariadb-rest-service-authorization` skill in ai-plugins describes it. First release
  with it: 26.12.0 (`VERSION`).

### 2026-12-16: session 15 (sanitizers, fuzzing, hardening)

- Plan for resilience testing, modelled on the language server's: `docs/fuzzing-plan.md`.
  Sanitizer builds (`WITH_ASAN`, `WITH_UBSAN`, `WITH_TSAN`), libFuzzer targets in `fuzz/`
  (`WITH_FUZZERS`), the suite failing on sanitizer reports, `sanitizers.yml` (#31).
- Found by the fuzzers and fixed with regression tests (#31): rejected requests no longer
  parse an invalid URI; an unknown method gets 501 without an out-of-range index; libcno
  callbacks catch exceptions; JWTs whose header or payload is not an object are refused,
  and `verify()` accepts only signed HS256 tokens; `owned_buffer` writes after the data
  still to send. A Connector/C leak is suppressed.
- Connections keep backslash escapes on when the server's global `sql_mode` has
  `NO_BACKSLASH_ESCAPES` (#32), confirmed live on a shell sandbox first; suite test
  `sql_mode_no_backslash_escapes`.
- Fuzz targets 5 and 6 (#33): `json_mapper_fuzz`, `helpers_fuzz`. `get_type_inside_text()`
  no longer reads past a value that is only a sign, and quotes a value with no digit
  before its exponent.
- ThreadSanitizer pass (#33): ctest and the suite against a TSan build. Fixed: the
  session state is atomic and a verified session's user is replaced under its lock; the
  metadata logger's flush thread starts and stops under one lock (no double join, a start
  waits for a stop). A libFuzzer symbolizer leak on macOS is suppressed.
- MRS-app sign-in with the cookie of a signed-in session: the account is looked up into
  a local value and put on the session only after the password or proof checks out
  (`Session::set_user()`), confirmed live first; suite test
  `authentication_mrs_signin_keeps_user`.

### 2026-12-17: session 16 (attack tests, client errors as 4xx)

- Phase 3 of the resilience plan, first part: `tests/attack/` (MariaDB Shell sandbox, pytest inside the shell as in the plugins), protocol abuse over raw sockets, Hypothesis per kind of endpoint, Schemathesis from the OpenAPI document; `sanitizers.yml` runs them. No crash and no sanitizer report.
- They found client input answered 500; the user decided on 400 with a fixed text: MariaDB data, NULL/missing and duplicate/foreign-key errors (`err_to_http_error()`), DELETE without a usable filter; a PUT of a missing row on an object without `@INSERT` is 404. Suite tests `json_view`, `function_item`, `response_cache` and two unit tests changed with them.
- Noted, not changed: no read/idle timeout (slow clients), `Transfer-Encoding` lists read as chunked, control characters in a header field close the connection, the shell's back-reference field without a column.
- The mariadb-shell-plugins runners left their temporary folders behind; fixed there (mariadb-shell-plugins #218).

### 2026-12-18: session 17 (attack tests of the sign-in and of resource exhaustion)

- The sanitizers workflow failed on main: `http_request_fuzz` saw a stale libcno error after the server refused a request (fixed in `guarded()`; a second libcno copy linked into the fuzzer had hidden it on macOS), and the Connector/C public-key leak escaped its suppression on Linux (the test now frees the key).
- `test_auth.py` against a second restd over HTTPS: SCRAM out of order and mixed between sessions and apps, forged JWTs, garbage cookies, parallel sign-ins, floods against the rate limits. Fixed: a session's sign-in requests run one at a time (a race on the exchange state), a JWT with a malformed id is refused instead of answered 500, and a session removed during a sign-in releases its sign-in lock first.
- `test_exhaustion.py` (a million-row view on its own service): deep JSON crashed restd (stack overflow), so client JSON nests at most 100 levels (400); a response over `max_response_body_size` is answered 400, as the user decided, and a table GET stops collecting rows at it. The attack daemons run with a 32 MB ASan quarantine.
- Noted, not changed: unlimited sessions from unfinished sign-ins, 404s while a global config change rebuilds the endpoints, whole result sets held in memory, slow procedure calls holding up other requests, the size check's 400 after a write has run, sign-ins of one session queuing on its lock.

### 2026-12-18: session 18 (attack tests of injection and traversal, and of changes under load; phase 3 done)

- `test_injection.py`: no injected SQL ran and no header was injected. Fixed: `$match` resolves its field names (a filter could name a column the object does not expose; no FULLTEXT index is 400), a numeric key that is no number is 404 and `offset`/`limit` are digits only (`1 OR 1=1` acted on row 1), a JSON number or boolean for a text column is quoted (a text key `0` was answered 500), a NUL no longer cuts a string off (in the SQL and in procedure results), and the static folder answers 404 to ENOTDIR, a name too long and a NUL in the path (`/..%00` was the folder's parent).
- `test_changes.py` (own sandbox and daemon for MariaDB killed and SIGTERM): restd stopped on UndefinedBehaviorSanitizer at the first `DROP REST SERVICE` (the entry of a deleted row read uninitialized; now initialized); a request whose endpoint was removed meanwhile is 404 (was 504/503). restd answers again right after MariaDB is back and exits on SIGTERM with 0.
- Noted, not changed: 500s while the shell has revoked the grants of a dropped or replaced object and restd still serves it (the user decided to keep the 500); 500, not 503, while MariaDB is down; a filter compares text with a numeric column as SQL does; `onCompletionRedirect` is open unless the service sets a validation pattern.
- Review of the work: a procedure value over the 1 MB bind buffer came truncated with its whole length, which the templates now read past (fetched again whole; `test_large_procedure_value`); the schema metadata catalog ignored `offset` and wrapped `offset + limit` (`test_metadata_catalog_paging`); the static folder's read loop read past its buffer for a growing file and looped for a shrinking one. `get_type_inside_text()` recognizes decimals and unsigned exponents, which replaced a second number check.


### 2026-12-18: session 19 (long runs, ThreadSanitizer pass; phase 4 done)

- Long runs by hand: `MRSD_FUZZ_JOBS` runs each fuzz target with libFuzzer's `-fork`; `sanitizers.yml` takes `fuzz_jobs`, `attack_examples` and `thread_sanitizer` (a second leg built with ThreadSanitizer). The user decided against a nightly schedule. A fork run exits 0 whatever it found, so CTest fails it on libFuzzer's "exiting" line. All nine targets ran 30 minutes clean, after the `auth_backend` harness stopped hashing htpasswd entries that ask for over 100000 rounds.
- ThreadSanitizer, attack tests and suite against a TSan build: data races between the schema monitor's `configure()`/`set()` and request threads, fixed in the cache limit, the slow query timeout, the JWT and passthrough settings, the GTID refresh settings, the destinations' round-robin counter, each endpoint's entry (`Monitor<T>`) and `Table::needs_etag()` (`test_global_options_under_load`). The attack tests' memory bound is four times larger on a TSan build.
- The slow query monitor killed a query with an earlier deadline than the one it waited for only after that one (`test_shorter_timeout_while_a_longer_one_runs`); a killed query that failed with another code than 2013/2026 was 500 (now 504); a `KILL` sent as a query ended reached its connection back in the pool and failed the next request on it (the thread now waits for it, and a query whose `KILL` went through is 504; `test_queries_ending_at_their_timeout`); a query that started as the monitor went idle was never killed (a flag under the wait's lock wakes it).
- Long attack run (3000 requests per test): a JSON number went into the SQL as `%f` (1e300 as 301 digits, refused; 1.5e-7 as 0): `sqlstring` writes the shortest exact text, and JSON numbers go in as doubles (not through `GetFloat()`); error 167 (no AUTO_INCREMENT value left) is 400. On macOS the tests' connections wait for a free local port.
- Noted, not changed: a query timeout cannot `KILL` a `SQL SECURITY DEFINER` routine's call without `CONNECTION ADMIN` (handled separately, with the account's grants); the attack tests' timeout cases use `SQL SECURITY INVOKER` procedures.

### 2026-12-18: session 20 (phase 2 finished)

- `json_mapper_fuzz` already reached `check`: insert and update run it on the body first. The first byte now also picks upsert (no current row) and an owned object (an owner column and an unnested to-one), the parts of `check` the target did not reach; seven seeds and the new names in the dictionary. `RowMergePatch` is an empty stub that is not built, so there is nothing to fuzz.
- The Connector/C leak is already fixed upstream: CONC-889 frees `server_public_key` in 3.3 (2026-12-07), not yet merged into 3.4, so nothing to report; the workaround in `test_mysql_session.cc` says when to drop it.

### 2026-12-30: session 21 (SBOM in every release package)

- `WITH_SBOM` (`cmake/sbom.cmake`, on in `tools/release/build_package.sh`) runs `tools/release/sbom.py generate` as the last install rule: `docs/sbom.cdx.json`, CycloneDX 1.6, in every package CPack makes. Components: the vcpkg ports (libmariadb with its client plugins, OpenSSL, ICU, zlib), `graalvm-community` (libjitexecutor, CPE `graalvm_for_jdk`) with the Polyglot Native API commit and the polyglot Maven artifacts nested, libcno (with picohttpparser), rapidjson, the MSVC runtime; the MySQL Router fork base as the daemon's pedigree, no CPE. duktape and googletest are left out: only the unit tests build them.
- `verify_package.sh` runs `sbom.py check` (every native file belongs to a component); `publish-release.yml` publishes each package's SBOM as `<package>.cdx.json`, in `SHA256SUMS` (the installers pick their package by its ending, so the extra lines are harmless), and refuses a package without one.
- Tested on the Mac: a Release build with `WITH_SBOM` and `cpack` (no JIT library) checks clean; a planted library and a wrong `--expect-version` fail the check; an SBOM generated for the published 26.12.2 macOS package (with the JIT library) checks clean and Grype matches its CPEs and purls.

### 2026-12-30: session 21 (Milestone 6: Galera failover of the daemon's own connections)

- Base: the fork point is MySQL 26.7.0 (`06a5c1c99c3`). Upstream's routing plugin was not ported: it is built around InnoDB Cluster metadata and a listener. Decided by the user: the name is "failover", nothing listens to the outside, one writer.
- Each phase on a branch of its own, stacked, local: `wip/galera-failover-plan`, `wip/m6.0-galera-spike` … `wip/m6.5-failover-discovery`. After each phase a simplify pass and a code review, committed separately.
- M6.0: a three-node MariaDB 11.8 cluster in Docker (`tests/galera/`: `cluster.sh`, `probe.sh`), and what a client sees when a node is killed, frozen, desynced or cut off.
- M6.1: `GaleraMonitor` (a poll thread per node) feeds the pure `GaleraSelector`, which chooses one writer (the first usable node in the configured order, failback after a delay) and the readers; `DestinationGalera` hands them out. Options `failover_mode`, `failover_check_interval`, `failover_check_timeout`, `failover_failback_delay`.
- M6.2: the pools follow the selector: a connection is reused only on a node that is still chosen, a failed request names its node for an immediate poll, a statement is sent again only when it cannot have run. Answers: 503 for a node failure or no node, 409 for a certification conflict (1213). On the test cluster under load no acknowledged write was lost (writer killed, frozen, quorum lost, set read-only); the writes in flight fail.
- M6.3: `failover_sync_reads` (default on): `wsrep_sync_wait=1` on every connection, so that a read sees the writes the cluster committed before it. Read-your-write misses went from 138 of 8000 to 0; the median read from 2.3 to 3.2 ms.
- M6.4: `GET /api/20190715/daemon/failover` (needs `[rest_daemon]` with `require_realm`), `--setup --failover-nodes`, README, sample configuration.
- M6.5: `failover_discover_nodes` (default off): the members the usable nodes list are used too, after the configured ones.
- Behaviour that changed outside failover mode: the pass-through pool keeps its size and reconnects a lost connection; a deadlock is 409 and a lost connection 503 (were 500); `sync_wait_on_galera` only takes "unknown variable" for "not Galera".
- Fixed on the way: the component tests' mock answered the `sql_mode` statement wrongly (`common_statements.js`).
- M6.6, follow-ups on `wip/m6.6-failover-followups`: a request waits for a node that wasn't polled yet; a node configured under two addresses is used once; `/daemon/failover` in the OpenAPI document; one reusability check for both pools, one default port, one state in the monitor, the metadata monitor's sync wait left to the pool.
- Review findings not taken: one retry rule (2006 only) outside failover mode too, which changes what works today (to decide); one parser for `--failover-nodes` and the plugin's lists (different rules).
- Not tested: Linux and Windows builds; the pass-through pool's reconnect; a read's 1205 against a lagging node; a real (non-Docker) cluster. The shell's dba plugin is getting a Galera deployment on Proxmox to test against; it was not ready.

### 2026-12-30: session 22 (Milestones 4 and 7: read-your-writes by GTID, failover for a primary with replicas)

- Asked for by the user after Milestone 6: what MySQL Router's REST plugin had for a primary with read replicas. Planned as two parts that need each other (PLAN.md "Milestones 4 and 7"). Branches, stacked on `wip/m6.6-failover-followups`, local: `wip/replica-failover-plan`, `wip/m7.0-replication-spike`, `wip/m4.1-mariadb-gtids`, `wip/m7.1-replication-monitor`, `wip/m7.2-replica-lag`. After each phase a simplify pass and a code review, committed separately.
- M7.0: a primary with two replicas in Docker (`tests/replication/`: `cluster.sh` with promote, replicate, partition, rejoin; `restd.sh`; `asof.py`), and what MariaDB's GTID statements answer there. `MASTER_GTID_WAIT` only times out on a primary; an account without privileges sees `read_only`, the positions and `Slave_running`/`Slaves_running`/`Slaves_connected`, not `SHOW REPLICA STATUS`.
- M4.1: `_metadata.gtid` from `@@last_gtid` (tracked per connection for writes; a function's with a statement of its own, as the client library reads the tracker only from an answer without rows), `{"$asof": gtid}` compares with `@@gtid_current_pos` and waits with `MASTER_GTID_WAIT` on a server that replicates, then moves to the writer. `Gtid`/`GtidSet` are MariaDB's (`domain-server-sequence`, one per domain). Upstream's embedded wait is gone; `sqlQuery.embedWait` and `gtid.cache.refreshWhenIncreasesBy` are accepted without effect.
- M4.1 review: a `passthroughDbUser` read with `$asof` could move to a connection of the daemon's account (now it never leaves the user's and is a 400 when the GTID isn't there); pass-through writes carried no GTID; a cached position could be filed under another server's address; the wait is capped under the read timeout.
- M7.1: `failover_mode=replication`. `GaleraMonitor`/`DestinationGalera` became `FailoverMonitor`/`DestinationFailover` with a `FailoverSelector` per mode; `ReplicationSelector` chooses the primary (not read-only, replicates from nobody; it keeps the writes while it is that; a second one is an error and not used) and the readers. The monitor hands polled positions to the `$asof` cache.
- M7.2: `failover_max_replica_lag`, requests wait through a planned promotion, `position` and `lagSeconds` in the status endpoint, `--setup --failover-nodes` finds the mode, README.
- Behaviour that changed outside these modes: a write refused by `read_only` (1290) is 503 (was 500); `$asof` is served (was 400).
- Live results are with each phase in PLAN.md. In short: reads with `$asof` missed none where plain reads from replicas 1 s late missed all; a promotion under load lost no write and failed two; a killed primary cost the writes until the promotion, no acknowledged write.
- Seen, not fixed (suggested as a task of its own): after a failed metadata refresh the monitor removes and adds every URL handler, a request in that millisecond is a 404.
- Not tested: Linux and Windows builds; named replication connections; several replication domains; a real (non-Docker) deployment; the SDKs' and the shell's `readOwnWrites` against MariaDB (their repositories).
- M7.3 (`wip/m7.3-failover-followups`), asked for by the user: the open points of M7.1/M7.2. Endpoints register new URL handlers before dropping the old ones (no 404 while metadata is applied; upstream had the window); a write refused by a read-only server during a promotion runs once more on the new primary; a promotion logs as a wait; `--setup --failover-mode`; a replica over a named connection takes reads when its measured lag shows it keeps up; a server without binary log or `gtid_strict_mode` is named in the log.
- M7.4 (`wip/m7.4-galera-writer-switch`): first runs on a real Galera Cluster (three hosts, deployed by the shell's dba tools, one writable node, the others `read_only=ON`). Setup, load, a killed writer and a node coming back behaved as on Docker. Found and fixed: Galera mode did not wait while the writes are moved (old writer read-only, then the new one writable); it now does, as replication mode waits for a promotion. Results in PLAN.md. Open from there: at two of three daemon starts the first poll of every node failed ("Lost connection to server at handshake", 3 s after the start, about 100 ms away from the servers); two seconds later they answered. Cause unknown; the log says "no node can take writes" once for it.

### 2026-12-31: session 23 (HTTP/2 streams, request threads)

- Failover (Milestones 6, 4, 7) went to `main` as three squashed PRs (#47, #48, #49); the stack was rebased onto the SBOM commit first.
- Milestone 8 on `wip/http2-multiplexing` (PLAN.md "Milestone 8"): HTTP/2 by ALPN or the preface, request handlers on `RequestThreadPool` threads, responses written by the I/O thread, flow control for response bodies, a stream limit that also counts the requests a client left behind.
- New options in `[http_server]`: `http2`, `http2_max_concurrent_streams`, `request_threads`. The cache of database connections is sized by the request threads.
- The vendored libcno is changed (`core.c`): frames for ended streams are ignored instead of ending the connection. Found by the new test with a POST whose response is acknowledged after it is complete.
- Tests: `src/http/tests/test_server_http2.cc` (19, with libcno as the HTTP/2 client and an executor the test steps by hand); all of CTest passes with the request threads as the default.
- Live: `curl` over TLS (ALPN) and with prior knowledge; one connection, a 3 s function and five reads (6 ms). `curl -Z --http2-prior-knowledge` itself waits for the first response before it opens more streams, so that test needs TLS.
- Reviews (simplify, code review) changed: one helper for refused requests, responses copied outside the connection's lock, a request counts against the stream limit until it is answered (not until its handler returns), failed writes reset the stream, a limit for the request bodies of one HTTP/2 connection, the default of `request_threads` capped at 1024. A first version renamed `:authority` to `Host`, which would have broken services bound to a host name; it is `:authority` again, with a test for both versions. Tests now 23.
- Later the same day: GOAWAY at a stop and a limit for the responses kept for an HTTP/2 client; requests that can't take long (small static files, unknown paths) are answered by the I/O thread, which gives the static-file throughput back (52,000 requests a second).
- Sanitizers on the final code: unit tests under ASan/UBSan and TSan (99 of 99 each), attack tests on the ASan build (1250 passed), live runs with 120 parallel HTTP/2 requests against the Docker Galera cluster and with static files over TLS, each with a stop during a request: no reports. A first ASan live run reported a container overflow in `io_context`: the deployment of `tests/galera/restd.sh` named the plugins of the build that ran `setup`, so the ASan executable loaded uninstrumented plugins. `restd.sh setup` no longer writes a plugin folder (the daemon of a build tree finds its own); a deployment made before that needs `setup` again or the line removed.
- Fuzzers: a new target `http_streams_fuzz` (handlers held back and run later, in either order, a stop in between) and HTTP/2 seeds for it and for `http_request_fuzz` (`fuzz/make_http_seeds.py`), frame and HPACK entries in the dictionary. Their first minute found a signed shift in libcno's `read4()` (a frame length byte from 128 on, UBSan), fixed in the vendored copy. After that: 10 of 10 fuzz tests pass at 60 s, and ten minutes of each HTTP target (0.8 and 3.1 million inputs) found nothing more. The reviews moved the held executor into the driver, made HPACK's integer shift safe for Windows (`size_t`), and made the driver end with the connection's close while a waiting client keeps it open.
- Not tested: Linux and Windows builds; browsers; a client that keeps a stream open and never ends it (no timeout for a request body, as with HTTP/1.1).

### 2027-01-01: session 24 (the response cache: Milestone 9, steps 1 and 2)

- Why: with request threads a cache hit went to another thread like every REST request, 40,000 requests a second against 52,000 with `request_threads=0`; a read with one query lost 3% (9,700 against 10,100). And without request threads six 5 s requests made 12 of 36 cached reads wait 4.5 s.
- The plan (PLAN.md "Milestone 9") came out of a discussion of caching as the default: no invalidation, one bound (the time-to-live), the writer's session skips the cache.
- Done: the `Accept` variant in the key, 64 MB by default, a newer answer replaces its entry, an entry leaves once (two threads that found it expired took it out twice and the size went wrong), no cache with row group security or `passthroughDbUser`, the endpoint cache's destructor no longer takes its mutex before the list's (the other order than a shrink).
- Cache hits of endpoints without authentication are answered on the I/O thread (`RestRequestHandler::handle_if_quick()`, `RestHandler::find_cached_get()`), and the lookup comes before the database connection is taken: 68,000 requests a second, with and without request threads.
- Tests: `tests/test_mrs_response_cache.cc` (5).

### 2027-01-01: session 25 (the response cache: Milestone 9, step 3, the writer's session)

- After a POST, PUT or DELETE of a session (`Session::note_write()`, called in `RestRequestHandler::handle_request_impl()` before and after the dispatch), that session's GETs of a cached endpoint skip the cache for one time-to-live of that endpoint (`HandlerDbObjectTable::own_write_of()`), also the quick lookup on the I/O thread. The answer they get replaces the cached entry.
- A first version read on the write connection instead. That was rejected, as it loads the primary: the read now stays on the read connection and waits there for the write's GTID, as a read with `$asof` does (`FilterObjectGenerator::set_asof()`, then `QueryRetryOnRO`: `sqlQuery.wait` seconds, 1 by default, then the write connection). No wait with `failover_sync_reads` (`MysqlCacheManager::reads_in_sync()`), and none without a GTID (no binary log; a script).
- For that the write handlers always hand their GTID to the request (`RequestContext::written_gtid`) and show it in the answer only with `metadata.gtid`, as before. Procedures and functions ask for it when the request has a session.
- Checked on the replication cluster with both replicas one second behind (`tests/replication/restd.sh own-writes-setup`, `own_writes.py`): with `sqlQuery.wait` 3 the writer missed none of its rows, each read waited a second on the replica, and the only reads on the primary were the POSTs' reads of their new row. With the default wait of one second the reads fell back to the primary.
- Found on the way: in `failover_mode=replication` the first sign-in of a user the metadata does not know yet failed with 401; fixed separately ("a first sign-in where the reads go to a replica", below).
- The live suite found that a sign-in (a PUT or POST) marked its session: only data endpoints do (`RestHandler::writes_data()`). And that a replaced cache entry, counted together with its successor, pushed another entry out of a full cache: it leaves first.
- After the review: the wait is `QueryRetryOnRO::wait_for_own_write()`, not a `$asof` put into the filter (a timeout would have answered with the `$asof` error on a fixed session, and counted as one); the write handlers ask for the GTID in one place (`HandlerDbObjectTable::note_written_gtid()`) and only for a session or `metadata.gtid`; a session that never wrote is checked without a lock. Left: a function called with POST or PUT by a session costs one more query (`SELECT @@last_gtid`, as before for `metadata.gtid`; whether the session tracker could give it there is not checked).
- The code review: the session keeps its newest GTID (two writes may end in the other order, and a function that wrote nothing reports its connection's last one); a wait that times out while no server takes writes leaves the read where it is instead of answering 503; script endpoints skip the cache too; a POST without a key to read back and a PUT whose row is not read back hand their GTID over as well, and so does a procedure that fails after it committed. Not changed: an answer another session cached from a replica just after the write lives one time-to-live from then, so it can outlast the writer's window by the replica's lag.
- Tests: `tests/mrs/t/response_cache_own_writes.test`, one more in `tests/test_mrs_http_session_manager.cc`.

### 2027-01-01: a first sign-in where the reads go to a replica

- Found with `failover_mode=replication`: the first sign-in of a user the metadata does not know answered 401. A request's metadata session is one for reads, and `UserManager` registered the user through it (`query_insert_user()`; also `query_update_user()`, `update_email()`), which a read-only replica refuses.
- A session for reads can move to the pool of the writable ones (`CachedObject::use_writer()`; `MysqlCacheManager` links the metadata pools), and `UserManager` does so before its three writes. The user is read back there.
- Two more of the same kind, found by review: before a user is registered it is looked up where the writes go (a replica that had not got a user who just signed in let it be registered twice; `mrs_user` has no unique key for that), and a stale session's user is reloaded from there (`AuthorizeManager::refresh_session_user()`: a new user's default role makes its session stale at once, and a replica without the user ended the session).
- `MysqlCacheManager::get_type()` named two of the four pools wrongly (upstream); its one caller only asks about the user-data pools.
- Checked on the replication cluster of `tests/replication`, replicas three seconds behind: two sign-ins of a new user, one row in `mrs_user`, and the sessions worked. Without the fix: 401 and no row.
- Tests: `MysqlCacheManagerTest.a_session_for_reads_moves_to_the_writers`, `UserManagerFixture.a_user_not_found_is_looked_up_again_not_inserted`.

### 2027-01-01: nested options are inherited one by one

- Found by the review of the `CACHE` clause of `CREATE REST VIEW` (MariaDB Shell): options were merged service, schema, object by their top-level keys only (upstream), so an object that named `result.cacheTimeToLive` lost the `result.includeLinks` of its schema. With a cache time in every new view that would have been the rule.
- `helper::json::merge_objects()` merges objects inside objects the same way. It holds for every group (`sqlQuery`, `logging`, `http`, `headers`). A null is a value of its own and hides the inherited one.
- A negative `cacheTimeToLive` means no caching; it was converted to an unsigned number, which is undefined.
- Tests: `JsonMerge.*` in `tests/test_helper_json.cc`.

### 2027-01-01: no links in the answers by default

- The shell and the VS Code extension gave new services the option `includeLinksInResults: false`, which the daemon never read: it reads `result.includeLinks`, with the default `true`. Neither SDK uses the links (both hide them from the app), and a page of 25 small rows is a fifth smaller without them.
- `result.includeLinks` is `false` by default (`interface/rest_handler.h`), so that no tool has to write it; the tools no longer write the other option.
- The answers of POST and PUT had links whatever the option said (upstream); they follow it now.
- Tests: `options_include_links_table_feed.test` covers the default, the answers of writes and the option on each level. The tests about links (`url_host`, `authentication_url_host`, `table_offset_limit`, `table_feed_pk_matching`) and `response_cache`, which fills a small cache, turn them on; the results of the others were recorded again and differ only by the links.

### 2027-01-01: uncached reads

- Profiling an uncached list showed the request threads waiting for each other in the system's allocator: `post_process_json()` runs for each row and its JSON pools took 64 KB from the heap, twice. The pool now starts in a 16 KB buffer on the stack.
- On the same path: the handler copied `shared_ptr`s of the metadata, whose counters all threads write (plain pointers now); `Sha256Digest` kept a copy of all it hashed and never used it, and got its input in pieces of a few bytes; the field filter was copied for each row; the list was written through a `std::stringstream` one character at a time; the row past the page limit was processed and then dropped.
- `log_debug()` and `DomainLogger::log()` took the logging registry's lock, several times per request, before they knew that nobody takes the message. `Handler::any_takes()` asks the level of the most verbose handler there is, without a lock.
- Optimised build, macOS, 18 cores, 32 connections, daemon, server and client on one machine, `main` → now: list of 25 rows 13,200 → 37,000 requests a second, with nested objects 13,200 → 33,000, one row 35,000 → 35,000 to 37,000, cache hits 71,000 both. The database takes the rest of the CPU then.
- Answers and ETags are the same bytes: the old and the new `post_process_json()` and `compute_checksum()` gave the same for 840,000 random views and documents. One difference: a broken row past the page limit no longer fails the request.
- Looked at and left alone: refilling an expired cache entry only once (a 1 s cache already answers as fast as a 60 s one), and joining the statements that set up a connection again after a procedure call (one round trip less, but other error handling).
- Tests: `ObjectChecksum.rows_of_any_size`, `QueryRestTable.the_row_past_the_limit_only_tells_there_are_more`, `LoggingLowLevelTest.any_takes_follows_the_most_verbose_handler`.

### 2027-01-01: JSON-Relational Duality Views

- REST views are called JSON-Relational Duality Views again, in all MariaDB tools; upstream had renamed them to REST data mapping views in MRS 4.1. In the daemon that is the text of the write errors (`DualityViewError`) and the names of the flags it reads (`dualityViewInsert`, ...). The metadata tables `data_mapping*` and the internal `JsonMapping` classes keep their names: they also describe the parameters and results of routines.
- Metadata of older shells needs no change: they stored each flag a second time as `duality_view_*`, which the daemon falls back to.

### 2027-01-01: documents are updated with their nested rows

- Probing 55 cases over HTTP (lists, to-one objects, unnested objects, N:M, composite keys, three levels, every combination of rights) showed most changes below the first level failing with 500. The update now compares the new document with the stored one, level by level, and turns the difference into row operations (`json_mapper/change.cc`, `update.cc`). The rules and the comparison with Oracle are in `mariadb-differences.md`.
- `DocumentChanges` holds what all operations of a document share: the rows it names, so that a row that moves from one parent to another is not deleted by the first, and the values written, so that two different values for one row are an error. `JsonMappingUpdater::apply()` owns it; the operations only point to it (the fuzzer found the cycle).
- Rows are deleted bottom up with `DELETE ... WHERE (fk) IN (SELECT ...)`: the multi-table form with aliases fails without a default database, which the daemon's sessions don't have and the unit tests had.
- The review found two ways to lose a row with a 200: a key written in another way than it is stored (`"1"` for `1`, or another case under a case-insensitive collation) was taken for a new row while the stored one was deleted, and a row that moved between two lists of one table with a foreign key each was deleted by the first. Keys are now compared as they are stored, and `find_in_lists()` knows the foreign key of each list. It also found that a visible foreign key could put a row into another user's document (`check_link()`), and that lists linked to a unique key that is not the primary one lost the link.
- JSON values are compared with `same_json()`: rapidjson's `==` compares each member of an object with all of the other.
- The errors of a view (`DualityViewError`) are answered with 400 and their text.
- Tests: `duality_view_nested_updates.test`, `JsonMappingUpdate` in `test_mrs_json_mapper_update.cc` (`deep_nested`, `deep_nested_delete`, `to_one`, `many_to_many`, `same_row_twice`, `hidden_key`, `nested_rows_of_an_owned_row`, `key_written_differently`, `two_lists_of_a_table`, `visible_link`, `link_to_unique_key`, `nested_rows_of_another_user`, `hidden_key_of_an_object`). `unnest_11` expected an error for what is allowed now.
