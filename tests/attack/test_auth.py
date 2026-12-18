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

"""The authentication state machine, against the HTTPS daemon.

SCRAM steps out of order, replayed, or with the nonces and sessions of other
exchanges and apps; tampered, forged and expired JWTs; garbage cookies;
parallel sign-ins on one session; the rate limits under a flood. No request
may get a 5xx, and no request may read the protected object without a
completed sign-in.

After each test, conftest.daemon_survives checks the daemon is alive and
well.
"""

import base64
import hashlib
import http.client
import ssl
import hmac
import json
import os
import random
import string
import threading
import time
import urllib.parse
from concurrent.futures import ThreadPoolExecutor
from http.cookies import SimpleCookie

import pytest
from hypothesis import HealthCheck, given, note, settings
from hypothesis import strategies as st

import mysqlsh

import helpers

LOGIN = "/svc/authentication/login"
LOGOUT = "/svc/authentication/logout"
USER = "/svc/authentication/user"
STATUS = "/svc/authentication/status"
COMPLETED = "/svc/authentication/completed"
AUTH_APPS = "/svc/authentication/authApps"

# every user's password, by user name
PW = {u: p for users in helpers.AUTH_USERS.values() for u, p in users.items()}

SETTINGS = settings(
    max_examples=int(os.environ.get("ATTACK_EXAMPLES", "300")),
    deadline=None,
    database=None,
    print_blob=True,
    suppress_health_check=[
        HealthCheck.too_slow,
        HealthCheck.data_too_large,
        HealthCheck.function_scoped_fixture,
    ],
)


# --- clients ---------------------------------------------------------------


def call(d, method, path, body=None, cookies=None, headers=None, timeout=15):
    """One request to daemon d; a body other than bytes or text is sent as
    JSON, text as UTF-8.

    Returns:
        (status, headers, body bytes, the cookies it sets as a dict)
    """
    headers = dict(headers or {})
    if body is not None and not isinstance(body, (bytes, str)):
        body = json.dumps(body)
        headers.setdefault("Content-Type", "application/json")
    if isinstance(body, str):
        # http.client sends text as Latin-1 and refuses what that cannot hold
        body = body.encode("utf-8")
    if cookies:
        headers["Cookie"] = "; ".join(f"{k}={v}" for k, v in cookies.items())
    status, response_headers, data = helpers.request(
        d.port, method, path, body=body, headers=headers, timeout=timeout,
        tls=d.tls,
    )
    assert not helpers.is_server_error(status), (
        f"{method} {path} {body!r:.300} -> {status} {data[:300]!r}"
    )
    jar = SimpleCookie()
    if "set-cookie" in response_headers:
        jar.load(response_headers["set-cookie"])
    return status, response_headers, data, {k: m.value for k, m in jar.items()}


def call_or_closed(d, method, path, body=None, cookies=None, headers=None):
    """call(), where the daemon may also close the connection without an
    answer (a header over its limits, a control character in a value).
    """
    try:
        return call(d, method, path, body, cookies, headers)
    except (http.client.RemoteDisconnected, ConnectionResetError, BrokenPipeError):
        return None


def scram_proof(password: str, salt: bytes, iterations: int, auth_message: str):
    salted = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, iterations)
    client_key = hmac.new(salted, b"Client Key", hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).digest()
    signature = hmac.new(stored_key, auth_message.encode(), hashlib.sha256).digest()
    return [a ^ b for a, b in zip(client_key, signature)]


