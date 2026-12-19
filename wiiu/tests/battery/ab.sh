#!/usr/bin/env bash
# ab.sh: interleaved A/B speed rounds in Cemu. Round i runs the battery on A then B (odd i) or B then A (even i), so
# a drift in the host (other load, thermal, the shader cache warming) hits both builds alike. One battery at a time.
#   ab.sh <battery> <build A> <build B> [rounds, default 2] [run...]
#   Results: $RESULTS_DIR/ab-<battery>-<date>/  (one cemu.sh result per round and build, ab.txt = compare.sh --ab)
set -euo pipefail
source "$(dirname "$0")/lib.sh"
load_env
(( $# >= 3 )) || die "usage: ab.sh <battery> <build A> <build B> [rounds] [run...]"
BAT=$1 A=$2 B=$3; ROUNDS=${4:-2}; shift 3; (( $# )) && shift
[[ $ROUNDS =~ ^[0-9]+$ ]] || die "rounds must be a number"
CFG=$(battery_file "$BAT"); name=$(basename "$CFG" .cfg)
SET=ab-$name-$(date +%m%d-%H%M%S); mkdir -p "$RESULTS_DIR/$SET"
RA="" RB=""
for i in $(seq 1 "$ROUNDS"); do
    if (( i % 2 )); then order="A B"; else order="B A"; fi
    for s in $order; do
        [[ $s == A ]] && b=$A || b=$B
        tag=$SET/r$i-$s
        say "round $i/$ROUNDS: $s ($b)"
        "$BAT_HOME/cemu.sh" -t "$tag" "$CFG" "$b" "$@" > "$RESULTS_DIR/$tag.log" 2>&1 ||
            warn "round $i $s: cemu.sh failed (see $RESULTS_DIR/$tag.log)"
        [[ $s == A ]] && RA+="$RESULTS_DIR/$tag " || RB+="$RESULTS_DIR/$tag "
        cut -d' ' -f1-4 "$RESULTS_DIR/$tag/summary.txt" 2>/dev/null | sed "s|^|  r$i-$s |" || true
    done
done
"$BAT_HOME/compare.sh" --ab -c "$CFG" "$RA" "$RB" | tee "$RESULTS_DIR/$SET/ab.txt"
