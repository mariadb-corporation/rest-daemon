#!/usr/bin/env python3
# Copyright (c) 2027, MariaDB plc.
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
"""Does a signed-in client see its own write in a cached endpoint?

  own_writes.py COUNT

Needs `restd.sh own-writes-setup <primary>` and the daemon of restd.sh,
started with TLS as that command's description says.
Signs in twice (a writer and a reader) at /svc/authentication/login and,
COUNT times: both read the list of the writer's rows at /svc/app/notec (it
is cached for 30 s), the writer POSTs a row, and both read the list again at
once. Prints how many of those reads missed the row, and how long the
writer's took: its reads skip the cache and wait on a replica for the
write's GTID. `cluster.sh delay <n> <s>` makes the wait visible.
"""
import base64
import http.cookiejar
import json
import pathlib
import ssl
import statistics
import sys
import time
import urllib.parse
import urllib.request

BASE = "https://127.0.0.1:18444/svc"
PASSWORD_FILE = pathlib.Path(__file__).parent / ".restd" / "own_writes_password"


def sign_in():
    """An opener whose cookie jar holds a session of the account."""
    # the daemon's certificate is the self-signed one of restd.sh
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    opener = urllib.request.build_opener(
        urllib.request.HTTPSHandler(context=context),
        urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))
    credentials = "own_writes:" + PASSWORD_FILE.read_text().strip()
    request = urllib.request.Request(
        BASE + "/authentication/login",
        headers={"Authorization": "Basic " +
                 base64.b64encode(credentials.encode()).decode()})
    opener.open(request, timeout=30).read()
    return opener


def rows(opener, client):
    """The seq values of `client`, and the seconds the read took."""
    query = urllib.parse.quote(json.dumps({"client": client}))
    started = time.monotonic()
    with opener.open(f"{BASE}/app/notec?q={query}&limit=500",
                     timeout=30) as response:
        items = json.load(response)["items"]
    return {item["seq"] for item in items}, time.monotonic() - started


def post(opener, client, seq):
    request = urllib.request.Request(
        BASE + "/app/notec",
        data=json.dumps({"client": client, "seq": seq}).encode(),
        headers={"Content-Type": "application/json"})
    opener.open(request, timeout=30).read()


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 20
    writer, reader = sign_in(), sign_in()
    client = f"own-{int(time.time())}"
    missed = {"writer": 0, "reader": 0}
    times = []
    for seq in range(count):
        rows(writer, client)
        rows(reader, client)
        post(writer, client, seq)
        seen, seconds = rows(writer, client)
        times.append(seconds)
        missed["writer"] += seq not in seen
        missed["reader"] += seq not in rows(reader, client)[0]
    print(f"{count} writes, each read back at once")
    print(f"  the writer missed its row {missed['writer']} times; its reads "
          f"took {statistics.median(times) * 1000:.0f} ms (median), "
          f"{max(times) * 1000:.0f} ms (longest)")
    print(f"  another session missed it {missed['reader']} times "
          "(served from the cache, or replaced by the writer's answer)")
    return 1 if missed["writer"] else 0


if __name__ == "__main__":
    sys.exit(main())
