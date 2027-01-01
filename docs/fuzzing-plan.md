# Fuzzing and attack tests (plan)

Status: phases 1 to 4 are in, and the long runs are by hand (no nightly
schedule); see [Status](#status) (2026-12-18). The goal is a daemon that
survives hostile clients: no crash, no hang, no memory error, no unbounded
growth and no SQL built from unchecked input, whatever an HTTP client sends.

## Why

Every test we have sends well-formed requests. The unit tests cover valid and
expected-invalid inputs, and the functional suite (`tests/mrs`) drives the
daemon through `mariadb-restd-mrs-client`, which cannot send a malformed
request. Its negative tests are semantic (401, 403, 400), not hostile.

The crash fixed in #27 shows the gap: one unauthenticated POST to the login
endpoint, a SCRAM response with a nonce no session had, stopped the daemon.
Nothing in the tests could have sent it.

## What exists today

| Layer | What | Gap |
|---|---|---|
| Unit tests (ctest) | about 150 gtest files; 51 for the REST service (JSON mapper, filter object, JWT, SCRAM and password, OAuth2, sessions), 14 for HTTP (URI, base64, server limits, auth backend) | valid and expected-invalid inputs only |
| Component tests | `tests/component/`: HTTP server, REST API, configuration, shutdown, logging | no hostile clients |
| Functional suite | 142 tests in `tests/mrs/t/`, one daemon per test against a real MariaDB | well-formed requests only |
| Smoke test | `tools/smoke/run_smoke.sh` | happy path |
| Fuzzing | from upstream: `cmake/fuzzer.cmake`, three HTTP targets (`fuzz_auth_backend`, `fuzz_auth_method_basic`, `fuzz_base64`) and about 30 `mysql_protocol` targets, with corpora | never built: nothing includes `fuzzer.cmake` |
| Sanitizers | `tests/sanitizers/*.supp`; `cmake/testing.cmake` reads `WITH_ASAN` | no `WITH_ASAN`, `WITH_UBSAN` or `WITH_TSAN` option is defined; no sanitizer build in CI |

## The model: the language server

The language server (`lsp-server`) got sanitizers and fuzzing in October 2026,
and this plan follows it where it fits:

- `-DWITH_ASAN=ON` and `-DWITH_UBSAN=ON` for the whole tree, with the
  sanitizers' defaults linked into each binary. `-DWITH_FUZZERS=ON` (LLVM's
  clang, not AppleClang) turns both on and instruments the tree for coverage.
- libFuzzer targets in `fuzz/` that check properties, not only "no crash".
- Each target is a ctest test (label `fuzz`) that runs for a configurable
  number of seconds (default 10), seeded from the test fixtures. A failing
  input is written to `<build>/fuzz/artifacts/<target>/`.
- A `sanitizers.yml` workflow runs every test under the sanitizers and each
  fuzz target for a minute, on a push to `release/candidate` and by hand.
- Longer runs (15 minutes per target, `-fork=4`) by hand.

Known from there: RapidJSON's SIMD string scan reads past a string's end within
its aligned block, which ASan reports (this repository never turns it on); with
Homebrew LLVM 22 the fuzzers need `ASAN_OPTIONS=detect_container_overflow=0`.

## Phase 1: sanitizer builds

Fuzzing without AddressSanitizer misses most memory errors, so this comes
first. It will probably produce findings before any fuzzer is written.

- Define `WITH_ASAN`, `WITH_UBSAN` and `WITH_TSAN`. Undefined behaviour aborts.
  The defaults are linked into the binaries.
- Run ctest and the functional suite against the ASan and UBSan daemon. The
  suite's harness fails a test whose daemon wrote a sanitizer report or exited
  on one, and keeps the report.
- Run the suite under ThreadSanitizer as a separate pass. The daemon is
  heavily threaded (change monitors, session manager, response cache,
  connection cache), and #24 was a shutdown race.
- The JIT executor library (a GraalVM native image) cannot be instrumented.
  The first sanitizer builds are without it; with it, its reports are
  suppressed.

## Phase 2: libFuzzer targets

`-DWITH_FUZZERS=ON` adds `fuzz/`, laid out as the language server's. The three
HTTP targets from upstream are revived. The `mysql_protocol` targets fuzz code
only the mock server uses and are left out.

New targets, in the order an unauthenticated client can reach the code:

