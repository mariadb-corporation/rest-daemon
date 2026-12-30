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
#   cluster.sh up              start the cluster (a new one if none exists)
#   cluster.sh down            stop it and delete its data
#   cluster.sh status          the wsrep state of each node
#   cluster.sh sql <n> <sql>   run a statement on node <n> (1..3) as root
#   cluster.sh kill|stop|start|pause|unpause <n>
#   cluster.sh partition|heal <n>   cut node <n> off the network / reconnect it
#   cluster.sh rejoin <n>      delete node <n>'s data and start it (forces an SST)
#
# The root password is random, written to .env (not in git) on the first `up`.
set -euo pipefail
cd "$(dirname "$0")"

compose() { docker compose -p restd-galera "$@"; }
node() { echo "galera${1:?node number}"; }
container() { compose ps -a -q "$(node "$1")"; }

# Runs SQL from the client container; the password stays in its environment.
sql_on() {
  local host=$1
  shift
  compose exec -T client sh -c \
    'exec mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" --connect-timeout=3 -N -B -e "$1"' \
    "$host" "$*"
}

wait_synced() {
  local host=$1 size=$2
  for _ in $(seq 120); do
    if [ "$(sql_on "$host" "SELECT CONCAT(VARIABLE_VALUE, ' ',
        (SELECT VARIABLE_VALUE FROM information_schema.GLOBAL_STATUS
          WHERE VARIABLE_NAME = 'wsrep_cluster_size'))
        FROM information_schema.GLOBAL_STATUS
        WHERE VARIABLE_NAME = 'wsrep_local_state_comment'" 2>/dev/null)" \
      = "Synced $size" ]; then
      return 0
    fi
    sleep 1
  done
  echo "$host did not reach Synced in a cluster of $size" >&2
  return 1
}

case "${1:-}" in
  up)
    if [ ! -f .env ]; then
      (umask 077 && echo "MARIADB_ROOT_PASSWORD=$(openssl rand -hex 16)" > .env)
    fi
    compose up -d client galera1
    wait_synced galera1 1
    compose up -d galera2
    wait_synced galera2 2
    compose up -d galera3
    wait_synced galera3 3
    ;;
  down)
    compose down -v
    rm -f .env
    ;;
  status)
    for n in 1 2 3; do
      printf '%s: ' "$(node $n)"
      sql_on "$(node $n)" "SELECT GROUP_CONCAT(CONCAT(VARIABLE_NAME, '=',
          VARIABLE_VALUE) ORDER BY VARIABLE_NAME SEPARATOR ' ')
          FROM information_schema.GLOBAL_STATUS WHERE VARIABLE_NAME IN
          ('wsrep_cluster_status', 'wsrep_ready', 'wsrep_local_state_comment',
           'wsrep_cluster_size', 'wsrep_connected')" 2>&1 | tail -1
    done
    ;;
  sql)
    n=$2
    shift 2
    sql_on "$(node "$n")" "$*"
    ;;
  kill | stop | start | pause | unpause)
    compose "$1" "$(node "$2")"
    ;;
  partition)
    docker network disconnect restd-galera_galera "$(container "$2")"
    ;;
  heal)
    docker network connect --alias "$(node "$2")" restd-galera_galera \
      "$(container "$2")"
    ;;
  rejoin)
    compose rm -sf "$(node "$2")"
    docker volume rm "restd-galera_data$2"
    compose up -d "$(node "$2")"
    ;;
  *)
    sed -n '/^# Drives/,/^# The root/p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac
