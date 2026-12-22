#!/usr/bin/env bash
set -euo pipefail

CDP_HOST="${CDP_HOST:-127.0.0.1}"
CDP_PORT="${CDP_PORT:-9222}"
TEST_URL="${TEST_URL:-https://www.reddit.com/r/aww/comments/1/test/}"
OUT_DIR="${OUT_DIR:-./downloads}"
JOBS="${JOBS:-$(nproc)}"

echo "=== 1. Check toolchain and external binaries ==="
cmake --version
g++ --version || clang++ --version
command -v ninja || true
which ffmpeg ffprobe
ffmpeg -version | head -n 1

echo "=== 2. Configure and build Release ==="
cmake -S . -B build-release \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-release -j "${JOBS}"

echo "=== 3. Configure and build Debug ==="
cmake -S . -B build-debug \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build-debug -j "${JOBS}"

echo "=== 4. Check CDP endpoint (/json) ==="
if curl -fsS --max-time 5 "http://${CDP_HOST}:${CDP_PORT}/json/version" >/tmp/cdp_version.json; then
    cat /tmp/cdp_version.json
else
    echo "WARN: CDP endpoint http://${CDP_HOST}:${CDP_PORT}/json/version is unreachable"
fi

echo "=== 5. Run smoke check if binary exists ==="
BIN_PATH=""
for candidate in \
    "build-release/reddit-cdp" \
    "build-release/reddit_cdp" \
    "build-debug/reddit-cdp" \
    "build-debug/reddit_cdp"; do
    if [[ -x "${candidate}" ]]; then
        BIN_PATH="${candidate}"
        break
    fi
done

if [[ -n "${BIN_PATH}" ]]; then
    mkdir -p "${OUT_DIR}" "${OUT_DIR}/.tmp"
    "${BIN_PATH}" --cdp-host "${CDP_HOST}" --cdp-port "${CDP_PORT}" --max-posts 1 --output "${OUT_DIR}" || true
else
    echo "INFO: No executable target yet (library-only CMakeLists.txt); inspect target names:"
    cmake --build build-release --target help || true
fi

echo "=== 6. Inspect downloaded media metadata ==="
find "${OUT_DIR}" -maxdepth 4 -type f 2>/dev/null | head -n 20 || true
for f in "${OUT_DIR}"/r_*/videos/*.mp4 "${OUT_DIR}"/r_*/images/*.png; do
    [[ -e "${f}" ]] || continue
    echo "--- ffprobe: ${f}"
    ffprobe -v quiet -show_entries format_tags=title,keywords -of default=nw=1 "${f}" || true
done
for f in "${OUT_DIR}"/r_*/images/*.jpg "${OUT_DIR}"/r_*/images/*.jpeg; do
    [[ -e "${f}" ]] || continue
    echo "--- jpeg metadata check: ${f}"
    if command -v exiftool >/dev/null 2>&1; then
        exiftool -XPTitle -XPKeywords -Title -Subject "${f}" || true
    else
        grep -aboE "dc:title|dc:subject|rdf:Bag" "${f}" | head -n 10 || true
    fi
done
echo "Test URL reference: ${TEST_URL}"
