# restd: standalone MySQL REST Service daemon (plan)

This is the plan of record. Progress is tracked in [PROGRESS.md](PROGRESS.md) and
findings in [phase0-inventory.md](phase0-inventory.md). If the plan changes, update this
file and add a line to the "Decision log" at the end.

## Goal

Fork MySQL Router's **MySQL REST Service (MRS)** out of the MySQL server
repository into a standalone project that builds a single-purpose MRS daemon, `mrsd`.

**Milestone 1 ✅ done (2026-10-07):** `mariadb-restd` builds against a stock
**MySQL 9.x client library**, runs in the **MySQL ecosystem** (MySQL Server 9.x,
MySQL Shell `mrs` plugin, MySQL Shell for VS Code), and serves the same REST
endpoints as `mysqlrouter` with MRS enabled. Verified on Linux, macOS and Windows
(unit + component tests, MRS functional suite, smoke test incl. MRS scripts).

**Milestone 2 ✅ done (2026-10-13):** migrate to MariaDB (Connector/C,
MRS metadata schema and queries, MariaDB-aware destination providers).
Phases are listed under "Milestone 2" below.

**Milestone 3 (current):** the MariaDB metadata schema 5.0.0 (`mariadb_rest_service`,
with an optional name prefix/postfix; tables renamed, e.g. `db_object` →
`rest_object`, `router` → `rest_daemon`; roles `mariadb_rest_service_*`), as it
lands on the main branches of the MariaDB shell and plugins. Milestone 2 stays
on the schema of their main branches today (4.1.6).

**Milestone 4:** GTID read-your-writes (`asof`, `_metadata.gtid`) on MariaDB GTIDs, done
together with the MariaDB shell and plugins (it touches the three repositories). Until
then the daemon refuses `asof` with a clear error and the MySQL implementation stays
parked in the tree (see the open point below).

**Milestone 5:** packaging and CI (the former Phase 4, see below). The
packaging done so far (tar.gz, deb, rpm, Windows ZIP) stays in the tree; the
remaining items (real deb/rpm installs, MSI, GitHub Actions) are finished last.

**Milestone 6 (draft):** Galera failover for the daemon's own database connections: the
REST service follows the state of a Galera Cluster and moves to another node when one
fails. Internal only, no new network port (see "Milestone 6" below).

## Scope decisions

| Topic | Decision |
|---|---|
| Source origin | `mysql-server` repo, `router/` tree (trunk, forked 2026-09-30 at `06a5c1c99c3`) |
| Git history | **Not preserved.** Plain copy |
| Client library | Milestone 1: stock **MySQL 9.x** libmysqlclient (public API only) from a MySQL server package (`-DMYSQL_PACKAGE_DIR`). Since 2026-10-13: **MariaDB Connector/C only** (`-DMARIADB_CONNECTOR_DIR`) |
| JIT executor (JavaScript endpoints) | **Included**; `-DMRS_JIT_EXECUTOR_LIB=<dir>` points to a directory with the prebuilt `libjitexecutor` **and** its headers (`polyglot_api.h`, `graal_isolate.h`, …). Local: `<dev>/workflow-test/ext/polyglot/polyglot-nativeapi-native-library/target` |
| InnoDB Cluster / ClusterSet / ReplicaSet | **Out of scope.** No `metadata_cache`, no cluster bootstrap |
| Galera Cluster | Failover of the REST service's own connections: Milestone 6 (draft) |
| X Protocol | **Out of scope.** No mysqlxclient, mysqlxmessages or protobuf |
| Platforms | **Linux, Windows, macOS** |
| Upstream sync | **None.** Directory layout may be changed freely |
| Tests | Keep the GoogleTest/CTest suites; port the MRS-relevant mtr tests to gtest; no mtr |
| Source repo location | `https://github.com/mariadb-corporation/rest-daemon`, local clone `<dev>/rest-daemon` |

## Guiding principles

1. **Copy first, prune second.** Get a green build and tests with minimal code
   changes, then remove parts with the tests as a safety net. The one exception
   is `routing`/`metadata_cache`, which are cut up front (see Phase 1).
2. **Only the public client API.** Anything Router takes from libmysqlclient
   internals (mysys/strings) gets a small in-tree replacement in `compat/`.
3. **Stay compatible with the MySQL ecosystem.** The MRS metadata schema, router
   registration and config semantics stay compatible, so MySQL Shell tooling keeps working.
4. **Each phase ends with explicit exit criteria**, recorded in PROGRESS.md.

## Target module set

**Copy (from `router/src/`):** `harness`, `router` (only `router_utils`,
`router_mysql`, `router_lib` minus cluster parts; a new `mrsd` front end),
`http` (minus `http_auth_backend_metadata_cache.cc`), `rest_api`, `io`,
`mysql_protocol`, `mysql_rest_service`, `jit_executor`, `json_schema_embedder`,
`openssl`, `plugin_info`, `destination_status`, `keepalive`, `rest_router`
(optional status endpoints), `mock_server` (minus X), plus `router/tests/helpers`
and the relevant test suites.

**Leave out:** `routing`, `routing_guidelines`, `metadata_cache`,
`connection_pool` (it includes routing headers; MRS has its own pool in
`mrs/collector`), `rest_routing`, `rest_metadata_cache`,
`rest_connection_pool`, `host_cache`, `rest_host_cache`, `mysqlxmessages`,
`protobuf`, `bootstrap`, `router_cluster`, `routing_guidelines`.

## Phases

### Phase 0: dependency inventory ✅ done (2026-09-30)
See [phase0-inventory.md](phase0-inventory.md). **Verdict: GO.** The kept code uses
46 public client API functions plus 10 internal symbols, all with simple replacements.

### Phase 1: new repo that builds ✅ done (2026-09-30: macOS, Linux, Windows x64, with JIT)
- **1.1 Skeleton:** repo layout (below), top-level CMake, `cmake/` helpers
  replacing the server macros (`ADD_HARNESS_PLUGIN`, `ADD_STATIC_LIBRARY`,
  `ROUTER_ADD_SHARED_LIBRARY`, `MYSQL_ADD_EXECUTABLE`, `ADD_SCHEMA_COMMAND`,
  `ROUTER_COPY_CUSTOM_*`), and `GenerateExportHeader` for the export headers.
