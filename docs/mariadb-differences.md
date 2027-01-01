# Differences from the MySQL REST Service

`mariadb-restd` is a port of MySQL Router's MySQL REST Service (MRS) to MariaDB.
It serves the same endpoints from the MariaDB REST Service metadata schema 5.0
(MRS's metadata, renamed and with UUID ids); this is what behaves
differently, for people and tools coming from MRS. Found while porting the MRS
test suite (Milestone 2, see [PROGRESS.md](PROGRESS.md)); the test-suite
entries are in `tests/mrs/disabled.def` and `tests/mrs/known_failures.def`.

## Reads after writes (`$asof`)

Read-your-writes works as in MRS, on MariaDB's GTIDs: the answer of a write
carries `_metadata.gtid` (`domain-server-sequence`, from `@@last_gtid`), and a
read with `{"$asof": "<gtid>"}` in its filter waits on its server until that
transaction is there (`MASTER_GTID_WAIT`), for `sqlQuery.wait` seconds
(default 1), and then runs on the server the writes go to. Differences:

- The server needs the binary log; without it answers carry no GTID.
- `$asof` takes one GTID. Anything else, a MySQL GTID included, is a 400.
- `sqlQuery.embedWait` has no effect: the wait is a statement of its own.
- `gtid.cache.refreshWhenIncreasesBy` has no effect: the cache holds one GTID
  per domain and server, refreshed every `gtid.cache.refreshRate` seconds.
- A domain must have one history (`gtid_strict_mode`, or one server that
  writes): a later sequence number is taken to include every earlier one, as
  `MASTER_GTID_WAIT` takes it.
- A function's answer costs one more statement for its GTID (`SELECT
  @@last_gtid`): the server reports it with an answer that has no rows only.
- A read of a signed-in database user (`passthroughDbUser`) never moves to
  another connection: when its server hasn't got the GTID, it is a 400.
- The wait ends 5 s before the connection's read timeout at the latest.
- A Galera Cluster needs none of this, see "Failover" below.

## Not available

- **REST async tasks** (`mysql_tasks`) are not part of `mariadb-restd`:
  routines are always called directly, `POST` answers with the result, and
  there is no `{taskId}` status endpoint. The `mysqlTask` options in existing
  metadata are ignored.
- **MySQL servers**: `mariadb-restd` refuses to start against anything but a
  MariaDB server, 11.7 or later (the metadata schema's `UUID_v7()` defaults).
- **MRS metadata 4.x** (`mysql_rest_service_metadata`): only the MariaDB REST
  Service metadata schema 5.0.x is served, see below.

## Metadata schema and configuration

- **Schema 5.0**, deployed by MariaDB Shell's `CONFIGURE REST METADATA`:
  `mariadb_rest_service` (option `metadata_schema` / `--metadata-schema` for a
  `<prefix>mariadb_rest_service<postfix>` deployment), with MRS's tables
  renamed (`router` → `rest_daemon`, `db_schema` → `rest_schema`, `db_object`
  → `rest_object`, `object*` → `data_mapping*`, ...) and `UUID` ids. A 4.x
  schema, or a newer 5.x minor, is refused with a message naming the
  supported version.
- **Roles** carry the schema's prefix and postfix:
  `<prefix>mariadb_rest_service_meta_provider<postfix>`,
  `..._data_provider` (MRS: `mysql_rest_service_*`).
- **Instance id**: `rest_daemon_id`, the UUID of the instance's `rest_daemon`
  row (MRS: `router_id`, an integer). A master key reader gets it in
  `REST_DAEMON_ID` (MRS: `ROUTER_ID`); JWTs carry it as `instance_id` (MRS:
  `router-<id>`). `--setup` names the accounts it creates
  `mariadb_restd_<random>` (MRS: `mysql_router<id>_<random>`).
- **Configuration**: the daemon's section is `[mariadb_rest_service]` (MRS:
  `[mysql_rest_service]`) and its options carry no `mysql_` prefix:
  `metadata_user`, `data_user`, `read_write_destinations`,
  `read_only_destinations`, `ssl_mode`, `ssl_ca`, ..., `tls_version` (MRS:
  `mysql_user`, `mysql_user_data_access`, `mysql_read_write_route`,
  `mysql_ssl_mode`, ...). The pid file's environment variable is
  `MARIADB_RESTD_PID` (MRS: `ROUTER_PID`); `--setup` writes `restd-key.pem`
  and `restd-cert.pem` (MRS: `router-*.pem`). The old section, option and
  variable names are still read, with a deprecation warning. The optional
  status plugin is `[rest_daemon]` at `/api/20190715/daemon/status` (MRS:
  `[rest_router]`, `/router/status`).
- **Failover** is restd's own, for a MariaDB Galera Cluster
  (`failover_mode=galera`, README "Galera Cluster failover"): it follows the
  nodes named in `read_write_destinations` / `read_only_destinations` and
  moves its connections. MRS leaves this to MySQL Router's routing and
  metadata cache plugins and an InnoDB Cluster, which restd doesn't have.
  Seen by clients: `503` for a request on a failed node or without a usable
  node, `409` for a deadlock or certification conflict (MRS: `500`), and with
  failover on a lost statement is not run again on another node. The
  pass-through connections of a signed-in user are connected again when they
  are lost (MRS: dropped, until every request got `429`).
- **Status counters** are written to `rest_daemon_status` as
  `mariadb_connections`, `mariadb_queries` and `active_mariadb_connections`;
  the counter names are `mariadbConnectionsCreated`, `mariadbQueries`, ...
  (MRS: `mysql...`), and the daemon publishes the list (`statusVariables`:
  name, column, nonResettable) in `rest_daemon.attributes`, which the
  metadata's status downsampling reads.
- **Ids on the wire** are UUID text, like everywhere in the 5.0 metadata: the
  user's `id` and the role ids in `/authentication/status` (MRS: 32 hex
  digits; role ids were raw bytes), and `getCurrentMrsUserId()` in MRS scripts
  (MRS: 32 hex digits, so scripts that looked users up with `UNHEX(?)` use
  `WHERE id = ?`). `vendorId` in `/authApps` stays `0x…`, as the client SDKs
  compare it. A routine's ownership parameter gets the user id as a 16-byte
  value, which fills a `BINARY(16)` or a `UUID` parameter (MRS bound the 32 hex
  digits as text, too long for `BINARY(16)`).
- The built-in authentication vendor is **MariaDB Internal** (MRS: MySQL
  Internal), identified by its id, as before.

## Server behaviour

- **JSON routine results and parameters** are LONGTEXT to MariaDB everywhere
  (`information_schema`, result metadata): a function `RETURNS JSON` delivers
  its value as a JSON *string*, not as a nested document. JSON *columns* are
  recognised in results (extended column metadata). But the metadata schema
  records a JSON column's datatype as `longtext` (MariaDB's `COLUMN_TYPE`),
  so on writes the service treats it as text: arrays, objects, numbers and
  `null` are stored correctly, while a JSON *string* value (`"hello"`, `""`)
  is written unquoted and rejected by the column's `json_valid` check. Fixing
  this needs the metadata schema (shell and plugins) to report `json`.
- **Roles**: MariaDB activates one role at a time and no role by default
  (MRS runs `SET ROLE ALL` on its connections). The service accounts created
  by `--setup` get a default role. For pass-through authentication
  (`data_user`, MariaDB Internal auth) the service activates the
  account's role when it has exactly one and no default; with several roles
  it logs a warning and the DBA sets one with `SET DEFAULT ROLE`. The account running
  `--setup` must hold the REST service roles `WITH ADMIN OPTION` to grant
  them (`GRANT ALL ... WITH GRANT OPTION` is not enough on MariaDB).
- **Read-only destinations**: there is no `super_read_only`; `read_only` does
  not apply to accounts with SUPER privilege, so the service only notices a
  read-only server when its own writes fail (an unprivileged service account).
- **Offline mode** does not exist on MariaDB.
- **Geometry**: MariaDB has no SRID attribute on columns and no geographic
  axis order; coordinates are returned as stored (MRS swaps them to
  latitude-longitude for SRID 4326). Equality filters use the column's SRID.
- **VECTOR** columns have a fixed dimension on MariaDB (`VECTOR(n)`); MySQL's
  accept up to a maximum. A `VECTOR` value in a *routine's result set* is
  indistinguishable from binary data to a client (MariaDB sends no type
  attribute for it, unlike for JSON), so it renders as base64 unless the
  REST object defines the result's fields with their types; OUT/INOUT
  `VECTOR` parameters render as arrays.
- **Malformed base64** for a BINARY field is stored as NULL, as in MRS
  (MySQL's `FROM_BASE64` yields NULL; the service checks the value itself).
- **Metadata changes are polled Galera-safe**: audit-log ids are taken at insert,
  not at commit, so with concurrent writers (on Galera: several write nodes) a change
  can become visible after one with a higher id. MRS reads only the ids after the last
  one it saw and misses such a change until a full reload; restd also re-reads the
  last 60 seconds of the audit log (by `changed_at`) and skips what it already
  applied, and on a Galera node sets `wsrep_sync_wait` on its polling connection.
  After a start it skips the entries of that window that its initial full load
  already saw, so it doesn't apply them a second time (which reset the caches).
- **Statement timeouts** (`sqlQuery.timeout`) are applied with
  `SET STATEMENT max_statement_time=... FOR ...` (MRS uses the
  `MAX_EXECUTION_TIME` optimizer hint, which MariaDB only knows from 12.0 and
  ignores as a comment before that).
- **Invalid date/time literals** in filters compare as NULL (no match) instead
  of failing with 400.
- **Floats** are rendered with the server's precision (`-1000` where MRS
  prints the double `-999.9998779296876`).
- **Integer display widths** (`int(11)`) appear in MariaDB's metadata; the
  OpenAPI output strips them. Computed integer columns (`SELECT 1`,
  `MIN(id)`) are typed `INTEGER` in result metadata where MySQL says `BIGINT`.
- **JSON text** in JSON columns is returned and stored as given (MySQL
  normalizes to `{"a": 1}` with a space and sorts the keys), so document
  lengths differ. The objects the service builds itself (rows, nested
  references) are emitted in MRS's member order, so their documents and etags
  are the same as MRS's.
- **Accounts** created by `--setup` use the server's default authentication
  plugin (MRS names `caching_sha2_password`).
- `DROP USER` of an account with open connections emits a Note.
- Error texts differ (e.g. "Table doesn't exist" where MySQL says "Unknown
  database"; "for key 'PRIMARY'" without the table name), and so do declared
  lengths in result metadata (`CURRENT_USER()` is `VARCHAR(384)`, MySQL's
  `VARCHAR(288)`).

## REST service behaviour

- **A REST role of a service applies to that service only.** A role created
  for a service (`CREATE REST ROLE ... ON SERVICE /a`, `specific_to_service_id`)
  grants access to requests on that service alone, whatever paths its
  privileges name; a global role (`ON ANY SERVICE`) applies wherever its
  privilege paths match. MRS matched every privilege of every role of the
  user by path alone, so a service role with a privilege on `*` or on another
  service's path reached that service, and a clone of a service (MariaDB
  Shell's `CLONE REST SERVICE` copies the roles) widened access outside the
  clone. Suite test `role_service_scope`.
- **Role and privilege changes apply to signed-in users.** Granting or
  revoking a REST role, adding a user to a group or removing one, and
  changing a role's privileges or a group's roles take effect with the next
  metadata poll, also for a user who is already signed in: the session reloads
  the user's privileges on its next request. MRS watched only `mrs_user`, so a
  user it had cached kept its roles and privileges until a restart, even
  after signing in again. Suite test `authentication_invalidate_user_role`.
- **MRS authentication apps also accept the password in one step.** Besides
  the SCRAM exchange, `<service>/authentication/login` takes a JSON POST
  `{"username", "password", "authApp", "sessionType"}` or an
  `Authorization: Basic` header, as MariaDB Internal apps do, so `curl -u` and
  clients without SCRAM can sign in. The daemon derives the SCRAM key from the
  password and compares it with the stored one, so existing users work
  unchanged; like every auth app, this is only available over HTTPS. MRS
  accepted SCRAM only. Suite tests `authentication_mrs_password_post_jwt`
  and `authentication_mrs_password_get_cookie`.
- **A SCRAM proof must be as long as the client signature.** The
  `clientProof` of the final SCRAM message must have exactly the 32 bytes of
  SCRAM-SHA-256's client signature; a shorter or longer one is refused with
  401. MRS took a proof of any length and left the signature's bytes past its
  end as they were, so a valid proof without its last byte was accepted when
  that byte was zero. Unit test `MrsScramProof.a_proof_of_another_length_does_not`.
- **Row group security compares levels as its match level says.** For an
  object with row group security (`mrs_rest_object_row_group_security`), a
  user reads the rows of the groups whose level in the hierarchy is higher
  than, equal to or higher than, equal to, equal to or lower than, or lower
  than the configured level, as `match_level` names it. MRS read the ENUM's
  index, which counts from 1, as the match level, which counts from 0, so
  each level compared as the next one did and `LOWER` failed with 500. A user
  in no group reads the rows of no group (MRS answered 500); a match level
  restd does not know lets no group's rows through and is logged. Attack test
  `test_row_groups.py`.

- **Options are inherited one by one.** An endpoint takes each option it does
  not name from its REST schema, then the service, also inside groups such as
  `result` or `sqlQuery`. In MRS an endpoint that named one option of a group
  lost the others its schema or service had set. A null is a value of its own
  and hides the inherited one.

- **JSON-Relational Duality Views** are what MRS 4.1 and later call REST data
  mapping views. The flags in the options of `data_mapping` and
  `data_mapping_reference` are `dualityViewInsert`, `dualityViewUpdate`,
  `dualityViewDelete` and `dualityViewNoCheck`; without them restd reads
  `duality_view_insert` and so on, which every version has written. The
  `dataMappingView...` flags of MRS 4.1 are not read.

- **A document is updated with its nested rows, on every level.** A PUT takes
  the whole document and makes the rows what it says; MRS failed with 500 for
  most changes below the first level, updated rows the view keeps read-only
  through `INSERT ... ON DUPLICATE KEY UPDATE`, and left grandchildren behind.
  What each table allows is set with its own `@INSERT`, `@UPDATE` and
  `@DELETE`; what it does not allow is refused with 400 and the table's name.

  | In the document | List (1:n) | Object (n:1, 1:1), also unnested |
  |---|---|---|
  | changed values | row updated (`@UPDATE`) | row updated (`@UPDATE`), for all that refer to it |
  | new, without its key | row inserted (`@INSERT`), omitted fields get their defaults | row inserted (`@INSERT`) and referred to |
  | key of an existing row | row moved here, if the view may update its table | the reference changes (the parent's `@UPDATE`) |
  | removed | row deleted with its own lists (`@DELETE`); without it the foreign key is set to NULL, which needs `@UPDATE` | `null` or `{}` ends the reference, the row stays |
  | field omitted | unchanged; `[]` removes all rows | unchanged |
  | unchanged | accepted, whatever the view allows | accepted |

  - A nested table can only be changed if its key is in the document. Without
    it, and for an unnested list, its rows can be sent along unchanged.
  - A row the document has twice must have the same new values in both places.
  - A row removed from one list that is still in another list of the same table
    with another foreign key (`home` and `away` players) is not deleted: only
    the foreign key of the first list is set to NULL.
  - A nested row cannot name another parent than the document it is in: if the
    view has the foreign key as a field, a different value is refused.
  - A row can move to a new row of the document, but not out of one that the
    same PUT removes: move it first, then remove its old parent.
  - With row ownership, rows that belong to documents of other users cannot be
    taken over, and nested rows of the owned table that belong to other users
    cannot be changed or removed (403). The object of a to-one relationship is
    only protected if its table is the owned one. Any other table counts as
    shared: do not give it `@UPDATE`, or lists with `@DELETE`, if its rows
    are private to a user.
  - An existing row must be complete: an omitted field that is part of the
    ETag is refused. Columns that do not change are not written, and dates keep
    their value instead of following `ON UPDATE CURRENT_TIMESTAMP`.
  - Suite test `duality_view_nested_updates`, unit tests `JsonMappingUpdate.*`.

- **Compared with the Duality Views of Oracle Database 23ai**, the rights per
  table and column, the insert, update and delete of nested rows, the ETag over
  all levels and read-only keys work the same. These differ:
  - A view without annotations is read-only in both, but `@NOCHECK` does not
    make a changed read-only field be ignored: it is refused.
  - A nested list or object that is omitted from a PUT stays as it is, and a
    missing scalar field is refused; Oracle does not say what it does.
  - Deleting a document never deletes the row of a to-one object, which other
    documents can share; Oracle does with `WITH DELETE` once nobody refers to
    it.
  - A PUT without `_metadata.etag` is accepted and overwrites; one with an
    outdated ETag gets 412 in both.

- **No links by default.** Answers have `links` only when the service, the REST
  schema or the endpoint sets `{"result": {"includeLinks": true}}`; MRS
  includes them unless the option is `false`. The option also holds for the
  answers of `POST` and `PUT`, where MRS always includes them. Only the metadata
  catalog always has them, as in MRS. A feed keeps
  `limit`, `offset`, `count` and `hasMore`, which is what the SDKs page with.

- **The endpoint response cache** (`result.cacheTimeToLive` in an endpoint's
  options):
  - A cached answer is at most its time-to-live old; nothing else ends an
    entry, on this daemon or another.
  - The cache holds 64 MB by default (MRS: 1 MB;
    `responseCache.maxCacheSize` in the global options).
  - The `Accept` variant of an answer (big integers as strings) is part of the
    key; MRS answered both variants with whichever came first.
  - An endpoint with row group security or `passthroughDbUser` is not cached:
    the key has the owner of the rows and no more, so one user got the answer
    made for another.
  - A cache hit of an endpoint without authentication is answered on the I/O
    thread, before a database connection is taken.
  - An expired entry counts as a miss (MRS: a hit), and a newer answer
    replaces the entry of its key.
  - **A client sees its own writes:** after a POST, PUT or DELETE of a REST
    session on a data endpoint, that session's reads of a cached endpoint skip the cache for one
    time-to-live of the endpoint and wait on their server for the write's
    GTID, as a read with `$asof` does (`sqlQuery.wait`, then they run where
    the writes go; the wait fails no request). Their answers replace the
    cached ones. The servers need
    the binary log for the wait; with Galera's `failover_sync_reads` every
    read waits for the cluster and none for a GTID. Other sessions, requests without
    a session, and the same user on another daemon get the cached answer
    until it expires; `$asof` (the SDKs' `readOwnWrites`) is what holds
    across daemons.

## Test-suite only

- The upstream test fixtures declared `VECTOR` columns and routine parameters
  without a dimension and stored vectors of different lengths; the suite's
  copies declare `VECTOR(2)`/`VECTOR(3)` with consistent values (and
  `set_vector` returns a different 3-element vector instead of appending),
  with results recorded on MariaDB.
- `mariadb-install-db` creates anonymous accounts that shadow every `'%'`
  account for local connections; the harness and the smoke test drop them.
