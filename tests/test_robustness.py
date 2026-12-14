"""Robustness tests: bad input and bad servers must give an SQL error, never a server crash.

The autouse fixture `server_alive` fails a test when the Firebird process was replaced.
"""
import threading
import time

import pytest
from firebird.driver import DatabaseError

from conftest import fb_connect, http, scalar


def expect_error(con, *args, **kwargs):
    with pytest.raises(DatabaseError) as info:
        http(con, *args, **kwargs)
    return str(info.value)


# -------------------------------------------------------- printf-like input (S1)
@pytest.mark.parametrize("options", [
    "%s%s%s%s%s%s%s%s%s%s%s%s=1",
    "%n%n%n%n=1",
    "%x%x%x%x%x%x%x%x=1",
    "%999999d=1",
    "CURLOPT_%s%s%s%s=1",
])
def test_percent_sequences_in_option_name(con, base_url, options):
    message = expect_error(con, "GET", base_url + "/echo", options=options)
    assert "Unsupported CURL option" in message
    # the text must come back as it was sent (upper case), not formatted
    assert options.split("=")[0].upper() in message


@pytest.mark.parametrize("url", [
    "http://%s%s%s%s%s%s/",
    "%s%s%s%s%s%s%s%s",
    "http://127.0.0.1:1/%n%n%n%n",
])
def test_percent_sequences_in_url(con, url):
    expect_error(con, "GET", url)


def test_percent_sequences_in_headers_are_sent_unchanged(con, base_url):
    r = http(con, "GET", base_url + "/echo", headers="X-Fmt: %s%s%n%x\n")
    assert r.json()["headers"]["x-fmt"] == "%s%s%n%x"


# ------------------------------------------------------------------ bad options
@pytest.mark.parametrize("options", [
    "no equals sign",
    "CURLOPT_NO_SUCH_OPTION=1",
    "CURLOPT_TIMEOUT=abc",
    "CURLOPT_TIMEOUT=",
    "CURLOPT_TIMEOUT=1abc",
    "CURLOPT_TIMEOUT=1.5",
    "CURLOPT_FOLLOWLOCATION=yes",
    "CURLOPT_MAXFILESIZE_LARGE=-1",
    "CURLOPT_MAXFILESIZE_LARGE=10k",
    "CURLOPT_PROTOCOLS_STR=",
    "CURLOPT_PROTOCOLS_STR=no-such-protocol",
    "CURLOPT_PORT=99999999999999999999999999",
    "=",
    "===",
])
def test_bad_options_give_error(con, base_url, options):
    expect_error(con, "GET", base_url + "/echo", options=options)


def test_options_with_mixed_line_ends(con, base_url):
    r = http(con, "GET", base_url + "/echo",
             options="CURLOPT_TIMEOUT=20\nCURLOPT_USERAGENT=mixed/1\r\nCURLOPT_MAXREDIRS=3\r\n")
    assert r.json()["headers"]["user-agent"] == "mixed/1"


# ------------------------------------------------------------------ protocols
@pytest.mark.parametrize("url", [
    "file:///etc/hostname",
    "FILE:///etc/hostname",
    "ftp://127.0.0.1/x",
    "dict://127.0.0.1:1/x",
    "gopher://127.0.0.1:1/x",
])
def test_only_http_and_https_by_default(con, url):
    message = expect_error(con, "GET", url)
    assert "rotocol" in message
    assert "rotocol" in expect_error(con, "GET", url, options="CURLOPT_TIMEOUT=5")


def test_other_protocol_can_be_enabled_by_option(con):
    r = http(con, "GET", "file:///etc/hostname", options="CURLOPT_PROTOCOLS_STR=http, https, FILE")
    assert r.body


def test_redirect_to_other_protocol_is_refused(con, base_url):
    url = base_url + "/redirect-to?url=file:///etc/hostname"
    expect_error(con, "GET", url)
    # the list for redirects is separate: it stays http,https
    expect_error(con, "GET", url, options="CURLOPT_PROTOCOLS_STR=http,https,file")