| # | Target | Input | Property beyond "no crash" |
|---|---|---|---|
| 1 | HTTP parsing | raw bytes into a libcno connection: request line, headers, chunked bodies; HTTP/2 is reachable since 2026-12-31 (an input that starts with the preface; `http2=1` is the default), so this target now covers libcno's HTTP/2 frames and HPACK too. Before that: HTTP/2 is not reachable (the server refuses the prior-knowledge preface, and libcno's default refusal of `Upgrade: h2c` is never changed); the `Content-Length` and `Transfer-Encoding` checks | the body limit holds |
| 1b | HTTP/2 streams | as 1, with request threads: the first three bytes choose the size of the reads, when the handlers held back run and in which order, and when the connection is told to stop; handlers that answer late, with a large body, with none, by throwing, and on the I/O thread | the body limit holds; no exception leaves a callback; a handler that runs after its connection is gone does no harm |
| 2 | URI and routing | `http::base::Uri`, percent-decoding, the static-file path, the request router's matchers, the `Accept` and cookie parsers | a parsed URI written and parsed again is the same; a static-file path never leaves its folder |
| 3 | Authentication | SCRAM client-first and client-final messages, JWT decode and verify, credential parsing (JSON and Basic), the auth options parser, the identity provider's JSON for OAuth2 and OIDC | no input is accepted without the key or password |
| 4 | Filter object (`?q=`) | JSON into `filter_object_generator.cc` | the WHERE clause is one expression with balanced quoting; every value from the input is a literal or a bound parameter |
| 5 | JSON body to SQL | the JSON mapper (`json_input`, insert, update, upsert, check) over a fixed set of object definitions (`RowMergePatch` is an empty stub that is not built); `to_sqlstring`; the converters | as 4 |
| 6 | Helpers | media detector, response JSON template, `mysql_numeric_value`, `UniversalId::from_cstr`, the options JSON of the metadata (`parse_file_sharing_options`) | |

The corpora are seeded from the suite's `.test` files and the unit tests'
inputs. Targets 4 and 5 get a dictionary (`$eq`, `$orderby`, `$match`, ...).

## Phase 3: attacks over HTTP on the running daemon

A pytest directory, `tests/attack/`, run against the sanitizer build. Its
fixtures seed a service with a table, a view, a procedure, a function, a
content set and auth apps, and start one daemon on it.

Every test ends with the same check: the daemon is alive, a canary request
answers 200, there is no sanitizer report, and the daemon's memory has not
grown past a bound.

- **Protocol abuse over raw sockets.** Truncated requests; slow headers and
  bodies (slowloris); oversized request lines and headers, and very many
  headers; conflicting `Content-Length` and `Transfer-Encoding` (request
  smuggling); invalid chunk sizes; pipelining; a disconnect in the middle of a
  response; abandoned TLS handshakes; connection floods against
  `max_http_connections`.
- **Structure-aware request fuzzing.** A seeded generator (Hypothesis) mutates
  valid requests per endpoint type: methods, paths, the query parameters (`q`,
  `offset`, `limit`, `f`), bodies and headers. A failure prints its seed and
  the request, and running with that seed reproduces it. No request may be
  answered with a 5xx or not at all.
- **Requests from the OpenAPI document.** Schemathesis reads the OpenAPI
  document each service publishes and generates requests for every endpoint
  in it, with the same rule: no 5xx, no missing answer.
