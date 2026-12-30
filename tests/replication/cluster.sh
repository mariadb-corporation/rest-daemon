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
#   cluster.sh up              start the servers; a new one is set up: db1 as
#                              the primary if there is none, the others as
#                              its replicas (GTID)
#   cluster.sh down            stop them and delete their data
#   cluster.sh status          role, read_only, GTID position, replication
#   cluster.sh sql <n> <sql>   run a statement on server <n> (1..3) as root
#   cluster.sh kill|stop|start|pause|unpause <n>
#                              a server is read-only after a start: a primary
#                              that comes back takes no writes by itself
#   cluster.sh readonly <n> on|off
#   cluster.sh promote <n>     make replica <n> the primary; the other
#                              servers that answer become its replicas
#   cluster.sh replicate <n> <primary>
#                              make server <n> a replica of <primary>, from
#                              the position it has (an old primary that is
#                              back; it must not be ahead)
#   cluster.sh replication stop|start <n>
#   cluster.sh delay <n> <s>   replica <n> applies each change <s> seconds late
#   cluster.sh partition|heal <n>   cut server <n> off the network / reconnect
#   cluster.sh rejoin <n>      delete server <n>'s data and set it up again
#
# The passwords are random, written to .env (not in git) on the first `up`.
set -euo pipefail
self=$(basename "$0")
cd "$(dirname "$0")"

node() { echo "db${1:?server number}"; }
container() { docker compose ps -a -q "$(node "$1")"; }

sql_on() { # <host> <sql>
  docker compose exec -T client mariadb -h "$1" -uroot --connect-timeout=3 \
    -N -B -e "$2"
}

# Runs in the client container, where REPL_PASSWORD is.
in_client() { docker compose exec -T client bash -c "$@"; }

wait_up() { # <host>
  in_client 'until mariadb -h "$0" -uroot --connect-timeout=3 -e "SELECT 1" \
        >/dev/null 2>&1; do
      [ $SECONDS -lt 120 ] || { echo "$0 did not start" >&2; exit 1; }
      sleep 0.5
    done' "$1"
}

# Makes <host> a replica of <primary>, from the position it has.
replicate() { # <host> <primary>
  in_client 'exec mariadb -h "$0" -uroot --connect-timeout=3 -e "
      STOP SLAVE;
      SET GLOBAL read_only=ON;
      SET GLOBAL gtid_slave_pos=@@gtid_current_pos;
      CHANGE MASTER TO MASTER_HOST=\"$1\", MASTER_USER=\"repl\",
        MASTER_PASSWORD=\"$REPL_PASSWORD\", MASTER_USE_GTID=slave_pos,
        MASTER_CONNECT_RETRY=1;
      START SLAVE;"' "$1" "$2"
}

# The first server that takes writes; nothing if there is none.
primary() {
  for host in db1 db2 db3; do
    if [ "$(sql_on "$host" 'SELECT @@read_only' 2>/dev/null)" = 0 ]; then
      echo "$host"
      return
    fi
  done
}

status() {
  in_client 'for host in db1 db2 db3; do
      mariadb -h $host -uroot --connect-timeout=3 -N -B -e "$0" \
        >/tmp/status.$host 2>&1 &
    done
    wait
    for host in db1 db2 db3; do
      echo "$host: $(tail -1 /tmp/status.$host)"
    done' "SELECT CONCAT_WS(' ',
      IF((SELECT COUNT(*) FROM information_schema.SLAVE_STATUS) > 0,
         'replica', 'primary'),
      CONCAT('read_only=', @@read_only),
      CONCAT('pos=', @@gtid_current_pos),
      (SELECT CONCAT('of=', Master_Host, ' io=', Slave_IO_Running,
                     ' sql=', Slave_SQL_Running,
                     ' behind=', IFNULL(Seconds_Behind_Master, 'NULL'))
         FROM information_schema.SLAVE_STATUS LIMIT 1))"
}

case "${1:-}" in
  up)
    if [ ! -f .env ]; then
      (umask 077
       printf 'MARIADB_ROOT_PASSWORD=%s\nREPL_PASSWORD=%s\n' \
         "$(openssl rand -hex 16)" "$(openssl rand -hex 16)" > .env)
    fi
    docker compose up -d
    for host in db1 db2 db3; do
      wait_up "$host"
      # set up once per server: it has the replication account then
      [ "$(sql_on "$host" \
        "SELECT COUNT(*) FROM mysql.user WHERE User='repl'")" = 0 ] || continue
      # the servers start from the same, empty position: what the image's
      # setup wrote to the binary log is not for the others
      in_client 'exec mariadb -h "$0" -uroot -e "
          SET sql_log_bin=0;
          CREATE USER repl@\"%\" IDENTIFIED BY \"$REPL_PASSWORD\";
          GRANT REPLICATION SLAVE ON *.* TO repl@\"%\";
          RESET MASTER;
          SET GLOBAL gtid_slave_pos=\"\";"' "$host"
      current=$(primary)
      if [ -z "$current" ]; then
        sql_on "$host" 'SET GLOBAL read_only=OFF'
      else
        replicate "$host" "$current"
      fi
    done
    status
    ;;
  down)
    docker compose down -v
    rm -f .env
    ;;
  status)
    status
    ;;
  sql)
    sql_on "$(node "${2:-}")" "${*:3}"
    ;;
  kill | stop | start | pause | unpause)
    docker compose "$1" "$(node "${2:-}")"
    [ "$1" != start ] || wait_up "$(node "$2")"
    ;;
  readonly)
    case "${3:-}" in
      on | off) sql_on "$(node "${2:-}")" "SET GLOBAL read_only=$3" ;;
      *) "./$self"; exit 2 ;;
    esac
    ;;
  promote)
    new=$(node "${2:-}")
    sql_on "$new" 'STOP SLAVE; RESET SLAVE ALL; SET GLOBAL read_only=OFF'
    for host in db1 db2 db3; do
      [ "$host" = "$new" ] && continue
      replicate "$host" "$new" || echo "$host: not reachable, left as it is"
    done
    status
    ;;
  replicate)
    replicate "$(node "${2:-}")" "$(node "${3:-}")"
    ;;
  replication)
    case "${2:-}" in
      stop | start) sql_on "$(node "${3:-}")" "$2 SLAVE" ;;
      *) "./$self"; exit 2 ;;
    esac
    ;;
  delay)
    sql_on "$(node "${2:-}")" \
      "STOP SLAVE; CHANGE MASTER TO MASTER_DELAY=${3:?seconds}; START SLAVE"
    ;;
  partition)
    docker network disconnect restd-replication "$(container "${2:-}")"
    ;;
  heal)
    docker network connect --alias "$(node "${2:-}")" restd-replication \
      "$(container "$2")"
    ;;
  rejoin)
    docker compose rm -sf "$(node "${2:-}")"
    docker volume rm "restd-replication-data$2"
    "./$self" up
    ;;
  *)
    sed -n '/^# Drives/,/^# The passwords/s/^# \{0,1\}//p' "$self"
    exit 2
    ;;
esac
