#!/usr/bin/env bash
# Copyright (c) 2026, 2027, MariaDB plc.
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

# Runs a REST Daemon of this source tree against the servers of cluster.sh.
#
#   restd.sh setup <n> [failover]
#                     the REST metadata and a test service on server <n>, the
#                     primary, and a deployment in .restd that writes there
#                     and reads from the other two servers. failover: with
#                     --failover-nodes, the daemon follows a promotion
#                     (failover_mode=replication)
#   restd.sh start [--mariadb_rest_service.OPTION=VALUE ...]
#                     start the daemon (HTTP on 127.0.0.1:18444, no TLS)
#   restd.sh stop
#   restd.sh log      print its log
#   restd.sh own-writes-setup <n>
#                     for own_writes.py: the table once more at
#                     /svc/app/notec, with a response cache and behind a
#                     sign-in, and the database account to sign in with.
#                     The daemon then needs TLS:
#                     restd.sh start --http_server.ssl=1 \
#                       --http_server.ssl_cert=$PWD/.restd/own_writes_cert.pem \
#                       --http_server.ssl_key=$PWD/.restd/own_writes_key.pem
#
# MRSD_BUILD: the build tree to take the daemon from (default: ../../build).
# The deployment names no plugin folder: the daemon of a build tree takes the
# plugins of its own tree, so a deployment can be started with another build
# (a sanitizer build) than the one that ran "setup".
set -euo pipefail
cd "$(dirname "$0")"

BUILD=${MRSD_BUILD:-$PWD/../../build}
BIN=$BUILD/runtime_output_directory
DEPLOY=$PWD/.restd
HTTP_PORT=18444

case "${1:-}" in
  setup)
    n=${2:?the number of the primary}
    failover=${3:-}
    readers=
    for other in 1 2 3; do
      [ "$other" = "$n" ] || readers+="${readers:+,}127.0.0.1:1331$other"
    done
    # a fresh metadata schema each time
    { echo 'DROP SCHEMA IF EXISTS mariadb_rest_service;'
      cat ../mrs/include/schema/mariadb_rest_service-5.0.0.sql \
        ../galera/service.sql; } |
      docker compose exec -T client mariadb -h "db$n" -uroot
    rm -rf "$DEPLOY"
    # the prompt for root's password reads it from here, not from the
    # command line
    sed -n 's/^MARIADB_ROOT_PASSWORD=//p' .env |
      "$BIN/mariadb-restd" --setup "root@127.0.0.1:1331$n" -d "$DEPLOY" \
        ${failover:+--failover-nodes "$readers"} \
        --jwt-secret "$(openssl rand -hex 16)" \
        --conf-set-option=http_server.port=$HTTP_PORT \
        --conf-set-option=http_server.ssl=0 \
        --conf-set-option=logger.level=debug
    # without the failover --setup writes one server; the daemon gets the
    # others when it starts
    [ -n "$failover" ] || echo "$readers" > "$DEPLOY/readers"
    ;;
  own-writes-setup)
    n=${2:?the number of the primary}
    # the account own_writes.py signs in with; its password is random and
    # stays in the deployment's folder and the client container's environment
    [ -f "$DEPLOY/own_writes_password" ] ||
      (umask 077; openssl rand -hex 16 > "$DEPLOY/own_writes_password")
    OWN_WRITES_PASSWORD=$(cat "$DEPLOY/own_writes_password") \
      docker compose exec -T -e OWN_WRITES_PASSWORD client bash -c '
        exec mariadb -h "$0" -uroot -e "
          CREATE OR REPLACE USER own_writes@\"%\"
            IDENTIFIED BY \"$OWN_WRITES_PASSWORD\";
          GRANT SELECT, INSERT, UPDATE, DELETE ON failover_test.*
            TO own_writes@\"%\""' "db$n"
    docker compose exec -T client mariadb -h "db$n" -uroot < own_writes.sql
    # a sign-in needs HTTPS: a certificate for the daemon (see "start")
    [ -f "$DEPLOY/own_writes_key.pem" ] ||
      openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj /CN=localhost \
        -keyout "$DEPLOY/own_writes_key.pem" \
        -out "$DEPLOY/own_writes_cert.pem" 2>/dev/null
    ;;
  start)
    options=()
    if [ -f "$DEPLOY/readers" ]; then
      options=(--mariadb_rest_service.read_only_destinations="$(cat "$DEPLOY/readers")")
    fi
    "$BIN/mariadb-restd" -c "$DEPLOY/mariadb-restd.conf" ${options[@]+"${options[@]}"} \
      "${@:2}" \
      > "$DEPLOY/stdout.log" 2>&1 &
    echo $! > "$DEPLOY/pid"
    ;;
  stop)
    kill "$(cat "$DEPLOY/pid")"
    rm -f "$DEPLOY/pid"
    ;;
  log)
    cat "$DEPLOY"/log/mariadb-restd.log
    ;;
  *)
    sed -n '/^# Runs/,/^# MRSD_BUILD/s/^# \{0,1\}//p' "$(basename "$0")"
    exit 2
    ;;
esac
