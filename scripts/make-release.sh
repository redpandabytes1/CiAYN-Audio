#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build and verify a CiAYN Audio source release.
#
# Usage: scripts/make-release.sh VERSION [REF] [--out DIR] [--jobs N]
#   VERSION  semantic version, must equal project(VERSION) at REF
#   REF      commit or tag to release (default: HEAD; v$VERSION once tagged)
#   --out    output directory (default: build/release/$VERSION)
#   --jobs   parallel build / test jobs (default: nproc)
#
# Steps (any failure stops the script with a non-zero exit and no success
# message):
#   1. refuse a dirty working tree (tracked or untracked changes), an
#      invalid version, a version that differs from CMakeLists.txt at REF,
#      or an existing tag v$VERSION that does not point at REF;
#   2. `git archive` REF into ciayn-audio-$VERSION.tar.gz (deterministic:
#      gzip -n, file times = commit time) and check that archiving again
#      gives the same bytes;
#   3. check the archive contents: no build trees, validation evidence,
#      recordings, editor/agent state; no home paths, host or user names or
#      hardware addresses (except the documented fictitious fixture);
#      LICENSE present;
#   4. write SHA256SUMS and verify it;
#   5. extract into a fresh directory and build it from scratch: Release,
#      GUI and PipeWire on, CIAYN_TEST_HOOKS=OFF, SOURCE_DATE_EPOCH = the
#      commit time (reproducible binaries);
#   6. run the full CTest of that build;
#   7. check build-info.json (version, test_hooks false), every executable's
#      --version, and `ciayn-install check` on the extracted build (isolated
#      HOME: nothing is installed);
#   8. verify SHA256SUMS again.
#
# Only the output directory and a work directory under build/release are
# written. Nothing is installed, pushed or uploaded.
set -euo pipefail

die() { echo "make-release: $*" >&2; exit 1; }

VERSION=""; REF=""; OUT=""; JOBS=$(nproc)
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT=$2; shift 2 ;;
        --jobs) JOBS=$2; shift 2 ;;
        -h|--help) sed -n '3,32p' "$0"; exit 0 ;;
        -*) die "unknown option $1" ;;
        *) if [ -z "$VERSION" ]; then VERSION=$1; elif [ -z "$REF" ]; then REF=$1; else die "too many arguments"; fi
           shift ;;
    esac
done
[ -n "$VERSION" ] || die "usage: scripts/make-release.sh VERSION [REF] [--out DIR] [--jobs N]"
REF=${REF:-HEAD}

ROOT=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
cd "$ROOT"
NAME=ciayn-audio-$VERSION

# --- 1. preconditions ---------------------------------------------------------
[[ "$VERSION" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]] \
    || die "invalid version '$VERSION' (expected MAJOR.MINOR.PATCH)"
[ -z "$(git status --porcelain)" ] || die "the working tree is not clean (commit or remove changes first)"
COMMIT=$(git rev-parse --verify -q "$REF^{commit}") || die "unknown ref '$REF'"
CMAKE_VERSION=$(git show "$COMMIT:CMakeLists.txt" \
    | sed -n '/^project(/,/)/s/^[[:space:]]*VERSION[[:space:]]\+\([0-9.]\+\).*/\1/p' | head -1)
[ "$CMAKE_VERSION" = "$VERSION" ] || die "CMakeLists.txt at $REF says version '$CMAKE_VERSION', not $VERSION"
if TAGGED=$(git rev-parse -q --verify "refs/tags/v$VERSION^{commit}"); then
    [ "$TAGGED" = "$COMMIT" ] || die "tag v$VERSION exists and points at $TAGGED, not $REF ($COMMIT)"
fi
EPOCH=$(git log -1 --format=%ct "$COMMIT")
OUT=${OUT:-$ROOT/build/release/$VERSION}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
mkdir -p "$ROOT/build/release"
WORK=$(mktemp -d "$ROOT/build/release/work-$VERSION-XXXXXX")
LOG=$WORK/logs
mkdir -p "$LOG"
echo "release $VERSION from $REF ($COMMIT), SOURCE_DATE_EPOCH=$EPOCH"
echo "output: $OUT   work: $WORK"

