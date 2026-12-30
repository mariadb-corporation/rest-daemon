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
# Lines: <time> <node> <kept|new> <ms> <result>, where <ms> is the time the
# statements took; for "new" that includes starting the client and connecting.
set -euo pipefail
cd "$(dirname "$0")"

docker compose exec -T client bash -s "${1:-60}" <<'PROBE'
end=$((SECONDS + $1))
# cluster status, local state, ready, cluster size (the order of FIELD)
state="SELECT CONCAT(GROUP_CONCAT(VARIABLE_VALUE ORDER BY FIELD(VARIABLE_NAME,
  'WSREP_CLUSTER_STATUS', 'WSREP_LOCAL_STATE', 'WSREP_READY',
  'WSREP_CLUSTER_SIZE') SEPARATOR ' '), ' ro=', @@read_only)
  FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN
  ('wsrep_cluster_status', 'wsrep_local_state', 'wsrep_ready',
   'wsrep_cluster_size')"
write="INSERT INTO probe.t (node) VALUES (@@hostname)"
# --force: after an error the rest of the statements still runs
# $limit: empty, or a `timeout` that ends a client the node doesn't answer
client() {
  $limit mariadb -h "$1" -uroot -p"$MARIADB_ROOT_PASSWORD" -N -B --force \
    --connect-timeout=3 "${@:2}" 2>&1
}
now_ms() { local us=${EPOCHREALTIME/[.,]/}; echo $((us / 1000)); }
report() { # <node> <kind> <started ms> <output>: one line per probe
  local ms=$(($(now_ms) - $3))
  printf '%(%T)T.%s %s %-4s %5d %s\n' -1 "${EPOCHREALTIME: -6:1}" "$1" "$2" \
    "$ms" "${4//$'\n'/ }"
}

client galera1 -e "CREATE DATABASE IF NOT EXISTS probe; CREATE TABLE IF NOT
  EXISTS probe.t (id BIGINT AUTO_INCREMENT PRIMARY KEY, node VARCHAR(32),
  at TIMESTAMP(6) DEFAULT CURRENT_TIMESTAMP(6))" || true

for node in galera1 galera2 galera3; do
  # one connection kept open: statements are fed to it over time
  (
    coproc C { client "$node" --unbuffered; }
    seq=0
    while [ $SECONDS -lt $end ]; do
      t0=$(now_ms)
      # each batch ends with its own number, so that an answer arriving after
      # the 20 s isn't taken for the answer to a later batch
      seq=$((seq + 1))
      echo "$state; $write; SELECT 'done $seq';" >&"${C[1]}" 2>/dev/null ||
        { report "$node" kept "$t0" "the client exited"; break; }
      out= answered=
      while IFS= read -r -t 20 line <&"${C[0]}"; do
        case $line in
          "done $seq") answered=1; break ;;
          "done "*) out= ;; # the late end of an earlier batch
          *) out+="$line " ;;
        esac
      done
      [ -n "$answered" ] || out+="(no answer in 20 s, or the client exited)"
      report "$node" kept "$t0" "$out"
      sleep 0.5
    done
    # a client still waiting for a frozen node must not outlive the probe
    kill "${C_PID:-}" 2>/dev/null
  ) &
  # a new connection (and a new client process) for every probe
  (
    # the client has no read timeout: a node frozen or cut off after the
    # connect would hold this probe, and the script, for good
    limit="timeout 20"
    while [ $SECONDS -lt $end ]; do
      t0=$(now_ms)
      out=$(client "$node" -e "$state; $write")
      [ $? -ne 124 ] || out+="(no answer in 20 s)"
      report "$node" new "$t0" "$out"
      sleep 0.5
    done
  ) &
done
wait
PROBE
