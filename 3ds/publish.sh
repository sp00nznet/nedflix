#!/bin/sh
# Build nedflix.3dsx and put it on the PULLDOWN share: /beta/releases/3ds/nedflix/<YYYYMMDD-HHMM-sha>/
# with a release.txt, then rebuild the share's index.json (same as xash3d-3ds/scripts/3ds/publish.sh).
# The NFS export is read-only, so this goes over ssh to the storage host (dpiprox).
#   3ds/publish.sh            HOST=root@192.168.100.23 by default
set -e
cd "$(dirname "$0")"
HOST=${HOST:-root@192.168.100.23}
DIR=/beta/releases/3ds
MSYS_NO_PATHCONV=1 docker run --rm -v "$(cd .. && (pwd -W 2>/dev/null || pwd))":/w -w /w/3ds devkitpro/devkitarm make -j8
V=$(date +%Y%m%d-%H%M)-$(git rev-parse --short HEAD 2>/dev/null || echo dev)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
git log -1 --format=%s > "$tmp/release.txt" 2>/dev/null || echo "$V" > "$tmp/release.txt"
ssh "$HOST" "mkdir -p $DIR/nedflix/$V"
scp -q nedflix.3dsx "$tmp/release.txt" "$HOST:$DIR/nedflix/$V/"
ssh "$HOST" "cd $DIR && chown -R sp00nz:sp00nz nedflix && chmod -R a+rwX nedflix &&
  { echo '{'; first=1; for g in */; do g=\${g%/}; [ \$first = 1 ] || echo ','; first=0
    printf '\"%s\": [' \"\$g\"; ls -r \"\$g\" | sed 's/.*/\"&\"/' | paste -sd, | tr -d '\n'; printf ']'; done; echo '}'; } > index.json.new &&
  mv index.json.new index.json && chown sp00nz:sp00nz index.json && chmod a+rw index.json"
echo "nedflix -> $DIR/nedflix/$V/"