class Scram:
    """One SCRAM exchange over the JSON messages, step by step, so that
    tests can reorder, repeat and mix the steps.
    """

    def __init__(self, d, app, user, password, bearer=False, cookies=None):
        self.d = d
        self.app = app
        self.user = user
        self.password = password
        self.bearer = bearer
        self.cookies = dict(cookies or {})
        self.client_nonce = "".join(random.choices(string.ascii_letters, k=16))
        self.challenge = None

    def first(self):
        body = {"authApp": self.app, "user": self.user, "nonce": self.client_nonce}
        if self.challenge:
            # again: on the session of the first challenge (its cookie comes
            # only with a completed sign-in)
            body["session"] = self.challenge["session"]
        if self.bearer:
            body["sessionType"] = "bearer"
        status, _, data, cookies = call(self.d, "POST", LOGIN, body, self.cookies)
        self.cookies.update(cookies)
        if status == 200:
            self.challenge = json.loads(data)
        return status

    def auth_message(self, challenge=None):
        c = challenge or self.challenge
        salt = base64.b64encode(bytes(c["salt"])).decode()
        return (
            f"n={self.user},r={self.client_nonce},"
            f"r={c['nonce']},s={salt},i={c['iterations']},r={c['nonce']}"
        )

    def response_body(self, password=None, challenge=None):
        c = challenge or self.challenge
        return {
            "state": "response",
            "clientProof": scram_proof(
                password or self.password, bytes(c["salt"]), c["iterations"],
                self.auth_message(c),
            ),
            "nonce": c["nonce"],
            "session": c["session"],
        }

    def response(self, body=None, cookies=None):
        """Sends the final message.

        Returns:
            (status, body bytes)
        """
        status, _, data, new_cookies = call(
            self.d, "POST", LOGIN, body or self.response_body(),
            self.cookies if cookies is None else cookies,
        )
        self.cookies.update(new_cookies)
        return status, data

    def login(self):
        assert self.first() == 200, "the SCRAM challenge"
        return self.response()


def secret_status(d, cookies=None, token=None):
    headers = {"Authorization": f"Bearer {token}"} if token is not None else None
    return call(d, "GET", helpers.SECRET_PATH, cookies=cookies, headers=headers)[0]


def password_login(d, app, user, password, cookies=None, bearer=False):
    """The one-step sign-in with the password in a JSON POST.

    Returns:
        (status, body bytes, cookies after the request)
    """
    body = {"authApp": app, "username": user, "password": password}
    if bearer:
        body["sessionType"] = "bearer"
    status, _, data, new_cookies = call(d, "POST", LOGIN, body, cookies)
    return status, data, {**(cookies or {}), **new_cookies}


def signed_in_cookies(d, app="MRS", user="alice"):
    status, _ = (s := Scram(d, app, user, helpers.AUTH_USERS[app][user])).login()
    assert status == 200, "SCRAM sign-in"
    assert secret_status(d, s.cookies) == 200
    return s.cookies


def bearer_token(d, app="MRS", user="alice"):
    s = Scram(d, app, user, helpers.AUTH_USERS[app][user], bearer=True)
    status, data = s.login()
    assert status == 200, "SCRAM sign-in for a token"
    return json.loads(data)["accessToken"]


def signed_in_user(d, cookies):
    status, _, data, _ = call(d, "GET", USER, cookies=cookies)
    return json.loads(data).get("name") if status == 200 else None


# --- the happy paths, which the other tests build on -------------------------


def test_sign_in(auth_daemon):
    d = auth_daemon
    assert secret_status(d) == 401
    cookies = signed_in_cookies(d)
    assert signed_in_user(d, cookies) == "alice"
    assert secret_status(d, token=bearer_token(d)) == 200
    status, _, cookies = password_login(d, "MRS", "bob", PW["bob"])
    assert status == 200 and secret_status(d, cookies) == 200
    status, _, cookies = password_login(d, "MRS", "bob", "wrong")
    assert status == 401 and secret_status(d, cookies) == 401


def test_sign_out(auth_daemon):
    d = auth_daemon
    cookies = signed_in_cookies(d)
    for _ in range(3):
        call(d, "GET", LOGOUT, cookies=cookies)
        call(d, "POST", LOGOUT, cookies=cookies)
    assert secret_status(d, cookies) == 401
    call(d, "POST", LOGOUT)
    for path in (USER, STATUS, COMPLETED, AUTH_APPS):
        call(d, "GET", path, cookies=cookies)


# --- SCRAM out of order, replayed and mixed ----------------------------------


