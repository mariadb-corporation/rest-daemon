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

"""Row group security: which rows a signed-in user may read.

A table whose rows each belong to a group (or to none), on a service of its
own (/groups). alice is in group A, whose parents P1, P2 and P3 sit at levels
1, 2 and 3 of a group hierarchy; bob is in no group. The REST object
restricts its rows by that hierarchy at level 2, and each match level must
let alice read the rows of exactly the levels it names, plus the rows of no
group. A match level restd does not know lets no group's rows through.

Each case starts a daemon of its own over HTTPS, which reads the metadata as
it is set up for that case.
"""

import json

import pytest

import conftest
import helpers

M = "mariadb_rest_service"
PATH = "/groups/rg/doc"
LOGIN = "/groups/authentication/login"

# match level -> the labels alice reads
EXPECTED = {
    "HIGHER": ["level-3", "no-group"],
    "EQUAL OR HIGHER": ["level-2", "level-3", "no-group"],
    "EQUAL": ["level-2", "no-group"],
    "LOWER OR EQUAL": ["level-1", "level-2", "no-group"],
    "LOWER": ["level-1", "no-group"],
}


def _one(db, statement, *args):
    return db.run_sql(statement, list(args)).fetch_one()[0]


@pytest.fixture(scope="module")
def row_groups(db):
    """Sets up the groups, the hierarchy, the table and its REST object.

    Returns:
        the REST object's id
    """
    for s in [
        "CREATE SCHEMA attack_rg",
        "CREATE TABLE attack_rg.doc (id INT PRIMARY KEY, grp UUID NULL,"
        " label VARCHAR(32))",
    ]:
        db.run_sql(s)
    groups = {}
    for name in ["A", "P1", "P2", "P3"]:
        db.run_sql(f"INSERT INTO {M}.mrs_user_group (caption) VALUES (?)",
                   [f"rg-{name}"])
        groups[name] = _one(
            db, f"SELECT id FROM {M}.mrs_user_group WHERE caption = ?", f"rg-{name}")
    db.run_sql(f"INSERT INTO {M}.mrs_group_hierarchy_type (caption) VALUES ('rg-type')")
    hierarchy = _one(
        db, f"SELECT id FROM {M}.mrs_group_hierarchy_type WHERE caption = 'rg-type'")
    for parent, level in [("P1", 1), ("P2", 2), ("P3", 3)]:
        db.run_sql(
            f"INSERT INTO {M}.mrs_user_group_hierarchy"
            " (user_group_id, parent_group_id, group_hierarchy_type_id, level)"
            " VALUES (?, ?, ?, ?)", [groups["A"], groups[parent], hierarchy, level])
    alice = _one(db, f"SELECT id FROM {M}.mrs_user WHERE name = 'alice'")
    db.run_sql(f"INSERT INTO {M}.mrs_user_has_group (user_id, user_group_id)"
               " VALUES (?, ?)", [alice, groups["A"]])
    for i, parent in [(1, "P1"), (2, "P2"), (3, "P3")]:
        db.run_sql("INSERT INTO attack_rg.doc VALUES (?, ?, ?)",
                   [i, groups[parent], f"level-{i}"])
    db.run_sql("INSERT INTO attack_rg.doc VALUES (4, NULL, 'no-group')")
    for s in [
        "CREATE OR REPLACE REST SERVICE /groups PUBLISHED",
        "ALTER REST SERVICE /groups ADD AUTH APP 'MRS'",
        "CREATE OR REPLACE REST SCHEMA /rg ON SERVICE /groups FROM `attack_rg`"
        " AUTHENTICATION REQUIRED",
        "CREATE OR REPLACE REST VIEW /doc ON SERVICE /groups SCHEMA /rg"
        " AS `attack_rg`.`doc` { id: id @KEY, grp: grp, label: label }"
        " AUTHENTICATION REQUIRED",
    ]:
        db.run_sql(s)
    obj = _one(db, f"SELECT o.id FROM {M}.rest_object o"
               f" JOIN {M}.rest_schema s ON s.id = o.rest_schema_id"
               " WHERE s.request_path = '/rg' AND o.request_path = '/doc'")
    db.run_sql(f"INSERT INTO {M}.mrs_rest_object_row_group_security"
               " (rest_object_id, group_hierarchy_type_id,"
               " row_group_ownership_column, level) VALUES (?, ?, 'grp', 2)",
               [obj, hierarchy])
    return obj


def _set_match_level(db, obj, level):
    # a name the ENUM does not have is stored as '' outside strict mode
    db.run_sql("SET SESSION sql_mode = ''")
    try:
        db.run_sql(f"UPDATE {M}.mrs_rest_object_row_group_security"
                   " SET match_level = ? WHERE rest_object_id = ?", [level, obj])
    finally:
        db.run_sql("SET SESSION sql_mode = DEFAULT")


def _labels(d, user):
    """The labels user reads from PATH through daemon d."""
    body = {"authApp": "MRS", "username": user,
            "password": helpers.AUTH_USERS["MRS"][user]}
    status, headers, data = helpers.request(
        d.port, "POST", LOGIN, body=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"}, tls=True)
    assert status == 200, f"sign-in of {user}: {status} {data[:200]!r}"
    cookie = headers["set-cookie"].split(";", 1)[0]
    status, _, data = helpers.request(d.port, "GET", PATH,
                                      headers={"Cookie": cookie}, tls=True)
    assert status == 200, f"{status} {data[:300]!r}\n{d.output_tail(30)}"
    return sorted(item["label"] for item in json.loads(data)["items"])


@pytest.mark.parametrize("level", list(EXPECTED))
def test_match_level(mariadb, db, row_groups, level):
    _set_match_level(db, row_groups, level)
    with conftest.running_daemon(mariadb, tls=True) as d:
        assert _labels(d, "alice") == EXPECTED[level]
        assert _labels(d, "bob") == ["no-group"]
        status, _, _ = helpers.request(d.port, "GET", PATH, tls=True)
        assert status == 401


def test_unknown_match_level(mariadb, db, row_groups):
    _set_match_level(db, row_groups, "SIDEWAYS")
    assert _one(db, f"SELECT match_level FROM {M}.mrs_rest_object_row_group_security"
                " WHERE rest_object_id = ?", row_groups) == ""
    with conftest.running_daemon(mariadb, tls=True) as d:
        assert _labels(d, "alice") == ["no-group"]
        assert "unknown match level" in d.log_path.read_text(errors="replace")
