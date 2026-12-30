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

# Drives the primary and its two replicas of docker-compose.yml.
#
#   cluster.sh up              start db1 as the primary, db2 and db3 as its
#                              replicas (GTID, read-only); later: start the
#                              stopped servers again
#   cluster.sh down            stop them and delete their data
#   cluster.sh status          role, read_only, GTID position and lag of each
#   cluster.sh sql <n> <sql>   run a statement on server <n> (1..3) as root
#   cluster.sh kill|stop|start|pause|unpause <n>
#   cluster.sh promote <n>     make replica <n> the primary; the other
#                              servers that answer become its replicas
#   cluster.sh delay <n> <s>   replica <n> applies each change <s> seconds late
#   cluster.sh replication stop|start <n>
#
# The passwords are random, written to .env (not in git) on the first `up`.
set -euo pipefail
self=$(basename "$0")
cd "$(dirname "$0")"

compose() { docker compose "$@"; }
node() { echo "db${1:?server number}"; }
container() { compose ps -a -q "$(node "$1")"; }

# Runs in the client container; the passwords stay in its environment.
in_client() { compose exec -T client bash -c "$@"; }

sql_on() { # <host> <sql>
  in_client 'exec mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" \
    --connect-timeout=3 -N -B -e "$1"' "$1" "$2"
}

wait_up() { # <host>
  in_client 'for _ in $(seq 120); do
      mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" --connect-timeout=3 \
        -e "SELECT 1" >/dev/null 2>&1 && exit
      sleep 1
    done
    echo "$0 did not start" >&2
    exit 1' "$1"
}

# Makes <host> a replica of <primary>, from its own GTID position.
replicate() { # <host> <primary>
  in_client 'exec mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" -e "
      STOP SLAVE;
      CHANGE MASTER TO MASTER_HOST=\"$1\", MASTER_USER=\"repl\",
        MASTER_PASSWORD=\"$REPL_PASSWORD\", MASTER_USE_GTID=slave_pos,
        MASTER_CONNECT_RETRY=1;
      SET GLOBAL read_only=ON;
      START SLAVE;"' "$1" "$2"
}

case "${1:-}" in
  up)
    new=
    if [ ! -f .env ]; then
      new=1
      (umask 077
       printf 'MARIADB_ROOT_PASSWORD=%s\nMARIADB_ROOT_HOST=%%\nREPL_PASSWORD=%s\n' \
         "$(openssl rand -hex 16)" "$(openssl rand -hex 16)" > .env)
    fi
    compose up -d
    for n in 1 2 3; do
      wait_up "$(node $n)"
      [ -n "$new" ] || continue
      # the servers start from the same, empty position: what the image's
      # setup wrote to the binary log is not for the others
      in_client 'exec mariadb -h "$0" -uroot -p"$MARIADB_ROOT_PASSWORD" -e "
          SET sql_log_bin=0;
          CREATE USER repl@\"%\" IDENTIFIED BY \"$REPL_PASSWORD\";
          GRANT REPLICATION SLAVE ON *.* TO repl@\"%\";
          RESET MASTER;
          SET GLOBAL gtid_slave_pos=\"\";"' "$(node $n)"
      [ $n = 1 ] || replicate "$(node $n)" db1
    done
    "./$self" status
    ;;
  down)
    compose down -v
    rm -f .env
    ;;
  status)
    for n in 1 2 3; do
      printf 'db%s: ' "$n"
      sql_on "$(node $n)" "SELECT CONCAT_WS(' ',
          IF((SELECT COUNT(*) FROM information_schema.SLAVE_STATUS) > 0,
             'replica', 'primary'),
          CONCAT('read_only=', @@read_only),
          CONCAT('pos=', @@gtid_current_pos),
          (SELECT CONCAT('io=', Slave_IO_Running, ' sql=', Slave_SQL_Running,
                         ' behind=', IFNULL(Seconds_Behind_Master, 'NULL'))
             FROM information_schema.SLAVE_STATUS LIMIT 1))" 2>&1 || true
    done
    ;;
  sql)
    sql_on "$(node "${2:-}")" "${3:?statement}"
    ;;
  kill|stop|start|pause|unpause)
    compose "$1" "$(node "${2:-}")"
    ;;
  promote)
    new=$(node "${2:-}")
    sql_on "$new" 'STOP SLAVE; RESET SLAVE ALL; SET GLOBAL read_only=OFF'
    for n in 1 2 3; do
      [ "$(node $n)" = "$new" ] && continue
      replicate "$(node $n)" "$new" || echo "db$n: not reachable, left as it is"
    done
    "./$self" status
    ;;
  delay)
    sql_on "$(node "${2:-}")" \
      "STOP SLAVE; CHANGE MASTER TO MASTER_DELAY=${3:?seconds}; START SLAVE"
    ;;
  replication)
    case "${2:-}" in
      stop) sql_on "$(node "${3:-}")" 'STOP SLAVE' ;;
      start) sql_on "$(node "${3:-}")" 'START SLAVE' ;;
      *) echo "usage: $self replication stop|start <n>" >&2; exit 2 ;;
    esac
    ;;
  *)
    sed -n '/^# Drives/,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'
    exit 2
    ;;
esac