# ------------------------------------------------------------------ size limit
def test_max_file_size_known_length(con, base_url):
    expect_error(con, "GET", base_url + "/big?mb=1", options="CURLOPT_MAXFILESIZE_LARGE=1000")


def test_max_file_size_unknown_length(con, base_url):
    expect_error(con, "GET", base_url + "/chunked?n=10&size=1000", options="CURLOPT_MAXFILESIZE_LARGE=2500")


def test_max_file_size_permits_smaller_body(con, base_url):
    r = http(con, "GET", base_url + "/chunked?n=10&size=1000", options="CURLOPT_MAXFILESIZE_LARGE=10000")
    assert len(r.body) == 10000


# ------------------------------------------------------------------ cancel
def test_cancel_stops_a_waiting_request(con, base_url):
    """DELETE FROM MON$STATEMENTS must stop a request that waits for a slow HTTP server."""
    result = {}
    worker_con = fb_connect()
    attachment_id = scalar(worker_con, "select current_connection from rdb$database")
    worker_con.commit()

    def worker():
        started = time.time()
        try:
            http(worker_con, "GET", base_url + "/slow?ms=20000")
            result["error"] = None
        except Exception as e:  # noqa: BLE001
            result["error"] = str(e)
        result["seconds"] = time.time() - started

    t = threading.Thread(target=worker)
    t.start()
    time.sleep(1.5)
    cur = con.cursor()
    cur.execute("delete from mon$statements where mon$attachment_id = ?", (attachment_id,))
    con.commit()
    t.join(30)
    try:
        worker_con.close()
    except Exception:  # noqa: BLE001
        pass
    assert not t.is_alive()
    assert result["error"] is not None
    assert result["seconds"] < 8, result


def test_empty_options_are_accepted(con, base_url):
    assert http(con, "GET", base_url + "/echo", options="").status_code == 200
    assert http(con, "GET", base_url + "/echo", options="\r\n\n  \n").status_code == 200


# ----------------------------------------------------------------- bad requests
def test_null_url_and_method(con, base_url):
    expect_error(con, "GET", None)
    expect_error(con, None, base_url + "/echo")
    expect_error(con, "BREW", base_url + "/echo")


@pytest.mark.parametrize("url", ["", " ", "not a url", "http://", "http://[::1", "://x", "http://a b/"])
def test_bad_url(con, url):
    expect_error(con, "GET", url)


def test_very_long_url(con, base_url):
    url = base_url + "/echo?" + "a" * 7900
    assert http(con, "GET", url).status_code == 200


def test_empty_headers_and_content_type(con, base_url):
    assert http(con, "GET", base_url + "/echo", None, "", "", None).status_code == 200
    assert http(con, "GET", base_url + "/echo", headers="\n\n\r\n").status_code == 200


def test_max_size_headers_parameter(con, base_url):
    # 86 lines of 95 bytes: the test server accepts at most 100 headers
    headers = "".join("X-H%03d: %s\n" % (i, "v" * 85) for i in range(86))
    assert len(headers) <= 8191
    r = http(con, "GET", base_url + "/echo", headers=headers)
    assert r.status_code == 200
    assert r.json()["headers"]["x-h085"] == "v" * 85


# ------------------------------------------------------------------ bad network
def test_connection_refused(con, closed_port_url):
    expect_error(con, "GET", closed_port_url)


def test_dns_failure(con):
    expect_error(con, "GET", "http://no-such-host.invalid/", options="CURLOPT_CONNECTTIMEOUT=5")


def test_timeout(con, base_url):
    message = expect_error(con, "GET", base_url + "/slow?ms=5000", options="CURLOPT_TIMEOUT_MS=300")
    assert "time" in message.lower()


def test_connection_reset_in_body(con, base_url):
    expect_error(con, "GET", base_url + "/reset")


def test_not_http_answer(con, base_url):
    expect_error(con, "GET", base_url + "/garbage")


def test_redirect_loop(con, base_url):
    message = expect_error(con, "GET", base_url + "/redirect-loop", options="")
    assert "redirect" in message.lower()


def test_redirect_limit_option(con, base_url):
    expect_error(con, "GET", base_url + "/redirect/5", options="CURLOPT_MAXREDIRS=2")


