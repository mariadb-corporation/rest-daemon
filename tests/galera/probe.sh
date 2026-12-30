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

# Shows what a client sees on each node of the cluster while nodes fail:
# every half second, per node, one line from a connection kept open ("kept")
# and one from a new connection ("new"), each with the node's wsrep state and
# the result of a write. Errors are printed as the client reports them.
#
#   probe.sh [seconds]    (default 60; run cluster.sh up first)
#
# Lines: <time> <node> <kept|new> <ms> <result>, where <ms> is the time
# the statement or the connection attempt took.
set -euo pipefail
cd "$(dirname "$0")"

docker compose -p restd-galera exec -T client bash -s "${1:-60}" <<'PROBE'
secs=$1
state="SELECT CONCAT_WS(' ',
  (SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS
    WHERE VARIABLE_NAME = 'wsrep_cluster_status'),
  (SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS
    WHERE VARIABLE_NAME = 'wsrep_local_state'),
  (SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS
    WHERE VARIABLE_NAME = 'wsrep_ready'),
  (SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS
    WHERE VARIABLE_NAME = 'wsrep_cluster_size'),
  CONCAT('ro=', @@read_only))"
write="INSERT INTO probe.t (node) VALUES (@@hostname)"
client() { mariadb -h "$1" -uroot -p"$MARIADB_ROOT_PASSWORD" "${@:2}" 2>&1; }
now_ms() { date +%s%3N; }
stamp() { # <node> <kind> <started ms>: prefixes each line read from stdin
  local out
  out=$(tr '\n' ' ')
  printf '%s %s %-4s %5d %s\n' "$(date +%T.%1N)" "$1" "$2" \
    $(($(now_ms) - $3)) "$out"
}

client galera1 -e "CREATE DATABASE IF NOT EXISTS probe; CREATE TABLE IF NOT
  EXISTS probe.t (id BIGINT AUTO_INCREMENT PRIMARY KEY, node VARCHAR(32),
  at TIMESTAMP(6) DEFAULT CURRENT_TIMESTAMP(6))" || true

for node in galera1 galera2 galera3; do
  # one connection kept open: statements are fed to it over time
  (
    coproc C { client "$node" -N -B --force --unbuffered \
      --connect-timeout=3 2>&1; }
    end=$((SECONDS + secs))
    while [ $SECONDS -lt $end ]; do
      t0=$(now_ms)
      echo "$state; $write; SELECT 'done';" >&"${C[1]}" 2>/dev/null ||
        { echo "$(date +%T.%1N) $node kept     - client exited"; break; }
      out=
      while IFS= read -r -t 20 line <&"${C[0]}"; do
        [ "$line" = done ] && break
        out+="$line "
        # an error on the first statement: the rest still runs (--force)
      done
      printf '%s %s kept %5d %s\n' "$(date +%T.%1N)" "$node" \
        $(($(now_ms) - t0)) "${out:-no answer in 20 s}"
      sleep 0.5
    done
  ) &
  # a new connection for every probe
  (
    end=$((SECONDS + secs))
    while [ $SECONDS -lt $end ]; do
      t0=$(now_ms)
      client "$node" -N -B --force --connect-timeout=3 \
        -e "$state; $write" | stamp "$node" new "$t0"
      sleep 0.5
    done
  ) &
done
wait
PROBE
