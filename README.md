# mariadb-restd: MariaDB REST Daemon

mariadb-restd ("restd" for short) is the **MariaDB REST Service** daemon: it
serves REST endpoints for MariaDB tables, views, stored procedures, functions
and JavaScript/TypeScript scripts, as defined in the REST service metadata
schema (`mariadb_rest_service`, version 5.0, deployed by MariaDB Shell's
`CONFIGURE REST METADATA`) of a MariaDB server.

It is a fork of the MySQL REST Service (MRS) plugin of MySQL Router (`router/`
in mysql-server), without the router's connection routing, InnoDB
Cluster/ClusterSet support, bootstrap and X protocol, ported to MariaDB: it is
built against MariaDB Connector/C and runs against a MariaDB server, 11.7 or
later (the metadata schema's ids are `UUID`s with `UUID_v7()` defaults). It
serves metadata schema 5.0.x only and refuses to start on another version.
What it does differently from the MySQL REST Service is listed in
[docs/mariadb-differences.md](docs/mariadb-differences.md).

> **Status:** work in progress. restd builds and passes its tests on Linux,
> macOS and Windows against MariaDB 11.8 and 13.2; see [docs/PLAN.md](docs/PLAN.md)
> and [docs/PROGRESS.md](docs/PROGRESS.md). Self-contained packages for Linux,
> macOS and Windows are on the
> [releases page](https://github.com/mariadb-corporation/rest-daemon/releases)
> (pre-releases so far).

## Installing

`install.sh` (Linux, macOS) and `install.ps1` (Windows) install a release
package for this machine: they read the release's `SHA256SUMS`, download and
verify the matching package, unpack it into a folder per version and link its
programs (`mariadb-restd`, `mariadb-restd-passwd`, `mariadb-restd-keyring`,
`mariadb-restd-plugin-info`). Every release so far is a pre-release, which
needs `--pre-release` (`-PreRelease`) or a release tag:

```sh
curl -fsSL https://github.com/mariadb-corporation/rest-daemon/raw/main/install.sh | bash -s -- --pre-release
```

```powershell
$env:MARIADB_RESTD_PRERELEASE = 1
irm https://github.com/mariadb-corporation/rest-daemon/raw/main/install.ps1 | iex
```

| | Linux, macOS | Windows |
|---|---|---|
| Versions | `~/.local/share/mariadb-restd/<version>` | `%LOCALAPPDATA%\Programs\mariadb-restd\<version>` |
| Programs | symlinks in `~/.local/bin` | `.cmd` shims in `<prefix>\bin` |

The newest two versions are kept. Settings, as environment variables (and
parameters of `install.ps1`): `MARIADB_RESTD_TAG` (`-Tag`, a release such as
`v26.10.1`), `MARIADB_RESTD_PRERELEASE` (`-PreRelease`), `MARIADB_RESTD_PREFIX`
(`-Prefix`), `MARIADB_RESTD_BINDIR` (`-BinDir`), `MARIADB_RESTD_SHA256SUMS`
(`-Sha256Sums`, a local copy of the release's checksums to verify against,
with a tag), `MARIADB_RESTD_REPO` (`-Repo`) and, on Windows,
`MARIADB_RESTD_ADDTOPATH` (`-AddToPath`, add the shims' folder to the user
`PATH`). The Linux packages need glibc 2.34 or later; Windows on ARM runs the
x64 package under emulation. Installs started at the same time into one prefix
wait for each other. The scripts work like MariaDB Shell's installers.

## Building

### Requirements

- CMake 3.24 or later and a C++23 compiler (tested: GCC 15, AppleClang 21,
  MSVC 2022 17.14)
- **MariaDB Connector/C** 3.4 or later, built with OpenSSL, and OpenSSL 3:
  by default, configure gets both from [vcpkg](https://vcpkg.io), as MariaDB
  Shell does (below). Alternatively, pass a Connector/C installation with
  `MARIADB_CONNECTOR_DIR` (a release package, Homebrew's
  `mariadb-connector-c`, Debian's `libmariadb-dev`, ...); OpenSSL is then
  taken from the system or `OPENSSL_ROOT_DIR`
- ICU 69 or later (system packages on Linux/macOS; on Windows, e.g. the official ICU
  zip), or from vcpkg with `-DVCPKG_MANIFEST_FEATURES=icu`, as the release
  packages do
- optional: the **JIT executor library** (`libjitexecutor` and its headers),
  needed for MRS scripts; built from `ext/polyglot` (below)

### CMake options

| Option | |
|---|---|
| `MARIADB_CONNECTOR_DIR` | prefix of a MariaDB Connector/C installation; without it, Connector/C and OpenSSL come from vcpkg |
| `WITH_VCPKG_TRIPLET` | vcpkg triplet to get the dependencies with (default: the dynamic triplet of the host, if `MARIADB_CONNECTOR_DIR` is not set; `OFF`: no vcpkg) |
| `VCPKG_ROOT` | the vcpkg checkout (default: `$VCPKG_ROOT` if it is a vcpkg git checkout, else `../vcpkg`, cloned if missing) |
| `MRS_JIT_EXECUTOR_LIB` | directory with `libjitexecutor` and its headers; without it (and without `WITH_JIT_EXECUTOR`), restd is built without MRS script support |
| `WITH_JIT_EXECUTOR` | build `libjitexecutor` from `ext/polyglot` at configure time, downloading GraalVM and Maven (`OFF`) |
| `RESTD_DEPS_DIR` | where `WITH_JIT_EXECUTOR` puts GraalVM, Maven and the Graal sources (`../restd-deps`) |
| `WITH_UNIT_TESTS` | build the unit tests and the test tools (`OFF`) |
| `WITH_COMPONENT_TESTS` | build the component tests, needs `WITH_UNIT_TESTS` (`OFF`) |
| `WITH_ASAN`, `WITH_UBSAN`, `WITH_TSAN` | build the whole tree with AddressSanitizer, UndefinedBehaviorSanitizer (both may be on) or ThreadSanitizer, for testing; see [Testing](#testing) (`OFF`) |
| `WITH_FUZZERS` | build the libFuzzer targets of `fuzz/` as ctest tests (label `fuzz`); LLVM's clang only, needs `WITH_UNIT_TESTS`, turns on `WITH_ASAN` and `WITH_UBSAN` (`OFF`) |
| `MRSD_FUZZ_SECONDS` | how long each fuzz test runs (`10`) |
| `MRSD_FUZZ_JOBS` | fuzzing processes per fuzz test, libFuzzer's `-fork`, for long runs; `0` is one, in-process (`0`) |
| `VCPKG_MANIFEST_FEATURES` | `icu`: ICU from vcpkg too, instead of the system's |
| `OPENSSL_ROOT_DIR`, `ICU_ROOT` | where to find OpenSSL / ICU, if not in a default location |
| `INSTALL_GIT_HOOKS` | link the hooks in `.githooks/` into the clone at configure time (`ON`) |
| `WITH_SBOM` | write a CycloneDX SBOM of the package into it, `docs/sbom.cdx.json`; needs vcpkg and Python 3.9+ (`OFF`; the release build turns it on) |

### Dependencies from vcpkg

Without `MARIADB_CONNECTOR_DIR`, configure installs the dependencies listed in
`vcpkg.json` (Connector/C and OpenSSL) into `<build>/vcpkg_installed/<triplet>`
and builds against them, the way MariaDB Shell's `-DWITH_VCPKG_TRIPLET` works
(`cmake/bootstrap_vcpkg.cmake`):

- vcpkg is taken from `-DVCPKG_ROOT`, the `VCPKG_ROOT` environment variable
  (if it is a vcpkg git checkout: a Visual Studio developer environment sets
  it to Visual Studio's bundled vcpkg, which is ignored) or `../vcpkg` (next
  to the source tree, where MariaDB Shell's build puts it too), in that
  order. If there is no checkout there, configure clones vcpkg at the
  `builtin-baseline` commit of `vcpkg.json` and bootstraps it; a directory
  that exists and isn't a vcpkg checkout is left alone and configure stops.
- An existing checkout follows `builtin-baseline`: the next configure, of a
  new or an existing build directory, moves it to that commit (fetching it if
  needed) and bootstraps vcpkg again when the commit needs a newer executable.
  A checkout with local changes is left where it is, with a warning.
  `-DVCPKG_GIT_TAG=<ref>` opts out: that ref is what a fresh clone checks out,
  and an existing checkout is not moved.
- The triplet is the host's dynamic one (`arm64-osx-dynamic`,
  `x64-linux-dynamic`, `x64-windows`, ...), as restd links the shared
  `libmariadb`; choose another with `-DWITH_VCPKG_TRIPLET=<triplet>`.
- A vcpkg toolchain file passed with `-DCMAKE_TOOLCHAIN_FILE` is used as is.

### JIT executor library

`ext/polyglot` builds `libjitexecutor` (the GraalVM Polyglot Native API with
the patch in `polyglot-nativeapi/patches`) into
`ext/polyglot/polyglot-nativeapi-native-library/target`, the directory to pass
as `MRS_JIT_EXECUTOR_LIB`. It needs GraalVM 23.0.1, its source code and Maven.

`-DWITH_JIT_EXECUTOR=ON` does all of it at configure time
(`cmake/bootstrap_jit_executor.cmake`): it downloads GraalVM CE for JDK
23.0.1 and Maven (checksums pinned), sparse-clones the Graal sources at
`jdk-23.0.1`, all into `RESTD_DEPS_DIR` (`../restd-deps`), runs `mvn package`
and uses its output. The first configure takes a few minutes (about 3 on an
M-series Mac); later ones reuse the library until the versions, the poms or
the patch change. `native-image` asks for a 20 GB heap.

By hand:

```sh
cd ext/polyglot
JAVA_HOME=/path/to/graalvm-community-openjdk-23.0.1/Home \
GRAALJDK_ROOT=/path/to/graal-jdk-23.0.1 \
PATH=$JAVA_HOME/bin:$PATH mvn package
```

On Windows, run it from a `vcvars64.bat` environment; see `ext/polyglot/README.txt`.

### Linux / macOS

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DMRS_JIT_EXECUTOR_LIB=$PWD/ext/polyglot/polyglot-nativeapi-native-library/target
cmake --build build
```

With an installed Connector/C instead of vcpkg's, add e.g.
`-DMARIADB_CONNECTOR_DIR=/opt/homebrew/opt/mariadb-connector-c`.

On macOS, OpenSSL and ICU are found in Homebrew's default locations.

### Windows

restd is built for x64 (the JIT executor library is x64 only on Windows). From
a Visual Studio 2022 developer environment (`vcvarsall.bat amd64`, or
`arm64_amd64` on Windows on ARM), with Connector/C and OpenSSL from vcpkg
(triplet `x64-windows`):

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DICU_ROOT=C:\path\to\icu ^
  -DMRS_JIT_EXECUTOR_LIB=%CD%\ext\polyglot\polyglot-nativeapi-native-library\target
cmake --build build
```

At run time, the DLLs of Connector/C (`libmariadb.dll`), OpenSSL (in
`build\vcpkg_installed\x64-windows\bin`) and ICU must be on `PATH`.

### Build output

In the build directory:

- `runtime_output_directory/`: `mariadb-restd` (the daemon), `mariadb-restd-keyring`
  (keyring tool), `mariadb-restd-passwd` (password file tool for HTTP basic
  auth), `mariadb-restd-plugin-info` and, with the tests, `mysql_server_mock` and
  `mariadb-restd-mrs-client` (the REST functional suite's client)
- `plugin_output_directory/`: the plugins (`mariadb_rest_service`,
  `http_server`, `jit_executor`, ...)

`mariadb-restd` runs from the build directory as it is: without a
`plugin_folder` option, it loads the plugins from `plugin_output_directory/`
when the installed layout's plugin folder (`../lib/mariadb-restd`, Windows
`..\lib`) does not exist.

The program name (`mariadb-restd`), the product name and the package metadata
are set in `cmake/settings.cmake`, the version in `VERSION`.

### Packages

`cmake --build build --target package` (CPack) builds the packages of the
configured layout. Build them without `WITH_UNIT_TESTS`.

| `INSTALL_LAYOUT` | Packages | Layout |
|---|---|---|
| `STANDALONE` (default) | `.tar.gz` (Linux, macOS), `.zip` (Windows) | relocatable: `bin/`, `lib/` (plugins in `lib/mariadb-restd/`), `docs/`; the defaults are relative to the executable |
| `SYSTEM` (with `-DCMAKE_INSTALL_PREFIX=/usr`) | `.deb`, `.rpm` | `/usr/bin`, `/usr/lib/mariadb-restd/` (plugins), `/usr/lib/mariadb-restd/private/` (libraries), `/etc/mariadb-restd`, `/var/lib/mariadb-restd`, `/var/log/mariadb-restd` |

The packages bundle Connector/C (`libmariadb`) and the JIT executor library; the `STANDALONE` packages also bundle OpenSSL and ICU, which
deb/rpm take from the system. The deb/rpm packages add a systemd unit, a
`mariadb-restd` service account (sysusers.d) and its folders (tmpfiles.d); the
service is enabled after `--setup`. Building packages needs `patchelf` on
Linux, `dpkg-shlibdeps` for deb and `rpmbuild` for rpm. The Windows packages
include the MSVC runtime.

With `-DWITH_SBOM=ON`, as the release build configures it, every package
carries a CycloneDX 1.6 SBOM, `docs/sbom.cdx.json` (`share/doc/mariadb-restd/`
in deb/rpm), written by `tools/release/sbom.py` as the last install rule
(`cmake/sbom.cmake`). It lists the vcpkg ports the package bundles (from
vcpkg's `vcpkg.spdx.json` records), the GraalVM release and polyglot artifacts
the JIT executor library is built from (pinned in
`cmake/bootstrap_jit_executor.cmake` and `ext/polyglot/pom.xml`), the code in
`extra/` that reaches the package (libcno, rapidjson), the MSVC runtime, and,
as the daemon's pedigree, the MySQL Router commit it was forked from. Each
component names its files in the package; a native file no component accounts
for fails the install, so a library added to the package needs an entry in
`tools/release/sbom.py`.

**Release packages** (`.github/workflows/rest-daemon-release.yml`, started by
hand on `release/candidate`, never by a push; every run waits until a reviewer
of the `release-build` environment approves it): built on GitHub-hosted runners for
macOS x64 and arm64, Windows x64 and arm64 and Linux x64 and arm64, each
uploaded as the artifact `pkg-<os>-<arch>` of the run. The Linux packages are
built in a Rocky Linux 9 container (`docker/linux-rocky9.Dockerfile`), so they
run on glibc 2.34 and later (RHEL 9+, Ubuntu 22.04+, Debian 12+). The macOS
packages run on the two latest macOS releases, macOS 15 and later: every
component, the vcpkg ports and the JIT executor library included, is built for
the deployment target in `cmake/macos_deployment_target.cmake`. GraalVM has
no Windows ARM64 release, so the Windows arm64 leg builds x64 restd and the x64
JIT executor library on an ARM64 runner (`vcvarsall arm64_amd64`); its package
is an x64 one that runs on Windows on ARM under emulation. Every leg runs
`tools/release/build_package.sh`, which takes Connector/C, OpenSSL and ICU
from vcpkg; the JIT executor library and vcpkg's binary cache are kept with
`actions/cache`, so the library is rebuilt only when `ext/polyglot` or
`cmake/bootstrap_jit_executor.cmake` change (on macOS, also the deployment
target).

**macOS signing** (`.github/workflows/sign-macos.yml`, called by a build
started with `sign=true`, as `/release` always starts it): once every platform
has built, and after a second `release-build` approval, every Mach-O file in
the two macOS packages is signed with the Developer ID (hardened runtime,
secure timestamp) and notarized by Apple, and the signed tarballs replace the
`pkg-macos-*` artifacts; the run then carries a `macos-signed-<Team ID>`
artifact. `mariadb-restd` gets the `allow-jit` entitlement
(`packaging/macos/entitlements.plist`), without which the hardened runtime
keeps the JIT executor from compiling MRS scripts. The work is
`tools/release/sign_macos_package.sh <package.tar.gz> <out dir>`, which also
runs on a Mac (`SIGN_IDENTITY=-` signs ad hoc, without notarizing).

**Package verification** (`.github/workflows/verify-packages.yml`, after every
successful release run, or started by hand with a run id): each package is
unpacked on a pristine GitHub-hosted runner of its platform (Ubuntu x64 and
arm64, macOS 15 x64, macOS 15 and 26 arm64, Windows x64 and, for the x64
package under emulation, Windows on ARM) and checked by
`tools/release/verify_package.sh`:
the layout, `--version`, that every plugin loads, the keyring tool, a daemon
started with the HTTP server and the REST API that serves requests, and that
no binary depends on anything outside the package except the OS (and on
Windows the MSVC runtime), and that the SBOM matches the package
(`tools/release/sbom.py check`). On macOS, no binary may ask for a macOS newer than
the deployment target. For a signed build, the macOS legs also require
every binary to carry the signing team's signature with the hardened runtime
and to be notarized, and `mariadb-restd` to have the `allow-jit` entitlement.
When every platform passes, the run records an artifact
`verified-build-<run id>`. The script runs on any unpacked package:
`EXPECT_VERSION=<version> [EXPECT_TEAM_ID=<team>] tools/release/verify_package.sh <dir>`.

**Publishing a release** (`.github/workflows/publish-release.yml`, started by
hand with a build run id, blank for the latest successful one): refuses a
build run that didn't succeed or has no `verified-build-<run id>` artifact,
takes one package per platform from its artifacts (the Windows package of the
x64 leg), takes each package's SBOM out of it as `<package>.cdx.json` (a
package without one is refused), writes `SHA256SUMS` over both and creates or updates the GitHub release
`v<version>` (`VERSION` at the build's commit) on that commit. `dry_run`
assembles and checks everything without creating a release; `prerelease`
keeps it out of `/releases/latest/`. The packages are self-contained, so a
release is the five packages, their SBOMs and their checksums, plus the build commit's
`install.sh` and `install.ps1` as a record (users run the ones on `main`); its
notes give the install commands, with the tag pinned for a pre-release, and
`notes` puts Markdown of its own before them, such as the changes of the
release (`gh workflow run publish-release.yml ... -F notes=@changes.md`; a
re-publish without it drops that part).

**The whole procedure** (version bump PR, moving `release/candidate` and
starting the signed build, the build's two approvals, verification, publish) is the Claude Code command `/release`
(`.claude/commands/release.md`, `/release --help`), with the checks and waiting
in `tools/release/release.py`; it pre-releases by default, `--official` for a
release, `--dry-run` to publish nothing.

## Setting up a deployment

`mariadb-restd --setup` prepares a self-contained deployment directory for a
MariaDB server that has the REST service metadata schema (created with the
MariaDB shell's `CONFIGURE REST METADATA`):

```sh
mariadb-restd --setup admin@db1.example.com:3306 -d /srv/restd
/srv/restd/start.sh          # start.ps1 on Windows; stop.sh / stop.ps1 to stop
```

It registers the instance in the REST metadata (table `rest_daemon`; the
server generates the instance's UUID, written to the configuration as
`rest_daemon_id`), creates a server account `mariadb_restd_<random>` with the
`mariadb_rest_service_meta_provider` and `mariadb_rest_service_data_provider`
roles (the first is its default role; MariaDB activates one role at a time), stores its password and the JWT secret in a keyring, creates a
self-signed TLS certificate and writes `mariadb-restd.conf` (HTTPS on port
8443). The account in the URI needs to create accounts, grant those roles and
write the MRS metadata; passwords that aren't given are prompted for. If
anything fails, what was created is removed again.

| Option | |
|---|---|
| `-d`, `--directory` | the deployment directory (created if needed); without it, the default folders (`mariadb-restd --help` lists them; `/etc/mariadb-restd`, `/var/lib/mariadb-restd`, ... for deb/rpm) |
| `-u`, `--user` | the system account that runs restd, owner of the created files (needed when running as root without `-d`) |
| `--name` | name of the instance in the REST metadata (default: `<hostname>:<HTTP port>`) |
| `--report-host` | host name stored in the REST metadata (default: the local host name) |
| `--metadata-schema` | the REST metadata schema to serve, `<prefix>mariadb_rest_service<postfix>` (default: `mariadb_rest_service`); the roles follow it |
| `--metadata-account`, `--data-account` | use these server accounts (passwords prompted for) instead of a generated one |
| `--jwt-secret` | secret for signing JSON Web Tokens; the same for all instances of the same MRS metadata |
| `--developer`, `--developer-debug-port` | also serve the services in development by this developer |
| `--failover-nodes` | the other nodes of the server's Galera Cluster, or the server's replicas, `host[:port],...`; turns the failover on ([Galera Cluster](#galera-cluster-failover), [primary with replicas](#failover-for-a-primary-with-replicas)) |
| `--failover-mode` | with `--failover-nodes`: `galera` or `replication`, when it is not what the setup finds by asking the server (the asynchronous replicas of a Galera node: `replication`) |
| `--socket` | connect through a Unix socket (URI host `localhost`); the deployment uses it too |
| `--ssl-mode`, `--ssl-ca`, `--ssl-capath`, `--ssl-crl`, `--ssl-crlpath`, `--ssl-cipher`, `--tls-version` | TLS to the MariaDB server, for the setup and the deployment |
| `--conf-set-option=<section>.<option>=<value>` | set or add an option of the generated configuration, e.g. `http_server.port=8080` |
| `--master-key-reader`, `--master-key-writer` | commands that read/store the keyring's master key, instead of a key file |
| `--force` | overwrite an existing deployment, keeping its accounts and JWT secret |

`mariadb-restd --setup --help` describes all options.

With the deb/rpm packages, which create the `mariadb-restd` service account and
a systemd unit:

```sh
sudo mariadb-restd --setup admin@db1.example.com:3306 --user mariadb-restd
sudo systemctl enable --now mariadb-restd
```

## Configuration

`--setup` writes the configuration; it can also be written by hand. A minimal
one:

```ini
[DEFAULT]
logging_folder=/var/log/mariadb-restd
runtime_folder=/var/run/mariadb-restd
data_folder=/var/lib/mariadb-restd
keyring_path=/var/lib/mariadb-restd/keyring
master_key_path=/etc/mariadb-restd/mariadb-restd.key

[http_server]
port=8443
ssl=1
ssl_cert=/etc/mariadb-restd/server-cert.pem
ssl_key=/etc/mariadb-restd/server-key.pem

[mariadb_rest_service]
metadata_user=mrs_user
read_write_destinations=db1.example.com:3306
rest_daemon_id=0199a1b2-6c3e-7d41-9a0f-2b8c4d5e6f70
```

`rest_daemon_id` is the UUID of the instance's row in the metadata table
`rest_daemon` (`--setup` registers it); at start-up restd refuses to run when
the metadata holds the same name and address under another id.

The account in `metadata_user` needs the `mariadb_rest_service_meta_provider` and
`mariadb_rest_service_data_provider` roles; its password, and the secret used
to sign JWTs, are read from the keyring:

```sh
mariadb-restd-keyring init /var/lib/mariadb-restd/keyring --master-key-file=/etc/mariadb-restd/mariadb-restd.key
mariadb-restd-keyring set  /var/lib/mariadb-restd/keyring mrs_user password '<password>' \
  --master-key-file=/etc/mariadb-restd/mariadb-restd.key
mariadb-restd-keyring set  /var/lib/mariadb-restd/keyring rest-user jwt_secret '<secret>' \
  --master-key-file=/etc/mariadb-restd/mariadb-restd.key
```

Start it with `mariadb-restd -c <config file>`. Without `-c`, it reads
`mariadb-restd.conf` from its configuration folder (`mariadb-restd --help` lists
the locations). It logs to `mariadb-restd.log` in `logging_folder`.

### The `[http_server]` section: HTTP/2 and request threads

restd speaks HTTP/1.1 and HTTP/2. A client chooses HTTP/2 in the TLS
handshake (ALPN `h2`, what browsers and `curl` do by themselves) or, without
TLS, by starting with the HTTP/2 preface (`curl --http2-prior-knowledge`).
`Upgrade: h2c` is not supported; such a request is served as HTTP/1.1.

An HTTP/2 connection carries many requests at once, each on a stream of its
own. A request that takes long holds up only its stream: the others on the
connection are answered as they finish, in any order. An HTTP/1.1 connection
still handles one request at a time.

The requests are handled by request threads, not by the threads that read and
write the connections. A request that can't take long (a file of
`static_folder` up to 256 KiB, an unknown path; neither with `require_realm`,
which computes a password hash) is answered by the I/O thread itself. With `request_threads=0` the I/O threads handle all requests,
as before: a request that takes long then holds up every connection of its
I/O thread.

| Option | |
|---|---|
| `http2` | `1` (default) or `0`: whether clients may use HTTP/2 |
| `http2_max_concurrent_streams` | requests a client may have open on one HTTP/2 connection (default 100, 1 to 1000); a client that has that many requests being handled gets `503` for the next |
| `request_threads` | threads that handle the requests (default: twice the I/O threads, at least 8; at most 1024); `0`: the I/O threads handle them |

At most `request_threads` requests are handled at a time; more wait their
turn. Each needs a database connection, and restd keeps that many (plus
three) open per kind by default.

The request bodies of one HTTP/2 connection share a limit of four times
`max_request_body_size`: a request whose body would go over it while others
are still being received or handled gets `503` and can be sent again.
The response bodies a client has not read yet share a limit of four times
`max_response_body_size` in the same way.

When restd is stopped, a request that is being handled still gets its
response. An HTTP/2 client is told that no new request is taken (`GOAWAY`);
a request it has not sent completely is refused (`REFUSED_STREAM`), so the
client knows that it was not carried out. Connections that are still open
30 seconds after the stop are closed.

### The `[mariadb_rest_service]` section

| Option | |
|---|---|
| `metadata_user` | **required**, the account restd reads the REST metadata with (`--setup`: `--metadata-account`) |
| `data_user` | the account for the REST requests' data access (`--setup`: `--data-account`); defaults to `metadata_user` |
| `read_write_destinations` | **required**, comma-separated `host[:port]`, `[ipv6]:port` or `local:/path/to/mysql.sock`; port 3306 if omitted |
| `read_only_destinations` | same format; defaults to the read-write destinations |
| `metadata_schema` | the REST metadata schema this instance serves, `<prefix>mariadb_rest_service<postfix>` (default: `mariadb_rest_service`); the role names (`<prefix>mariadb_rest_service_meta_provider<postfix>`, ...) follow it |
| `rest_daemon_id` | **required**, the instance's UUID in the metadata; a master key reader gets it as `REST_DAEMON_ID` |
| `ssl_mode` | TLS to the servers: `DISABLED`, `PREFERRED` (default), `REQUIRED`, `VERIFY_CA`, `VERIFY_IDENTITY` |
| `ssl_ca`, `ssl_capath`, `ssl_crl`, `ssl_crlpath` | CA and CRL files/directories for verifying the servers |
| `ssl_cipher`, `ssl_curves`, `tls_version` | TLS ciphers, curves and versions |
| `metadata_refresh_interval`, `wait_for_metadata_schema_access`, `developer`, `developer_debug_port` | as in the MySQL REST Service |

The section was `[mysql_rest_service]` and these options carried a `mysql_`
prefix (`mysql_user`, `mysql_user_data_access`, `mysql_read_write_destinations`,
`mysql_ssl_mode`, ...) until 26.10.0. The old names are still read, with a
deprecation warning in the log; so is the `ROUTER_PID` environment variable
(now `MARIADB_RESTD_PID`). MySQL Router's `mysql_read_write_route` /
`mysql_read_only_route` (routing plugins) don't exist: the servers are named in
the section directly.

The optional `[rest_daemon]` plugin (MySQL Router: `rest_router`) serves the
instance's status at `/api/20190715/daemon/status`.

### Galera Cluster failover

With `failover_mode=galera` restd follows the nodes of a MariaDB Galera
Cluster and moves its own connections when one fails. Nothing is opened to the
outside: this is not a router for other clients.

```ini
[mariadb_rest_service]
read_write_destinations=db1:3306,db2:3306,db3:3306
read_only_destinations=db1:3306,db2:3306,db3:3306
failover_mode=galera
```

`mariadb-restd --setup admin@db1:3306 --failover-nodes db2:3306,db3:3306`
writes this, after checking that the nodes are in the server's cluster.

- **Writes** go to one node: the first usable one of
  `read_write_destinations`, in that order, so that every instance with the
  same list writes to the same node. When it fails the writes move to the
  next one, usually within a second. When it returns they move back after
  `failover_failback_delay`.
- **Reads** go in turn to the usable nodes of `read_only_destinations`;
  without that option, to the writer.
- A node is usable when it answers, is in the primary component
  (`wsrep_cluster_status`), is ready (`wsrep_ready`), is Synced or
  Donor/Desynced and doesn't reject queries (`wsrep_reject_queries`). A node
  with `read_only=ON` takes reads only. A desynced node takes reads only
  when no synced one is left.
- **A cluster run with one writable node** (the others have `read_only=ON`):
  the writes follow the node that is writable. When they are moved (the old
  writer is made read-only, then another node writable), requests that arrive
  in between wait for the new writer, for up to twice the check interval plus
  the check timeout (6 s by default); a write to a table that the old writer
  refused in that moment runs once more on the new one; one that was
  committing just then is answered `503`, and nothing of it is stored. They
  wait only while another node that may take the writes is usable (one of
  `read_write_destinations`, or a discovered one). When
  the writer fails, writes are answered `503` until someone makes another node
  writable; reads go on.
- A request that was running on the failed node is answered `503 Service
  Unavailable`; it is not repeated, as the node may have executed it. So is
  every request while no node is usable (the cluster lost its quorum). A
  write that lost against another transaction (deadlock, error 1213) is
  answered `409 Conflict` and can be sent again.
- A client sees its own writes: a read waits until its node has applied what
  the cluster committed before it (`failover_sync_reads`, about a
  millisecond).

| Option | |
|---|---|
| `failover_mode` | `none` (default), `galera`, or `replication` ([below](#failover-for-a-primary-with-replicas)) |
| `failover_check_interval` | seconds between two checks of a node (default 1, fractions allowed) |
| `failover_check_timeout` | seconds a node has to answer a check (default 2) |
| `failover_failback_delay` | seconds a returning node must be usable before it takes the writes back (default 30) |
| `failover_sync_reads` | `1` (default) or `0`: reads wait for the writes the cluster committed before them |
| `failover_discover_nodes` | `0` (default) or `1`: also use the members of the cluster that aren't configured |

Each change is logged once (`Failover: writes move from db1:3306 to
db2:3306`, `Failover: node db1:3306 is not used: ...`). With the
`[rest_daemon]` plugin configured and a `require_realm` set for it,
`/api/20190715/daemon/failover` returns the writer and the state of every
node to the users of that realm.

With `failover_discover_nodes=1` restd also uses the members of the cluster
that the configuration doesn't name, so that a node added to the cluster needs
no change of the configuration. It reads the members from the usable nodes
(`wsrep_incoming_addresses`) and checks them like the configured ones. They
take reads (if `read_only_destinations` is set), and writes only while no
configured node can; a member is dropped when it leaves the cluster. The
members must advertise an address restd can reach (`wsrep_node_incoming_address`;
a member that advertises port 0 is tried on the port of the node that lists
it): one it can't reach, or a second address of a node it already knows, is
named once in the log and not used. The list isn't stored: restd starts from
the configured nodes, so name at least two.

A node that is listed under two addresses, its name and its IP for example, is
used once, under the first of them; the log and the status endpoint name the
second. A second address stays in use for what the first isn't listed for: the
name in the read-write list and the IP in the read-only one.

While the cluster decides that a member has failed (`evs.suspect_timeout`,
5 s by default) its other nodes answer neither writes nor, with
`failover_sync_reads`, reads; a read that waits longer than its time limit is
answered `504`.

A request that is running on a node that stops answering without closing its
connections (a frozen host, a network partition) waits for the read timeout
(30 s) before it is answered 503.

### Failover for a primary with replicas

With `failover_mode=replication` restd follows a primary and its asynchronous
replicas: writes go to the primary, reads to the replicas. When another server
is made the primary, restd's connections follow. restd doesn't promote a
replica itself; that is the job of whoever runs the servers (MaxScale, a
script, a person).

```ini
[mariadb_rest_service]
read_write_destinations=db1:3306,db2:3306,db3:3306
read_only_destinations=db1:3306,db2:3306,db3:3306
failover_mode=replication
```

Name every server that may become the primary in both lists.
`mariadb-restd --setup admin@db1:3306 --failover-nodes db2:3306,db3:3306`
writes this when `db1` is the primary and the others replicate; for a server
of a Galera Cluster the same command writes `failover_mode=galera`;
`--failover-mode replication` says that a Galera node's asynchronous replicas
are meant.

- **Writes** go to the primary: the server of `read_write_destinations` that
  is not read-only and replicates from nobody. It keeps the writes while it is
  that.
- **Reads** go in turn to the servers of `read_only_destinations` that
  replicate and are not further behind the primary than
  `failover_max_replica_lag`. When there is none, every replica that answers
  takes reads, then the primary.
- **A planned promotion** (the primary is made read-only, then a replica is
  made the primary): requests that arrive in between wait for the new primary,
  for up to twice the check interval plus the check timeout (6 s by default);
  reads too, if no replica can take them.
  The writes that were running on the old primary at that moment are answered
  `503`; nothing was changed by them.
- **A primary that fails**: writes are answered `503` until a replica is made
  the primary; reads go on.
- **An old primary that comes back** as it went down, not read-only, is a
  second primary. restd names it in the log as an error and sends nothing to
  it until it is made a replica. Start servers with `read_only=ON` to avoid
  this.
- **A client sees its own writes** only if it asks to: the answer of a write
  carries `_metadata.gtid`, and a read with `{"$asof": "<gtid>"}` in its filter
  waits on its replica for that transaction, for `sqlQuery.wait` seconds
  (default 1), and then runs on the primary. Without `$asof` a read may miss a
  write of a moment ago. The servers need the binary log.

What the servers have to be like, because restd's accounts can only see so
much:

- A replica is `read_only`. One that isn't, and whose replication is stopped
  or broken, looks like a primary.
- A replica uses the default replication connection, or
  `failover_max_replica_lag` is not 0: restd then sees that a replica over a
  named connection keeps up with the primary. Without the limit such a replica
  takes reads only when no other replica does.
- The servers that may become the primary have the binary log. restd names
  one that hasn't in its log, and one with `gtid_strict_mode=OFF`, and uses
  them all the same.
- Within a replication domain one server writes at a time
  (`gtid_strict_mode=ON` keeps it so): restd compares positions by their
  sequence numbers.
- restd finds how far a replica is behind from its own checks, to the
  precision of `failover_check_interval`, not from `Seconds_Behind_Master`.
  After the primary is cut off the network a replica still counts as
  replicating until the server notices (`slave_net_timeout`, 60 s by default).
  When restd starts, and after a promotion, it takes up to the limit to find
  that a replica is behind.

| Option | |
|---|---|
| `failover_max_replica_lag` | seconds a replica may be behind the primary and still take reads (default 10; `0`: any; at most a year) |

`failover_check_interval` and `failover_check_timeout` apply as for a Galera
Cluster, and so do the log and `/api/20190715/daemon/failover`, which also
returns each server's GTID position and, for a replica, `lagSeconds`: how far
it is behind as far as restd knows, which is never more than the limit (and
nothing with `failover_max_replica_lag=0`).
`failover_failback_delay`, `failover_sync_reads` and `failover_discover_nodes`
are for a Galera Cluster only.

REST services, schemas and objects are defined in the REST metadata schema with
the MariaDB shell's REST SQL (`CREATE REST SERVICE ...`) or its VS Code
extension.

## Testing

Configure with `-DWITH_UNIT_TESTS=ON -DWITH_COMPONENT_TESTS=ON`.

**Unit and component tests** (GoogleTest, run with CTest):

```sh
ctest --test-dir build -j8
```

The component tests start `mariadb-restd` and `mysql_server_mock` processes;
cases that exercise features restd doesn't have are excluded in
[tests/component/excluded_cases.cmake](tests/component/excluded_cases.cmake).

**REST functional tests** (`tests/mrs`): the MRS tests of mysql-server's
`mysql-test/suite/router`, kept as `.test` scripts with golden `.result`
files and run by pytest against a real `mariadbd`, from a server package
(`MARIADB_PACKAGE_DIR`) or a server build tree (`MARIADB_BUILD_DIR` and
`MARIADB_SOURCE_DIR`):

```sh
python3 -m venv venv && venv/bin/pip install -r tests/mrs/requirements.txt
MRSD_BUILD=$PWD/build MARIADB_PACKAGE_DIR=/path/to/mariadb-<version>-<platform> \
  venv/bin/python -m pytest tests/mrs -q -n 4
```

The scripts carry MariaDB's SQL (upstream's MySQL-only constructs were rewritten
in the files) and the results are recorded on MariaDB. `-n 4` runs the tests
in four pytest-xdist workers, each with its own `mariadbd` (most of the suite's
time is spent waiting, so more workers than cores still help; leave `-n` out
to run serially). `-k <test>` runs single tests and `--record` rewrites the
`.result` files. Disabled tests are listed in
`tests/mrs/disabled.def`, expected failures in `tests/mrs/known_failures.def`.
On Windows, use `venv\Scripts\python`, put the DLL directories and a `perl` on
`PATH` (Git for Windows' `usr\bin` has one), and expect the tests' `exec`
commands to run through `cmd.exe`, as they do under mtr.

**Sanitizers**: `-DWITH_ASAN=ON -DWITH_UBSAN=ON` (clang or GCC; MSVC has
AddressSanitizer only) or `-DWITH_TSAN=ON` builds every target with the
sanitizers, in a build directory of its own and without the JIT executor
library (`-DWITH_JIT_EXECUTOR=OFF`, no `MRS_JIT_EXECUTOR_LIB`), which cannot be
instrumented. Undefined behaviour aborts, and leaks are reported, also on
macOS with LLVM's clang (not with Xcode's). CTest and the functional suite then
run under them; the suite fails a test in which any program it ran (restd, the
keyring tool, the REST client) wrote a sanitizer report, and shows the report.

**Fuzzing**: `-DWITH_FUZZERS=ON` with LLVM's clang (on macOS Homebrew's
`llvm`; Xcode's clang has no libFuzzer) builds the targets of `fuzz/` (raw HTTP
requests into the server connection, HTTP/2 streams whose handlers answer
late, URIs, the authentication parsers, the
`?q=` filter, a JSON body as the insert and update SQL it becomes, the small
helpers that see request data) and upstream's three HTTP targets. Each is a ctest test that runs
for `MRSD_FUZZ_SECONDS`, seeded from `fuzz/corpus/<target>`:
`ctest --test-dir <build> -L fuzz`. A failing input is written to
`artifacts/<target>/` in its build folder (`<build>/fuzz/` for the targets of
`fuzz/`); the target replays it when given the file
(`runtime_output_directory/<target> <file>`). For a long run, set
`MRSD_FUZZ_SECONDS` to 15 to 60 minutes and `MRSD_FUZZ_JOBS` to the fuzzing
processes per target (libFuzzer's `-fork`), and run fewer targets at once
(`ctest -j`). See `docs/fuzzing-plan.md`.

**Attack tests** (`tests/attack`): attacks over HTTP on a running restd, best
a sanitizer build: malformed and abusive HTTP over raw sockets (framing,
oversized requests, slow clients, connection floods), requests generated with
Hypothesis per kind of endpoint, requests Schemathesis generates from the
service's OpenAPI document, and attacks on the sign-in (SCRAM messages out of
order or mixed between sessions, forged JWTs, garbage cookies, parallel
sign-ins, floods against the rate limits) on a second restd over HTTPS, and
requests that ask for too much (deeply nested JSON, huge limits, bodies at the
size limit, expensive filters, more slow calls than database connections),
injection and traversal (SQL metacharacters in every value, `../` towards the
protected object, through a content set and out of a static folder, CR and LF
in the login's redirect), and changes under load (REST objects, schemas and
services changed and dropped while requests run, MariaDB killed and started
again, SIGTERM). After each test, restd must be alive, answer a
canary request, have written no sanitizer report and not have grown in memory
past a bound; no request may get a server error. As for the mariadb-shell-plugins,
pytest runs inside MariaDB Shell, which deploys the test server as a sandbox
(a `mariadbd` on the `PATH`) and removes it afterwards:

```sh
MRSD_BUILD=$PWD/build-asan python3 tests/attack/run_tests.py
```

The script installs `tests/attack/requirements.txt` into a temporary folder
of its own, never into the shell. `-k <pattern>` selects tests, a file name
runs that file, `ATTACK_EXAMPLES` sets the number of generated requests per
test (300) and `MRSD_LOG_LEVEL=debug` logs the exception behind each error
answer. A Hypothesis failure prints the request and the seed that reproduces
it (`--pytest=--hypothesis-seed=<n>`). On a ThreadSanitizer build, pass
`TSAN_OPTIONS=suppressions=$PWD/tests/sanitizers/tsan.supp`; the memory bound
is larger there, as ThreadSanitizer's shadow memory grows with the daemon's.

**Smoke test** (`tools/smoke/run_smoke.sh`): starts `mariadbd`, deploys the
metadata schema with MariaDB Shell's `CONFIGURE REST METADATA` (shell 26.10.2
or later; through the mariadb-shell-plugins' msm plugin when `SHELL_PLUGINS`
is given), configures restd with `--setup`, starts it, creates a REST view
with REST SQL and checks that it is served; optionally uploads and calls an
MRS script (`MRS_SCRIPTS_DIR`, needs `SHELL_PLUGINS`). See the script for its
parameters.

**Continuous integration** (`.github/workflows/rest-daemon-ci.yml`): every
pull request (unless its title has `[bypass-ci]`) starts MariaDB Shell's
self-hosted runner (`devtools-ci-start.yml`), builds restd with the JIT
executor and the tests, and runs CTest, the live-server unit tests, the MRS
functional suite and the smoke test against the MariaDB server package and
the shell the runner keeps in `~/.cache/ci`. Objects are cached with ccache in
`~/.cache/ci/ccache-restd`, the JIT executor library in
`~/.cache/ci/jit-executor/<key>` (rebuilt only when `ext/polyglot` or
`cmake/bootstrap_jit_executor.cmake` change).

**Sanitizer runs** (`.github/workflows/sanitizers.yml`): on a push to
`release/candidate` and by hand (`gh workflow run sanitizers.yml --ref
<branch>`), never on pull requests, the same runner builds restd with
AddressSanitizer, UndefinedBehaviorSanitizer and the fuzz targets, and runs
CTest, each fuzz target, the functional suite and the attack tests. Its inputs
make a long run: `fuzz_seconds`, `fuzz_jobs` (fuzzing processes per target),
`attack_examples`, and `thread_sanitizer`, a second leg built with
ThreadSanitizer that runs CTest, the functional suite and the attack tests.

## Repository layout

| | |
|---|---|
| `src/` | the router modules restd uses (harness, http, mysql_rest_service, jit_executor, ...) |
| `compat/` | replacements for the client-library internals the router code used, and what Connector/C lacks |
| `cmake/compat/` | the parts of the MySQL server's build system the router CMake files expect, the Connector/C finder |
| `extra/` | vendored code: rapidjson, libcno, googletest, duktape, MySQL server headers |
| `ext/polyglot/` | Maven build of the JIT executor library (from the MySQL Shell sources) |
| `tests/` | component tests, test helpers, REST functional tests (`tests/mrs`), test data |
| `tools/` | smoke test, analysis scripts (dependency closure, the suite's schema generator and converter) |
| `docs/` | plan, progress log, inventories, differences from the MySQL REST Service |

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

GPLv2, see [LICENSE](LICENSE).

## Trademarks

MySQL is a registered trademark of Oracle and/or its affiliates. The MariaDB
REST Daemon is not affiliated with or endorsed by Oracle.