# ------------------------------------------------------------- unusual answers
def test_answer_without_headers(con, base_url):
    r = http(con, "GET", base_url + "/no-headers")
    assert r.status_code == 200
    assert r.body is None


@pytest.mark.parametrize("count", [100, 1000])
def test_many_response_headers(con, base_url, count):
    r = http(con, "GET", base_url + "/many-headers?n=%d" % count)
    assert r.status_code == 200
    assert "X-H%d: %d" % (count - 1, count - 1) in r.headers


@pytest.mark.parametrize("size", [1000, 30000, 60000])
def test_long_response_header(con, base_url, size):
    r = http(con, "GET", base_url + "/long-header?n=%d" % size)
    assert r.status_code == 200
    assert "a" * size in r.headers


def test_too_long_response_header_does_not_crash(con, base_url):
    # libcurl rejects very large headers; an error or a row are both acceptable
    try:
        http(con, "GET", base_url + "/long-header?n=400000")
    except DatabaseError:
        pass


def test_long_status_text_does_not_crash(con, base_url):
    try:
        http(con, "GET", base_url + "/reason?code=200&text=" + "A" * 3000)
    except DatabaseError:
        pass


def test_bytes_that_are_not_utf8_do_not_crash(con, base_url):
    try:
        http(con, "GET", base_url + "/latin1")
    except DatabaseError:
        pass


# ---------------------------------------------------------------- helper input
@pytest.mark.parametrize("url", ["", " ", "no scheme", "http://", "http://[::1", "%s%s%s%s", "x" * 8000])
def test_parse_url_bad_input(con, url):
    cur = con.cursor()
    try:
        cur.execute("select url_host from http_utils.parse_url(?)", (url,))
        cur.fetchall()
    except DatabaseError:
        pass


@pytest.mark.parametrize("args", [
    ("%s%s%s", None, None, "host", None, None, None, None),
    ("http", "u", "p", "bad host", None, None, None, None),
    ("http", None, None, "host", -1, None, None, None),
    ("http", None, None, "host", 99999999, None, None, None),
    ("http", None, None, "host", 80, "p" * 8000, "q" * 8000, "f" * 8000),
])
def test_build_url_bad_input(con, args):
    try:
        scalar(con, "select http_utils.build_url(?, ?, ?, ?, ?, ?, ?, ?) from rdb$database", args)
    except DatabaseError:
        pass


def test_header_helpers_with_binary_input(con):
    data = bytes(range(256)).decode("latin-1") * 20
    cur = con.cursor()
    for sql in ("select count(*) from http_utils.parse_headers(?)",
                "select http_utils.get_header_value(?, 'x') from rdb$database"):
        try:
            cur.execute(sql, (data,))
            cur.fetchall()
        except DatabaseError:
            pass


# ----------------------------------------------------------------- concurrency
def test_parallel_requests(base_url):
    threads, per_thread = 16, 40
    errors, done = [], []

    def worker(n):
        try:
            c = fb_connect()
            try:
                for i in range(per_thread):
                    r = http(c, "POST", base_url + "/echo?t=%d&i=%d" % (n, i), b"x" * (i * 100 + 1), "text/plain")
                    assert r.status_code == 200 and r.json()["body_len"] == i * 100 + 1
                    assert scalar(c, "select http_utils.url_encode(?) from rdb$database", ("a b",)) == "a%20b"
                done.append(n)
            finally:
                c.close()
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))

    pool = [threading.Thread(target=worker, args=(n,)) for n in range(threads)]
    for t in pool:
        t.start()
    for t in pool:
        t.join(300)
    assert not errors, errors[:3]
    assert len(done) == threads


def test_client_disconnects_during_slow_request(base_url):
    """The client goes away while the server waits for an HTTP answer."""
    def worker():
        c = fb_connect()
        try:
            http(c, "GET", base_url + "/slow?ms=3000")
        except Exception:  # noqa: BLE001
            pass
        finally:
            try:
                c.close()
            except Exception:  # noqa: BLE001
                pass

    pool = [threading.Thread(target=worker) for _ in range(4)]
    for t in pool:
        t.start()
    for t in pool:
        t.join(60)
