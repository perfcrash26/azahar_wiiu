#!/usr/bin/env bash
# compare.sh: HASH lines and RESULT times of battery runs.
#   compare.sh [-c BATTERY] [-x 'GLOB FRAME...'] A B
#       A, B = a cemu.sh result dir, a summary.txt, an app log (Cemu app-output.txt, console azahar_log.txt,
#       UDP log) or a dir of console run folders. Prints, per run, equal / differing frames, then a time table.
#       Exit 0 when every compared hash is equal, 1 otherwise.
#   compare.sh --ab [-c BATTERY] [-x ...] 'A1 A2 ...' 'B1 B2 ...'
#       A/B rounds (ab.sh): per run, every round's seconds, the mean per build and the difference; hashes of every
#       round are checked against A1.
#   compare.sh --summary INPUT...    the one-line-per-run summary (name status seconds fps_play frame=video/audio ...)
# Excludes: frames known to vary run to run are skipped. -c reads a battery's "#@ exclude:" lines; -x adds one.
#   GLOB matches run names (pk* = pk, pk2); FRAME is a frame number (video and audio) or NNNNv / NNNNa (one of them).
set -euo pipefail
source "$(dirname "$0")/lib.sh"

EXCL=()
add_excl() { EXCL+=("$1"); }
excluded() {   # run frame part(v|a)
    local e glob tok
    for e in ${EXCL[@]+"${EXCL[@]}"}; do
        glob=${e%% *}
        # shellcheck disable=SC2053
        [[ $1 == $glob ]] || continue
        for tok in ${e#* }; do [[ $tok == "$2" || $tok == "$2$3" ]] && return 0; done
    done
    return 1
}

# summary_of INPUT: the summary lines of a result dir / file
summary_of() {
    local in=$1
    if [[ -d $in ]]; then
        if [[ -f $in/summary.txt ]]; then to_summary "$in/summary.txt"
        elif [[ -f $in/app-output.txt ]]; then to_summary "$in/app-output.txt"
        else
            local logs; logs=$(find "$in" -name azahar_log.txt -o -name citra_log.txt -o -name log.txt | sort)
            [[ -n $logs ]] || die "no summary.txt, app-output.txt or azahar_log.txt in $in"
            # shellcheck disable=SC2086
            to_summary $logs
        fi
    else
        [[ -f $in ]] || die "no such file: $in"
        to_summary "$in"
    fi
}

# field SUMMARY RUN N: field N of RUN's line (1 = name); hashes RUN: "frame=v/a" words
line_of() { grep -E "^$2 " <<< "$1" | head -1 || true; }
tenths() {   # "62.9" -> 629; "-" -> empty
    local s=$1; [[ $s =~ ^[0-9]+(\.[0-9]+)?$ ]] || { echo ""; return; }
    [[ $s == *.* ]] || s="$s.0"
    local i=${s%.*} d=${s#*.}; d=${d:0:1}
    echo $((10#$i * 10 + 10#$d))
}
fmt_tenths() { local v=$1 s=""; (( v < 0 )) && { s=-; v=$((-v)); }; echo "$s$((v / 10)).$((v % 10))"; }
pct() {   # a b (tenths): (b-a)/a in %, one decimal, signed
    [[ -n $1 && -n $2 && $1 != 0 ]] || { echo "-"; return; }
    local d=$(( ($2 - $1) * 1000 / $1 ))
    local s; s=$(fmt_tenths "$d"); [[ $s == -* ]] || s="+$s"; echo "$s%"
}

# cmp_hashes SA SB LABEL: per-run hash comparison; sets BAD=1 on a difference; prints one line per run
BAD=0 STRICT=0 NOTIN=""
cmp_hashes() {
    local sa=$1 sb=$2 label=${3:-} run la lb w f va aa vb ab eq diff excl miss n
    while read -r run _; do
        [[ -n $run ]] || continue
        la=$(line_of "$sa" "$run"); lb=$(line_of "$sb" "$run")
        if [[ -z $lb ]]; then NOTIN+=" $run"; (( STRICT )) && BAD=1; continue; fi
        eq=0 n=0 diff="" excl="" miss=""
        for w in $(cut -d' ' -f5- <<< "$la"); do
            f=${w%%=*}; va=${w#*=}; aa=${va#*/}; va=${va%/*}
            w=$(tr ' ' '\n' <<< "$lb" | grep -E "^$f=" | head -1) || true
            if [[ -z $w ]]; then miss+=" $f"; continue; fi
            vb=${w#*=}; ab=${vb#*/}; vb=${vb%/*}
            for p in v a; do
                local x=$aa y=$ab; if [[ $p == v ]]; then x=$va; y=$vb; fi
                if excluded "$run" "$f" "$p"; then excl+=" $f$p"; continue; fi
                n=$((n + 1))
                if [[ $x == "$y" ]]; then eq=$((eq + 1)); else diff+=" $f$p($x/$y)"; fi
            done
        done
        local out="$label$run: $eq/$n equal"
        [[ -n $diff ]] && { out+="; DIFF$diff"; BAD=1; }
        [[ -n $miss ]] && { out+="; missing in B:$miss"; BAD=1; }
        (( n == 0 )) && [[ -z $excl ]] && { out+="; NO HASHES"; BAD=1; }
        [[ -n $excl ]] && out+="; excluded:$excl"
        echo "$out"
    done <<< "$sa"
    while read -r run _; do
        [[ -n $run && -z $(line_of "$sa" "$run") ]] && { echo "$label$run: only in B"; BAD=1; }
    done <<< "$sb"
    return 0
}

time_table() {   # SA SB
    printf '%-8s %-6s %8s %8s   %-6s %8s %8s   %8s\n' run A:status sec fps_play B:status sec fps_play "d sec"
    local run x sta sea fpa stb seb fpb
    while read -r run _; do
        [[ -n $run && -n $(line_of "$2" "$run") ]] || continue
        read -r x sta sea fpa _ <<< "$(line_of "$1" "$run")"
        read -r x stb seb fpb _ <<< "$(line_of "$2" "$run")"
        printf '%-8s %-6s %8s %8s   %-6s %8s %8s   %8s\n' "$run" "$sta" "$sea" "$fpa" "${stb:--}" "${seb:--}" \
            "${fpb:--}" "$(pct "$(tenths "$sea")" "$(tenths "${seb:--}")")"
    done <<< "$1"
}

ab_mode() {   # 'A1 A2..' 'B1 B2..'
    local -a A B SA SB; read -r -a A <<< "$1"; read -r -a B <<< "$2"
    local i s
    for i in "${A[@]}"; do SA+=("$(summary_of "$i")"); done
    for i in "${B[@]}"; do SB+=("$(summary_of "$i")"); done
    echo "== hashes against A1 (${A[0]})"
    for i in "${!SA[@]}"; do (( i == 0 )) || cmp_hashes "${SA[0]}" "${SA[$i]}" "A$((i + 1)) "; done
    for i in "${!SB[@]}"; do cmp_hashes "${SA[0]}" "${SB[$i]}" "B$((i + 1)) "; done
    echo "== seconds per round (A: ${#A[@]} rounds, B: ${#B[@]} rounds)"
    printf '%-8s %-28s %-28s %8s %8s %8s\n' run A B "A mean" "B mean" "B vs A"
    local run sum n la lb ta tb ma mb ra rb
    while read -r run _; do
        [[ -n $run ]] || continue
        sum=0 n=0 ra=""
        for s in "${SA[@]}"; do la=$(line_of "$s" "$run"); ta=$(tenths "$(cut -d' ' -f3 <<< "$la")")
            ra+="$(cut -d' ' -f3 <<< "$la") "; [[ -n $ta ]] && { sum=$((sum + ta)); n=$((n + 1)); }; done
        ma=""; (( n > 0 )) && ma=$((sum / n))
        sum=0 n=0 rb=""
        for s in "${SB[@]}"; do lb=$(line_of "$s" "$run"); tb=$(tenths "$(cut -d' ' -f3 <<< "$lb")")
            rb+="$(cut -d' ' -f3 <<< "$lb") "; [[ -n $tb ]] && { sum=$((sum + tb)); n=$((n + 1)); }; done
        mb=""; (( n > 0 )) && mb=$((sum / n))
        printf '%-8s %-28s %-28s %8s %8s %8s\n' "$run" "$ra" "$rb" "${ma:+$(fmt_tenths "$ma")}" \
            "${mb:+$(fmt_tenths "$mb")}" "$(pct "$ma" "$mb")"
    done <<< "${SA[0]}"
}

MODE=pair
while (( $# )); do
    case $1 in
        -c) cfg=$(battery_file "$2"); while IFS= read -r e; do add_excl "$e"; done < <(cfg_meta "$cfg" exclude); shift 2 ;;
        -x) add_excl "$2"; shift 2 ;;
        --strict) STRICT=1; shift ;;
        --ab) MODE=ab; shift ;;
        --summary) MODE=summary; shift ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) break ;;
    esac
done

case $MODE in
    summary) for i in "$@"; do summary_of "$i"; done ;;
    ab) (( $# == 2 )) || die "usage: compare.sh --ab 'A1 A2 ...' 'B1 B2 ...'"; ab_mode "$1" "$2" ;;
    pair)
        (( $# == 2 )) || die "usage: compare.sh [-c BATTERY] [-x 'GLOB FRAME...'] A B (see -h)"
        SUMA=$(summary_of "$1"); SUMB=$(summary_of "$2")
        echo "== hashes: A=$1  B=$2"
        cmp_hashes "$SUMA" "$SUMB"
        [[ -z $NOTIN ]] || echo "not in B (not compared):$NOTIN"
        echo "== time (seconds of the hashed span as RESULT reports it; d sec = B vs A)"
        time_table "$SUMA" "$SUMB"
        ;;
esac
if (( BAD )); then echo "== RESULT: hashes DIFFER"; exit 1; fi
[[ $MODE == summary ]] || echo "== RESULT: hashes equal"
