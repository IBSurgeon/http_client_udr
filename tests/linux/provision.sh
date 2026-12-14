#!/usr/bin/env bash
# Prepare a clean Ubuntu 22.04 / 24.04 machine or container for the UDR tests.
#
# Installs the build tools and puts official Firebird 3, 4 and 5 builds
# into /opt/fb3, /opt/fb4 and /opt/fb5. No Firebird service is registered:
# tests/linux/run.sh starts and stops the server itself.
#
# Run as root:  bash tests/linux/provision.sh
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    build-essential cmake libcurl4-openssl-dev \
    python3 python3-pip valgrind curl ca-certificates procps \
    libtommath1 libncurses5 libicu-dev >/dev/null

python3 -m pip install -q --disable-pip-version-check firebird-driver pytest \
    || python3 -m pip install -q --disable-pip-version-check --break-system-packages firebird-driver pytest

# Firebird 3 looks for libtommath.so.0
TOMMATH=$(ls /usr/lib/x86_64-linux-gnu/libtommath.so.1 2>/dev/null || true)
if [ -n "$TOMMATH" ] && [ ! -e /usr/lib/x86_64-linux-gnu/libtommath.so.0 ]; then
    ln -s "$TOMMATH" /usr/lib/x86_64-linux-gnu/libtommath.so.0
fi

# Find the newest official x64 Linux package of each major version.
python3 - > /tmp/fb_urls.txt <<'EOF'
import json, re, urllib.request
req = urllib.request.Request(
    "https://api.github.com/repos/FirebirdSQL/firebird/releases?per_page=100",
    headers={"User-Agent": "udr-test-setup"})
releases = json.load(urllib.request.urlopen(req, timeout=60))
for major in ("3", "4", "5"):
    best = None
    for rel in releases:
        if rel.get("prerelease") or rel.get("draft"):
            continue
        for asset in rel.get("assets", []):
            name = asset["name"]
            m = re.match(r"Firebird-%s\.0\.(\d+)\.(\d+)-\d+[.-](amd64|linux-x64)\.tar\.gz$" % major, name)
            if m:
                key = (int(m.group(1)), int(m.group(2)))
                if best is None or key > best[0]:
                    best = (key, asset["browser_download_url"])
    if best is None:
        raise SystemExit("no Linux x64 package found for Firebird %s" % major)
    print(major, best[1])
EOF

while read -r major url; do
    target=/opt/fb$major
    if [ -x "$target/bin/firebird" ]; then
        echo "Firebird $major: already in $target"
        continue
    fi
    echo "Firebird $major: $url"
    work=$(mktemp -d)
    curl -fsSL "$url" -o "$work/fb.tar.gz"
    tar xzf "$work/fb.tar.gz" -C "$work"
    mkdir "$work/root"
    tar xzf "$work"/Firebird-*/buildroot.tar.gz -C "$work/root"
    rm -rf "$target"
    mv "$work/root/opt/firebird" "$target"
    rm -rf "$work"
done < /tmp/fb_urls.txt

for major in 3 4 5; do
    printf 'Firebird %s: ' "$major"
    FIREBIRD=/opt/fb$major LD_LIBRARY_PATH=/opt/fb$major/lib /opt/fb$major/bin/isql -z </dev/null 2>&1 | head -1 || true
done
echo "provision done"
