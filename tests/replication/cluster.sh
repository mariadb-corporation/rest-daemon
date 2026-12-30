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
#                              the primary when all are new, else as a
#                              replica of the primary (GTID). A server that is
#                              cut off the network (partition) is started anew
#   cluster.sh down            stop them and delete their data
#   cluster.sh status          role, read_only, GTID position, replication
#   cluster.sh sql <n> <sql>   run a statement on server <n> (1..3) as root
#   cluster.sh kill|stop|start|pause|unpause <n>
#                              a server is read-only after a start: a primary
#                              that comes back takes no writes by itself
#   cluster.sh readonly <n> on|off
#   cluster.sh promote <n>     make replica <n> the primary; the other
#                              servers that answer become its replicas. A
#                              primary that answers is read-only first, and
#                              <n> has its writes before it takes any
#   cluster.sh replicate <n> <primary>
#                              make server <n> a replica of <primary>, from
#                              the position it has (an old primary that is
#                              back; it must not be ahead)
#   cluster.sh replication stop|start <n>
#   cluster.sh delay <n> <s>   replica <n> applies each change <s> seconds late
#   cluster.sh partition|heal <n>   cut server <n> off the network / reconnect
#   cluster.sh rejoin <n>      delete server <n>'s data and set it up again,
#                              as a replica of the primary (not the primary
#                              itself) and with a new server id: <n> + 10,
#                              + 20, ...
#
# The passwords are random, written to .env (not in git) on the first `up`.
set -euo pipefail
self=$(basename "$0")
cd "$(dirname "$0")"

# The server ids of the servers that were set up again (rejoin), for
# docker-compose.yml.
if [ -f .server_ids ]; then
  set -a
  . ./.server_ids
  set +a
fi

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

# For the client container's shell, inside the statements it gives to mariadb:
# points a server at the primary $1 and starts replicating.
change_master='CHANGE MASTER TO MASTER_HOST=\"$1\", MASTER_USER=\"repl\",
        MASTER_PASSWORD=\"$REPL_PASSWORD\", MASTER_USE_GTID=slave_pos,
        MASTER_CONNECT_RETRY=1;
      START SLAVE;'

# Makes <host> a replica of <primary>, from the position it has.
replicate() { # <host> <primary>
  in_client 'exec mariadb -h "$0" -uroot --connect-timeout=3 -e "
      STOP SLAVE;
      SET GLOBAL read_only=ON;
      SET GLOBAL gtid_slave_pos=@@gtid_current_pos;
      '"$change_master"'"' "$1" "$2"
}

# Sets up a new server in one go: as a replica of <primary>, as the primary
# without one. The servers start from the same, empty position: what the
# image's setup wrote to the binary log is not for the others. The replication
# account comes after the role: it is what says that a server is set up.
setup() { # <host> [<primary>]
  in_client 'if [ -n "$1" ]; then
      role="'"$change_master"'"
      writes=""
    else
      role=""
      writes="SET GLOBAL read_only=OFF;"
    fi
    exec mariadb -h "$0" -uroot -e "
      SET sql_log_bin=0;
      RESET MASTER;
      SET GLOBAL gtid_slave_pos=\"\";
      $role
      CREATE USER repl@\"%\" IDENTIFIED BY \"$REPL_PASSWORD\";
      GRANT REPLICATION SLAVE ON *.* TO repl@\"%\";
      $writes"' "$1" "${2:-}"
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

# With SHOW SLAVE STATUS: information_schema.SLAVE_STATUS is not in the
# servers before 11.6.
status() {
  in_client 'for host in db1 db2 db3; do
      mariadb -h $host -uroot --connect-timeout=3 -B -e "$0" \
        >/tmp/status.$host 2>&1 &
    done
    wait
    for host in db1 db2 db3; do
      echo "$host: $(awk -F": " "$1" /tmp/status.$host)"
    done' "SELECT CONCAT('read_only=', @@read_only, ' pos=', @@gtid_current_pos);
      SHOW SLAVE STATUS\G" '
      NR == 2 { first = $0 }
      /^ERROR/ { error = $0 }
      $1 ~ /^ *Master_Host$/ { of = $2 }
      $1 ~ /^ *Slave_IO_Running$/ { io = $2 }
      $1 ~ /^ *Slave_SQL_Running$/ { sql = $2 }
      $1 ~ /^ *Seconds_Behind_Master$/ { behind = $2 }
      END {
        if (error != "") print error
        else if (of == "") print "primary " first
        else print "replica " first " of=" of " io=" io " sql=" sql \
          " behind=" behind
      }'
}

case "${1:-}" in
  up)
    if [ ! -f .env ]; then
      (umask 077
       printf 'MARIADB_ROOT_PASSWORD=%s\nREPL_PASSWORD=%s\n' \
         "$(openssl rand -hex 16)" "$(openssl rand -hex 16)" > .env)
    fi
    # all servers, or the one that rejoin sets up again: the others are left
    # as they are then
    hosts="db1 db2 db3"
    [ -z "${2:-}" ] || hosts=$(node "$2")
    docker compose up -d client $hosts
    # set up once per server: it has the replication account then
    new=()
    for host in $hosts; do
      wait_up "$host"
      count=$(sql_on "$host" "SELECT COUNT(*) FROM mysql.user WHERE User='repl'")
      [ "$count" != 0 ] || new+=("$host")
    done
    for host in ${new[@]+"${new[@]}"}; do
      current=$(primary)
      # only where no server has data yet is a new one the primary: with none
      # that takes writes among servers that have, it would be an empty one
      if [ -z "$current" ] && [ ${#new[@]} -lt 3 ]; then
        echo "$host is new and no server takes writes to set it up from:" \
          "make one the primary (readonly <n> off), then \`$self up\`" >&2
        exit 1
      fi
      setup "$host" "$current"
    done
    status
    ;;
  down)
    docker compose down -v
    rm -f .env .server_ids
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
    old=$(primary)
    if [ -n "$old" ] && [ "$old" != "$new" ]; then
      # a primary that answers takes no writes from here on, and the new one
      # has all of its writes before it takes any
      sql_on "$old" 'SET GLOBAL read_only=ON'
      pos=$(sql_on "$old" 'SELECT @@gtid_current_pos')
      if [ "$(sql_on "$new" "SELECT MASTER_GTID_WAIT('$pos', 30)")" != 0 ]; then
        sql_on "$old" 'SET GLOBAL read_only=OFF'
        echo "$new did not reach the position $pos of $old: not promoted" >&2
        exit 1
      fi
    fi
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
    host=$(node "${2:-}")
    current=$(primary)
    if [ -z "$current" ] || [ "$current" = "$host" ]; then
      echo "$host has no other server that takes writes to be set up from:" \
        "promote one first" >&2
      exit 1
    fi
    # under a new server id: a replica skips the changes that carry its own,
    # and so those that this server made as a primary
    var=SERVER_ID_$2
    id=$((${!var:-$2} + 10))
    { grep -v "^$var=" .server_ids 2>/dev/null || true; echo "$var=$id"; } \
      > .server_ids.new
    mv .server_ids.new .server_ids
    docker compose rm -sf "$host"
    docker volume rm "restd-replication-data$2"
    # only this server: `up` for all starts one that is cut off the network
    # (partition) anew
    "./$self" up "$2"
    ;;
  *)
    sed -n '/^# Drives/,/^# The passwords/s/^# \{0,1\}//p' "$self"
    exit 2
    ;;
esac