# --- 2. archive -----------------------------------------------------------------
ARCHIVE=$OUT/$NAME.tar.gz
rm -f "$ARCHIVE" "$OUT/SHA256SUMS"
git archive --format=tar --prefix="$NAME/" "$COMMIT" | gzip -n -9 > "$ARCHIVE"
git archive --format=tar --prefix="$NAME/" "$COMMIT" | gzip -n -9 > "$WORK/again.tar.gz"
cmp -s "$ARCHIVE" "$WORK/again.tar.gz" || die "archiving twice gave different bytes"
rm -f "$WORK/again.tar.gz"
echo "archive: $ARCHIVE ($(stat -c %s "$ARCHIVE") bytes)"

# --- 3. contents ------------------------------------------------------------------
tar -tzf "$ARCHIVE" > "$LOG/contents.txt"
grep -q "^$NAME/LICENSE$" "$LOG/contents.txt" || die "LICENSE missing from the archive"
grep -q "^$NAME/CMakeLists.txt$" "$LOG/contents.txt" || die "CMakeLists.txt missing from the archive"
if grep -vE "^$NAME/" "$LOG/contents.txt" | grep -q .; then die "entries outside $NAME/"; fi
if grep -E "^$NAME/(build|build-[^/]*|\.claude|\.vscode|\.idea)/|m20-evidence|m20-work|scratchpad|\.(wav|f32|raw|flac|pcm|log)$" \
        "$LOG/contents.txt" > "$LOG/forbidden.txt"; then
    die "forbidden paths in the archive (see $LOG/forbidden.txt)"
fi
SRC=$WORK/src
mkdir -p "$SRC"
tar -xzf "$ARCHIVE" -C "$SRC"
TREE=$SRC/$NAME
PRIVATE=0
scan() {  # scan LABEL PATTERN [grep options]
    local label=$1 pat=$2; shift 2
    if grep -rIl "$@" -e "$pat" "$TREE" > "$LOG/private-$label.txt" 2>/dev/null; then
        echo "private-data check FAILED: $label in $(wc -l < "$LOG/private-$label.txt") file(s), see $LOG/private-$label.txt" >&2
        PRIVATE=1
    fi
}
scan home-path "/home/[A-Za-z0-9_.-]\+/"
[ -n "${HOME:-}" ] && scan this-home "$HOME" -F
scan user-name "$(id -un)" -F -w
HOST=$(hostname -s)
if [[ "$HOST" =~ ^(localhost.*|fedora|ubuntu|debian|archlinux|linux|[a-z]+-live)$ ]]; then
    echo "note: host name '$HOST' is a distribution default (not private); host-name scan skipped"
else
    scan host-name "$HOST" -F -w -i
fi
EMAIL=$(git config user.email || true)
[ -n "$EMAIL" ] && scan git-email "$EMAIL" -F -i
# Hardware addresses (MAC, also with _ as in PipeWire node names); the only
# allowed one is the documented fictitious fixture 00:11:22:33:44:55.
grep -rIoEn "([0-9A-Fa-f]{2}[:_]){5}[0-9A-Fa-f]{2}" "$TREE" \
    | grep -vE ":00[:_]11[:_]22[:_]33[:_]44[:_]55$" > "$LOG/private-mac.txt" || true
if [ -s "$LOG/private-mac.txt" ]; then
    echo "private-data check FAILED: hardware addresses, see $LOG/private-mac.txt" >&2
    PRIVATE=1
fi
[ $PRIVATE -eq 0 ] || die "the archive contains private data"
echo "contents: $(wc -l < "$LOG/contents.txt") entries; no build trees, evidence, recordings or private data"

