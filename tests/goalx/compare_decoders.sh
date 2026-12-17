#!/bin/sh
# Checks that LogGOPSim (goalx/) gives identical results with the run-time GenericDecoder and with
# a static decoder generated for each trace's exact layout, over the legacy format and several
# GOALX layouts (packed, aligned, explicit schemas), and the same as LogGOPSim-classic's
# hand-written fixed decoder on the legacy file. Also checks that the legacy layout in the
# checked-in goalx/decoders/GoalxLayouts.generated.hpp is the one --print-layout computes.
#
# usage: compare_decoders.sh <src/LogGOPSim directory, built> <schedule.goal>...
#   It builds LogGOPSim-static in that directory with the layouts of all converted traces.
#   MAKE_ARGS is passed to make, e.g. MAKE_ARGS='CXX=g++-14 OPT="-O3 -DNDEBUG" LDFLAGS=-lcgraph'.

set -e

SRC=$1
shift
if [ -z "$SRC" ] || [ $# -eq 0 ]; then
	echo "usage: $0 <src/LogGOPSim directory> <schedule.goal>..." >&2
	exit 2
fi
SRC=$(cd "$SRC" && pwd)
SIM=$SRC/LogGOPSim
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT

# GOALX layouts: automatic widths packed (records shorter than 8 bytes) and aligned, ANY in 32-bit
# fields, wide unaligned fields, a 64-bit field (one plain load), an explicit start-edge index
# (sdepix) and an unaligned 61-bit field in the last 8 bytes of the record
SCHEMAS="auto,peer:32,tag:32 auto,size:40,depix:27 auto,peer:20,tag:31,ndep:13 auto,size:64,sdepix:9 auto,size:61,sdepix:5"
TRACES=""
for goal in "$@"; do
	g=$(basename "$goal" .goal)
	"$SRC/txt2bin" -i "$goal" -o "$DIR/$g.legacy.bin" > /dev/null
	"$SRC/txt2bin" -i "$goal" -o "$DIR/$g.goalx.bin" --format goalx > /dev/null
	"$SRC/txt2bin" -i "$goal" -o "$DIR/$g.aligned.bin" --format goalx --layout aligned > /dev/null
	TRACES="$TRACES $g.legacy $g.goalx $g.aligned"
	i=0
	for s in $SCHEMAS; do
		i=$((i + 1))
		"$SRC/txt2bin" -i "$goal" -o "$DIR/$g.schema$i.bin" --format goalx --schema "$s" > /dev/null
		TRACES="$TRACES $g.schema$i"
	done
done

status=0
fail() {
	echo "FAIL: $*" >&2
	status=1
}

# the checked-in legacy layout is what layout_of() computes for a legacy file
first=$(echo $TRACES | cut -d' ' -f1)
init=$("$SIM" -f "$DIR/$first.bin" --print-layout | grep '^LAYOUT ' | cut -d' ' -f4-)
grep -qF "legacy = $init;" "$SRC/goalx/decoders/GoalxLayouts.generated.hpp" ||
	fail "the legacy layout in GoalxLayouts.generated.hpp is not --print-layout's: $init"
"$SIM" -f "$DIR/$first.bin" --decoder static --timing -b | grep -q 'decoder=static:legacy' ||
	fail "the default build does not read legacy traces with static:legacy"

# a build with a static decoder for every layout
files=""
for t in $TRACES; do files="$files $DIR/$t.bin"; done
# shellcheck disable=SC2086
sh "$SRC/goalx/gen_layouts.sh" "$SIM" "$DIR/layouts.hpp" $files
eval "make -s -C \"$SRC\" LogGOPSim-static LAYOUTS=\"$DIR/layouts.hpp\" $MAKE_ARGS" > "$DIR/build.log" 2>&1 ||
	{ cat "$DIR/build.log" >&2; exit 1; }

finish() { grep -E '^Host|^Maximum|queue on host' "$1"; }
for goal in "$@"; do
	g=$(basename "$goal" .goal)
	ref=$DIR/$g.ref
	"$SIM" -f "$DIR/$g.legacy.bin" --decoder generic -V "$ref.viz" > "$ref.out"
	finish "$ref.out" > "$ref.txt"
	if [ -x "$SRC/LogGOPSim-classic" ]; then
		"$SRC/LogGOPSim-classic" -f "$DIR/$g.legacy.bin" --decoder fixed -V "$DIR/$g.classic.viz" > "$DIR/$g.classic.out"
		finish "$DIR/$g.classic.out" > "$DIR/$g.classic.txt"
		cmp -s "$ref.txt" "$DIR/$g.classic.txt" && cmp -s "$ref.viz" "$DIR/$g.classic.viz" ||
			fail "$g: LogGOPSim-classic (fixed) differs from LogGOPSim (generic)"
	fi
	for t in $TRACES; do
		case $t in "$g".*) ;; *) continue ;; esac
		for d in generic static; do
			bin=$SIM
			[ $d = static ] && bin=$SRC/LogGOPSim-static
			if ! "$bin" -f "$DIR/$t.bin" --decoder $d --timing -V "$DIR/$t.$d.viz" > "$DIR/$t.$d.out"; then
				fail "$t: --decoder $d failed"
				continue
			fi
			finish "$DIR/$t.$d.out" > "$DIR/$t.$d.txt"
			cmp -s "$ref.txt" "$DIR/$t.$d.txt" && cmp -s "$ref.viz" "$DIR/$t.$d.viz" ||
				fail "$t ($d): results differ from $g.legacy (generic)"
			sum=$("$bin" -f "$DIR/$t.bin" --decoder $d --bench-decode 1 --bench-min-seconds 0 | grep -o 'checksum=[0-9]*')
			[ $d = generic ] && gsum=$sum
			[ "$sum" = "$gsum" ] || fail "$t: decode checksum static $sum, generic $gsum"
		done
		echo "$t: $(grep -o 'decoder=[^ ]*' "$DIR/$t.static.out"), $(wc -c < "$DIR/$t.bin") bytes, $(wc -l < "$ref.viz") events: same results as generic"
	done
done
[ $status = 0 ] && echo "all decoders agree"
exit $status
