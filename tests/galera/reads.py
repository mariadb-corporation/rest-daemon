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

"""Does a client see its own write in the read that follows it?

  reads.py COUNT [BACKGROUND_WRITERS]

POSTs a row to /svc/app/note of the daemon of restd.sh and reads it back at
once, COUNT times, while BACKGROUND_WRITERS threads (default 8) keep the
cluster busy. With read_only_destinations the read runs on another node
than the write. Prints how many reads missed their row and how long the
reads took.
"""
import json
import statistics
import sys
import threading
import time
import urllib.parse
import urllib.request

URL = "http://127.0.0.1:18443/svc/app/note"
stop = threading.Event()


def post(client, seq):
    body = json.dumps({"client": client, "seq": seq}).encode()
    request = urllib.request.Request(
        URL, data=body, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=40) as response:
        response.read()


def found(client, seq):
    query = urllib.parse.quote(json.dumps({"client": client, "seq": seq}))
    with urllib.request.urlopen(f"{URL}?q={query}", timeout=40) as response:
        return bool(json.loads(response.read())["items"])


def background(name):
    seq = 0
    while not stop.is_set():
        seq += 1
        post(name, seq)


def main():
    count = int(sys.argv[1])
    writers = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    run = f"r{int(time.time())}"
    threads = [threading.Thread(target=background, args=(f"{run}-bg{i}",))
               for i in range(writers)]
    for t in threads:
        t.start()
    missed, times = 0, []
    try:
        for seq in range(1, count + 1):
            post(run, seq)
            t0 = time.perf_counter()
            if not found(run, seq):
                missed += 1
            times.append((time.perf_counter() - t0) * 1000)
    finally:
        stop.set()
        for t in threads:
            t.join()
    times.sort()
    print(f"reads: {count}  missed their write: {missed}  "
          f"median {statistics.median(times):.1f} ms  "
          f"p99 {times[int(len(times) * 0.99) - 1]:.1f} ms")
    sys.exit(1 if missed else 0)


main()
