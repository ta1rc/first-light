#!/usr/bin/env bash
# How big is the chip on a real FPGA, and how fast can its clock go? Uses the open tools from YosysHQ's OSS CAD Suite,
# for a Lattice ECP5-85, a part found on many hobby boards. Set TOOLS to the folder the suite was unpacked into.
set -euo pipefail
cd "$(dirname "$0")"
tools=${TOOLS:-${CACHE:-$HOME/Library/Caches/first-light}/fpga/oss-cad-suite}; out=$(mktemp -d)
cp rtl/*.v fpga_wrapper.v "$out"; cd "$out"
source "$tools/environment"
yosys -q -l synth.log -p "read_verilog -sv camera.v colour.v pack.v writer.v fifo.v gamma.v fpga_wrapper.v; synth_ecp5 -top fpga_wrapper -json chip.json; tee -o size.txt stat"
nextpnr-ecp5 --85k --speed 6 --package CABGA381 --json chip.json --textcfg chip.config --freq 100 --seed "${SEED:-1}" --timing-allow-fail >place.log 2>&1 || (tail place.log; exit 1)
grep -E "Total LUT4s|Total DFFs|DP16KD:|MULT18X18D:" place.log | sed 's/^Info: *//'
grep "Max frequency" place.log | tail -1  # the last one is after routing
[ -z "${PATH_TOO:-}" ] || awk '/Critical path report for clock/ {p = ""} {p = p "\n" $0} END {print p}' place.log | grep -E "Defined in|\.v:|Source|Sink|logic|routing" | head -60
rm -rf "$out"
