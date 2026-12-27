#!/usr/bin/env bash
# Starts First Light.
#   ./run.sh            the camera on this laptop, at http://localhost:8420 (the first start paints the scene, about half a minute)
#   ./run.sh board      the same, on an emulated board running Linux and the driver (needs board/build.sh once)
#   ./run.sh test       every test; those that need the board or the phone are skipped if these are not there
#   ./run.sh measure    the measurements in the README, about 15 minutes; writes docs/measured.json
set -euo pipefail
cd "$(dirname "$0")"
case ${1:-laptop} in laptop | board | test | measure) ;; *) sed -n '2,6s/^# *//p' "$0"; exit 1 ;; esac
for tool in uv verilator clang++ make; do
  command -v $tool >/dev/null || { echo "$tool is missing. On a Mac: brew install uv verilator, and xcode-select --install"; exit 1; }
done
[ -x .venv/bin/python ] || uv sync -q
build() { make -s "$1" || exit 1; }
case ${1:-laptop} in
  test)
    build tests
    .venv/bin/ruff check -q . && .venv/bin/ruff format --check -q .
    verilator --lint-only -Wall chip/rtl/*.v --top-module camera >/dev/null
    exec .venv/bin/pytest -q "${@:2}" ;;
  measure) build tests; exec .venv/bin/python -m tests.measure "${@:2}" ;;
  board)
    [ -x "${CACHE:-$HOME/Library/Caches/first-light}/qemu-build/qemu-system-aarch64" ] || { echo "Run board/build.sh first. It takes about an hour, once."; exit 1; } ;;
esac
build all
exec .venv/bin/python -m app.server "$@"