- **1.2 Third-party libraries:**
  - OpenSSL: system on Linux/macOS; a custom location on Windows.
  - rapidjson: vendor MySQL's copy from `extra/rapidjson`, keeping the `my_rapidjson_size_t.h` semantics.
  - ICU: **keep** (used by `harness/regex_matcher.cc` for the HTTP request router, MRS auth handler and log filter; chosen upstream for speed, see Bug#36797250). System ICU on Linux/macOS; vendored `extra/icu` or vcpkg on Windows.
  - libcno: vendor `extra/libcno` with its huffman generator.
  - GTest: FetchContent or vendored.
  - MySQL client: required `-DMYSQL_PACKAGE_DIR=<server package>`; find `mysql.h` in `<pkg>/include` and libmysqlclient in `<pkg>/lib`; check `mysql_version.h` ≥ 9.0.
- **1.3 Copy the code:** the module set above, the vendored header-only server
  headers in `extra/mysql-internals/`, and a slim generated `my_config.h`
  (`extra/mysql-internals/my_config.h.in`, only the macros that are used).
- **1.4 `compat/` library** replacing the 10 internal symbols (see inventory §3).
- **1.5 Cut `routing`:** MRS static destination provider. New `[mysql_rest_service]`
  options replace `mysql_read_write_route`/`mysql_read_only_route`:
  `mysql_read_write_destinations` (required), `mysql_read_only_destinations`
  (comma-separated `host[:port]`, `[ipv6]:port` or `local:/path.sock`; port
  defaults to 3306), and backend TLS options `mysql_ssl_mode`
  (DISABLED|PREFERRED|REQUIRED|VERIFY_CA|VERIFY_IDENTITY, default PREFERRED),
  `mysql_ssl_ca`, `mysql_ssl_capath`, `mysql_ssl_crl`, `mysql_ssl_crlpath`,
  `mysql_ssl_curves`, `mysql_ssl_cipher`, `mysql_tls_version`.
- **1.6 Split `router_lib`:** drop the link to `router_cluster`/`routing_guidelines`;
  the new `mrsd` front end (main, config, Windows service) replaces
  `router_app.cc`/`config_generator.cc`.
- **1.7 `mock_server` without X:** moved to Phase 2. The mock server needs
  duktape, which upstream removed from `extra/` (Bug#37009228), so it isn't
  built and the change can't be validated yet.
- **1.8 Build JIT on:** `-DMRS_JIT_EXECUTOR_LIB=<dir with lib + headers>`,
  same semantics as upstream (`FIND_LIBRARY(jitexecutor HINTS <dir> NO_DEFAULT_PATH)` + include dir).
- **Exit criteria:** `mrsd` and all plugins build on Linux, macOS and Windows,
  with and without JIT, and `tools/smoke/run_smoke.sh` passes (`mysql_server_mock`
  moved to Phase 2).

### Phase 2: tests and validation in the MySQL ecosystem ✅ done (2026-10-05)
- ✅ duktape 2.7.0 restored from git history (`214f378700f^:extra/duktape`) into
  `extra/duktape`; mock server without X (step 1.7).
- **MRS functional suite (mysql-test/suite/router, ~115 tests after dropping
  bootstrap) → pytest + golden files** (decided 2026-09-30): a small Python
  interpreter for the mysqltest subset these tests use (let, echo, source, exec,
  eval, if/while, replace_regex, query/result log switches, error, assert,
  sleep, remove_file; ~10 perl blocks need porting), run by pytest one item per
  `.test`, comparing against the existing `.result` files. Needs upstream's
  `router/tests/mrs_client` (C++ REST client) and an mrsd-based replacement for
  the bootstrap step in `predefined_setup/configure_router_mrs_root.inc`.
- Move the TLS fixtures (`mysql-test/std_data` → `tests/data/ssl`) and repoint
  `SSL_TEST_DATA_DIR`. Copy the `unittest/gunit/benchmark.h` helper.
- Get the unit suites green: MRS, HTTP, harness, router_lib, jit_executor.
- Get the component tests green against `mysql_server_mock`.
- ~~Get the integration tests green against a real MySQL 9.x `mysqld`.~~ Dropped:
  they all test routing (see the decision log).
- Triage `mysql-test/suite/router` (137 tests) and port the MRS-related ones.
- Manual end-to-end check: MySQL Shell `mrs` plugin creates the metadata schema and a
  service; configure `mrsd` by hand (config plus keyring); verify CRUD, auth apps,
  and JavaScript endpoints.
- **Exit criteria:** unit, component and MRS functional tests pass on 3 OSes (run
  on the local machine and VMs; CI moved to the end, see Phase 4); end-to-end checked
  by the smoke test (REST view and MRS scripts) and the MRS functional suite (CRUD,
  auth apps, scripts).

### Phase 3: MRS-specific setup and cleanup ✅ done (2026-10-05)
- ✅ Branding (2026-10-05): program `mariadb-restd` (+ `-keyring`, `-passwd`,
  `-plugin-info`), product name "MariaDB REST Service Daemon" (version line, logs,
  Windows service/event log, REST API title, MRS metadata `product_name`), default
  `mariadb-restd.conf` / `mariadb-restd.log`. Both names are set only in
  `cmake/settings.cmake`. Config section names and log domains are kept (router-style
  configs stay valid). Install layout (`lib/mysqlrouter`, `/var/lib/mysqlrouter`,
  `C:\ProgramData\MySQL\MySQL Router`) is renamed with packaging (Phase 4); the
  Windows password vault is `C:\ProgramData\MariaDB\MariaDB REST Daemon` (2026-10-30).
- ✅ `mariadb-restd --setup <server URI> -d <dir>` (2026-10-05): from `BootstrapConfigurator::configure_mrs()`
  (check_mrs_metadata, register_mrs_router_instance, create_mrs_users, keyring,
  config writing) against a single standalone server; no router account and no routing
  sections. Options without the `mrs-` prefix: `--metadata-account`, `--data-account`,
  `--jwt-secret`, `--developer`, `--developer-debug-port`. Directory deployment only;
  system-wide deployment comes with packaging.
- ✅ Remove leftover routing and cluster code and options from harness/router_lib
  (destination_status, metadata_cache/bootstrap paths, DynamicState, config exposure).
- **Exit criteria:** a fresh install works via `mrsd --setup` alone on each OS.

### Phase 4: packaging and CI (moved to Milestone 5)
Decided 2026-10-05: CPack for all formats (not upstream's deb-in/rpm/WiX trees);
formats deb + rpm, Linux tar.gz, Windows MSI + ZIP, macOS tar.gz; libmysqlclient and
libjitexecutor always bundled, OpenSSL/ICU from the OS in deb/rpm and bundled in the
other packages; vendor MariaDB plc; `VERSION` file with `VERSION = x.y.z` entries.
1. Version + CPack metadata.
2. Install layout: STANDALONE (tarballs, ZIP, MSI) and system (deb/rpm) layouts, names
   derived from the program name (no `mysqlrouter` paths left).
3. Bundled runtime libraries, rpath/install-name fixups.
4. Linux and macOS tarballs, verified with `--setup` + smoke test from the unpacked tree.
5. deb/rpm: systemd unit, service user, system-wide `--setup`.
6. Windows ZIP + MSI (service installation option). MSI deferred (2026-10-05): the
   Windows VM has no WiX/.NET and little disk; the ZIP ships for now.
- CI matrix: 3 OSes × JIT on/off × MySQL 9.x server: unit + component tests, MRS
  functional suite, smoke test. Last step of the whole work, once the final remote
  repository exists (it decides the CI system).

## Milestone 2: MariaDB

Goal: `mariadb-restd` builds against **MariaDB Connector/C**, runs against a
**MariaDB server** with the MRS metadata schema deployed by the MariaDB Shell
plugins (schema 4.1.6+), and serves the same REST endpoints. Findings:
[milestone2-inventory.md](milestone2-inventory.md). Same recipe as Milestone 1:
inventory, build, tests, cleanup.

Scope decisions (2026-10-08, see the decision log):

| Topic | Decision |
|---|---|
| MySQL build | Kept during the port as the safety net; **dropped on 2026-10-13** (M2.4) together with MySQL server support, once the MariaDB suites were at parity on the three platforms |
| Client library | **MariaDB Connector/C package** (release build with OpenSSL), found through `-DMARIADB_CONNECTOR_DIR` / `mariadb_config`; public API only, as in Milestone 1. Since 2026-10-14, without `-DMARIADB_CONNECTOR_DIR` configure gets Connector/C and OpenSSL from vcpkg (`vcpkg.json`), as MariaDB Shell does |
| Minimum MariaDB server | **10.11 (oldest supported LTS)**; develop and test on `main` (13.2). Caveat: the MRS metadata schema 4.1.6 uses `JSON_SCHEMA_VALID` (11.1+) and `JSON_OVERLAPS` (10.9+); deploying on 10.11 needs a schema change on the plugin side. `sqlQuery.timeout` uses `SET STATEMENT max_statement_time` (done 2026-10-13: the `MAX_EXECUTION_TIME` hint only exists from 12.0 and was silently ignored on 11.8), `VECTOR` only where the server has it (11.7+) |
| REST async tasks (`mysql_tasks`) | **Removed** (2026-10-12, a product decision: MariaDB REST routines are always called directly, as in the MariaDB shell plugins); code removed in M2.4 (2026-10-13) |
| GTID / "asof" | **Out of Milestone 2**: `asof` is refused with a clear error; the MySQL implementation stays parked in the tree for **Milestone 4** (see the open point below) |
| `--setup` accounts | MariaDB's **default auth plugin** (`CREATE USER ... IDENTIFIED BY`) |
| MRS scripts (JIT) | **In scope**: the smoke test's script step (example scripts deployed with `LOAD SCRIPTS` through the MariaDB Shell plugins) must pass on MariaDB; plugin-side problems go to the plugin team |

### Phase M2.0: MariaDB dependency inventory ✅ done (2026-10-07)
Verdict GO, in stages. Client switch is mechanical; server-side work is JSON
document generation, GTID tracking, `mysql_tasks`, account setup, tests.

### Phase M2.1: build against MariaDB Connector/C
- CMake: `-DMARIADB_CONNECTOR_DIR` (or `mariadb_config`) finder replacing
  `cmake/compat/mysql_package.cmake`; `MySQL::client` → `MariaDB::client`; bundling of
  `libmariadb` and its dynamic client auth plugins (`MYSQL_PLUGIN_DIR`).
- Client-API gaps (inventory §2): nonblocking API → `_start/_cont` (since removed with
  the async tasks); project `SslMode`
  enum emulated with `SSL_ENFORCE`/`SSL_VERIFY_SERVER_CERT`; drop the TLS session cache,
  query attributes, missing option aliases and type enums; `MYSQL_BIND::is_null` as
  `my_bool`; `CR_*`/`ER_*` constants; headers; `compat/` client errors and charset table.
- Exit: all three platforms build with JIT; unit and component tests (mock server) pass.

### Phase M2.2: run against a MariaDB server
- Server gating (`server_compatibility.cc`), `@@super_read_only`, offline mode, error-code
  mapping, `SET ROLE`, `sql_mode` default; `--setup` account creation with MariaDB syntax
  and the 1973 "already exists" note.
- Metadata loaders: `->>` → `JSON_EXTRACT`; `UUID_TO_BIN`; `INSERT ... AS new`.
- JSON document generation (`JSON_OBJECT`/`JSON_ARRAYAGG` nesting, `CAST AS JSON`,
  `ST_AsGeoJSON`) measured against MariaDB and fixed; JSON/VECTOR column detection through
  Connector/C extended metadata; `VEC_FromText`/`VEC_ToText`; GIS SRID handling.
- GTID / "asof": disabled on MariaDB with a clear error (open point, see below). REST async tasks: removed.
- Smoke test variant for MariaDB (`mariadbd`, `mariadb-shell` + plugins, schema 4.1.6).
- Behaviour differences for users: [mariadb-differences.md](mariadb-differences.md).
- Exit: smoke test (REST view GET, and MRS scripts if in scope) passes on MariaDB on all
  three platforms.

### Phase M2.3: test suites on MariaDB ✅ done (2026-10-13)
- `tests/mrs` harness: `mariadbd` start/reset, 4.1.6 deployment script instead of the v4
  dump, MariaDB-specific expectations (result files, GTID format, error codes), disabled
  tests with reasons (`disabled.def`).
- Live-DB unit tests (`shared_server.cc`) and fixtures on MariaDB.
- Exit: unit + component + MRS suite pass on Linux, macOS, Windows against MariaDB, with a
  recorded list of disabled tests and why.

### Phase M2.4: cleanup ✅ done (2026-10-13)
- ✅ 2026-10-13: REST async tasks removed: `mysql_tasks` calls, the task monitor, the
  task-status endpoints, the `mysqlTask` options (still tolerated in metadata), the async
  OpenAPI variant, and the nonblocking query path of `MySQLSession` (only the task
  monitor used it). `DELETE` on a routine keeps answering 403.
- ✅ 2026-10-13: the MySQL build and MySQL server support dropped (decision: MariaDB
  only): Connector/C is the only client (`cmake/compat/mysql_package.cmake` and the
  `MRSD_CLIENT_MARIADB` ifdefs gone), a MariaDB server 10.11+ the only one accepted, the
  `is_mariadb()` runtime branches collapsed to the MariaDB code, the MySQL modes of the
  functional suite, the live-DB tests and the smoke test gone; README/docs for MariaDB.
- ✅ 2026-10-13 follow-ups: the pass-through pool activates an account's single role
  (`passthrough_db_user` passes); `sqlQuery.timeout` through `SET STATEMENT` (`timeout`
  passes; the hint was inert below 12.0); the minimum stays 10.11 for the daemon, with the
  schema's 11.1 and VECTOR's 11.7 stated in the README.
- ✅ 2026-10-13: VECTOR coverage: the 7 vector tests ported to fixed dimensions and
  re-enabled, which found two daemon bugs (INOUT `VECTOR` parameters failed with 1292,
  OUT ones rendered as base64) and the malformed-base64 500.
- ✅ 2026-10-13: the `restd:` markers reworded for the MariaDB-only tree.

## Milestone 3: metadata schema 5.0.0

Goal: `mariadb-restd` serves the MariaDB REST Service metadata schema 5.0.0
(`mariadb_rest_service`, with a prefix/postfix per deployment), as deployed by the
MariaDB shell's `CONFIGURE REST METADATA`. No 4.x compatibility: nothing of 5.0.0 was
released before. Spec: the shell repo's `.claude/context/rest-daemon-5.0.md`; findings:
[milestone3-inventory.md](milestone3-inventory.md).

Decisions (2026-10-13, see the decision log):

| Topic | Decision |
|---|---|
| Minimum server | **MariaDB 11.7+**: the 5.0.0 schema uses `UUID_v7()` defaults (11.7). Tested on 11.8 LTS and 13.2; the gate says so |
| Version gate | **5.0.x only**; a newer minor is refused with a message naming the daemon version it needs (the shell's `required_rest_daemon_version` is 26.10.0) |
| Daemon id | `router_id` becomes **`rest_daemon_id`, a UUID** (config, `--setup`, the keyring's reader variable, JWT `instance_id`); `--setup` account names drop the id (`mariadb_restd_<random>`, 32-character limit) |
| Ids on the wire | user ids as **canonical UUID text** (`/authentication/status`, the script API, routine ownership parameters); `vendorId` keeps `0x…` (the SDKs and the landing page compare it) |
| Status counters | renamed to the spec's `mariadb…` names **and** `statusVariables` published in `rest_daemon.attributes` |
| Schema name | a plugin option and a `--setup` option, default `mariadb_rest_service`, prefix/postfix validated; roles derived from it; no auto-discovery |

### Phase M3.0: delete v2/v3 schema support (still on 4.1.6) ✅ done (2026-10-13)
- The v2/v3 query variants, factories and `SupportedMrsMetadataVersion` 2/3; the
  `schema_version` fallback; the version-specific tests. Fix `WHEREa.id` in the
  row-ownership SQL on the way.

### Phase M3.1: bake the suite's SQL rewrites into the tests (still on 4.1.6) ✅ done (2026-10-13)
- The MySQL-only SQL of the upstream scripts and fixtures rewritten in the files
  (`mrstest/mariadb_sql.py`'s rules), results re-recorded on MariaDB, the rewrite and
  most of the normaliser retired. A clean baseline for the 5.0.0 diff.

### Phase M3.2: central schema and role names (still on 4.1.6) ✅ done (2026-10-13)
- The options, the validation, one accessor used by every statement; default still the
  old name.

### Phase M3.3: UUID spike, then type-driven id reading (still on 4.1.6) ✅ done (2026-10-13)
- Spike on MariaDB 11.8.9 (Ubuntu and macOS packages) and 13.2 (macOS build):
  - A `UUID` column arrives as 36-character text (`MYSQL_TYPE_STRING`, length 144, the
    connection charset, `BINARY_FLAG` set); `BINARY(16)` is `MYSQL_TYPE_STRING`, length
    16, charset 63. **The charset number tells them apart, not the flag.**
  - `HEX(id)` and `CAST(id AS BINARY(16))` give the canonical byte order; a 16-byte
    literal `X'…'` in canonical order matches a `UUID` column (the swapped order does
    not), as do the dashed text, the undashed hex text and `UNHEX()`.
  - `BINARY(16)` owner columns compare, join and `IN` against `UUID` ids in both
    directions without a cast; `GROUP_CONCAT(HEX(id))` is unchanged; `UUID_v7()` works;
    a `?` bound as text matches a `UUID` column.
  - `LAST_INSERT_ID()` is 0 for a `UUID DEFAULT UUID_v7()` key (not relied on).
- Decision: **binding stays `X'…'` everywhere** (metadata ids and owner columns alike), so
  the planned split between metadata binding and owner rendering is not needed.
- Reading: `UniversalId::from_cstr()` accepts 16 raw bytes, 36-character dashed text or
  32 hex digits; `helper::MySQLRow` converts a `UniversalId` by the field's charset
  (text charset → parsed text, charset 63 or no field metadata → raw bytes), so the 32
  `unserialize_with_converter(…, from_raw)` sites became `unserialize(&id)`. The readers
  without field metadata (`query_one` in the object loader, the user-group set, the
  sequence id) go by the data size. Unit tests for both paths.

### Phase M3.4: switch to 5.0.0 (atomic) ✅ done (2026-10-13)
Done on branch `m3.4` (one commit per step). Mac, 13.2: unit 395/395, ctest 113/113,
live 102/104, suite 108/0/4/5/1 (as before the switch), smoke test incl. MRS scripts with
shell 26.10.2 and the plugins' `main`. Ubuntu and Windows (11.8.9, shell 26.10.2 packages):
ctest 113/113, live 102/104, suite 109/0/3/5/1 and 108/0/4/5/1, smoke test OK.
Fast-forwarded to `main`. Deviations from the steps below: see the decision
log (2026-10-13, M3.4 done on macOS).
On branch `m3.4`, several commits, fast-forwarded to `main` when every suite is green
(the tree is red in between). Decisions: the keyring master-key reader's `ROUTER_ID`
variable becomes `REST_DAEMON_ID` (nothing released depends on it); the config section
`[mysql_rest_service]` and the other option names stay (product-level renames are a
separate decision); only `router_id` → `rest_daemon_id`.
1. **Daemon SQL to 5.0.0:** `kMetadataSchemaBaseName`/`kMetadataRoleBaseName` →
   `mariadb_rest_service`, the 54 literals rewritten to the new names; the table and
   column renames of the inventory (section 2; `rest_daemon` with `name`,
   `rest_daemon_status`, `rest_daemon_general_log`, `rest_daemon_services` + columns,
   `rest_schema`, `rest_object`, `data_mapping`, `data_mapping_field`,
   `data_mapping_reference`, `mrs_rest_object_row_group_security`,
   `content_set_has_rest_object`; `rest_schema_id`, `rest_object_id`,
   `data_mapping_id`, `rest_daemon_id`); the audit-log dispatch names and the
   `<table>_id` aliases in `query_changes_*`; the status columns in
   `query_statistics.cc`. Gate `{5,0,0}`, 5.0.x only, 4.x and 5.1+ refused with a
   message naming the daemon version (26.10.0); the `--setup` and `metadata_logger`
   gates likewise; server gate 10.11 → 11.7.
2. **`rest_daemon_id` as a UUID:** option `rest_daemon_id` (UUID text, validated),
   `configuration.h`, `QueryRouterInfo`/`find_existing_routers`, schema monitor, metadata
   logger, `query_entries_db_service`, JWT `instance_id` = the UUID; `--setup` inserts
   without an id and reads it back by `address`+`name`, account `mariadb_restd_<random>`,
   `write_config` writes the text, `product_name` from `router_config.h`; keyring
   `REST_DAEMON_ID`.
3. **Test schema asset:** `tests/mrs/include/schema/mariadb_rest_service-5.0.0.sql`
   generated by `tools/analysis/make_test_schema.py` from the shell's deployment script
   (markers → empty, `--` comments → `#`, seeded `MariaDB` auth app removed,
   `DELIMITER` kept); `initialize_schema.inc`, `check_mrs_schema_version.inc`,
   `is_mrs_schema_v4.inc` → v5.
4. **Suite renames + re-record:** a reviewable converter that rewrites only SQL
   identifiers in `include/`, `t/`, `r/` (schema name, roles, tables, renamed columns),
   `MySQL Internal` → `MariaDB Internal`, `extra_mrs_router_id=1` → one fixed UUID (also
   `conftest.py`), the `0x3…` vendor/role literals → UUID text; the suite's own
   `$mrs_add_db_object`/include vocabulary stays. `--record` on 13.2, diff review,
   `known_failures.def`/`disabled.def` revisited.
5. **Unit/component tests:** `test_rest_mrs_user_manager.cc`,
   `test_mrs_query_entries_db_object.cc`, `test_mrs_json_mapper_metadata.cc`,
   `mock_endpoint_configuration.h`, `test_mrs_config.cc`/`test_config.cc`/
   `test_master_key_reader_writer.cc`, the component mocks; live tests:
   `prepare_user_metadata` builds `UUID` metadata under the configured name (the real
   test of `BINARY(16)` owners against `UUID` users).
6. **Smoke test, README, docs:** `run_smoke.sh` takes the 5.0.0 script from the shell
   repo's `main` (`git archive`, never the working tree) and the plugins' `main`; README
   (default schema name, roles, `rest_daemon_id`, min server 11.7); PLAN/PROGRESS/context.

Verification: Mac unit/ctest/live/suite, then Ubuntu and Windows (11.8.9), smoke test.
Left for M3.5: user ids on the wire, the raw-bytes role id, counter names +
`statusVariables`, the "MySQL Internal" message and other texts. M3.6: Galera polling.

### Phase M3.5: wire formats and texts ✅ done (2026-10-13)
- Checked against the shell's and plugins' `main` first. User id in `/authentication/status`
  and role ids as UUID text (role ids were raw bytes), `getCurrentMrsUserId()` as UUID text,
  routine ownership parameters bound as `X'…'` (fills `BINARY(16)` and `UUID`; the 32-hex
  text failed on `BINARY(16)`), `vendorId` kept `0x…` (the SDKs compare it). Counters
  `mariadb…` and `statusVariables` published in `rest_daemon.attributes` from the counter
  registry. Texts: REST metadata / MariaDB server / MariaDB REST Service / MariaDB Shell.
  Tests: a unit test for the list, the status document and the published list (with
  `rest_daemon_status_do_cleanup()`) in the suite; `scripting_base_tests`' `UNHEX(?)`
  lookup fixed (its failure was hidden by the test's xfail).
- Mac 13.2: unit 396/396, ctest 113/113, live 102/104, suite 108/0/4/5/1, smoke OK; Ubuntu
  and Windows (11.8.9): ctest 113/113, live 102/104, suite 109/0/3/5/1 and 108/0/4/5/1,
  smoke OK. Open items for later: the PLAN open point on ids and names shared with the
  shell and plugins.

### Phase M3.6: Galera-safe audit polling
- An overlap window by id and `changed_at` (clock-skew margin), a set of processed ids,
  best-effort `wsrep_sync_wait`.
- Done: every audit-log poll reads `id > <last id> OR changed_at >= NOW(6) - INTERVAL 60
  SECOND` (the server's clock; `changed_at` is indexed) and skips the ids it already
  returned within the window (`QueryAuditLogEntries`, one instance kept per monitor). On a
  Galera node (`@@wsrep_on`) each poll sets `wsrep_sync_wait = 1` on its connection. The
  column list of the audit query is no longer a `static` (the first call fixed it).
- The daemon follows the audit log per kind of object (eight monitors, each with its own
  last id), so a late row is only missed when a higher id of the *same* kind was read
  first. Changes of REST objects (and schemas, services, content sets) can't overlap at
  all: the metadata's request-path validation reads them with locking reads, so concurrent
  writers serialize. Auth apps, users and content files can.
- Tests: `AuditLogWindowTest` (unit) and the suite test `audit_log_late_commit`: a
  transaction adding an auth app commits after another one that took higher ids; it fails
  without the window ("late_app is not listed") and passes with it.

## Milestone 6: Galera failover (draft, 2026-12-30)

**Goal:** a REST service on a Galera Cluster keeps working when a node fails, leaves the
primary component or is taken out for maintenance, without a restart or a configuration
change.

**Scope:** the connections the daemon opens itself, for the REST metadata and for the
REST requests' data. The daemon opens no new port and doesn't forward database traffic of
other clients; that is the job of a dedicated router or proxy, which this feature doesn't
replace. To keep the two apart, everything here is named **failover**: options, classes,
log messages and docs.

### Where it stands today
- `DestinationStatic` (`mysql_rest_service_plugin_config.cc`) hands out the configured
  servers in turn and never checks them. With a dead server in the list, every attempt
  that lands on it fails; the next server isn't tried.
- Several `read_write_destinations` therefore spread the writes over all of them, which on
  Galera invites certification conflicts.
- A pooled connection is checked against the server list when it is returned, not when it
  is taken out. The reconnect after a lost connection goes to the same server.
- The pass-through pool (`MysqlFixedPoolManager`) opens all its connections to one server
  when it is set up and doesn't replace a lost one.
- The metadata monitor is Galera-safe for audit-log polling (M3.6).

### Design
- **No proxy code is ported.** The extension point exists: `collector::DestinationProvider`
  has `get_node()` with wait modes, `is_node_supported()` and `is_dynamic()`. A
  `DestinationGalera` implements it, one for reads and one for writes, both on one shared
  `GaleraMonitor`.
- **Reference:** MySQL Router 26.7.0, the version the daemon was forked from (tag
  `mysql-26.7.0` = `06a5c1c99c3`). Its `metadata_cache` shows the refresh loop and the
  change notification; its Group Replication queries and InnoDB Cluster metadata don't
  apply.
- **Monitor:** one thread per configured node polls it with short timeouts, on its own
  connection with the `metadata_user` account and the section's `ssl_*` options. A node
  that doesn't answer therefore doesn't delay the polls of the others. Each poll
  publishes an immutable snapshot, so requests never wait for a poll.
- **Usable node:** `wsrep_cluster_status` = `Primary`, `wsrep_ready` = `ON`,
  `wsrep_local_state` = 4 (Synced) or 2 (Donor/Desynced), `wsrep_reject_queries` =
  `NONE`; for writes also `read_only` off. Reads prefer Synced nodes (M6.0). Nodes whose `wsrep_cluster_state_uuid` differs from the others' are
  refused with an error in the log: they belong to another cluster.
- **Writes** go to one node (decided 2026-12-30; writing to all nodes would make
  certification conflicts a normal case for REST clients): the first usable one in the order of
  `read_write_destinations`. Daemons with the same list and the same view of the cluster
  choose the same node without talking to each other. A returning node takes the writes
  back only after it has been usable for a while, so a flapping node doesn't move them
  each time.
- **Reads** go in turn to the usable nodes of `read_only_destinations`; to the writer if
  none is left or the option isn't set.
- **Lost connections:** a connection error reported by a request triggers a poll at once
  instead of waiting for the interval.
- **Retries:** a failed connection attempt moves on to the next usable node. A statement
  is repeated only where that is safe; a connection lost during `COMMIT` is never
  retried, because the outcome is unknown.

### Configuration (proposed, section `[mariadb_rest_service]`)

| Option | |
|---|---|
| `failover_mode` | `none` (default, today's behaviour) or `galera` |
| `failover_check_interval` | seconds between two polls of a node (default 1; fractions allowed) |
| `failover_check_timeout` | connect and read timeout of a poll, in whole seconds (default 2) |
| `failover_failback_delay` | seconds a returning node must be usable before it takes the writes back (default 30) |
| `failover_sync_reads` | `1` (default) or `0`: a read waits until its node has applied what the cluster committed before it, so a client sees its own writes (M6.3) |
| `failover_discover_nodes` | `0` (default) or `1`: also use the cluster's members that aren't configured (M6.5) |

### Phase M6.0: spike on a three-node cluster ✅ done (2026-12-30)
- Record what a client sees (status values, error codes, timing) when a node is killed,
  frozen, partitioned, desynced, used as a donor and shut down cleanly.
- Decide from it: the default interval and timeouts, whether a donor stays usable for
  reads, and the list of error codes that mean "leave this node".
- **Exit:** the findings and the decisions are recorded here.

Done on MariaDB 11.8.10 with Galera's default timeouts, three nodes in Docker on one
machine (`tests/galera`: `cluster.sh` drives the cluster and injects the faults,
`probe.sh` prints what a kept and a new connection see on each node twice a second).
Timings on real hosts will differ; the order of events shouldn't.

| Fault | On the failed node | On the other nodes |
|---|---|---|
| Killed (`SIGKILL`) | kept connection: 2013, then 2006; new: 2002 at once | writes wait about 6 s (Galera's `evs.suspect_timeout`, 5 s), then go on in a cluster of 2 |
| Frozen | kept: no answer at all; new: 2013 in the handshake when the connect timeout ends | as killed |
| Cut off the network | kept: the write waits, no answer; later `non-Primary`, state 0, `wsrep_ready` `OFF`, error 1047 | writes wait about 5 s |
| Shut down cleanly | kept: 2013, 2006; new: 2002 | no wait at all |
| Two of three killed | the survivor's writes wait about 6 s, fail with 1180, then 1047; it turns `non-Primary` | |
| Rejoining (IST or SST) | not reachable, then usable when Synced | the donor is in state 2 for about 1 s; its writes take up to 1 s |
| `wsrep_desync=ON` | state 2, `wsrep_ready` `ON`, reads and writes work | none |
| `wsrep_reject_queries=ALL` | status unchanged; statements fail with 1047 | none |
| `read_only=ON` | visible in `@@read_only`; an account with `READ ONLY ADMIN` still writes | none |

Findings that shape the design:
- **The status can be out of date.** For up to 6 s after a freeze ends or the quorum is
  lost, a node still reports `Primary`, Synced and `wsrep_ready` `ON` while its writes fail
  (1180). The errors of requests have to count as well, not only the polls.
- **The status is readable in every state**, also on a `non-Primary` node and with
  `wsrep_reject_queries=ALL`: `information_schema.GLOBAL_STATUS` and `@@` variables answer
  where other statements get 1047.
- **A frozen or cut-off node never answers.** Only timeouts end the wait: the connect
  timeout for a new connection, the read timeout for a kept one.
- **The cluster needs about 5 s to drop a dead node**, and writes on the healthy nodes
  wait that long. The daemon can't shorten that.
- **Rejoining is fast and makes a healthy node a donor** (state 2) for a moment.
- Members are advertised as `galera1:0`: with `wsrep_node_incoming_address=AUTO` the port
  can be 0, and the name is the one inside the cluster's network (for M6.5).

Decisions:
1. Defaults: `failover_check_interval` 1 s, `failover_check_timeout` 2 s (connect and
   read), `failover_failback_delay` 30 s. A dead writer is left within about 3 s, before
   the cluster itself has dropped it.
2. A donor (state 2) stays usable. Leaving the writer each time a node rejoins would move
   the writes for a second, for nothing. Reads prefer Synced nodes, because a desynced
   node can fall behind without limit, and use a donor only when no Synced node is left.
3. Errors of requests that make the monitor poll the node at once: the client's
   connection errors (2002, 2003, 2005, 2006, 2013, 2026) and the server's 1047 and 1180.
   1213 (certification conflict) says nothing about the node.
4. A node with `read_only=ON` takes no writes, whatever the account may do.
5. A member advertised with port 0 is tried on the port of the configured server that
   reported it (M6.5).

Limit, to be documented: with `wsrep_sst_method=rsync` a donor blocks its writes for the
length of a full state transfer, and the status doesn't show it. `mariabackup` doesn't.

### Phase M6.1: monitor and provider ✅ done (2026-12-30)
- `GaleraMonitor`, `DestinationGalera`, the options above, their validation and the
  `is_dynamic()` paths of the metadata monitor.
- **Exit:** unit tests cover node states, choice of the writer, failback delay and a mixed
  cluster; `failover_mode=none` behaves exactly as before.

Done, in `src/mysql_rest_service` (`collector/`):
- `GaleraSelector` (`galera_selector.{h,cc}`): the choice itself, without threads or a
  clock of its own. A node behind one that wasn't polled yet isn't chosen, so that at
  startup the first answer doesn't decide. Two clusters behind one list: the one most
  usable nodes name, the first node's in a tie.
- `GaleraMonitor` (`galera_monitor.{h,cc}`): the poll threads, `check_now()` for M6.2 and
  `wait_for()`; one statement per poll.
- `DestinationGalera` (`destination_galera.{h,cc}`): the provider. The plugin waits for
  the first round of polls when it starts; with a wait mode a caller waits up to twice
  the interval plus the timeout.
- Without `read_only_destinations` the reads go to the writer.
- `tests/galera/restd.sh` runs the daemon against the test cluster. Seen there: the writer
  is left within 1 s of its node being killed, the metadata monitor goes on on the next
  node, and the writes return 30 s after the node is back.
- Tests: `GaleraSelector*`, `GaleraMonitorTest` (26 cases); ctest 115/115 on macOS.
- Also fixed: the component tests' mock server still expected the `sql_mode` statement
  from before #32, so `RouterMrsConfig.id_mismatch` failed on `main`.

### Phase M6.2: connection pools and errors (done)
- Pools: a connection is checked when it is taken out as well, so the idle connections
  of a node that was left are dropped one by one, not all at once. The pass-through pool
  keeps its size: a connection that was lost, or is to a node that was left, is connected
  again on the node of the moment when it is taken out (before, the pool shrank until
  every request of the session was answered 429), with the account's role.
- A connection knows its provider (`CountedMySQLSession::set_destination_provider`): a
  failed connect or statement with one of the M6.0 error codes has the node polled at
  once (`DestinationProvider::report_failure`), and a reconnect goes to the node the
  provider names then.
- The first statement on a pooled connection runs again after a reconnect only when it
  could not be sent (2006). A connection lost while waiting for the answer (2013) is not
  retried with failover on: the node may have run the statement before it died.
- Answers: 503 for the node errors and when no node is usable (`NoDestinationError`);
  409 for a deadlock or certification conflict (1213), which changed nothing and may be
  sent again.
- Metadata monitor: reads with `wsrep_sync_wait=1`, so the node it moves to is not behind
  and the audit log check holds. Losing its connection makes it load the metadata again
  from the next node, as every error does; requests are served meanwhile.
- `tests/galera/service.sql` and `load.py`: a REST service on the test cluster and a
  constant load that compares the answers with the table. Seen with 4 writers and 2
  readers (MariaDB 11.8, macOS):

  | Fault | Failed requests | Lost writes |
  |---|---|---|
  | writer killed | the 4 writes in flight (503) | 0 |
  | writes move back after 30 s | none | 0 |
  | writer frozen | the 4 writes in flight, answered 503 after the 30 s read timeout | 0 |
  | writer set to `read_only` | 1 write (500), which has the node polled at once | 0 |
  | quorum lost for 12 s | all, 503, until the cluster is back | 0 |

- Limits: a request in flight on a frozen node waits for the read timeout (30 s), also
  the metadata monitor's. The pass-through pool's reconnect has no test yet (it needs a
  MariaDB Internal sign-in on the test cluster).

### Phase M6.3: reads after writes (done)
- Decision: the read connections of a cluster wait until their node has applied what the
  cluster committed before the statement (`SET SESSION wsrep_sync_wait = 1` when the
  connection is set up). On by default, off with `failover_sync_reads=0`. `asof` stays
  with Milestone 4: it needs GTIDs, this does not, and it covers every client without a
  change on its side.
- The write connections and the pass-through pool wait as well: they run reads too, and
  a node may become the writer before it has applied the last writes of the one before.
  The wait only affects reads and the start of a transaction.
- A desynced node (state 2) can fall behind without limit, and a read that waits for it
  can wait long. So with no Synced reader left the reads go to a Synced writer; a
  desynced node takes reads only when the writer is desynced as well (this refines
  M6.0's rule).
- Measured with `tests/galera/reads.py` (write a row, read it back at once, 16 writers in
  the background, readers on all three nodes, 8000 reads): without the wait 138 reads
  missed their own write, with it none; the median read went from 2.3 ms to 3.2 ms, the
  99th percentile stayed at 12.5 ms.
- Limit: a read on a node that can't catch up within the provider's
  `repl.causal_read_timeout` (30 s) fails with error 1205; these connections' read
  timeout is 35 s, so that the error arrives. Not tested against a lagging node.

### Phase M6.4: visibility, setup and docs (done)
- The log names each change of the writer and of a node's state once, with the reason
  (M6.1).
- Status: `/api/20190715/daemon/failover`, next to `/daemon/status` and behind the realm
  of the `[rest_daemon]` section (not served without that section or without a realm): the writer, and per
  node what the configuration lets it do, its state (`synced`, `desynced`, `unusable`
  with the reason, `unknown` before the first check) and whether writes and reads go to
  it now.
- `--setup --failover-nodes host[:port],...`: checks each node as the daemon will (the
  same statement and rules, `GaleraNodeStatus::query`) and that it is in the server's
  cluster, then writes both destination lists and `failover_mode=galera`. `tests/galera/restd.sh` uses it.
- README ("Galera Cluster failover"), `packaging/sample.conf`,
  `docs/mariadb-differences.md`.
- Left as it is: the endpoint is registered by the REST service plugin, which reads the
  `[rest_daemon]` section's realm, and is not in the OpenAPI document of the status API.
  Cleaner would be a registry in the status plugin that other plugins add documents to.

### Phase M6.5: finding nodes automatically (opt-in, done)
- `failover_discover_nodes=1`: the selector reads the members from the usable nodes of
  the cluster (`wsrep_incoming_addresses`, in the status statement every poll runs; no
  privilege on `mysql.wsrep_cluster_members` needed) and the monitor polls them like the
  configured ones, with a thread each that ends when the member leaves.
- Order: the configured nodes first, in their order, then the members sorted by address.
  Members take reads if the configuration has nodes for reads, and writes only when no
  configured node can; the writes return to a configured node after the failback delay.
- A member is dropped when no usable node lists it any more; a configured node never is.
  Without a usable node there is no list, and what is known stays.
- A member listed with port 0 is tried on the port of the node that lists it (M6.0).
- The same node under two addresses (configured by one, advertising another) is told by
  `wsrep_gcomm_uuid` and used once. It and a member that can't be reached are named once
  in the log, at info level, not used, and polled only every 30th interval (the selector
  says so with each poll it records).
- A member that wasn't used stays unused until a poll of its own says otherwise, and is
  polled at once when the other nodes' answers would let it be used: its status may be
  30 intervals old. Its member list isn't read either.
- The configured nodes decide which cluster is the one (M6.1); the members only when no
  configured node is usable. Which members are found depends on the order of the polls,
  and two daemons must not decide differently.
- A node that lists `AUTO` for a member couldn't work out the address: skipped.
- A member found a moment ago and not polled yet holds up the choice of a new writer
  like a configured node at startup, for the check timeout at most: passing it would
  move the writes twice. A request waits for that answer (M6.6).
- The list isn't stored. The status endpoint marks the members (`"discovered": true`).
- Seen on the test cluster: with the container names advertised (the default there) no
  member is reachable from the host and the requests are not affected. With
  `ADVERTISE_PUBLISHED=1 cluster.sh up` and one configured node, the other two are found
  and take reads; the configured node killed, the writes move to a member (the 4 writes
  in flight fail); a member stopped, it is dropped.
- Seen there too, and due to M6.3, not to this phase: while the cluster decides that a
  killed member is gone (5 s), reads wait like writes; those with a time limit of 2 s
  were answered 504.
- Limit: nodes that advertise port 0 and are configured with different ports (published
  container ports) give one guess per port, none of them usable.
- Tests: `GaleraDiscovery*` (12 cases).

### Phase M6.6: follow-ups (done)
- A request that finds no node waits while a node hasn't been polled yet (the daemon
  starts, a member was just found): until that node answers, which the check timeout
  bounds as a rule (twice the check interval and timeout at the very most). It fails at once
  when every node has answered and none can be used: no queue of waiting requests
  while the cluster is down.
- One node under two addresses is used once, also when both are configured (its name
  and its IP): the first in the lists is the node, the second is named in the log
  (warning) and in the status endpoint, and takes over when the first stops answering.
  It has one vote for the cluster (M6.1). A configured second address stays in use
  for what the first isn't listed for (the name for writes, the IP for reads).
- `/daemon/failover` is in the OpenAPI document. The handler stays in the REST service
  plugin, which owns the monitor; the `rest_daemon` plugin gives the realm.
- One check for a pooled connection that can be handed out again, for both pools; one
  constant for the default port; the monitor's state is one value; the metadata
  monitor leaves the sync wait to the pool when `failover_sync_reads` sets it.
- Not changed: outside failover mode a statement is still sent again after 2013 on the
  first use of a pooled connection, as upstream does. It can run twice; 2006-only (the
  failover rule) would be safe but answers 503 where it works today. To decide.
- Not shared: `--failover-nodes` and the plugin's destination lists are parsed by
  different rules (TCP only and blanks skipped; sockets allowed and blanks refused).

### Tests
- Unit tests with scripted node states, and component tests with several
  `mysql_server_mock` processes: no cluster needed.
- Failover tests on a real three-node cluster (`tests/galera/cluster.sh`, Docker; the
  nodes listen on 127.0.0.1:13301..13303). Started by hand, to keep the CI time down.

## Milestones 4 and 7: a primary with replicas (draft, 2026-12-30)

Two parts that need each other. Milestone 4: a read waits on its node for the GTID of
the client's last write (`$asof`), as upstream did on MySQL. Milestone 7: the daemon's
connections follow a primary with asynchronous replicas (`failover_mode=replication`):
writes to the primary, reads to the replicas.

Galera needs neither: `failover_sync_reads` (M6.3) makes every read wait, without a
GTID. `$asof` there would only spare the reads that follow no write that wait; not
planned.

### What is there
- Upstream's flow is in the tree, parked: a write's answer carries `_metadata.gtid`
  (from the session tracker), a read takes `{"$asof": "<gtid>"}` in its filter, the
  `GtidManager` remembers per node what it has seen so that most reads need no wait, the
  read waits on a reader and moves to the writer when the wait times out
  (`QueryRetryOnRO`). Options per service/schema/object: `query.wait`, `query.embedWait`;
  global: `gtid.cache.enable`, `gtid.cache.refreshRate`, `gtid.cache.refreshWhenIncreasesBy`.
- All of it speaks MySQL: `session_track_gtids`, `gtid_executed`,
  `WAIT_FOR_EXECUTED_GTID_SET`, `GTID_SUBSET`, GTIDs as `uuid:interval`. On MariaDB the
  session tracker is not asked for, and `$asof` is refused with a 400.
- The SDKs and the shell send `$asof` when `readOwnWrites` is set; their side is the
  open point "unverified on MariaDB" of those repositories. The wire format stays:
  a string in `_metadata.gtid`, the same string back in `$asof`.

### MariaDB's side (seen in M7.0 on MariaDB 11.8, `tests/replication/`)
- A GTID is `domain-server-sequence`; a position is one GTID per domain. Within a
  domain the sequence alone orders: `MASTER_GTID_WAIT('0-9-2')` is true on a node at
  `0-1-5`, and after a promotion the new primary goes on at `0-2-8` after `0-1-7`.
- The session's last write is `@@last_gtid`, and `session_track_system_variables`
  takes `last_gtid`: the answer of a write can carry it without a statement more.
- `MASTER_GTID_WAIT(gtid, timeout)` on a replica: 0 when it is there, -1 at the
  timeout, also for a replica that applies late (`MASTER_DELAY`); -1 at once with
  timeout 0. Garbage is error 1941.
- **On the primary it is -1 for the primary's own writes**: it looks at
  `gtid_slave_pos`, which a primary doesn't move. A promoted replica has both
  (`gtid_slave_pos=0-1-7`, `gtid_binlog_pos=0-2-8`). `@@gtid_current_pos` is right on
  every node. So: on the writer no wait, on any node "is it there" by comparing with
  `@@gtid_current_pos`.
- What an account without privileges sees: `@@read_only`, the three positions, and
  the status `Slave_running` (ON: both threads run and the primary is connected) and
  `Slaves_running` (the count of configured, started replications). `SHOW REPLICA
  STATUS` and `information_schema.SLAVE_STATUS` need `REPLICA MONITOR`: no
  `Seconds_Behind_Master` for the daemon's accounts.
  - replica, fine: `read_only=1 Slave_running=ON Slaves_running=1`
  - replica, stopped or broken: `Slave_running=OFF Slaves_running=0`
  - replica, its primary gone: `Slave_running=OFF Slaves_running=1`. At once when
    the primary is killed; when it is cut off the network (`partition`), `Slave_running`
    stays ON for `slave_net_timeout` (60 s by default) first: it is no proof that a
    replica still gets its primary's writes.
  - primary: `read_only=0 Slaves_running=0`, `Slaves_connected` counts its replicas
- A write on a replica is 1290 for an account without `READ_ONLY ADMIN`; root writes
  there, and breaks the replica.
- **An old primary that comes back is a second primary** (`read_only=0`, at its old
  position) until someone makes it a replica. It is the first in the configured order
  as often as not: the order must not decide.
- Galera without the binary log (the test cluster) has no GTIDs: `last_gtid` is empty,
  `MASTER_GTID_WAIT` is -1. Answers carry no GTID there, and `$asof` isn't needed
  (M6.3).

### Design
- **GTIDs:** a MariaDB `Gtid` and position next to the MySQL classes of `gtid.h`, which
  go; the `GtidManager` keeps a position per node (the highest sequence per domain).
  "Is it there" is a comparison, a wait is `MASTER_GTID_WAIT`.
- **Monitor:** the poll threads, the snapshot and the provider of Milestone 6 stay; what
  a poll asks and how a node is chosen is the mode's. Galera: as it is. Replication:
  - writer: the node that is not read-only and replicates from nobody. It stays the
    writer while it is one: a second such node (an old primary that came back) is
    named in the log as an error and not used. With no writer yet and several
    candidates: the one with the most replicas connected, then the highest position,
    then the configured order. None: no writes.
    A node that replicates and is not read-only (a replica restarted without
    `read_only` in its configuration) is a replica: it takes reads, no writes.
  - readers: the replicas that replicate (`Slave_running`) and are not behind by more
    than `failover_max_replica_lag`; when there is none, every replica that answers
    (their primary is gone: old data is what there is), then the primary.
  - lag: the daemon's accounts can't read `Seconds_Behind_Master`. The monitor polls
    the writer's position anyway: a replica is behind by the age of the oldest of
    those positions it has not reached, to the poll interval's precision (M7.2).
  - The daemon follows a promotion, it doesn't make one: that is the job of whoever
    runs the servers (MaxScale, a script, a person).
- **Reads after writes:** `$asof` (Milestone 4). Without it a read from a replica may
  miss the client's last write; `failover_max_replica_lag` bounds by how much.
- **Pools, errors, status endpoint, setup:** as Milestone 6. A write on a node that
  turned replica fails with 1290, which already asks for a poll (M6.2).

### Configuration (proposed)
| Option | Meaning |
|---|---|
| `failover_mode` | adds `replication` |
| `failover_max_replica_lag` | seconds a replica may be behind and still take reads (default 10; 0: any) |

The other `failover_*` options apply as they are; `failover_sync_reads` and
`failover_discover_nodes` are Galera's and refused with `replication`.

### Phases, each on a branch of its own
- **M7.0 spike (done):** a primary with two replicas in Docker (`tests/replication/
  cluster.sh`: up, down, status, sql, kill, promote, replicate, readonly, delay,
  replication stop/start, partition, heal, rejoin), and what the statements above
  answer. Its servers start read-only; `readonly <n> off` on a primary that came back
  makes the second primary of the finding above.
- **M4.1 GTIDs of MariaDB and `$asof` (done, one branch):**
  - `Gtid` and `GtidSet` of `gtid.h` are MariaDB's (a position: the highest sequence of
    a domain); the `GtidManager` is upstream's, on them.
  - Connections for writes ask for `last_gtid` in `session_track_system_variables`,
    and a write's answer carries it as `_metadata.gtid`. No binary log: no GTID.
  - `$asof` takes one valid GTID (else 400). A read looks at the node's position
    (cached per node), then waits with `MASTER_GTID_WAIT` for `sqlQuery.wait` seconds,
    but only on a node that replicates; then it moves to the writer, as upstream did.
    A GTID no node has is a 400 after the wait on the reader.
  - `sqlQuery.embedWait` is accepted and without effect: `MASTER_GTID_WAIT` inside the
    statement would be wrong on a primary.
  - Seen on `tests/replication` (`asof.py`): replicas in step, 1 of 300 reads missed
    its write without `$asof`, none with it (median 1.4 and 2.9 ms); replicas 1 s
    late, 20 of 20 against none (the reads then take the wait of 1 s and run on the
    primary).
  - Unit tests: `Gtid*`, `GtidSet*`, `GtidManagerTest*`. The MTR tests of upstream for
    this need an InnoDB Cluster and stay disabled.
- **M7.1 monitor (done):** `failover_mode=replication`.
  - `FailoverMonitor` and `DestinationFailover` (renamed: no longer Galera's alone)
    drive a `FailoverSelector`: `GaleraSelector` as it was, `ReplicationSelector` new.
    A poll is one statement that needs no privilege (`ReplicationNodeStatus`).
  - The selector's rules as designed, and two more that the tests asked for:
    - The first writer is chosen once every node has answered or failed to: the first
      primary to answer may be an old one.
    - A primary that no node replicates from and that lacks transactions another node
      has takes no writes: an old primary that is back while the primary is away.
      (Sequence numbers decide, as everywhere: an old primary with unreplicated writes
      of its own can look newer. Then the one with replicas wins, or nobody.)
  - The monitor hands each polled position to the `$asof` cache (`GtidManager`), so a
    node that lost transactions isn't trusted for `gtid.cache.refreshRate`.
  - Review: a writer that no node replicates from gives the writes to a primary that
    has replicas (an old primary that was chosen while the primary didn't answer).
    Two things the polls can't tell, now requirements for the docs of M7.2: a replica
    is `read_only` (one that isn't, with its replication stopped or broken, answers as
    a primary does), and it uses the default replication connection (`Slave_running`
    says nothing of a named one; such a replica takes reads only when no other
    replicates. The wait of `$asof` counts named connections too).
  - `failover_sync_reads` and `failover_discover_nodes` are refused with `replication`.
  - A write refused by `read_only` (1290) is a 503, in every mode: it was a 500.
  - Unit tests: `ReplicationSelectorTest*`, `ReplicationMonitorTest*`.
  - Live (`tests/replication`, `restd.sh start failover`, load of 4 writers and 2
    readers): a promotion under load lost no write, 76 writes got a 503 in the 60 ms
    between "old primary read-only" and "new primary writable"; primary killed, replica
    promoted 8 s later, old primary back, made a second primary, then a replica: no
    write lost, 503 for writes while there was no primary, reads went on, the second
    primary was named as an error and not used.
  - Seen there, not the failover's: when the metadata refresh fails (no primary) and
    works again, the metadata monitor starts over and removes and adds every URL
    handler; a request in that millisecond is a 404 (two in that run). Fixed in M7.3.
- **M7.2 lag, promotion, visibility, setup, docs (done):**
  - `failover_max_replica_lag` (default 10 s, 0: any; refused without
    `failover_mode=replication`). The selector keeps the writer's positions of the last
    `max_lag`, each with the time a poll first returned it, and one older: a replica is
    behind by the age of the oldest of them it hasn't reached. A replica that trails by
    a poll all the time is not behind; one that lacks the last transaction of a writer
    that has been idle for an hour is, by that hour.
  - A request waits through a promotion: when the writer answers and is no primary
    any more, the snapshot says `awaiting_writer` for the monitor's `max_wait()`, and
    the provider waits for the new writer instead of failing at once. Not when the
    writer died: nobody promotes a replica that fast, and the requests would only pile
    up.
  - Status endpoint: `position` and `lagSeconds` per node, the states of this mode in
    the OpenAPI document.
  - `--setup --failover-nodes` finds the mode: `@@wsrep_on` says Galera (not the wsrep
    status: a server built with Galera has it, "Disconnected", without a cluster),
    else the server must be a primary and the nodes its replicas.
  - README ("Failover for a primary with replicas", with what the servers have to be
    like), sample configuration.
  - Review: the lag is measured at the replica's own poll, not at the poll that came
    last (with a check interval above the limit, the wait between polls counted as
    lag); a replica that is behind stays so while it doesn't answer or its
    replication is stopped, only a primary loses the verdict; the limit is at most a
    year (more is a configuration error: it overflowed the clock's unit).
  - Unit tests: `ReplicationLagTest*`, `ReplicationMonitorTest.a_write_waits_through_a_promotion`.
  - Live (`restd.sh setup <n> failover`): a promotion under load: 2 writes of 1734
    answered 503 (those running on the old primary as it became read-only, error
    1290; 76 and 117 before the wait), none lost. A replica delayed by 30 s: named as
    behind after 10 s and out of the readers, back 4 s after the delay was removed.
  - Simplify pass: a replica that lacks even the oldest position known of the writer
    (after the daemon's start, after a promotion) keeps the verdict it had, and so
    does every replica while there is no writer: a promotion doesn't bring a replica
    that is far behind back into the readers. The positions are kept at most 128 to
    the limit. One `is_wsrep_on()` for the setup and the metadata monitor; the setup
    says which mode it found.
- **M7.4 Galera with one writable node (done):** found on the first real
  cluster (three nodes on three hosts, deployed by the shell's dba tools, which
  keep `read_only=ON` on all nodes but the writer).
  - Moving the writes there is "old writer read-only, then the new one
    writable". Galera mode answered every write in between 503 (239 in a gap of
    1.3 s); now the snapshot says `awaiting_writer` for as long as replication
    mode waits for a promotion, when the writer is in service and turns
    read-only and no other node is writable. With every node writable nothing
    changes: the next one takes over at once.
  - Measured there under load (4 writers, 2 readers, about 100 ms to the
    servers): writer killed, 503 for the 43 s until another node was made
    writable, followed within a second, one read 504 while the cluster dropped
    the node, nothing lost; three switches with gaps of 20 ms, 3.2 s and 17 ms:
    3 writes answered 503, each a COMMIT the old writer refused (not run again:
    the request had changed rows), nothing lost.
  - Discovery there: one node configured, `failover_discover_nodes=1`: the
    other two were found by the addresses they advertise and used, the writes
    went to a discovered node (the writable one); 1149 writes, none lost.
  - Review: no wait when no other usable node may take the writes (one
    configured write node, no discovery), and a running wait ends when no
    usable node for writes is left (quorum lost meanwhile).
  - Simplify: the wait (how long, until when, over once there is a writer)
    is the selector base's, for both modes; each mode keeps only its rule for
    when the writer stepped down. One wording in the log for both: "waiting
    for the new writer".
  - Not taken (both modes): a waiting request sees the new writer at that
    node's next poll, up to one check interval later; polling the write nodes
    faster while a writer is awaited would shorten that.
  - Not taken: running a request again whose COMMIT was refused with 1290. The
    server rolls the transaction back, but a table without transactions in the
    same request would keep its rows.
- **M7.3 follow-ups (done):**
  - No 404 while the metadata is applied: an endpoint that gets its entry again
    (any change of it, and every entry when the monitor starts over after a refresh
    that failed) registers its new URL handlers before it drops the old ones. The
    HTTP server takes two handlers on a path and removes a handler by itself, not
    by its path; upstream dropped the old ones first ("for a small window there is
    no handler"). The directory index of a content set, which the content files
    register, stays until they have (`EndpointBase::keep_through_update`).
  - A write that a read-only server refuses (1290) while the writes follow a
    failover runs once more, on the server that takes the writes now
    (`RestRequestHandler`, around the handler's call; the request's body is kept
    for it). Only for a handler whose writes are one transaction
    (`RestHandler::writes_in_one_transaction()`: the table handler; not a
    procedure, a function or a script, whose statements may each commit by
    themselves), and only when the refused statement was the request's first that
    changed rows (`collector::WriteRefused`, which the connection throws when none
    did since it left its pool): a request on tables of an engine without
    transactions that had written a row keeps its 503. The second run waits until the monitor has polled the
    server that refused (`FailoverMonitor::wait_for_checks()`), or it would get a
    connection to the same one. Refused again, for other handlers, or without
    failover: 503 as before.
  - A promotion is logged as "takes no writes any more, waiting for the new
    primary"; "no node can take writes" is an error only when none came in the
    time requests wait.
  - `--setup --failover-mode galera|replication`, for what asking the server
    doesn't tell (a Galera node's asynchronous replicas).
  - With a lag limit a replica whose `Slave_running` is OFF is measured like the
    others and takes reads while it keeps up: a named replication connection is
    no requirement any more. Without a limit it comes last, as before.
  - `@@log_bin` and `@@gtid_strict_mode` are polled; a server that may take the
    writes without the binary log, and any server without strict mode, is named in
    the log once and used all the same. `@@wsrep_on` is not: a Galera node with
    asynchronous replicas is a setup this mode serves.
  - Unit tests: `EndpointHandlerReplacementTest*`,
    `HttpRequestRouterDirectMatchTest.a_successor_on_the_same_path`,
    `ReplicationLagTest.a_replica_over_a_named_connection_takes_reads`.
  - Live: a promotion under load, then the primary killed and another promoted
    8 s later: no write failed in the promotion (2 before; none in six more
    promotions), none lost, no 404
    (2 before) after the metadata refresh failed and worked again; 503 for the
    writes while there was no primary.
  - Simplify pass: the run-again per handler and its wait (above; it ran for every
    handler, and at once); `--failover-mode` in any case; the setup prints the
    settings' warnings the daemon would log; a replica is measured when
    `Slaves_running` says it is one.
  - Review: a replica over a named connection keeps what was known of it while
    there is no writer (it fell back among the replicas of last resort, and one
    that was behind took reads again); the wait for the monitor is for a poll that
    began after the report, and only for the server that takes the writes; the
    run-again asks the connection whether the request had written (tables without
    transactions). Live after it: three promotions under load, 6 writes run
    again, none failed, none lost, none stored twice. The connection's part has no
    unit test.
  - Not taken from the reviews: one place in `EndpointBase` that holds every
    handler an update retires, instead of the endpoints each keeping theirs (a
    larger change of upstream's classes). Seen there, upstream's: the redirect of
    a database object that is its schema's directory index is dropped right after
    it is created (`DbObjectEndpoint::activate_public` adds it to the list that
    `OptionEndpoint::update` then empties).
  - Left as it is: a poll replaces what the daemon remembers of a node's GTIDs,
    also when a request noted a newer one a moment ago (one position query more);
    replacing is what corrects a node that lost transactions.

### Not in the daemon
The SDKs' and the shell's `readOwnWrites` on MariaDB (their repositories); promoting
a replica.

## Milestone 8: HTTP/2 streams (done, 2026-12-31)

Asked for by the user: a long-running request should occupy only its own
stream of an HTTP/2 connection, not the connection.

### What was there

- libcno speaks HTTP/2, but the server never let a client choose it: no ALPN,
  and the prior-knowledge preface was refused.
- A request ran to its end on the I/O thread of its connection, inside
  libcno's callback. Streams would have been served one after the other, and
  a slow request held up every connection of that thread.

### What was built (`wip/http2-multiplexing`)

- **Choosing HTTP/2:** ALPN `h2` over TLS, the preface without TLS
  (`ServerConnection::consume()` looks at the first bytes; libcno starts once
  the version is known). `Upgrade: h2c` stays off, as libcno advises.
- **Request threads:** `RequestThreadPool` runs the handlers
  (`request_threads`, default twice the I/O threads, at least 8). Only the
  I/O thread uses libcno: a response from another thread is queued and
  written by a function posted to the I/O thread.
- **Lifetime:** a request is shared between its connection and its handler's
  thread, and reaches the connection through a `ConnectionLink` that the
  connection leaves when it goes. A response for a connection or a stream
  that is gone is dropped; a request whose stream ended before its handler
  started isn't run.
- **HTTP/1.1** keeps one request at a time: nothing is read while a request
  is with its handler (libcno's stream limit is 1, it stops at a pipelined
  request), and reading goes on after the response.
- **Flow control:** what the client's window doesn't take of a response body
  is kept with the stream and written on `on_flow_increase`.
- **Limits:** `http2_max_concurrent_streams` (100) is announced, and it also
  bounds the requests of a connection that are with their handlers: a client
  that resets its streams at once gets 503 beyond it.
- **A request refused on an HTTP/2 connection** (body too large, bad headers,
  unknown method) loses its stream, not the connection. So does one whose
  response can't be written (the stream is reset), and one whose handler
  throws (500), with or without request threads.
- **Memory:** the request bodies of one HTTP/2 connection together stay under
  four times `max_request_body_size` (`kHttp2RequestBodyBudgetFactor`), 503
  beyond it. Without it a connection could hold one full body per stream
  before any handler or authentication ran.
- **Shutdown:** `ServerConnection::stop()` sends GOAWAY, refuses the
  requests that are not complete (REFUSED_STREAM) and closes when the last
  stream is gone and its output is sent. The close must not cancel the
  socket while the response is being sent: found live, the unit test's
  socket did not cancel sends until then. The base connection's `stop()`
  now waits for the output, for HTTP/1.1 too. `Server::stop()` closes what
  is still open after 30 seconds (a client that never reads).
- **Response memory:** what is written and not sent plus what waits for the
  client's window stays under four times `max_response_body_size` per
  HTTP/2 connection (`kHttp2ResponseBodyBudgetFactor`); a response that
  would go over it becomes 503, and no new request is run for a client
  that is over it already.
- **Requests that can't take long** run on the I/O thread: a handler says
  so per request (`RequestHandler::handle_if_quick()`), and the router's
  `route_or_defer()` handles the request or returns what a request thread
  runs. Quick are a static file up to 256 KiB and an unknown path, both
  only without a realm (a password hash is computed). The 6-byte static
  file is back at 52,000 requests a second, as with `request_threads=0`.
  No REST handler is quick; `HandlerString` and `HandlerRedirection`
  without authentication could be.
- **The host of a request** stays the header `:authority` for both versions,
  as libcno hands it on and as the request router and OAuth2 read it.
- **libcno, changed:** a WINDOW_UPDATE or RST_STREAM for a stream that has
  ended is ignored, as RFC 9113 5.1 says; libcno closed the connection with a
  protocol error unless the stream was one of the last ten it had reset.
  And `read4()` shifts unsigned values: a frame whose first length byte is
  128 or more was undefined behaviour (found by the fuzzers within a minute
  of their first HTTP/2 seeds). HPACK's multi-byte integer is read as
  `size_t`: as `unsigned long` its shift was undefined on Windows.

### Measured (macOS, the Docker Galera cluster of `tests/galera`)

- One HTTP/2 connection over TLS, a function that sleeps 3 s and five reads:
  the reads were answered after 6 ms, the function after 3.0 s. With
  `request_threads=0` the reads waited 3.0 s too.
- Twenty parallel downloads of 3 MB on one connection: all complete.
- A static file of 6 bytes over HTTP/1.1 keep-alive, 16 clients: 39,000
  requests a second with the request threads, 53,000 with
  `request_threads=0`. The hand-over to another thread costs about a quarter
  of the peak for requests that do nothing; a request that asks the database
  takes a millisecond or more.

### Not done

- `Upgrade: h2c`, server push, priorities, trailers of a response.
- The TLS requirements of RFC 9113 9.2 (TLS 1.2 cipher block list) are not
  checked for an HTTP/2 connection.
- A handler that runs can't be stopped when its client goes; its response is
  dropped.
- A lingering close: the server closes a stopped connection when its output
  is sent, without waiting for the client to close. What the client sends
  in that moment (a WINDOW_UPDATE) can make the TCP stack reset the
  connection before the client has read the end of its response. Not seen
  in the live runs (2 MB responses over loopback).
- The 30 seconds the server gives its connections at a stop
  (`kStopGracePeriod`) are not an option. An HTTP/1.1 request that is with
  its handler is still waited for after them, as before.
- Linux and Windows builds were only run by CI.

## Milestone 9: the response cache as the normal path for reads (started 2027-01-01)

Goal: a read that needs no fresh data is answered from the endpoint
response cache, on the I/O thread, at the speed restd had before the request
threads; a client still sees its own writes.

### What was there

- The cache is per endpoint and opt-in (`result.cacheTimeToLive`); entries
  end by time only. Writes clear nothing.
- A cache hit goes to a request thread like every REST request: 40,000
  requests a second against 52,000 with `request_threads=0` (debug build,
  macOS, 16 keep-alive clients). A read with one query: 9,700 against 10,100.
- A hit takes a database connection from the pool before it looks in the
  cache.
- The key is the path and query (and the owner, with row ownership), not the
  `Accept` variant that decides whether big integers are strings.
- The cache holds 1 MB in all by default.

### Decisions (with the user, 2027-01-01)

- **One rule for staleness:** a cached answer is at most the endpoint's
  time-to-live old, on every daemon. No invalidation between daemons: they
  share no channel but the database, which cannot notify; polling gives what
  a short time-to-live gives.
- **No invalidation by table or endpoint either:** what a nested view reads
  is known, what SQL views, procedures and functions read and write is not;
  and a daemon that reads from a replica would fill the entry again with the
  old row.
- **A writer sees its own writes through its session:** after a write through
  a daemon, the reads of that REST session skip the cache for one
  time-to-live (always, for an endpoint whose answers do not expire); the
  fresh answer replaces the entry. Relies on the sticky load balancing OAuth2 needs anyway, and fails
  soft on another daemon.
  - The reads wait on their server for the write's GTID, as one with
    `$asof` does, and run where the writes go only if the server doesn't get
    there within `sqlQuery.wait`: the primary takes no reads for this.
    Unlike `$asof` the wait never fails a request, and a `$asof` of the
    client goes first. (A
    first version sent them to the write connection; the user, 2027-01-01:
    that loads the primary.) Without a GTID (no binary log, a write under
    way) the read skips the cache and waits for nothing. With
    `failover_sync_reads` (Galera) no read waits for a GTID: each waits for
    the cluster anyway.
- **A daemon always has its write connection** (`read_write_destinations` is
  required), so every daemon can take the write and remember it.
- **The time-to-live does not follow the replication lag:** caching less when
  a replica is behind loads it more, caching more makes old data older.
- **The default comes from the tooling:** the extension and the shell plugin
  write a short `cacheTimeToLive` (1 to 2 s) into new table and view
  endpoints; never for procedures, functions and scripts, whose cached call
  is not executed. Existing services keep their behaviour.
- The SDKs' `readOwnWrites` stays the guarantee across daemons.

### Steps

1. **The cache is safe and big enough:** the `Accept` variant is part of
   the key; the default size goes up; an answer written for a key that exists
   replaces the entry.
2. **Cache hits on the I/O thread:** `RestRequestHandler::handle_if_quick()`
   answers a GET of an endpoint with a cache and without authentication when
   the entry is there, and leaves everything else to the request threads. The
   lookup comes before the database connection is taken. Endpoints with
   authentication follow when the check of a session is known not to reach
   the database (a stale user is reloaded there today).
3. **The writer's session skips the cache** (above). Sessions only: a public
   endpoint has none, and the peer address stands for many users behind a
   load balancer. A POST, PUT or DELETE of a data endpoint counts as a write,
   whatever it calls (a sign-in does not);
   a GET of a procedure or function does not. Only endpoints with a cache are
   concerned: a read of an endpoint without one goes to a replica as before
   and waits for nothing.
4. **Tooling** (other repositories): the default time-to-live for new table
   and view endpoints, and the rule in the endpoint dialog and the SDK
   documentation.

## Open point: ids and names shared with the shell and plugins (review later)

Collected in M3.5 (2026-10-13) from the shell's and plugins' `main`; each needs a decision or
a change on their side, coordinated with the daemon:
- **`vendorId` in `/authApps`** stays `0x…` (M3.5 decision): the TS/Python SDKs
  (`MrsBaseClasses.ts:1571`, `mrs_base_classes.py:2291`, their tests) and `mrs_notes`'
  WelcomePage compare `"0x3000…"`, any other value silently falls back to the
  MariaDB-internal login. The shell's rule is UUID text for ids in JSON: switch together
  with the SDKs (or after they accept both forms).
- **The examples** are 4.x leftovers: `mrs_notes` (`BINARY(16)` owner columns and
  `IN user_id BINARY(16)` procedures, `0x…` ids in `mrsNotes.mrs.json`, a 4.0 REST schema
  dump nothing in 5.0 loads, and `mrs_notes.sql` fails on MariaDB at the view `notes_all`:
  MySQL's six-argument `REGEXP_REPLACE` and ICU's nested set `[^[[:alnum:]]]`; the MariaDB
  form `REGEXP_REPLACE(REGEXP_REPLACE(…, '[^[:alnum:]]', ' '), '[[:space:]]+', ' ')` deploys
  on 13.2) and `mrs_scripts`
  (grants on `mysql_rest_service_metadata`, `WHERE id = UNHEX(?)`, which no longer matches
  the UUID text `getCurrentMrsUserId()` returns since M3.5). Likely to move to `UUID`
  (user to confirm on the plugins' side); then a `UUID`-owner variant of the live test
  `row_owner_root`. The daemon handles both owner types (`BINARY(16)` = `UUID` in
  `IN`/joins; routine ownership binds `X'…'`, which fills either parameter type).
- **Custom auth procedure** (`rest_object.auth_stored_procedure`): the shell's docs say
  `IN user_id BINARY(16)`, an open point there too; the daemon loads the column but never
  calls it (upstream neither), so nothing to align until it is implemented.
- **Status variables**: the OPTIONS counter is named `kEntityCounterHttpRequestOptions`
  in the daemon and in the schema's fallback list (an upstream slip); rename on both
  sides together. The shell notes that `rest_daemon_status_downsample()` splices the names
  into SQL unchecked (hardening on the shell side).
- **Shell docs** still show `0x…` vendor ids (`python-client-api.md`,
  `typescript-client-api.md`); they follow the `vendorId` decision.
- **Product name**: "MariaDB REST Daemon", as the shell, the schema comments and the landing
  page (decided 2026-10-15; see "Rebranding round").
- Kept as is, matching the shell's docs: the session cookie names
  `session_<32 hex digits of the auth app id>`; JWT `user_id`/`iss` hex (internal).

## Rebranding round (started 2026-10-15)

What a user still sees as MySQL / Router / MRS / Oracle, and the plan to remove it. Scope:
user-visible parts only (help screens, messages, configuration, generated files, packages,
docs); internal namespaces, directories, include paths and CMake target names stay.

Decisions (2026-10-15): product name **MariaDB REST Daemon**; the help-screen banner worded
as MariaDB Shell's welcome banner ("Copyright (c) <first year>, <year>, Oracle, MariaDB plc
and others."); the configuration section and its `mysql_*` keys are renamed; package vendor
and contact as the shell's ("MariaDB Corporation <info@mariadb.com>"); the "Router" term goes
from everything user-visible; changes that touch the shell or the plugins are made in sync
with those repositories.

### Phase R1: text only, no compatibility impact ✅ done (2026-10-15)
- `cmake/settings.cmake`: product name, package summary/description, vendor, contact.
- The banner (`compat/include/mrsd/copyright_notice.h`, `MRSD_WELCOME_COPYRIGHT_NOTICE`) in
  the four help screens; `--help` wording ("MariaDB server", plugin-info's examples).
- Messages: `mysql_session.cc` ("Error executing query", "Error connecting to the MariaDB
  server at", reaching REST clients in the `what` field of error bodies),
  `bootstrap_mysql_account.cc`, the SCRAM handler's name ("MRS vendor authentication
  application"), the AppArmor hint, `main.cc`, systemd `STATUS`, the thread name, the HTTP
  client's User-Agent (`mariadb-restd/<version>`).
- Generated certificates: CN/issuer `MariaDB_REST_Daemon_Auto_Generated_*` (new deployments).
- `LICENSE` (was `LICENSE.router`, header as the shell's `LICENSE`); `README.router` and
  `MRS_README.router` dropped; README and release notes.
- "MRS scripts" stays: it is the shell's name for the feature.

### Phase R2: names with compatibility impact (in sync with the plugins) ✅ done (2026-10-15)
- `[mysql_rest_service]` → `[mariadb_rest_service]`: the section, the plugin file
  (`mariadb_rest_service.so`, `OUTPUT_NAME`; the CMake target keeps its name), the
  descriptor symbol, the log domain and the metadata log sink. The daemon renames an old
  section on loading (`MySQLRouter::rename_deprecated_sections`: options copied, the
  `library` default and the `[logger]` `sinks` entry follow) with a deprecation warning.
- The keys lose the `mysql_` prefix: `metadata_user`, `data_user` (as `--setup`'s
  `--metadata-account`/`--data-account`), `read_write_destinations`,
  `read_only_destinations`, `ssl_mode`, `ssl_ca`, `ssl_capath`, `ssl_crl`, `ssl_crlpath`,
  `ssl_curves`, `ssl_cipher`, `tls_version`. The old names stay in the supported list and
  are read with a warning (`PluginConfig`); `--setup --force` reads an old deployment's
  names too.
- `ROUTER_PID` → `MARIADB_RESTD_PID` (both read, the old one with a warning; `start.sh`/
  `start.ps1` write the new one); `router-key.pem`/`router-cert.pem` → `restd-key.pem`/
  `restd-cert.pem` (new deployments; existing configurations name the paths).
- `[rest_router]` → `[rest_daemon]` (plugin `rest_daemon.so`, `/api/20190715/daemon/status`,
  OpenAPI `DaemonStatus`); no deprecated alias (optional plugin, the shell and plugins
  don't use it).
- Plugins (`mariadb-shell-plugins`, same round): `restd.py` reads `[mariadb_rest_service]`
  or `[mysql_rest_service]`, `metadata_user`/`data_user` or the old keys (deployments
  written by restd 26.10.0 keep the old names), and sets both `MARIADB_RESTD_PID` and
  `ROUTER_PID`; its unit test's fake daemon and `rest.md` follow.
- Kept (the shell's own terms, not Router/MySQL branding): "MRS scripts", the log domains
  `mrs_*`, the OpenAPI security scheme `mrs_login`, the `rest_daemon.attributes` keys
  `mrs_metadata_accounts`/`mrs_data_accounts`.
- The old names are removed in the next major release.

### Phase R3: package file names ✅ done (2026-10-15)
- The shared libraries are `librestd_*`: `librestd` (Windows `restd_lib.dll`),
  `librestd_harness`, `librestd_harness_stdx`, `librestd_harness_tls`, `librestd_http`,
  `librestd_http_auth_backend`, `librestd_http_auth_realm`, `librestd_http_client`,
  `librestd_http_server`, `librestd_io_component`, `librestd_client` (was
  `libmysqlrouter_mysql`), `librestd_utils` (CMake `OUTPUT_NAME`s; the targets keep their
  names). The plugin `router_openssl` is `restd_openssl` (its name is in the other plugins'
  requires lists). The rpm requires-exclude list follows.

### Verification
Per phase: unit and component tests, the MRS suite (re-record only the results whose
output changed), the smoke test, a release build checked with `verify_package.sh`; for R2
also the plugins' tests against the new daemon.

## Open point: JSON columns on MariaDB (review after Milestone 3)

MariaDB's `JSON` is a `longtext` with a column-level `json_valid` check, and the 4.1.6
metadata schema records it as `longtext` (`COLUMN_TYPE`). The daemon then writes a JSON
*string* value unquoted and the check rejects it (arrays, objects, numbers, `null` and
reads work; see docs/mariadb-differences.md; the live tests `DatabaseQueryPut/Post.special_types`
fail on it). Candidate fixes:
- metadata schema (preferred): `table_columns_with_references` reports `json` when the
  column has `CHECK_CONSTRAINTS` `LEVEL='Column'`, `CONSTRAINT_NAME=<column>`,
  `CHECK_CLAUSE='json_valid(`<column>`)'`; plus the shell's fallback `query_plain_columns()`.
  Done in the shell and plugins together; view columns and objects created earlier
  (datatype stored in `db_column`) aren't covered;
- daemon: detect the same constraint when an object loads.
Review once the 5.0.0 schema (Milestone 3) is in, against that schema.

## Target repository layout

```
mrsd/
  CMakeLists.txt            top-level build
  cmake/                    build helpers (replacements for server macros)
  compat/                   replacements for client-library internals, Connector/C gaps
  extra/
    mysql-internals/        vendored header-only server headers
    rapidjson/  libcno/     vendored third-party
  src/                      router/src modules (same names as upstream)
    mrsd/                   new front end (main, config, Windows service)
  tests/                    helpers, component, mrs, mrs_client, data/ssl
  packaging/
  docs/                     PLAN.md, PROGRESS.md, inventories
  tools/analysis/           dependency analysis scripts
```

## Risks

| Risk | Status / mitigation |
|---|---|
| Stock client library lacks symbols Router needs | **Resolved in Phase 0:** 10 internal symbols, replaced by `compat/` |
| JIT library per platform | **Resolved:** the builder provides it through `MRS_JIT_EXECUTOR_LIB` (lib + headers); each platform's CI needs its own build of it |
| Windows build infrastructure (MSVC flags, DLL exports, OpenSSL/ICU) | Budget time in Phase 1. Resolved: builds and tests pass on the Windows VM; CI comes at the end |
| Hidden dependencies in test code (mock_server, test helpers) | Re-run `tools/analysis/include_closure.py --tests` after copying |
| Behaviour differences from replacing `my_gcvt` (JIT number formatting) | **Done:** vendored `strings/dtoa.cc` in `mrsd_compat` |
| Two OpenSSL copies in one process (Milestone 1: libmysqlclient's bundled OpenSSL vs the system's) | **Moot since 2026-10-13:** Connector/C is built against the same OpenSSL the daemon links |
| `mrsd_compat` is a static library linked into several shared libraries (harness, router_mysql, jit plugin) | Stateless code, so harmless; could become a shared library later |
| Component tests need `mysql_server_mock`, which needs duktape (removed upstream; public upstream builds skip the mock and all component tests, `IF(NOT TARGET duktape) RETURN()`) | Open, Phase 2 |

## Decision log

- 2026-09-30: fork MRS only; no history; MySQL 9.x client; JIT in; InnoDB Cluster
  out; X protocol out; platforms Linux/Windows/macOS; tests move to gtest.
- 2026-09-30: cut `routing`/`metadata_cache` in Phase 1 (not Phase 3), because with
  InnoDB Cluster out of scope, MRS needs only a static destination list.
- 2026-09-30: drop `connection_pool` (it depends on routing headers and isn't used by MRS).
- 2026-09-30: JIT via `-DMRS_JIT_EXECUTOR_LIB=<dir>` (lib + headers); client library from `-DMYSQL_PACKAGE_DIR=<server package>`.
- 2026-09-30: keep ICU. Upstream replaced std::regex with ICU for URL-matching speed (Bug#36797250: 330 → 173 ns/iter).
- 2026-09-30: MRS backend destinations via `mysql_read_write_destinations` /
  `mysql_read_only_destinations` plus `mysql_ssl_*` options (Phase 1.5).
- 2026-09-30: the upstream CMake files are kept almost unchanged; `cmake/compat/`
  supplies the server macros. The CMake project name stays `MySQLRouter` until
  the Phase 3 rename.
- 2026-09-30: version starts at the fork point, 26.10.0 (`VERSION` file).
- 2026-09-30: copyright notices follow the mariadb-shell recipe: `.githooks/pre-commit`
  (copied from the shell project) adds or refreshes a `MariaDB plc.` notice on every
  committed file (below the Oracle notice, or a full GPLv2 block for new files).
  `cmake/git_hooks.cmake` links the hook at configure time. Vendored third-party
  code is excluded in `.githooks/copyright-exceptions`.
- 2026-09-30: work is committed to the local repository in
  `<dev>/mysql/mrsd` until the final remote repository exists.
- 2026-09-30: `vio_io_wait()` (internal struct Vio) replaced by `poll()` on the
  public `NET::fd` in `MySQLSession::has_data_on_socket()`.
- 2026-09-30: step 1.7 (mock server) moved to Phase 2 because of the duktape dependency.
- 2026-09-30: component tests keep 17 suites; cases exercising removed features
  are excluded by name via GTEST_FILTER (`tests/component/excluded_cases.cmake`)
  so the upstream test sources stay unchanged. `rest_api_enable`, `user_option`
  and `test_mock_server` dropped.
- 2026-09-30: MTR suite → pytest harness interpreting the mysqltest subset,
  golden `.result` files kept.
- 2026-10-05: `tests/integration` removed. All 11 files (`test_routing_*`) test
  the routing plugin and connection pool (`[routing:...]`, `[connection_pool]`,
  `rest_routing`) and link the X protocol client; none touch MRS. Testing mrsd
  against a real `mysqld` is the MRS functional suite (`tests/mrs`).
- 2026-10-05: CI waits for the final remote repository and is the last step of the
  work (Phase 4). Phase 2 closed with the test suites passing on the three platforms
  in local runs.
- 2026-10-05: names: program `mariadb-mrsd`, product "MariaDB REST Service Daemon"
  (the final name may still change, hence one place in `cmake/settings.cmake`; tests,
  the pytest harness and the smoke test derive the names from the build). CMake
  target names stay the router's (internal). Config sections and log domains kept.
- 2026-10-05: `--setup` design: options without the `mrs-` prefix; directory
  deployment only for now; MRS metadata registration as upstream except
  `product_name`/`version` (MySQL Shell doesn't read them).
- 2026-10-05: `--setup` is handled in `main.cc` (first argument) by `MrsdSetup`
  (`src/router/src/mrsd_setup.cc`), not by the router app; upstream's
  `bootstrap_mysql_account.cc` is reused as is. `--force` re-runs reuse the accounts
  and JWT secret of the existing deployment (from its keyring) so no accounts are
  orphaned; upstream instead skipped the MRS configuration when the section existed.
  The generated account is `<program name with _>_<router id>_<random>`. The tests
  `bootstrap_mrs_*` are replaced by `setup_mrs_name`, `setup_mrs_default_name` and
  `setup_mrs_errors`; the smoke test configures mrsd with `--setup`.
- 2026-10-05: Windows MSI deferred (no WiX on the build VM); ZIP only for now. rpm
  packages are built and tested on a Fedora VM (<fedora-vm-ip>).
- 2026-10-07: program renamed `mariadb-mrsd` -> `mariadb-restd` (executables, config/log/key
  file names, service and service account, package names, generated MRS account prefix
  `mariadb_restd`). Product name unchanged. Internal identifiers (`MRSD_*` CMake variables,
  `MrsdSetup`, the repository name) are unchanged.
- 2026-10-07: final repository: `github.com/mariadb-corporation/rest-daemon` (private);
  the local history (all commits of `<dev>/mysql/mrsd`) moved to the clone
  in `<dev>/rest-daemon`. The VM clones (`<dev>/mrsd` on the Ubuntu and
  Fedora VMs, `<win-home>\mrsd` on Windows) stay as build/test clones.
- 2026-10-07: the JIT executor library build (`ext/polyglot` of the MySQL Shell sources)
  is part of this repository, same path, copied verbatim; `MRS_JIT_EXECUTOR_LIB` stays the
  way to point the build at its output.
- 2026-10-07: Milestone 1 (standalone daemon) declared complete: the daemon is
  verified on all three platforms. Phase 4 (packaging and CI) moves to a final
  Milestone 3; Milestone 2 (MariaDB) starts now.
- 2026-10-07: Phase M2.0 (MariaDB inventory) done, verdict GO in stages; phases M2.1-M2.4
  defined. Open decisions (inventory §5): dual MySQL/MariaDB build, Connector/C source,
  minimum MariaDB version, async tasks, GTID/asof, MRS scripts, setup auth plugin.
- 2026-10-08: Milestone 2 decisions: keep the MySQL build during the port; MariaDB
  Connector/C from a package; minimum server MariaDB 10.11 (develop on 13.2); REST async
  tasks and GTID/"asof" disabled on MariaDB and moved to a new Milestone 3; `--setup`
  creates accounts with MariaDB's default auth plugin. Packaging and CI become Milestone 4.
- 2026-10-08: MRS scripts stay in Milestone 2 (smoke test incl. scripts on MariaDB); the
  shell-side `LOAD SCRIPTS` is pure Python and unchanged in the MariaDB plugin port.
- 2026-10-12: Milestone 2 targets the metadata schema on the main branches of the MariaDB
  shell and plugins (4.1.6). The renamed schema 5.0.0 (`mariadb_rest_service`, work in
  progress on their branches) becomes Milestone 3; async tasks and GTID/"asof" move to
  Milestone 4, packaging and CI to Milestone 5.
- 2026-10-12: REST async tasks (`mysql_tasks`) are removed from the product, matching the
  MariaDB shell plugins (routines are always called directly); the code goes in Phase M2.4.
  Milestone 4 keeps GTID/"asof" only.
- 2026-10-12: GTID/"asof" on MariaDB is an open point, not a milestone, like in the
  MariaDB shell and plugins; solved in the three repositories together if needed.
  Packaging and CI are Milestone 4 again.
- 2026-10-12: JSON-string writes to MariaDB JSON columns (datatype `longtext` in the
  metadata) are an open point, reviewed after Milestone 3 (schema 5.0.0).
- 2026-10-13: the REST async-task code is removed from both builds (M2.4); the
  `mysqlTask` options in existing metadata are ignored, not rejected.
- 2026-10-13: the MySQL build and MySQL server support are dropped. MariaDB Connector/C
  becomes the only client library and a MariaDB server the only supported server; the
  libmysqlclient build, the `is_mariadb()` runtime branches and the MySQL modes of the
  test suites and smoke test go. Restore point: tag `m2-pre-build-decision` and the
  bundle `<dev>/rest-daemon-backups/rest-daemon-2026-10-13-m2-pre-build-decision.bundle`.
- 2026-10-13: GTID/"asof" becomes Milestone 4, after the schema upgrade, shared with the
  shell and plugins; its code is left in place (not deleted with the MySQL support).
  Packaging and CI are Milestone 5.
- 2026-10-13: Milestone 2 closed. The final smoke-test rerun was skipped by decision (the
  Mac's shell build already targets 5.0.0; Ubuntu passed after the MySQL removal).
  Milestone 3 (schema 5.0.0) starts: 5.0.0 is on the main branches of the MariaDB shell
  (deployment script `mariadb_rest_service_deployment_5.0.0.sql`) and plugins.
- 2026-10-13: Milestone 3 plan reviewed and approved: a UUID spike before the id work; the
  suite's SQL rewrites baked in before the schema switch; `rest_daemon_id` (UUID), user
  ids on the wire as UUID text, `vendorId` as `0x…`, counters renamed + `statusVariables`,
  gate 5.0.x only. Minimum server for 5.0.0 is MariaDB 11.7 (`UUID_v7()`).
- 2026-10-13: M3.4 plan approved (phase M3.4): branch `m3.4` fast-forwarded when green;
  keyring `ROUTER_ID` → `REST_DAEMON_ID`; the `[mysql_rest_service]` section and option
  names stay apart from `router_id` → `rest_daemon_id`. Binding stays `X'…'` (M3.3 spike).
- 2026-10-13: M3.4 done on macOS. Deviations: the smoke test deploys the schema with the
  shell's `CONFIGURE REST METADATA` (26.10.2 bundles 5.0.0; through the plugins' msm when
  `SHELL_PLUGINS` is set) instead of a `git archive` of the script, and uploads MRS scripts
  with `mrs.load.content_set()` (REST SQL takes no directory any more); the suite's test
  copy of the schema is still generated from the shell's `main` (`make_test_schema.py`).
  The passthroughDbUser message's "MariaDB Internal" was done in M3.4 (planned for M3.5).
  The suite's fixed daemon UUID must not start with `0` (mysqltest reads it as false in
  `if`); id-valued variables are tested with `== ''` / `IS NOT NULL`. `--setup` now goes
  through `metadata_sql()` for its `rest_daemon` statements (missed in M3.2). The shell and
  plugins checkouts may be used and built again (their 5.0.0 work is merged).
- 2026-10-15: rebranding round (user): product name "MariaDB REST Daemon" (as the shell,
  the schema comments and the landing page); help banner as the shell's welcome banner;
  `[mysql_rest_service]` and its `mysql_*` keys to be renamed (R2); package vendor/contact
  as the shell's; no "Router" term in anything user-visible, internals untouched; changes
  touching the shell or the plugins in sync with those repositories. R1 done.
- 2026-12-30: every release package carries a CycloneDX 1.6 SBOM (`docs/sbom.cdx.json`,
  `WITH_SBOM`), published beside it as `<package>.cdx.json` and listed in `SHA256SUMS`,
  as MariaDB Shell's packages do; `tools/release/sbom.py` is a cut-down copy of the
  shell's `scripts/sbom.py`, not shared with it. The MySQL Router fork base is the root
  component's pedigree without a CPE: no upstream sync, so Router advisories are checked
  one by one rather than all reported against the daemon.
- 2026-12-30: Milestone 6 drafted: Galera failover for the daemon's own connections. Named
  "failover" throughout, to stay apart from a dedicated router; internal only: no port
  is opened and no listener for other clients is planned (user). Writes go to a single
  node (user). Reference is MySQL Router 26.7.0, the fork's origin; its
  client-facing proxy code isn't ported.
- 2026-12-30: finding the cluster's nodes automatically is the last phase of Milestone 6
  (M6.5), opt-in (user). Failover for asynchronous replicas stays out.
- 2026-12-31: HTTP/2 on by default (`http2=1`): only a client that asks for it gets
  it. Requests run on request threads by default (`request_threads`), HTTP/1.1
  included, so that no request holds up an I/O thread; `0` gives the old behaviour.
