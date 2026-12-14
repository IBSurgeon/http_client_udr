# Tests

Integration tests for the HTTP Client UDR. They call the SQL API of a real Firebird server.
A local test HTTP server (`httpserver.py`, Python standard library only) gives normal, slow,
broken and very large answers.

| File | What it checks |
|------|----------------|
| `test_http_request.py` | `HTTP_REQUEST` and the `HTTP_*` wrappers |
| `test_utils.py` | URL and header helper routines |
| `test_robustness.py` | bad input and bad servers give an SQL error; the server process must stay alive |
| `test_leaks.py` | memory and file descriptors of the server process do not grow (Linux only) |

Tests marked `xfail` describe known defects that are not fixed yet. When a defect is fixed,
the test starts to pass and pytest reports it as an error: remove the mark then.

## Linux (dedicated machine or container)

```
bash tests/linux/provision.sh      # once: build tools + Firebird 3, 4, 5 in /opt/fb3..5
bash tests/linux/run.sh /opt/fb5   # build, start a private server, run the tests
bash tests/linux/matrix.sh         # all configurations, with an ASan + UBSan run
```

`run.sh` sets the SYSDBA password of the given Firebird root and stops servers started
from `/opt/fb3..5`. Do not run it on a machine with a Firebird server that you need.

## Any other server

Install the UDR and `sql/http_client_install.sql` in a test database, then:

```
FB_TEST_DSN=host:/path/test.fdb FB_TEST_USER=SYSDBA FB_TEST_PASSWORD=... python -m pytest tests
```

The test HTTP server listens on 127.0.0.1, so the Firebird server must run on the same machine.
`test_robustness.py` sends input that crashed old versions of the UDR: use a test server only.