# --- 4. checksums ---------------------------------------------------------------
(cd "$OUT" && sha256sum "$NAME.tar.gz" > SHA256SUMS && sha256sum -c --quiet SHA256SUMS) \
    || die "SHA256SUMS verification failed"
echo "SHA256SUMS: $(cat "$OUT/SHA256SUMS")"

# --- 5. clean build from the extracted archive -----------------------------------
BLD=$WORK/build
echo "configure + build (Release, GUI, PipeWire, CIAYN_TEST_HOOKS=OFF) ..."
SOURCE_DATE_EPOCH=$EPOCH cmake -S "$TREE" -B "$BLD" -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
    -DCIAYN_BUILD_GUI=ON -DCIAYN_BUILD_PIPEWIRE=ON -DCIAYN_TEST_HOOKS=OFF > "$LOG/configure.log" 2>&1 \
    || die "configure failed (see $LOG/configure.log)"
grep -q "^CIAYN_TEST_HOOKS:BOOL=OFF$" "$BLD/CMakeCache.txt" || die "CIAYN_TEST_HOOKS is not OFF"
SOURCE_DATE_EPOCH=$EPOCH cmake --build "$BLD" -j"$JOBS" > "$LOG/build.log" 2>&1 \
    || die "build failed (see $LOG/build.log)"

# --- 6. tests -------------------------------------------------------------------
echo "ctest ..."
ctest --test-dir "$BLD" -j"$JOBS" --output-on-failure > "$LOG/ctest.log" 2>&1 \
    || { tail -20 "$LOG/ctest.log" >&2; die "tests failed (see $LOG/ctest.log)"; }
grep -E "tests passed" "$LOG/ctest.log"

# --- 7. build info, versions, installer check -----------------------------------
python3 -I - "$BLD/ciayn-build-info.json" "$VERSION" <<'EOF' || die "build-info.json check failed"
import json, sys
info = json.load(open(sys.argv[1]))
ok = info.get("version") == sys.argv[2] and info.get("test_hooks") is False
print("build-info:", json.dumps(info))
sys.exit(0 if ok else 1)
EOF
for b in ciayn-audio ciayn-presets ciayn-preset-info; do
    [ "$("$BLD/bin/$b" --version)" = "$b $VERSION" ] || die "$b --version is not '$b $VERSION'"
done
for t in ciayn-routing ciayn-ctl ciayn-doctor ciayn-install; do
    [ "$(python3 -I "$TREE/tools/$t" --version | cut -d' ' -f1)" = "$t" ] || die "$t --version failed"
done
[ "$(python3 -I "$BLD/bin/ciayn-routing" --version)" = "ciayn-routing $VERSION" ] \
    || die "ciayn-routing (build tree) does not report $VERSION"
mkdir -p "$WORK/home"
python3 -I "$TREE/tools/ciayn-install" --home "$WORK/home" check --build "$BLD" > "$LOG/install-check.log" 2>&1 \
    || { cat "$LOG/install-check.log" >&2; die "ciayn-install check failed"; }
cat "$LOG/install-check.log"
(cd "$BLD/bin" && sha256sum ciayn-audio ciayn-audio-gui ciayn-presets ciayn-preset-info) > "$LOG/binaries.sha256"

# --- 8. checksums again -----------------------------------------------------------
(cd "$OUT" && sha256sum -c --quiet SHA256SUMS) || die "SHA256SUMS no longer verifies"

CHECKLOGS=$(cd "$OUT/.." && pwd)/$VERSION-check-logs
mkdir -p "$CHECKLOGS"
cp "$LOG"/{contents.txt,ctest.log,install-check.log,binaries.sha256} "$CHECKLOGS/"
rm -rf -- "$WORK"
echo
echo "RELEASE OK: $NAME"
echo "  archive  $ARCHIVE"
echo "  size     $(stat -c %s "$ARCHIVE") bytes"
echo "  sha256   $(cut -d' ' -f1 "$OUT/SHA256SUMS")"
echo "  commit   $COMMIT"
echo "  logs     $CHECKLOGS"