def test_response_without_challenge(auth_daemon):
    """A final message on a session that has no exchange open: a new one, and
    a signed-in one that sends another exchange's message (its cookie names
    the session, not the message's session id or nonce).
    """
    d = auth_daemon
    other = Scram(d, "MRS", "alice", PW["alice"])
    assert other.first() == 200
    body = other.response_body()
    bob = signed_in_cookies(d, user="bob")
    incomplete = [{"state": "response"},
                  {"state": "response", "clientProof": [], "nonce": ""},
                  {"state": "response", "nonce": "x" * 40, "clientProof": [1]},
                  {"state": "response", "session": "x" * 40, "clientProof": [1]}]
    for cookies, messages in (({}, incomplete), (bob, incomplete + [body])):
        s = Scram(d, "MRS", "alice", PW["alice"], cookies=cookies)
        for message in messages:
            status, _ = s.response(dict(message, authApp="MRS"))
            assert status in (400, 401, 307), message
            assert secret_status(d, s.cookies) == (200 if cookies else 401)
    assert signed_in_user(d, bob) == "bob"
    # the exchange whose message was sent elsewhere can still finish
    status, _ = other.response()
    assert status == 200 and secret_status(d, other.cookies) == 200


def test_challenge_twice(auth_daemon):
    """Two first messages on one session: only the second's proof counts."""
    d = auth_daemon
    s = Scram(d, "MRS", "alice", PW["alice"])
    assert s.first() == 200
    stale = dict(s.challenge)
    assert s.first() == 200
    status, _ = s.response(s.response_body(challenge=stale))
    assert status != 200 and secret_status(d, s.cookies) == 401
    status, _ = s.response()
    assert status == 200 and secret_status(d, s.cookies) == 200


def test_wrong_proofs(auth_daemon):
    d = auth_daemon
    s = Scram(d, "MRS", "alice", PW["alice"])
    assert s.first() == 200
    good = s.response_body()
    for proof in ([], [0] * 32, good["clientProof"][:-1],
                  good["clientProof"] + [0], [256] * 32, [-1] * 32,
                  [10**30] * 32, "AAAA", None, {"0": 1}, [[1]] * 32,
                  s.response_body(password="wrong")["clientProof"]):
        status, _ = s.response(dict(good, clientProof=proof))
        assert status in (400, 401), proof
        assert secret_status(d, s.cookies) == 401
    # wrong proofs leave the exchange open
    status, _ = s.response(good)
    assert status == 200 and secret_status(d, s.cookies) == 200


def test_replayed_response(auth_daemon):
    """The final message again: on its own session, on a new one, and after
    a sign-out.
    """
    d = auth_daemon
    s = Scram(d, "MRS", "alice", PW["alice"])
    assert s.first() == 200
    body = s.response_body()
    assert s.response(body)[0] == 200
    for _ in range(3):
        s.response(body)
        assert secret_status(d, s.cookies) == 200
    # the message names its session: sent without the cookie, it completes
    # that session again
    status, _ = s.response(body, cookies={})
    assert status == 200
    call(d, "POST", LOGOUT, cookies=s.cookies)
    assert secret_status(d, s.cookies) == 401
    # once that session is gone, the message signs nobody in
    replay = Scram(d, "MRS", "alice", PW["alice"])
    status, _ = replay.response(body, cookies={})
    assert status != 200
    assert secret_status(d, replay.cookies) == 401
    assert secret_status(d, s.cookies) == 401


def test_nonce_of_another_session(auth_daemon):
    """One exchange's proof with another's nonce or session, in both
    directions: neither session gets signed in.
    """
    d = auth_daemon
    a = Scram(d, "MRS", "alice", PW["alice"])
    b = Scram(d, "MRS", "bob", "wrong-pw")
    assert a.first() == 200 and b.first() == 200
    mixed = [
        dict(a.response_body(), nonce=b.challenge["nonce"]),
        dict(a.response_body(), session=b.challenge["session"]),
        dict(a.response_body(), nonce=b.challenge["nonce"],
             session=b.challenge["session"]),
    ]
    for body in mixed:
        for cookies in (a.cookies, b.cookies, {}):
            s = Scram(d, "MRS", "alice", PW["alice"], cookies=cookies)
            s.response(body)
            assert secret_status(d, s.cookies) == 401
    assert secret_status(d, a.cookies) == 401
    assert secret_status(d, b.cookies) == 401


