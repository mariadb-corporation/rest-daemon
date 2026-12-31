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

  asof.py COUNT

POSTs a row to /svc/app/note of the daemon of restd.sh and reads it back at
once, COUNT times: first as it is, then with the write's GTID in `$asof`.
The reads run on a replica. Prints how many reads of each kind missed their
row, and how long they took. `cluster.sh delay <n> <s>` makes the difference
visible.
"""
import json
import statistics
import sys
import time
import urllib.parse
import urllib.request

URL = "http://127.0.0.1:18444/svc/app/note"


def post(client, seq):
    body = json.dumps({"client": client, "seq": seq}).encode()
    request = urllib.request.Request(
        URL, data=body, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)["_metadata"].get("gtid")


def found(client, seq, gtid=None):
    query = {"client": client, "seq": seq}
    if gtid:
        query["$asof"] = gtid
    # the daemon doesn't take "+" for a space
    url = URL + "?q=" + urllib.parse.quote(json.dumps(query))
    with urllib.request.urlopen(url, timeout=30) as response:
        return bool(json.load(response)["items"])


def run(count, with_gtid):
    client = "%s-%d" % ("asof" if with_gtid else "plain", time.time())
    missed, without_gtid, took = 0, 0, []
    for seq in range(count):
        gtid = post(client, seq)
        without_gtid += gtid is None
        start = time.monotonic()
        missed += not found(client, seq, gtid if with_gtid else None)
        took.append(time.monotonic() - start)
    took.sort()
    print("%-12s missed %d of %d, median %.1f ms, slowest %.1f ms%s" % (
        "with $asof:" if with_gtid else "plain:", missed, count,
        statistics.median(took) * 1000, took[-1] * 1000,
        ", %d answers without a GTID" % without_gtid if without_gtid else ""))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    run(int(sys.argv[1]), False)
    run(int(sys.argv[1]), True)
