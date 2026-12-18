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

"""Requests generated from the OpenAPI document the service publishes.

Schemathesis reads /svc/open-api-catalog and generates requests for every
operation in it, valid ones and ones that break the documented schema. No
request may be answered with a 5xx (501 to a method the document does not
list aside) or not at all; a failure prints the curl command that sends the request again.
ATTACK_EXAMPLES sets the number of requests per operation, 300 by default.
"""

import os

import pytest
import schemathesis
from hypothesis import HealthCheck, settings

import helpers


@pytest.fixture(scope="session")
def api_schema(daemon):
    base = f"http://127.0.0.1:{daemon.port}"
    schema = schemathesis.openapi.from_url(f"{base}/svc/open-api-catalog", timeout=30)
    # the document has no servers entry; its paths start with the service's
    schema.config.update(base_url=base)
    return schema


# The procedures whose calls time out: 504. /slow (a DEFINER routine, which
# the daemon's account cannot KILL) only when its two-second sleep ends just
# as the default two-second timeout comes
TIMING_OUT = ("/slow", "/slowInvoker", "/slowShort")


# The operations a request got a 2xx answer for: a run whose requests all
# miss the service (a 404 is no server error) must not pass
ANSWERED = set()


schema = schemathesis.pytest.from_fixture("api_schema")


@schema.parametrize()
@settings(
    max_examples=int(os.environ.get("ATTACK_EXAMPLES", "300")),
    deadline=None,
    database=None,
    suppress_health_check=[HealthCheck.too_slow, HealthCheck.function_scoped_fixture],
)
def test_openapi(daemon, case):
    response = case.call(timeout=30)
    # Schemathesis also tries methods the document does not list (QUERY):
    # 501 is the answer to one the daemon does not implement
    undocumented = case.method.upper() != case.operation.method.upper()
    allowed = (501,) if undocumented else ()
    # the slow procedures time out on a long sleep: 504
    if case.path.endswith(TIMING_OUT):
        allowed += (504,)
    assert not helpers.is_server_error(response.status_code, allowed), (
        f"{response.status_code} {response.text[:300]}\n{case.as_curl_command()}"
    )
    if 200 <= response.status_code < 300:
        ANSWERED.add(f"{case.method} {case.path}")


def test_openapi_reached_the_service(api_schema):
    """Runs after test_openapi: most operations got a 2xx answer at least once."""
    operations = {
        f"{result.ok().method.upper()} {result.ok().path}"
        for result in api_schema.get_all_operations()
    }
    assert len(ANSWERED) >= len(operations) // 2, (
        f"2xx answers for {sorted(ANSWERED)} of {sorted(operations)}"
    )