def test_nonce_of_another_app(auth_daemon):
    """An exchange started on one app, finished on the other (the class of
    the unknown-nonce crash): the answer is no sign-in on either.
    """
    d = auth_daemon
    a = Scram(d, "MRS", "alice", PW["alice"])
    assert a.first() == 200
    body = a.response_body()
    for app in ("Other", None, "", "Nope"):
        message = dict(body) if app is None else dict(body, authApp=app)
        for cookies in (a.cookies, {}):
            s = Scram(d, "Other", "alice", PW["alice"], cookies=cookies)
            status, _ = s.response(message)
            if status == 200:
                # only the app that issued the nonce may complete it
                assert app is None, f"completed on {app!r}"
    # a user of the other app, with an exchange of this one
    c = Scram(d, "MRS", "carol", PW["carol"])
    assert c.first() == 200
    assert c.response()[0] == 401
    assert secret_status(d, c.cookies) == 401


def test_session_cookie_of_another_app(auth_daemon):
    """A session of one app presented as the other's."""
    d = auth_daemon
    (name, value), = signed_in_cookies(d).items()
    (other_name, other_value), = signed_in_cookies(d, "Other", "carol").items()
    assert name != other_name
    # the session id is the secret, whichever app's cookie carries it
    for jar in ({other_name: value, name: other_value}, {other_name: value},
                {name: other_value}):
        assert secret_status(d, jar) == 200, jar
    # a sign-in on the other app with this app's session drops that session
    s = Scram(d, "Other", "carol", PW["carol"], cookies={other_name: value})
    assert s.login()[0] == 200
    assert signed_in_user(d, s.cookies) == "carol"
    call(d, "GET", helpers.SECRET_PATH, cookies={name: value, other_name: other_value})


# --- JWTs --------------------------------------------------------------------


