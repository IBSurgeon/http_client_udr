"""Functional tests for HTTP_UTILS.HTTP_REQUEST and the HTTP_* wrappers."""
import base64
import hashlib
import os

import pytest

from conftest import blob, http, scalar

def test_get(con, base_url):
    r = http(con, "GET", base_url + "/echo?a=1&b=2")
    assert r.status_code == 200
    assert r.status_text == "OK"
    assert r.content_type == "application/json"
    assert r.json()["method"] == "GET"
    assert r.json()["query"] == "a=1&b=2"
    assert "Content-Type: application/json" in r.headers


def test_head(con, base_url):
    r = http(con, "HEAD", base_url + "/echo")
    assert r.status_code == 200
    assert r.body is None
    assert "Content-Length" in r.headers


@pytest.mark.parametrize("code", [201, 204, 400, 404, 418, 500, 503])
def test_status_codes_are_rows_not_errors(con, base_url, code):
    r = http(con, "GET", base_url + "/status/%d" % code)
    assert r.status_code == code


def test_status_text(con, base_url):
    r = http(con, "GET", base_url + "/reason?code=200&text=Very%20Fine")
    assert r.status_text == "Very Fine"


def test_empty_body_is_null(con, base_url):
    r = http(con, "GET", base_url + "/empty")
    assert r.status_code == 200
    assert r.body is None


def test_binary_response(con, base_url):
    r = http(con, "GET", base_url + "/binary?n=300")
    assert r.body == bytes(range(256)) * 300


def test_chunked_response(con, base_url):
    r = http(con, "GET", base_url + "/chunked?n=50&size=3000")
    assert len(r.body) == 150000


def test_response_without_length(con, base_url):
    r = http(con, "GET", base_url + "/no-length")
    assert r.body == b"body without length"


@pytest.mark.parametrize("size", [1, 100, 65535, 65536, 65537, 1024 * 1024])
def test_post_body_roundtrip(con, base_url, size):
    data = os.urandom(size)
    r = http(con, "POST", base_url + "/echo", data, "application/octet-stream")
    info = r.json()
    assert info["method"] == "POST"
    assert info["body_len"] == size
    assert info["body_sha256"] == hashlib.sha256(data).hexdigest()
    assert info["headers"]["content-type"] == "application/octet-stream"


def test_post_body_with_nul_bytes(con, base_url):
    data = b"a\x00b\x00\x00c"
    r = http(con, "POST", base_url + "/echo", data, "application/octet-stream")
    assert base64.b64decode(r.json()["body_b64"]) == data


def test_post_without_body(con, base_url):
    r = http(con, "POST", base_url + "/echo")
    assert r.json()["method"] == "POST"
    assert r.json()["body_len"] == 0


def test_post_sends_content_length(con, base_url):
    r = http(con, "POST", base_url + "/echo", b"12345", "text/plain")
    sent = r.json()["headers"]
    assert sent.get("content-length") == "5"
    assert "transfer-encoding" not in sent


def test_post_without_body_sends_zero_length(con, base_url):
    r = http(con, "POST", base_url + "/echo")
    assert r.json()["headers"].get("content-length") == "0"
    assert r.json()["body_len"] == 0


@pytest.mark.parametrize("method", ["PUT", "PATCH", "DELETE", "OPTIONS"])
def test_body_for_other_methods(con, base_url, method):
    data = b'{"k": "v"}'
    r = http(con, method, base_url + "/echo", data, "application/json")
    info = r.json()
    assert info["method"] == method
    assert base64.b64decode(info["body_b64"]) == data
    assert info["headers"]["content-length"] == str(len(data))
    assert info["headers"]["content-type"] == "application/json"


@pytest.mark.parametrize("method", ["PUT", "PATCH", "DELETE"])
def test_body_without_type_has_no_default_content_type(con, base_url, method):
    info = http(con, method, base_url + "/echo", b"abc").json()
    assert info["body_len"] == 3
    assert "content-type" not in info["headers"]


def test_content_type_from_headers_is_sent_with_put(con, base_url):
    info = http(con, "PUT", base_url + "/echo", b"abc", headers="Content-Type: text/x-test").json()
    assert info["headers"]["content-type"] == "text/x-test"


def test_put_large_binary_body(con, base_url):
    data = bytes(range(256)) * 2000
    info = http(con, "PUT", base_url + "/echo", data, "application/octet-stream").json()
    assert info["body_len"] == len(data)
    assert info["body_sha256"] == hashlib.sha256(data).hexdigest()


def test_post_body_is_sent_again_after_redirect_307(con, base_url):
    info = http(con, "POST", base_url + "/redirect/1?code=307", b"again", "text/plain").json()
    assert info["method"] == "POST"
    assert base64.b64decode(info["body_b64"]) == b"again"


@pytest.mark.parametrize("method", ["GET", "HEAD", "TRACE"])
def test_body_is_not_sent_for_methods_without_body(con, base_url, method):
    r = http(con, method, base_url + "/echo", b"ignored")
    assert r.status_code == 200
    if method != "HEAD":
        assert r.json()["body_len"] == 0


@pytest.mark.parametrize("method", ["PUT", "PATCH", "DELETE", "OPTIONS"])
def test_method_name_is_sent(con, base_url, method):
    r = http(con, method, base_url + "/echo")
    assert r.json()["method"] == method


def test_headers_each_on_own_line(con, base_url):
    r = http(con, "GET", base_url + "/echo", headers="X-One: 1\nX-Two: two words\n")
    sent = r.json()["headers"]
    assert sent["x-one"] == "1"
    assert sent["x-two"] == "two words"


def test_headers_crlf(con, base_url):
    r = http(con, "GET", base_url + "/echo", headers="X-One: 1\r\nX-Two: 2\r\n")
    sent = r.json()["headers"]
    assert (sent["x-one"], sent["x-two"]) == ("1", "2")


def test_last_header_without_newline(con, base_url):
    r = http(con, "GET", base_url + "/echo", headers="X-One: 1\nX-Last: last")
    assert r.json()["headers"].get("x-last") == "last"


def test_option_user_agent(con, base_url):
    r = http(con, "GET", base_url + "/echo", options="CURLOPT_USERAGENT=udr-test-agent/1.0")
    assert r.json()["headers"]["user-agent"] == "udr-test-agent/1.0"


def test_options_are_case_insensitive_and_trimmed(con, base_url):
    r = http(con, "GET", base_url + "/echo",
             options="  curlopt_useragent = abc \r\n CURLOPT_TIMEOUT=30\r\n")
    assert r.json()["headers"]["user-agent"] == "abc"


def test_redirect_followed_without_options(con, base_url):
    assert http(con, "GET", base_url + "/redirect/3").status_code == 200


def test_redirect_followed_by_default(con, base_url):
    r = http(con, "GET", base_url + "/redirect/3", options="")
    assert r.status_code == 200
    assert r.json()["method"] == "GET"
    # current behaviour: headers of every response in the chain are returned
    assert r.headers.count("HTTP/1.1 ") == 4


def test_redirect_not_followed_on_request(con, base_url):
    r = http(con, "GET", base_url + "/redirect/3", options="CURLOPT_FOLLOWLOCATION=0")
    assert r.status_code == 302


def test_big_response(con, base_url):
    cur = con.cursor()
    cur.execute("select status_code, octet_length(response_body) "
                "from http_utils.http_get(?)", (base_url + "/big?mb=30",))
    assert cur.fetchone() == (200, 30 * 1024 * 1024)


def test_wrappers(con, base_url):
    url = base_url + "/echo"
    cur = con.cursor()
    cases = [
        ("GET", "select response_body from http_utils.http_get(?)", (url,)),
        ("HEAD", "select cast(status_code as varchar(10)) from http_utils.http_head(?)", (url,)),
        ("POST", "select response_body from http_utils.http_post(?, ?, ?)", (url, b"x", "text/plain")),
        ("PUT", "select response_body from http_utils.http_put(?, ?, ?)", (url, b"x", "text/plain")),
        ("PATCH", "select response_body from http_utils.http_patch(?, ?, ?)", (url, b"x", "text/plain")),
        ("DELETE", "select response_body from http_utils.http_delete(?, ?, ?)", (url, None, None)),
        ("OPTIONS", "select response_body from http_utils.http_options(?)", (url,)),
        ("TRACE", "select response_body from http_utils.http_trace(?)", (url,)),
    ]
    for method, sql, params in cases:
        cur.execute(sql, params)
        value = blob(cur.fetchone()[0])
        if method == "HEAD":
            assert value == "200"
        else:
            assert ('"method": "%s"' % method).encode() in value


def test_many_requests_in_one_transaction(con, base_url):
    assert scalar(con, """
        execute block (url varchar(200) = ?) returns (n integer) as
          declare i integer = 0;
          declare code smallint;
        begin
          n = 0;
          while (i < 200) do
          begin
            select status_code from http_utils.http_get(:url) into :code;
            if (code = 200) then n = n + 1;
            i = i + 1;
          end
          suspend;
        end""", (base_url + "/echo",)) == 200
