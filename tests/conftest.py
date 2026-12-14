"""Shared fixtures for the HTTP Client UDR tests.

Connection settings come from the environment:
  FB_TEST_DSN       default localhost:/tmp/http_udr_test.fdb
  FB_TEST_USER      default SYSDBA
  FB_TEST_PASSWORD  no default
  FB_CLIENT_LIBRARY optional full path of the Firebird client library
"""
import json
import os
import socket
import subprocess
import sys
import time

import pytest
from firebird.driver import connect, driver_config

import httpserver

if os.environ.get("FB_CLIENT_LIBRARY"):
    driver_config.fb_client_library.value = os.environ["FB_CLIENT_LIBRARY"]

DSN = os.environ.get("FB_TEST_DSN", "localhost:/tmp/http_udr_test.fdb")
USER = os.environ.get("FB_TEST_USER", "SYSDBA")
PASSWORD = os.environ.get("FB_TEST_PASSWORD", "")

REQUEST_SQL = (
    "select status_code, status_text, response_type, response_body, response_headers "
    "from http_utils.http_request(?, ?, ?, ?, ?, ?)"
)


def fb_connect():
    return connect(DSN, user=USER, password=PASSWORD, charset="UTF8")


def server_pid():
    """PID of the Firebird server process (Linux only), or None."""
    if not os.path.isdir("/proc"):
        return None
    for name in os.listdir("/proc"):
        if name.isdigit():
            try:
                with open("/proc/%s/comm" % name) as f:
                    if f.read().strip() == "firebird":
                        return int(name)
            except OSError:
                pass
    return None


def rss_kb(pid):
    with open("/proc/%d/status" % pid) as f:
        for line in f:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    return 0


def peak_rss_kb(pid):
    """The highest resident memory of the process since its start."""
    with open("/proc/%d/status" % pid) as f:
        for line in f:
            if line.startswith("VmHWM:"):
                return int(line.split()[1])
    return 0


def fd_count(pid):
    return len(os.listdir("/proc/%d/fd" % pid))


def wait_for_server(timeout=40):
    """Wait until a new connection works. Return the server PID."""
    deadline = time.time() + timeout
    while True:
        try:
            con = fb_connect()
            try:
                cur = con.cursor()
                cur.execute("select 1 from rdb$database")
                cur.fetchall()
            finally:
                con.close()
            return server_pid()
        except Exception:
            if time.time() > deadline:
                raise
            time.sleep(0.5)


def blob(value):
    """Return the full value of a BLOB column (the driver gives a reader for big ones)."""
    if value is not None and hasattr(value, "read"):
        data = value.read()
        value.close()
        return data
    return value


class Response:
    def __init__(self, row):
        self.status_code, self.status_text, self.content_type = row[0], row[1], row[2]
        self.body, self.headers = blob(row[3]), blob(row[4])

    def json(self):
        return json.loads(self.body)


def http(con, method, url, body=None, content_type=None, headers=None, options=None):
    """Call HTTP_UTILS.HTTP_REQUEST and return one Response."""
    cur = con.cursor()
    cur.execute(REQUEST_SQL, (method, url, body, content_type, headers, options))
    rows = cur.fetchall()
    assert len(rows) == 1
    return Response(rows[0])


def scalar(con, sql, params=()):
    cur = con.cursor()
    cur.execute(sql, params)
    row = cur.fetchone()
    return blob(row[0])


@pytest.fixture(scope="session")
def base_url():
    """Start the test HTTP server in a separate process.

    It must not be a thread of the test process. The Firebird client library holds a lock
    during a call. When the garbage collector releases a driver object in the HTTP thread,
    that thread waits for this lock, the UDR waits for the HTTP answer: nothing moves.
    """
    proc = subprocess.Popen([sys.executable, httpserver.__file__, "0"],
                            stdout=subprocess.PIPE, text=True)
    url = proc.stdout.readline().strip()
    assert url.startswith("http://"), url
    yield url
    proc.kill()
    proc.wait()


@pytest.fixture(scope="session")
def closed_port_url():
    """URL of a local port where nothing listens."""
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return "http://127.0.0.1:%d/" % port


@pytest.fixture(autouse=True)
def server_alive():
    """Fail the test if the Firebird server process was replaced (= it crashed)."""
    before = server_pid()
    yield
    after = wait_for_server()
    if before is not None:
        assert after == before, "Firebird server restarted: it crashed during this test"


@pytest.fixture
def con():
    connection = fb_connect()
    yield connection
    try:
        connection.close()
    except Exception:
        pass