def b64(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def unb64(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def sign(header, payload, secret=helpers.JWT_SECRET, alg=hashlib.sha256) -> str:
    def part(v):
        return b64(v if isinstance(v, bytes) else json.dumps(v).encode())

    signing_input = part(header) + "." + part(payload)
    signature = hmac.new(secret.encode(), signing_input.encode(), alg).digest()
    return signing_input + "." + b64(signature)


def test_forged_tokens(auth_daemon):
    """Tokens signed with the right secret but odd claims, tokens with the
    wrong signature or algorithm, and tokens that are not tokens.
    """
    d = auth_daemon
    token = bearer_token(d)
    assert secret_status(d, token=token) == 200
    head, body, signature = token.split(".")
    header = json.loads(unb64(head))
    payload = json.loads(unb64(body))
    hs256 = {"alg": "HS256", "typ": "JWT"}

    def claims(**changes):
        p = dict(payload)
        for k, v in changes.items():
            if v is ...:
                p.pop(k, None)
            else:
                p[k] = v
        return p

    refused = [
        # the signature
        head + "." + body + "." + signature[:-2] + ("AA" if signature[-2:] != "AA" else "BB"),
        head + "." + body + ".",
        head + "." + body,
        sign(hs256, payload, secret="wrong"),
        sign(hs256, payload, secret=""),
        # the algorithm
        b64(json.dumps({"alg": "none", "typ": "JWT"}).encode()) + "." + body + ".",
        b64(json.dumps({"alg": "None"}).encode()) + "." + body + ".",
        sign({"alg": "HS512", "typ": "JWT"}, payload, alg=hashlib.sha512),
        sign({"alg": "HS384"}, payload, alg=hashlib.sha384),
        sign({"alg": "RS256"}, payload),
        sign({"alg": ["HS256"]}, payload),
        sign({"alg": None}, payload),
        sign({}, payload),
        # the claims, signed with the daemon's secret
        sign(hs256, claims(exp="2000-01-01 00:00:00")),
        sign(hs256, claims(exp="")),
        sign(hs256, claims(exp="not a time")),
        sign(hs256, claims(exp=99999999999)),
        sign(hs256, claims(exp=None)),
        sign(hs256, claims(user_id="")),
        sign(hs256, claims(user_id="zz")),
        sign(hs256, claims(user_id="0")),
        sign(hs256, claims(user_id="00" * 16)),
        sign(hs256, claims(user_id="ff" * 16)),
        sign(hs256, claims(user_id="ab" * 5000)),
        sign(hs256, claims(user_id=payload["user_id"] + "0")),
        sign(hs256, claims(user_id=123)),
        sign(hs256, claims(user_id=[payload["user_id"]])),
        sign(hs256, claims(iss="")),
        sign(hs256, claims(iss="00" * 16)),
        sign(hs256, claims(iss="zz")),
        sign(hs256, claims(iss={"a": 1})),
    ] + [
        sign(hs256, claims(**{name: ...}))
        for name in ("user_id", "exp", "iss", "jti", "instance_id")
    ] + [
        # not tokens
        "", ".", "..", "...", "a.b.c", "a.b.c.d", "!!!.###.$$$",
        b64(b"[]") + "." + b64(b"[]") + ".x",
        b64(b"null") + "." + b64(b"null") + ".x",
        b64(b"{") + "." + body + ".x",
        head + "." + b64(b"{\"user_id\":") + ".x",
        sign(hs256, b"\xff\xfe"),
        sign(b"\x00", payload),
        "A" * 100000,
        ".".join(["A" * 30000] * 3),
    ]
    for forged in refused:
        answer = call_or_closed(d, "GET", helpers.SECRET_PATH,
                                headers={"Authorization": f"Bearer {forged}"})
        # a token over the header limits may close the connection
        assert (answer is None and len(forged) > 50000) or answer[0] == 401, (
            f"{forged[:120]!r} -> {answer and answer[0]}")
    for authorization in ("Bearer", "Bearer ", "Bearer  " + token, "bearer " + token,
                          "Bearer " + token + " extra", "Basic " + token,
                          "Bearer " + token + "\t", "Bearer\t" + token):
        call(d, "GET", helpers.SECRET_PATH, headers={"Authorization": authorization})
    # the same claims under the header the daemon wrote still pass
    assert secret_status(d, token=sign(header, payload)) == 200


# --- cookies -----------------------------------------------------------------


def test_garbage_cookies(auth_daemon):
    d = auth_daemon
    cookies = signed_in_cookies(d)
    (name, value), = cookies.items()
    garbage = [
        {name: ""},
        {name: "0"},
        {name: value + "x"},
        {name: value[:-1]},
        {name: value.upper() if value.upper() != value else value.lower()},
        {name: "A" * 60000},
        {name: "%00%ff"},
        {name: '"' + value + '"'},
        {name + "x": value},
        {"session_": value},
        {"session_" + "0" * 32: value},
        {f"c{i}": "v" for i in range(2000)},
    ]
    for jar in garbage:
        answer = call_or_closed(d, "GET", helpers.SECRET_PATH, cookies=jar)
        assert answer is None or answer[0] == 401, list(jar)[:3]
    for header in ("", ";", ";;;=;=", "=", "a", "=" + value, name, name + "=",
                   f"{name}={value}; {name}=x", f"{name}=x; {name}={value}",
                   f"{name}={value}" + "; a=b" * 3000, "\x7f=\x7f"):
        call_or_closed(d, "GET", helpers.SECRET_PATH, headers={"Cookie": header})
        call_or_closed(d, "POST", LOGIN,
                       {"authApp": "MRS", "user": "alice", "nonce": "x"},
                       headers={"Cookie": header})
    assert secret_status(d, cookies) == 200


# --- the login endpoint, generated ---------------------------------------------

LOGIN_KEYS = ["state", "user", "username", "password", "nonce", "clientProof",
              "session", "authApp", "app", "sessionType", "data"]

login_texts = st.one_of(
    st.sampled_from(["", "initial", "response", "exchange", "INITIAL", "MRS",
                     "Other", "bearer", "cookie", "alice", "carol", PW["alice"],
                     "\x00", "'", "%", "a" * 2000]),
    st.text(max_size=30),
)
login_values = st.recursive(
    st.one_of(st.none(), st.booleans(), st.integers(), st.floats(), login_texts),
    lambda inner: st.one_of(st.lists(inner, max_size=40),
                            st.dictionaries(login_texts, inner, max_size=4)),
    max_leaves=60,
)
login_bodies = st.one_of(
    st.dictionaries(st.sampled_from(LOGIN_KEYS), login_values, max_size=8),
    login_values,
)


@SETTINGS
@given(
    method=st.sampled_from(["POST", "GET"]),
    body=login_bodies,
    signed_in=st.booleans(),
    raw_body=st.one_of(st.none(), st.binary(max_size=200)),
)
def test_generated_logins(auth_daemon, signed_in_session, method, body,
                          signed_in, raw_body):
    """Generated login messages, as JSON bodies and as query parameters, on
    a new and on a signed-in session. None may sign anyone in.
    """
    d = auth_daemon
    cookies = dict(signed_in_session) if signed_in else {}
    note(f"{method} {body!r:.2000} raw={raw_body!r} cookies={cookies}")
    if method == "POST":
        status, _, _, cookies_after = call(
            d, "POST", LOGIN, raw_body if raw_body is not None else body, cookies,
            headers={"Content-Type": "application/json"},
        )
    else:
        params = body if isinstance(body, dict) else {"data": body}
        query = urllib.parse.urlencode(
            {k: v if isinstance(v, str) else json.dumps(v) for k, v in params.items()}
        )
        status, _, _, cookies_after = call(d, "GET", LOGIN + "?" + query,
                                           cookies=cookies)
    if not signed_in:
        assert secret_status(d, {**cookies, **cookies_after}) == 401


@pytest.fixture(scope="module")
def signed_in_session(auth_daemon):
    return signed_in_cookies(auth_daemon)


# --- concurrency ---------------------------------------------------------------


def test_parallel_failed_sign_ins_keep_the_session(auth_daemon):
    """A signed-in session stays signed in as long as no proof matches,
    whatever many failed exchanges and password logins run on it at once.
    """
    d = auth_daemon
    cookies = signed_in_cookies(d)
    errors = []

    def attempt(i):
        try:
            if i % 3 == 0:
                Scram(d, "MRS", "bob", "wrong", cookies=cookies).login()
            elif i % 3 == 1:
                password_login(d, "MRS", "bob", "wrong", cookies)
            else:
                s = Scram(d, "MRS", "bob", PW["bob"], cookies=cookies)
                s.first()  # never finished
            if secret_status(d, cookies) != 200:
                errors.append(f"attempt {i}: signed out")
        except AssertionError as e:
            errors.append(str(e))

    with ThreadPoolExecutor(16) as pool:
        list(pool.map(attempt, range(240)))
    assert not errors, errors[:5]
    assert signed_in_user(d, cookies) == "alice"


def test_parallel_account_switches(auth_daemon):
    """Successful sign-ins of two accounts racing on one session, with reads
    in between: every read is either user's, the session ends as one of them.
    """
    d = auth_daemon
    cookies = signed_in_cookies(d)
    errors = []

    def attempt(i):
        try:
            user = ("alice", "bob")[i % 2]
            if i % 4 < 2:
                Scram(d, "MRS", user, PW[user], cookies=cookies).login()
            else:
                password_login(d, "MRS", user, PW[user], cookies)
            status, _, data, _ = call(d, "GET", USER, cookies=cookies)
            if status != 200 or json.loads(data).get("name") not in ("alice", "bob"):
                errors.append(f"attempt {i}: {status} {data[:200]!r}")
        except AssertionError as e:
            errors.append(str(e))

    with ThreadPoolExecutor(16) as pool:
        list(pool.map(attempt, range(200)))
    assert not errors, errors[:5]
    assert signed_in_user(d, cookies) in ("alice", "bob")


def test_parallel_sign_in_and_out(auth_daemon):
    """Sign-ins, sign-outs and reads on one session at once."""
    d = auth_daemon
    cookies = signed_in_cookies(d)

    def attempt(i):
        if i % 3 == 0:
            Scram(d, "MRS", "alice", PW["alice"], cookies=cookies).login()
        elif i % 3 == 1:
            call(d, "POST", LOGOUT, cookies=cookies)
        else:
            secret_status(d, cookies)
            call(d, "GET", STATUS, cookies=cookies)

    with ThreadPoolExecutor(16) as pool:
        list(pool.map(attempt, range(300)))


def test_many_open_exchanges(auth_daemon):
    """Exchanges started and never finished, each on a session of its own."""
    d = auth_daemon

    def start(i):
        Scram(d, ("MRS", "Other")[i % 2], f"user{i}", "x", bearer=i % 3 == 0).first()

    with ThreadPoolExecutor(16) as pool:
        list(pool.map(start, range(500)))
    assert secret_status(d, signed_in_cookies(d)) == 200


# --- rate limits -------------------------------------------------------------


@pytest.fixture
def metadata(mariadb):
    """A shell session on the metadata as root."""
    port, password = mariadb
    session = mysqlsh.globals.shell.open_session(f"root:{password}@127.0.0.1:{port}")
    try:
        yield session
    finally:
        session.close()


def set_config(session, data):
    session.run_sql(
        "UPDATE mariadb_rest_service.config SET data = ? WHERE id = 1",
        [json.dumps(data) if data is not None else None],
    )


def get_config(session):
    row = session.run_sql(
        "SELECT data FROM mariadb_rest_service.config WHERE id = 1"
    ).fetch_one()
    return json.loads(row[0]) if row and row[0] is not None else None


def wait_for(predicate, timeout=60, message="condition"):
    deadline = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < deadline, f"timed out waiting for {message}"
        time.sleep(0.5)


def test_rate_limits_under_a_flood(auth_daemon, metadata):
    """Sign-in floods against tight per-account and per-host limits, while the
    limits change: only 401 and 429, and sign-ins work again once the limits
    are lifted.
    """
    d = auth_daemon
    original = get_config(metadata)

    def throttling(per_minute, block):
        return dict(original or {}, authentication={"throttling": {
            "perAccount": {"maximumAttemptsPerMinute": per_minute},
            "perHost": {"maximumAttemptsPerMinute": per_minute * 20},
            "blockWhenAttemptsExceededInSeconds": block,
        }})

    statuses = []
    stop = threading.Event()

    def flood(i):
        # one kept-alive connection per thread: a connection per request
        # runs out of local ports
        user = ("alice", "bob", f"nobody{i}")[i % 3]
        connection = None
        while not stop.is_set():
            if connection is None:
                connection = http.client.HTTPSConnection(
                    "127.0.0.1", d.port, timeout=15,
                    context=ssl._create_unverified_context())
            if i % 2:
                body = {"authApp": "MRS", "username": user, "password": "wrong"}
            else:
                body = {"authApp": "MRS", "user": user, "nonce": "abcdefgh"}
            try:
                connection.request("POST", LOGIN, body=json.dumps(body),
                                   headers={"Content-Type": "application/json"})
                response = connection.getresponse()
                response.read()
                statuses.append(response.status)
                if response.will_close:
                    connection.close()
                    connection = None
            except (http.client.HTTPException, OSError):
                connection.close()
                connection = None
            time.sleep(0.02)
        if connection is not None:
            connection.close()

    try:
        set_config(metadata, throttling(3, 2))
        wait_for(lambda: any(
            password_login(d, "MRS", "nobody", "wrong")[0] == 429 for _ in range(5)
        ), message="the limits to apply")
        with ThreadPoolExecutor(12) as pool:
            futures = [pool.submit(flood, i) for i in range(12)]
            # the limits change under the flood
            for per_minute, block in ((1, 1), (50, 3), (2, 0), (3, 2)):
                time.sleep(1)
                set_config(metadata, throttling(per_minute, block))
            time.sleep(1)
            stop.set()
            for f in futures:
                f.result()
        assert 429 in statuses
        # 404: a change of the global configuration rebuilds the endpoints,
        # and a request in between finds none (docs/fuzzing-plan.md, noted)
        assert set(statuses) <= {200, 401, 404, 429}, sorted(set(statuses))
    finally:
        stop.set()
        set_config(metadata, original)
    # the limits gone, alice signs in again
    wait_for(lambda: password_login(d, "MRS", "alice", PW["alice"])[0] == 200,
             message="sign-ins to work again")
