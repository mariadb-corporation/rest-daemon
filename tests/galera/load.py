#!/usr/bin/env python3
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

"""Constant REST load on the daemon of restd.sh, to see what a failover costs.

  load.py SECONDS [WRITERS [READERS]]

Each writer POSTs rows (client, seq) to /svc/app/note, each seq once; each
reader GETs the table. Prints every answer that is not a success with its
time, then a summary, and compares the answers with the table:

  lost     a write answered with a success that is not in the table
  unknown  a write answered with an error that is in the table (the answer
           was lost, not the write)
  doubled  can't happen, the table has a unique key on (client, seq); a
           second execution shows as a 400 "Duplicate" answer
"""
import json
import os
import sys
import threading
import time
import urllib.error
import urllib.request

# RESTD_URL: another daemon, as that of tests/replication
URL = os.environ.get("RESTD_URL", "http://127.0.0.1:18443/svc/app/note")
T0 = time.time()
lock = threading.Lock()
answers = {}  # (client, seq) -> status
counts = {}


def note(kind, status, detail=""):
    with lock:
        counts[(kind, status)] = counts.get((kind, status), 0) + 1
        if status >= 300 or status == 0:
            print(f"{time.time() - T0:7.2f}s {kind} {status} {detail}", flush=True)


def call(request):
    try:
        with urllib.request.urlopen(request, timeout=40) as response:
            return response.status, response.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception as e:  # no answer at all
        return 0, str(e).encode()


def writer(name, until):
    seq = 0
    while time.time() < until:
        seq += 1
        body = json.dumps({"client": name, "seq": seq}).encode()
        status, text = call(urllib.request.Request(
            URL, data=body, headers={"Content-Type": "application/json"}))
        with lock:
            answers[(name, seq)] = status
        note("write", status, text[:80].decode(errors="replace"))
        time.sleep(0.02)


def reader(until):
    while time.time() < until:
        status, text = call(URL + "?limit=1")
        note("read", status, text[:80].decode(errors="replace"))
        time.sleep(0.02)


def stored():
    rows, offset = set(), 0
    while True:
        status, text = call(f"{URL}?limit=500&offset={offset}")
        if status != 200:
            sys.exit(f"can't read the table back: {status} {text[:200]}")
        page = json.loads(text)
        rows.update((r["client"], r["seq"]) for r in page["items"])
        if not page.get("hasMore"):
            return rows
        offset += 500


def main():
    seconds = float(sys.argv[1])
    writers = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    readers = int(sys.argv[3]) if len(sys.argv) > 3 else 2
    run = f"{int(T0)}"
    until = T0 + seconds
    threads = [threading.Thread(target=writer, args=(f"{run}-{i}", until))
               for i in range(writers)]
    threads += [threading.Thread(target=reader, args=(until,))
                for _ in range(readers)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    time.sleep(3)  # let the daemon settle on a node before reading back
    rows = {r for r in stored() if r[0].startswith(run)}
    ok = {k for k, s in answers.items() if 200 <= s < 300}
    print("answers:", ", ".join(f"{k} {s}: {n}"
                                for (k, s), n in sorted(counts.items())))
    print(f"lost: {len(ok - rows)}  unknown: {len(rows - ok)}  "
          f"stored: {len(rows)}")
    sys.exit(1 if ok - rows else 0)


main()