- **The authentication state machine.** SCRAM steps out of order or replayed;
  nonces of other sessions and apps (the class of #27); tampered and expired
  JWTs, `alg: none`; garbage cookies; parallel logins on one session; the
  rate limits under a flood.
- **Resource exhaustion.** Deeply nested JSON; a huge `limit`; bodies at and
  above `max_request_body_size`; expensive filters; many slow procedure calls
  at once against the connection cache.
- **Injection and traversal.** SQL metacharacters in every value position;
  `../` and its encoded forms on content sets; header injection through the
  redirect parameters of the login.
- **Changes under load.** Endpoints dropped and changed in the metadata while
  requests use them; MariaDB killed in the middle of a request; SIGTERM under
  load.

### How the tests run

The setup is the one of the plugins in `mariadb-shell-plugins` (`msm_plugin`,
`rest_plugin`, `dba_plugin/dba_core`), so that there is one way to run pytest
across the repositories:

- `tests/attack/run_tests.py` runs pytest inside MariaDB Shell
  (`mariadb-shell --pym pytest`), with a user config home of its own
  (`MARIADB_SHELL_USER_CONFIG_HOME`). The shell comes from `--shell`, the
  `MARIADB_SHELL` environment variable or the `PATH`.
- It installs `tests/attack/requirements.txt` into a folder of its own, put on
  `PYTHONPATH` for the run, never into the shell's site-packages. pip is held
  to the versions the shell has, and what the shell already has is removed
  from the folder again.
- `tests/attack/conftest.py` has the session fixtures: the shell's wizards
  off, and the MariaDB server.

**Every MariaDB server a test uses is a MariaDB Shell sandbox**, deployed by a
fixture and removed by it: `sandbox.deploy()` on a free port, in a temporary
directory, with `ssl` off; afterwards `sandbox.stop()`, `sandbox.kill()` and
`sandbox.delete()`, each best-effort, and the directory removed. The cleanup
is in a `finally`, so a run that fails half-way leaves no server behind. The
metadata schema is deployed with `CONFIGURE REST METADATA`. A test that needs
the server gone or back (MariaDB killed in the middle of a request) uses
`sandbox.kill()` and `sandbox.start()` on that instance. No test starts
`mariadbd` itself or connects to a server it did not deploy.

The daemon under test is the one of the build tree named by `MRSD_BUILD`, as
for the smoke test. The fixture that starts it stops it in a `finally` too.

Dependencies (`tests/attack/requirements.txt`): pytest, Hypothesis (with its
one dependency, about 7 MB) and Schemathesis (27 packages, about 70 MB, among
them a compiled JSON-schema library). They are installed only for these tests;
the functional suite's environment does not change. A dry run of the install with the pip of
MariaDB Shell 26.12.1 (Python 3.14), held to the shell's package versions,
resolves all of them (2026-12-16).

The libFuzzer targets of phase 2 need no server.

The functional suite (`tests/mrs`) keeps its own harness: it starts
`mariadbd` from a server build tree or package, one per pytest-xdist worker
(decided 2026-12-16). Moving it to sandboxes would need the shell's pytest to
run in parallel, which none of the plugins do.

## Phase 4: CI

- `sanitizers.yml`: clang, ASan and UBSan, `-DWITH_FUZZERS=ON`; ctest, the
  functional suite, each fuzz target for 60 seconds and the attack tests. It
  runs on a push to `release/candidate` and by hand
  (`gh workflow run sanitizers.yml --ref <branch>`), not on pull requests
  (decided 2026-12-16). Test results, sanitizer reports and failing fuzz
  inputs are archived.
- Long runs, by hand with the workflow's inputs: `fuzz_seconds` and
  `fuzz_jobs` (`MRSD_FUZZ_SECONDS`, `MRSD_FUZZ_JOBS`: libFuzzer's `-fork`),
  `attack_examples` (`ATTACK_EXAMPLES`, the requests Hypothesis generates per
  test) and `thread_sanitizer` (a second leg built with ThreadSanitizer:
  ctest, the functional suite and the attack tests). The workflow runs on
  demand only, with no nightly schedule.
- A finding becomes a fix, a regression test (a suite or unit test) and, for a
  fuzz target, a corpus input that is kept.

## Phase 5: static analysis, the script-engine bridge, a hostile server

Three parts, in this order: static analysis now, the hostile server after it,
and the bridge to the script engine once the engine is decided.

### 5.1 Static analysis with clang-tidy

clang-tidy, not CodeQL (decided 2026-12-19): it runs locally on the build's
`compile_commands.json`, in about 30 seconds for the daemon's code.

- **Scope:** the daemon's own code: `src/mysql_rest_service/src`,
  `src/http/src` and the headers under those two trees. Not the upstream
  harness, router and protocol libraries, not `extra/`, not the tests. The JIT
  executor plugin comes in with the V8 work (5.2).
- **Checks:** `bugprone-*`, `clang-analyzer-*` and `cert-*`, without
  `bugprone-easily-swappable-parameters` and `cert-err58-cpp`, in a
  `.clang-tidy` at the root. A check found to be all noise is turned off there,
  with the reason in a comment.
- **Running it:** `tools/analysis/run_clang_tidy.sh <build>` runs
  `run-clang-tidy` over the build's compile commands, limited to the scope, and
  fails on any warning. On macOS it passes the SDK
  (`-isysroot $(xcrun --show-sdk-path)`): Homebrew's clang reads the SDK from
  its config file, which clang-tidy does not read, and without the SDK every
  file fails on the C++ library's headers. Headers in `extra/` (RapidJSON) are
  excluded explicitly: the analyzer reports into them even with a header
  filter.
- **Triage:** every warning is fixed, or silenced at its line with
  `NOLINT(<check>)` and a reason. There is no baseline file: the tree stays at
  zero warnings. A fix that changes behaviour gets a regression test, as with
  the fuzzers' findings.
- **Not in CI** (decided 2026-12-19): it stays a manual run, like the long
  fuzz and attack runs, as it would add minutes to every CI run. Run it before
  a change to the daemon's code is merged.

The first run (LLVM 22.1.8, 2026-12-19) gave 269 warnings, none of them a
compile error. To read first:

| Check | Count | Why |
|---|---|---|
| `bugprone-suspicious-stringview-data-usage` | 12 | a `string_view`'s `data()` passed on as a C string: the NUL handling that the injection tests already touched (`filter_object_generator.cc`, `http/base/headers.cc`, `http/server/request.cc`) |
| `bugprone-unchecked-optional-access` | 24 | `std::optional` read without a check (`json_input.h`, `www_authentication_handler.cc`, `http_request_router.cc`) |
| `bugprone-unchecked-string-to-number-conversion` | 15 | `atoi`-style conversions that take garbage as 0 |
| `bugprone-exception-escape` | 17 | an exception out of a destructor, a `noexcept` function or a thread's entry: `std::terminate` |
| `bugprone-exception-copy-constructor-throws` | 13 | exception types whose copy can throw |
| `clang-analyzer-*` | 5 | all in RapidJSON's headers (`dtoa.h`, `stack.h`): read them, then exclude `extra/` |

Most of the rest is volume: `bugprone-narrowing-conversions` (57),
`bugprone-throwing-static-initialization` (37), `bugprone-branch-clone` (22),
`bugprone-derived-method-shadowing-base-method` (17). Each is fixed, silenced
per line, or turned off after a look at a sample.

### 5.2 The bridge to the script engine

Waits for the V8 decision (`docs/v8-plan.md`, PR #7). Then: a fuzz target for
what crosses the bridge (the arguments of `Session.runSql` and the other
callbacks, the conversion of a script's result to JSON), the JIT executor
plugin in the clang-tidy scope, and attack tests on a content set with
scripts.

### 5.3 A hostile MariaDB server

The server is trusted, so this comes last. What to check: result sets that do
not match the metadata (fewer or more columns, other types, a NULL in a key,
a value over the bind buffer, invalid UTF-8, an id of the wrong length), a
connection closed in the middle of a result, and a server that answers very
slowly. Upstream's `mysql_server_mock` (`src/mock_server`, still built) serves
scripted answers over the classic protocol and is the likely vehicle; details
when this part starts.

## Order

1. Phase 1.
2. Fuzz targets 1 to 4.
3. Phase 3: protocol abuse and the authentication state machine.
4. Phase 4.
5. Fuzz targets 5 and 6, the rest of phase 3.
6. Phase 5: clang-tidy (5.1), then the hostile server (5.3); the bridge (5.2)
   once the script engine is decided.

## Status

Done (2026-12-16):

- `cmake/sanitizers.cmake`: `WITH_ASAN`, `WITH_UBSAN`, `WITH_TSAN`,
  `WITH_FUZZERS`, `MRSD_FUZZ_SECONDS`; the defaults in
  `cmake/sanitizer_defaults.cc`, linked into every executable.
- The suite fails a test in which a program wrote a sanitizer report.
- `fuzz/`: `http_request_fuzz` (target 1, the real `ServerConnection` over a
  fake socket, `src/http/tests/server_connection_driver.h`),
  `http_streams_fuzz` (1b, the same driver with an executor that holds the
  handlers; `fuzz/make_http_seeds.py` writes the HTTP/2 seeds of both, since
  HPACK and frame lengths are tedious by hand), `uri_fuzz` (2),
  `auth_fuzz` (3), `filter_object_fuzz` (4), `json_mapper_fuzz` (5: insert,
  update and upsert through `JsonMappingUpdater`, each of which runs `check`
  on the body first, over a session that records the statements; a plain
  object with a column of each converted type, and an owned one with an
  owner column and an unnested to-one), `helpers_fuzz` (6), each
  with a seed corpus; the three upstream HTTP targets build again.
- `.github/workflows/sanitizers.yml`.

Phase 5.1 (2026-12-19), in progress: `.clang-tidy` and
`tools/analysis/run_clang_tidy.sh`. Fixed or marked at their line with the
reason: `string_view` `data()`, unchecked `std::optional`, unchecked
string-to-number conversions (`helper::to_int()`, `atoi()` without its
undefined behaviour) and exceptions escaping destructors. Turned off: copies of
exception types that may throw (they copy strings); `bugprone-exception-escape`
ignores allocation failures. From the unchecked conversions: row group
security's match level, confirmed live and fixed.

Then the rest, down to no warnings: `isprint()` was given negative `char`s
(SCRAM nonce characters), `ref_buffers::operator=` returned nothing, and the
retry after a dropped pooled connection ran a statement without a result again
and then threw the first error anyway (it now returns; not reproducible live,
as the pool drops a killed connection before reuse). Counters take any integer
type instead of narrowing to `int32_t`; the lengths passed to OpenSSL are
checked or cast. Turned off, each with the reason in `.clang-tidy`: switches
without a default (all handle the other values after the switch), static
objects whose constructor may throw (string constants), branches with the same
body (all deliberate), and methods hiding a base class's (RapidJSON handlers);
narrowing leaves out same-width signed conversions and integers to `double`.
Not in CI: it stays a manual run.

Changes from the findings, each with a regression test:

| Change | Where |
|---|---|
| A request with an invalid `Content-Length`, a body over the limit, or both `Content-Length` and `Transfer-Encoding` is rejected without parsing its URI | `src/http/src/http/server/connection.h`; `test_server_connection.cc` |
| An unknown method is answered 501 without indexing the allowed-method set | same |
| An exception in a callback from libcno closes the connection | `src/http/src/http/cno/callback_init.cc`; `test_server_connection.cc` |
| A JWT whose header or payload is not a JSON object is refused | `src/mysql_rest_service/src/helper/token/jwt.cc`; `test_helper_jwt.cc` |
| A JWT verifies only as HS256 with a matching signature, compared in constant time | same |
| A sign-in writes the session's user under its lock, and the session state is atomic, as the schema monitor reads both from its thread (ThreadSanitizer) | `src/mysql_rest_service/src/mrs/http/session_manager.h`, `www_authentication_handler.cc`, `handler_authorize_user.cc` |
| The metadata logger's flush thread is started and stopped under one lock, so that two threads stopping it at once do not both join it, and a start waits for a stop in progress (ThreadSanitizer) | `src/mysql_rest_service/src/mrs/database/metadata_logger.cc` |
| `get_type_inside_text()` reads no further than the end of a value that is only a sign, and calls a value with no digit before its exponent (`e+5`) a string, so it is quoted | `src/mysql_rest_service/src/helper/mysql_numeric_value.cc`; `test_helper_mysql_numeric_value.cc` |
| An MRS-app sign-in that comes with the cookie of a signed-in session leaves the session's user as it is until the new account's password or proof checks out (code review) | `scram_handler.cc`, `Session::set_user()` in `session_manager.h` |
| Connector/C 3.4 does not free `MYSQL_SERVER_PUBLIC_KEY` in `mysql_close()` (3.4.11); only a unit test sets it | the test sets it back to NULL, which frees it (a suppression by the test's frame did not match on Linux, where the leak's stack ends in `libmariadb.so`); already fixed upstream in 3.3 as CONC-889, not yet merged into 3.4: drop the workaround once vcpkg's libmariadb has it |
| A MariaDB error the client's data causes is answered 400 with a fixed text ("Invalid value.", "Missing or NULL value.", "Duplicate or conflicting row."), not 500; the server's text is not sent, as it names schemas, tables and constraints | `err_to_http_error()` in `src/mysql_rest_service/src/mrs/rest/rest_request_handler.cc`; suite tests `json_view`, `function_item`, `response_cache`, attack tests |
| A DELETE without a filter, or with an empty one or one with `$orderby`, is answered 400, not 500 | `handler_db_object_table.cc`, `query_rest_table_updater.cc`; attack tests |
| A PUT of a row that does not exist, on an object without `@INSERT`, is answered 404, not 500; an error of the row lookup other than a lock timeout is no longer taken for a missing row | `query_rest_table_updater.cc`; `test_put_of_a_missing_row` |
| HTTP header names and values are compared case-insensitively over their whole length; `strncasecmp()` stopped at a NUL (clang-tidy) | `compare_case_insensitive()` in `src/http/src/http/base/headers.cc`; `test_headers.cc` |
| A script endpoint whose content-set options are NULL (the column allows it) is refused like options that are not a JSON object, instead of reading an empty `std::optional` (clang-tidy) | `handler_db_object_script.cc` |
| `VariantPointer` for `std::chrono::seconds` (an OAuth2 token response's `expires_in`) wrote an `int` through the wrong union member (clang-tidy) | `helper/variant_pointer.h`; `test_helper_string.cc` |
| Row group security maps `match_level` by its name; it read the ENUM's index, which counts from 1, as `MatchLevel`, which counts from 0. An unknown level lets no group's rows through; the operator map is `const` (clang-tidy) | `query_entry_group_row_security.cc`, `query_rest_table.cc`; `test_row_groups.py` |
| Row group security for a user in no group writes `IN (NULL)`, not `IN ()`, which was 500 | `query_rest_table.cc`; `test_row_groups.py` |

Noted, not changed:

- `fuzz_auth_backend` (upstream) can time out on an htpasswd line whose hash
  asks for a huge number of rounds; the rounds come from the file, which only
  an admin writes.
- `UserOptionsParser` multiplies the iteration count by 1000
without an overflow check; the value comes from the metadata, which is trusted.

- ThreadSanitizer: ctest and the functional suite against a `-DWITH_TSAN=ON`
  build, with `TSAN_OPTIONS=suppressions=tests/sanitizers/tsan.supp`.

Phase 3, done: the harness (`tests/attack/run_tests.py`, `conftest.py`,
`helpers.py`), protocol abuse over raw sockets (`test_protocol.py`), the
Hypothesis generator (`test_requests.py`) and Schemathesis on the OpenAPI
document (`test_openapi.py`); `sanitizers.yml` runs them. Noted by them, not
changed:

- The HTTP server has no read or idle timeout: slow clients keep their
  connections as long as they like, up to `max_http_connections`; the
  daemon recovers once they go.
- `Transfer-Encoding: chunked, identity` (and other lists) is read as
  chunked; RFC 9112 asks for a 400 when chunked is not the last coding.
- A header field value with a control character (other than tab) closes the
  connection without an answer, a rejection RFC 9110 allows.
- MariaDB Shell's REST SQL adds a back-reference field without a column to
  a nested object (`country` in `city`); the daemon disables it with
  "Unknown datatype".

Phase 3, the authentication state machine, done (`test_auth.py`, against a
second daemon over HTTPS, `conftest.auth_daemon`, as the auth apps need it):
SCRAM steps out of order, repeated and replayed, proofs with the nonce or
session of another exchange or app, tampered and forged JWTs (signed with
the daemon's secret, too), garbage cookies, generated login messages,
parallel sign-ins and sign-outs on one session, and sign-in floods while the
rate limits change. Changed by it: the sign-in requests of one session run
one at a time (`Session::sign_in_mutex`, held by `RequestContext` until the
answer), as parallel SCRAM messages on one session raced on its exchange
state; a JWT whose `user_id` or `iss` is not 32 hex digits is refused
instead of answered with 500; a SCRAM proof must be exactly as long as the
client signature (`crypto_scram_proof_matches()`): a valid proof without its
last byte was accepted when that byte was zero, which `test_wrong_proofs`
sends and hit once in 256 runs. Noted by it, not changed:

- Every first message of a sign-in creates a session, signed in or not,
  kept for `session.expiration` (15 minutes by default) with no limit on
  their number; the session manager looks sessions up by a linear search
  under one lock.
- A change of the global configuration (`config.data`) rebuilds every
  endpoint (`EndpointManager::configure`), and a request in between is
  answered 404.
- The final SCRAM message names its session: whoever sends it completes
  that exchange and gets the session's cookie, whatever cookie it carries
  itself. (The message is the client's own and travels over HTTPS only.)

Phase 3, resource exhaustion, done (`test_exhaustion.py`; a million-row view
on a service of its own, `/heavy`, made by the SEQUENCE engine): deeply nested
JSON in bodies and filters, huge limits and offsets, bodies at the size limit,
expensive filters, and more slow procedure calls at once than the daemon
keeps database connections. Changed by it:

- A client's JSON may nest arrays and objects at most 100 levels deep
  (`helper::json::k_max_nesting_depth`); deeper, a body or filter is
  answered 400. rapidjson's parser and the code that walks a document
  recurse per level, and a deep enough document ran a thread out of stack.
  Every `text_to` parse checks it (the object and debug handlers parse
  request bodies with it), and the filter for its `q`.
- A response larger than `max_response_body_size` is answered 400 ("Ask for
  fewer items, with the limit parameter"), not dropped by the HTTP server
  with an empty 500; a table GET stops collecting rows once they pass the
  limit (`QueryRestTable::set_max_response_size`).
- The attack daemons run with a 32 MB ASan quarantine (`quarantine_size_mb`,
  unless `ASAN_OPTIONS` sets it): the default 256 MB of freed memory counted
  against the memory bound.

Noted by it, not changed:

- A query's whole result set is held in memory while the response is built
  (`MySQLSession` reads it with `mysql_store_result`), up to the `limit` the
  client asks for: eight parallel requests for a million small rows leave
  the daemon about 150 MB larger, memory it uses again.
- Slow procedure calls hold up other requests: while 60 two-second calls
  run, a request for one row waits about 7.5 seconds.
- A request head over about 64 KB (libcno: `CNO_MAX_CONTINUATIONS`) closes the
  connection without an answer; long filters in the URL meet it first.
- JSON read back from the database is parsed without the nesting limit
  (`object_checksum.cc`, the old row in `query_rest_table_updater.cc`); what
  clients store through the API is limited, what others write to a JSON
  column is not.
- Procedure and function results are built whole before the final size
  check refuses them; only a table GET stops early. Their size is the
  procedure's, not a client's `limit`.
- The size check runs after the handler: a POST, PUT, DELETE or procedure
  call whose answer is too large has already made its changes when it is
  answered 400.
- Concurrent sign-in requests of one session wait for its `sign_in_mutex`,
  each holding an HTTP thread meanwhile (a slow OAuth2 provider makes the
  wait long).

Phase 3, injection and traversal, done (`test_injection.py`; a table with a
text key, `/tag`, a table no REST object serves, `attack.victim`, and a
third daemon, `conftest.static_daemon`, with `http_server.static_folder`): SQL
metacharacters, sleeps, stacked statements and UNIONs in keys in the path,
filter values, field names and sort orders, `f`, paging, bodies, field names
in bodies and routine parameters, judged by the time a request takes, by the
result (a stored value reads back the same, a filter finds only its row) and
by the database (no change to what no request asked for); `../` in its encoded
forms towards the protected object, through the content set and out of the
static folder; CR, LF and NUL in the login's `onCompletionRedirect` and
`onCompletionClose` (on a MariaDB Internal app, whose sign-in redirects).
No injected SQL ran and no header was injected. Changed by it:

- `$match` took the names in `$params` as identifiers, unresolved: a filter
  could name any column of the table, one the object does not expose too.
  They are resolved as every other filter's fields; a `$match` on fields
  without a FULLTEXT index (1191) is 400, not 500.
- A key of a numeric column that is no number is 404: quoted, MariaDB turned
  `1 OR 1=1` or `1abc` into 1, and a GET, PUT or DELETE acted on row 1.
  `get_type_inside_text()` also takes a decimal or an exponent without a sign
  (`1.5`, `1e5`) for a number. `offset` and `limit` are digits only (`stoull`
  read `1 OR 1=1` as 1, and `-1` after a space as the largest value).
- The metadata catalog of a schema ignored `offset`, and an offset or limit
  near 2^64 wrapped `offset + limit` around and put the end of its range
  before the start: it pages from the offset, at most limit objects.
- A JSON number or boolean for a text column is quoted (`column_value()` in
  the JSON mapper): `INSERT ... (0)` stored `'0'`, and the lookup of the new
  row, `name = 0`, matched every name that is no number: 500.
- A string with a NUL in it was cut off there, in the SQL (`to_stream`, the
  filter's values) and in the response of a procedure (the templates took
  `strlen()` of a row's value instead of its length). A procedure's value
  longer than the million bytes its bind buffer holds came truncated, with
  the whole value's length: with that length, the templates read past the
  buffer. Such a value is fetched again whole (`mysql_stmt_fetch_column`).
- The static folder answered 500 to a file where a folder belongs (ENOTDIR)
  and to a name too long; they are 404, EACCES 403. A NUL in the decoded path
  (`/..%00`) made `stat()` see `<folder>/..`, the folder's parent (only a
  folder, as nothing after the NUL counts): refused with 404. A file that
  grew while read was read past the buffer, one that shrank looped for ever:
  each read asks only for what is left, and an early end of file is 500.

Noted by it, not changed:

- A filter compares a text value with a numeric column as SQL does:
  `{"id": "1 OR 1=1"}` finds row 1.
- `onCompletionRedirect` takes any `http` or `https` address unless the
  service sets `auth_completed_url_validation`.
- A `+` in a query string is no space (clients send `%20`).

Phase 3, changes under load, done (`test_changes.py`; the metadata changes
on a service of their own, `/churn`, on the session's daemon; MariaDB killed
and SIGTERM on a sandbox and a daemon of the module's own, `own_sandbox` and
`own_daemon`): while 8 to 16 clients send reads, writes, filters and catalog
requests without pause, REST objects, schemas and services disabled, renamed,
made to want a sign-in, made read-only, given other fields, dropped and
created again, one at a time and all at once; MariaDB killed three times in
the middle of requests (slow procedure calls among them) and started again;
SIGTERM under load and while MariaDB is down. Every request is answered;
restd answers again within a second of MariaDB's start, without a restart,
and exits on SIGTERM with 0 within 1.5 seconds. Changed by it:

- The schema monitor read the entry of a deleted service, schema, object or
  content set uninitialized (only its id and `deleted` are set):
  UndefinedBehaviorSanitizer stopped restd at the first `DROP REST SERVICE`.
  The entries' scalars are initialized.
- A request whose endpoint was removed after the router chose it was
  answered 504 (the request handler's) or 503 (the endpoint handlers'); it
  is 404, as a request a moment later gets.

Noted by it, not changed:

- `DROP REST VIEW`, `DROP REST SERVICE` and `CREATE OR REPLACE REST VIEW`
  make the shell revoke the data account's grants on the table at once, and
  restd serves the object until its next read of the metadata: requests in
  between get MariaDB's "command denied" (1142), answered 500. Kept so
  (decided 2026-12-18): a 404 would also hide a grant that is missing.
- While MariaDB is down, requests are answered 500 (504 for one whose
  statement times out), not 503.
- SIGTERM closes the connections of requests still running without an
  answer.

Phase 4, done: the long runs by hand (each fuzz target 30 minutes in fork
mode; ThreadSanitizer over ctest, the functional suite and the attack tests;
the attack tests with 3000 requests per Hypothesis test), and their options
in `sanitizers.yml`. Changed by it:

- In fork mode libFuzzer exits with the child's wait status, of which the
  exit code keeps the low byte: a crash or timeout exited 0 and ctest called
  the run passed. The fuzz tests fail on its last line when it names another
  status (`FAIL_REGULAR_EXPRESSION`, `cmake/fuzzer.cmake`).
- Upstream's `routertest_fuzz_http_auth_backend` signs in against the
  htpasswd file it parsed, whose hash names its own cost, up to 999,999,999
  rounds: every long run stopped on a timeout. The target skips the sign-in
  for a hash of more than 100,000 rounds (parsing and writing the file still
  run); such a file is written by an admin.
- Data races (ThreadSanitizer), all between the schema monitor applying the
  global configuration and request threads: the connection cache's limits
  (set without the cache's lock), the slow query monitor's default timeout,
  the sign-in's JWT expiration and passthrough pool size, the GTID manager's
  settings; and the round-robin counter of the database destinations, which
  every request thread that opens a connection bumps. Test:
  `test_global_options_under_load`.
- More data races: an endpoint's entry (of a host, service, schema, object,
  content set or file), which the schema monitor replaces on a change while
  request threads read it, is behind a mutex of its own (`get()`); the
  `needs_etag()` flag a table computes on first use is atomic; a query's
  "killed" mark is read under the monitor's lock.
- A query the slow query monitor killed was answered 500 when MariaDB
  reported the kill with another code than 2013 or 2026 (a kill as the
  statement ended): any error of a killed query is the timeout, 504.
- The slow query monitor waited for the first deadline it knew of and was
  woken only when no query ran: a query with an earlier deadline (an object's
  or the global `sqlQuery.timeout` shorter than another running query's) was
  killed only after that one, or finished first. A query that becomes the
  first deadline wakes it (`test_shorter_timeout_while_a_longer_one_runs`).
- The attack tests' memory bound is four times larger on a ThreadSanitizer
  build, whose shadow memory grows with every byte the daemon touches.
- The long attack run (3000 requests per test) found two 500s. A number went
  into the SQL as `std::to_string()` wrote it (`%f`): 1e300 with all its 301
  digits, which MariaDB refuses, and 1.5e-7 as 0.000000. `sqlstring` now
  writes the shortest text that reads back as the same double, and a JSON
  number goes in as a double (rapidjson's `IsFloat()` holds for any double
  in float's range, and `GetFloat()` lost digits: 12.1 became
  12.100000381469727) (`test_large_and_small_numbers`, `sqlstring.double` in
  `routertest_router_utils`). A row stored with an AUTO_INCREMENT column's
  highest value left none for the next insert, MariaDB's error 167: a 400
  now, like the other errors the client's data causes (`test_no_id_left`).
- A query that ended as its timeout came: the monitor sent its `KILL`
  (which ends the whole connection) after the query's thread had given the
  connection back to the pool, and it failed the next request on it (500).
  The query's thread now waits for a `KILL` on its way before it gives the
  connection back, and a query whose `KILL` went through is answered 504
  even when its statement returned (a `SLEEP` the `KILL` cut short does;
  `test_queries_ending_at_their_timeout`). One whose `KILL` failed (a
  DEFINER routine's call) keeps its result. The monitor also missed a
  query that started as it went idle and then waited with no timeout: a
  flag under its wait's lock now wakes it.
- On macOS a long run opens connections faster than the client's local ports
  come free (30 s each after a close): the attack tests' connections wait
  for a free port on `EADDRNOTAVAIL` (`conftest.py`).

Noted by it, not changed (handled separately, with the account's grants):

- A query of a `SQL SECURITY DEFINER` routine (the default) runs as the
  routine's definer, and MariaDB lets the daemon's account `KILL` it only
  with `CONNECTION ADMIN`: its timeout logs "You are not owner of thread"
  and the call runs on. The attack tests use a procedure with
  `SQL SECURITY INVOKER` for the timeout tests.
