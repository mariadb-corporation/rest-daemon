#!/usr/bin/env bash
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
#
# MRSD_BUILD: the build tree to take the daemon from (default: ../../build).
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
        --conf-set-option=DEFAULT.plugin_folder="$BUILD/plugin_output_directory" \
        --conf-set-option=http_server.port=$HTTP_PORT \
        --conf-set-option=http_server.ssl=0 \
        --conf-set-option=logger.level=debug
    # without the failover --setup writes one server; the daemon gets the
    # others when it starts
    [ -n "$failover" ] || echo "$readers" > "$DEPLOY/readers"
    ;;
  start)
    # the plugins of the same build: the deployment names the ones of the
    # build that ran "setup", and a sanitizer build with plugins of another
    # build reports errors that are none
    options=(--DEFAULT.plugin_folder="$BUILD/plugin_output_directory")
    if [ -f "$DEPLOY/readers" ]; then
      options+=(--mariadb_rest_service.read_only_destinations="$(cat "$DEPLOY/readers")")
    fi
    "$BIN/mariadb-restd" -c "$DEPLOY/mariadb-restd.conf" "${options[@]}" \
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
