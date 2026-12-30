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

# Drives the three-node Galera Cluster of docker-compose.yml.
#
#   cluster.sh up              start a new cluster, or the stopped nodes of a
#                              running one (after all nodes stopped: down, up)
#   cluster.sh down            stop it and delete its data
#   cluster.sh status          the wsrep state of each node
#   cluster.sh sql <n> <sql>   run a statement on node <n> (1..3) as root
#   cluster.sh kill|stop|start|pause|unpause <n>
#   cluster.sh partition|heal <n>   cut node <n> off the network / reconnect it
#   cluster.sh rejoin <n>      delete node <n>'s data and start it (forces an SST)
#
# The root password is random, written to .env (not in git) on the first `up`.
set -euo pipefail
self=$(basename "$0")
cd "$(dirname "$0")"

compose() { docker compose "$@"; }
node() { echo "galera${1:?node number}"; }
container() { compose ps -a -q "$(node "$1")"; }

# Runs in the client container; the password stays in its environment.
in_client() { compose exec -T client bash -c "$@"; }

sql_on() { # <host> <sql>
  in_client 'exec mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" \
    --connect-timeout=3 -N -B -e "$1"' "$1" "$2"
}

# The values of the given status variables, in the order of their names.
status_sql() {
  echo "SELECT GROUP_CONCAT($1 ORDER BY VARIABLE_NAME SEPARATOR ' ')
    FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN ($2)"
}

wait_synced() { # <host> <least cluster size>
  in_client 'for _ in $(seq 120); do
      out=$(mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" \
        --connect-timeout=3 -N -B -e "$2" 2>/dev/null) || out=
      [ "${out#* }" = Synced ] && [ "${out%% *}" -ge "$1" ] && exit
      sleep 1
    done
    echo "$0 did not reach Synced in a cluster of at least $1" >&2
    exit 1' "$1" "$2" "$(status_sql VARIABLE_VALUE \
    "'wsrep_cluster_size', 'wsrep_local_state_comment'")"
}

case "${1:-}" in
  up)
    if [ ! -f .env ]; then
      (umask 077 && echo "MARIADB_ROOT_PASSWORD=$(openssl rand -hex 16)" > .env)
    fi
    compose up -d client
    for n in 1 2 3; do
      BOOTSTRAP=1 compose up -d "$(node $n)"
      wait_synced "$(node $n)" $n
    done
    ;;
  down)
    compose down -v
    rm -f .env
    ;;
  status)
    for n in 1 2 3; do
      printf '%s: ' "$(node $n)"
      sql_on "$(node $n)" "$(status_sql \
        "CONCAT(VARIABLE_NAME, '=', VARIABLE_VALUE)" \
        "'wsrep_cluster_status', 'wsrep_ready', 'wsrep_local_state_comment',
         'wsrep_cluster_size', 'wsrep_connected'")" 2>&1 | tail -1 || true
    done
    ;;
  sql)
    sql_on "$(node "$2")" "${*:3}"
    ;;
  kill | stop | start | pause | unpause)
    compose "$1" "$(node "$2")"
    ;;
  partition)
    docker network disconnect restd-galera "$(container "$2")"
    ;;
  heal)
    docker network connect --alias "$(node "$2")" restd-galera \
      "$(container "$2")"
    ;;
  rejoin)
    compose rm -sf "$(node "$2")"
    docker volume rm "restd-galera-data$2"
    compose up -d "$(node "$2")"
    ;;
  *)
    sed -n '/^# Drives/,/^# The root/p' "$self" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac
