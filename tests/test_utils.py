"""Functional tests for the URL and header helper routines of HTTP_UTILS."""
import pytest

from conftest import scalar

HEADERS = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nX-Two: two words\r\nSet-Cookie: a=1\r\n\r\n"


def rows(con, sql, params=()):
    cur = con.cursor()
    cur.execute(sql, params)
    return cur.fetchall()


# ------------------------------------------------------------ URL encode/decode
@pytest.mark.parametrize("plain, encoded", [
    ("abc", "abc"),
    ("a b&c=d/e?f", "a%20b%26c%3Dd%2Fe%3Ff"),
    ("привет", "%D0%BF%D1%80%D0%B8%D0%B2%D0%B5%D1%82"),
])
def test_url_encode_decode(con, plain, encoded):
    assert scalar(con, "select http_utils.url_encode(?) from rdb$database", (plain,)) == encoded
    assert scalar(con, "select http_utils.url_decode(?) from rdb$database", (encoded,)) == plain


def test_url_encode_null(con):
    assert scalar(con, "select http_utils.url_encode(null) from rdb$database") is None
    assert scalar(con, "select http_utils.url_decode(null) from rdb$database") is None


def test_url_encode_empty_string(con):
    assert scalar(con, "select http_utils.url_encode('') from rdb$database") == ""
    assert scalar(con, "select http_utils.url_decode('') from rdb$database") == ""


@pytest.mark.parametrize("func", ["url_encode", "url_decode"])
def test_empty_string_does_not_return_previous_value(con, func):
    """S9: an empty input must not give data that is left in the buffer."""
    result = rows(con, """
        select http_utils.%s(s) from (
          select 1 n, cast('previous-secret-value' as varchar(100)) s from rdb$database
          union all
          select 2, cast('' as varchar(100)) from rdb$database
          union all
          select 3, cast('previous-secret-value' as varchar(100)) from rdb$database
          union all
          select 4, cast('' as varchar(100)) from rdb$database
        ) order by n""" % func)
    assert [r[0] for r in result] == ["previous-secret-value", "", "previous-secret-value", ""]


def test_url_encode_too_long_is_an_error(con):
    from firebird.driver import DatabaseError
    with pytest.raises(DatabaseError):
        scalar(con, "select http_utils.url_encode(rpad('', 8000, '&')) from rdb$database")


# ------------------------------------------------------------------- PARSE_URL
def test_parse_url(con):
    assert rows(con, "select url_scheme, url_user, url_password, url_host, url_port, "
                     "url_path, url_query, url_fragment from http_utils.parse_url(?)",
                ("https://user:pw@example.com:8443/a/b?x=1&y=2#frag",)) == [
        ("https", "user", "pw", "example.com", 8443, "/a/b", "x=1&y=2", "frag")]


def test_parse_url_minimal(con):
    assert rows(con, "select url_scheme, url_user, url_password, url_host, url_port, "
                     "url_path, url_query, url_fragment from http_utils.parse_url(?)",
                ("http://example.com",)) == [
        ("http", None, None, "example.com", None, "/", None, None)]


def test_parse_url_null_gives_no_rows(con):
    assert rows(con, "select url_host from http_utils.parse_url(null)") == []


# ------------------------------------------------------------------- BUILD_URL
def test_build_url(con):
    assert scalar(con, "select http_utils.build_url('https', 'user', 'pw', 'example.com', 8443, "
                       "'/a/b', 'x=1', 'frag') from rdb$database") == \
        "https://user:pw@example.com:8443/a/b?x=1#frag"


def test_build_url_minimal(con):
    assert scalar(con, "select http_utils.build_url('http', null, null, 'example.com', null, "
                       "null, null, null) from rdb$database") == "http://example.com/"


# ------------------------------------------------------------- query functions
def test_url_append_query(con):
    assert scalar(con, "select http_utils.url_append_query('https://example.com/a?x=1', 'y=2') "
                       "from rdb$database") == "https://example.com/a?x=1&y=2"
    assert scalar(con, "select http_utils.url_append_query('https://example.com/a', 'y=a b', true) "
                       "from rdb$database") == "https://example.com/a?y=a+b"
    assert scalar(con, "select http_utils.url_append_query('https://example.com/a', null) "
                       "from rdb$database") == "https://example.com/a"


def test_append_query(con):
    assert scalar(con, "select http_utils.append_query('x=1', 'y=2') from rdb$database") == "x=1&y=2"
    assert scalar(con, "select http_utils.append_query(null, 'y=2') from rdb$database") == "y=2"
    assert scalar(con, "select http_utils.append_query(null, null) from rdb$database") is None
    assert scalar(con, "select http_utils.append_query('x=1', 'y=a b', true) from rdb$database") == "x=1&y=a+b"


# --------------------------------------------------------------------- headers
def test_parse_headers(con):
    assert rows(con, "select header_line, header_name, header_value "
                     "from http_utils.parse_headers(?)", (HEADERS,)) == [
        ("HTTP/1.1 200 OK", None, None),
        ("Content-Type: text/html", "Content-Type", "text/html"),
        ("X-Two: two words", "X-Two", "two words"),
        ("Set-Cookie: a=1", "Set-Cookie", "a=1"),
    ]


def test_parse_headers_null_and_empty(con):
    assert rows(con, "select header_line from http_utils.parse_headers(null)") == []
    assert rows(con, "select header_line from http_utils.parse_headers('')") == []
    assert rows(con, "select header_line from http_utils.parse_headers(?)", ("\r\n\r\n\n",)) == []


@pytest.mark.xfail(strict=True, reason="F4: a header line longer than 1024 bytes is rejected (phase 2)")
def test_parse_headers_long_line(con):
    value = "v" * 3000
    assert rows(con, "select header_name, header_value from http_utils.parse_headers(?)",
                ("X-Long: %s\r\n" % value,)) == [("X-Long", value)]


def test_get_header_value(con):
    sql = "select http_utils.get_header_value(?, ?) from rdb$database"
    assert scalar(con, sql, (HEADERS, "x-two")) == "two words"
    assert scalar(con, sql, (HEADERS, "CONTENT-TYPE")) == "text/html"
    assert scalar(con, sql, (HEADERS, "missing")) is None
    assert scalar(con, sql, (None, "x-two")) is None
    assert scalar(con, sql, (HEADERS, None)) is None


def test_get_header_value_long(con):
    value = "v" * 8000
    assert scalar(con, "select http_utils.get_header_value(?, 'x-long') from rdb$database",
                  ("A: 1\r\nX-Long: %s\r\n" % value,)) == value
