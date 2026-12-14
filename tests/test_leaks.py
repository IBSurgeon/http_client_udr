"""Leak tests: memory and file descriptors of the Firebird process must not grow.

Each scenario runs many calls in several rounds. A round uses a new attachment
and ends with COMMIT (temporary BLOBs live until the end of the transaction,
so growth inside one transaction is not a leak).

The memory of the server process is read from /proc, so these tests run on Linux only.

  LEAK_ROUNDS     number of rounds (default 12)
  LEAK_LIMIT_KB   permitted growth after the warm-up rounds (default 6000)
  LEAK_SCALE      multiplier for the number of calls in one round (default 1.0)
"""
import os

import pytest

from conftest import fb_connect, fd_count, peak_rss_kb, rss_kb, server_pid

ROUNDS = int(os.environ.get("LEAK_ROUNDS", "12"))
LIMIT_KB = int(os.environ.get("LEAK_LIMIT_KB", "6000"))
SCALE = float(os.environ.get("LEAK_SCALE", "1.0"))

pytestmark = pytest.mark.skipif(server_pid() is None, reason="needs /proc and a local Firebird server")

CRLF = "ascii_char(13) || ascii_char(10)"

SCENARIOS = {
    "get_header_value": (20000, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare h blob sub_type text;
          declare v varchar(8191);
        begin
          h = 'HTTP/1.1 200 OK' || {crlf} || 'A: 1' || {crlf} || 'X-Two: two words' || {crlf};
          while (i < {count}) do
          begin
            v = http_utils.get_header_value(h, 'x-two');
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "parse_headers": (10000, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare h blob sub_type text;
          declare v varchar(8191);
        begin
          h = 'HTTP/1.1 200 OK' || {crlf} || 'A: 1' || {crlf} || 'X-Two: two words' || {crlf};
          while (i < {count}) do
          begin
            for select header_value from http_utils.parse_headers(:h) into :v do begin end
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "url_functions": (20000, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare v varchar(8191);
          declare u varchar(8191);
          declare p integer;
        begin
          while (i < {count}) do
          begin
            v = http_utils.url_decode(http_utils.url_encode('a b&c=d ' || i));
            v = http_utils.url_encode('');
            u = http_utils.build_url('https', 'u', 'p', 'example.com', 8443, '/a', 'x=' || i, 'f');
            u = http_utils.url_append_query(u, 'y=a b', true);
            v = http_utils.append_query('x=1', 'y=' || i);
            for select url_port from http_utils.parse_url(:u) into :p do begin end
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "url_function_errors": (20000, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare v varchar(8191);
        begin
          while (i < {count}) do
          begin
            begin
              v = http_utils.build_url('http', null, null, 'bad host', null, null, null, null);
            when any do begin end
            end
            begin
              for select url_host from http_utils.parse_url('http://[::1') into :v do begin end
            when any do begin end
            end
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "http_get": (400, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare code smallint;
          declare b blob;
          declare h blob sub_type text;
        begin
          while (i < {count}) do
          begin
            select status_code, response_body, response_headers
              from http_utils.http_get('{base}/echo?i=' || :i, 'X-One: 1' || ascii_char(10))
              into :code, :b, :h;
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "http_post_100k": (200, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare code smallint;
          declare body blob;
          declare b blob;
        begin
          body = '';
          while (i < 13) do
          begin
            body = body || rpad('', 8000, 'b');
            i = i + 1;
          end
          i = 0;
          while (i < {count}) do
          begin
            select status_code, response_body
              from http_utils.http_post('{base}/echo', :body, 'text/plain')
              into :code, :b;
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "http_get_1mb": (60, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare code smallint;
          declare b blob;
        begin
          while (i < {count}) do
          begin
            select status_code, response_body from http_utils.http_get('{base}/big?mb=1')
              into :code, :b;
            i = i + 1;
          end
          n = i; suspend;
        end"""),
    "http_errors": (300, """
        execute block returns (n integer) as
          declare i integer = 0;
          declare code smallint;
        begin
          while (i < {count}) do
          begin
            begin
              select status_code from http_utils.http_get('{closed}') into :code;
            when any do begin end
            end
            begin
              select status_code from http_utils.http_get('{base}/reset') into :code;
            when any do begin end
            end
            begin
              select status_code from http_utils.http_request('GET', '{base}/echo', null, null, null,
                'CURLOPT_NO_SUCH_OPTION=1') into :code;
            when any do begin end
            end
            begin
              select status_code from http_utils.http_request('GET', '{base}/echo', null, 'text/plain',
                'X-One: 1' || ascii_char(10), 'CURLOPT_TIMEOUT=abc') into :code;
            when any do begin end
            end
            i = i + 1;
          end
          n = i; suspend;
        end"""),
}


def run_round(sql):
    con = fb_connect()
    try:
        cur = con.cursor()
        cur.execute(sql)
        result = cur.fetchall()
        con.commit()
    finally:
        con.close()
    return result[0][0]


@pytest.mark.parametrize("name", list(SCENARIOS))
def test_no_growth(name, base_url, closed_port_url, record_property):
    count, template = SCENARIOS[name]
    count = max(1, int(count * SCALE))
    sql = template.format(count=count, crlf=CRLF, base=base_url, closed=closed_port_url)
    pid = server_pid()

    rss, fds = [], []
    for _ in range(ROUNDS):
        assert run_round(sql) == count
        rss.append(rss_kb(pid))
        fds.append(fd_count(pid))

    warm = ROUNDS // 3
    growth = rss[-1] - rss[warm]
    calls = count * (ROUNDS - 1 - warm)
    print("\n%s: RSS kB per round %s; growth after warm-up %d kB over %d calls; fds %s"
          % (name, rss, growth, calls, fds))
    record_property("rss_growth_kb", growth)

    assert server_pid() == pid, "server restarted during the leak test"
    assert fds[-1] - fds[warm] <= 4, "file descriptors grow: %s" % fds
    assert growth < LIMIT_KB, "memory grows: %s kB per round" % rss


def test_big_response_does_not_stay_in_memory(base_url, record_property):
    """The response body goes directly into the BLOB: the peak memory must not follow its size."""
    size_mb = int(os.environ.get("BIG_RESPONSE_MB", "256"))
    pid = server_pid()
    con = fb_connect()
    try:
        cur = con.cursor()
        cur.execute("select 1 from http_utils.http_request('GET', ?, null, null, null, null)",
                    (base_url + "/big?mb=1",))
        cur.fetchall()
        con.commit()
        before = peak_rss_kb(pid)
        cur.execute("select octet_length(response_body) from http_utils.http_request("
                    "'GET', ?, null, null, null, null)", (base_url + "/big?mb=%d" % size_mb,))
        assert cur.fetchone()[0] == size_mb * 1024 * 1024
        con.commit()
    finally:
        con.close()
    growth = peak_rss_kb(pid) - before
    record_property("peak_growth_kb", growth)
    print("big response %d MB: peak memory growth %d kB" % (size_mb, growth))
    # the old code kept two copies of the body: more than 2 * size_mb
    assert growth < size_mb * 1024 * 0.6
