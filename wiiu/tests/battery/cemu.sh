#!/usr/bin/env bash
# cemu.sh: run a battery in headless Cemu (Docker), one run at a time.
#   cemu.sh [-t TAG] <battery> <build> [run...]
#     battery  name in batteries/ (ref, smoke, perfab, e4c, ...) or a .cfg path
#     build    a build dir (azahar_wiiu.rpx, else citra_wiiu.rpx; packed here) or a ready .wuhb
#     run...   run names to do (default: all, in battery order)
#   Results: $RESULTS_DIR/<TAG>/ (TAG default <battery>-<build>-<date>-<time>): summary.txt (one line per run,
#   compare.sh reads it), app-output.txt (all accepted runs), NN-<run>/ (Cemu's run folder), attempts/ (retried runs),
#   harness.log. Settings from local.env (see local.env.example).
# Env: TIMEOUT (s per run, default 900), RETRIES (attempts per run, default 3), DUMPS=1 copies each run's frame dumps
#   (dump=1) to NN-<run>/dump/, KEEP=1 leaves the container running (it is stopped otherwise; never removed).
#
# How a run works: next.txt in the battery's SD folder is set to the run's index before each launch, so a launch that
# never started (Cemu start failure: no [battery] line) is retried instead of shifting every later run; a run is
# accepted only when its "[battery] <id> run N/M: <name>" line matches. cemu-run is started detached and its
# summary.txt polled with bounded docker calls (a host-side docker exec can hang after the run ended). Run ids are
# unique and their folders cleared first (old folders gave stale CRASH results). A lock in the container keeps it to
# one battery at a time.
set -eEuo pipefail
trap 'warn "cemu.sh failed at line $LINENO: $BASH_COMMAND"' ERR
source "$(dirname "$0")/lib.sh"
load_env

TAG=
while (( $# )); do case $1 in -t) TAG=$2; shift 2 ;; -h|--help) sed -n '2,20p' "$0"; exit 0 ;; *) break ;; esac; done
(( $# >= 2 )) || die "usage: cemu.sh [-t TAG] <battery> <build> [run...]"
CFG=$(battery_file "$1"); BUILD=$2; shift 2
BID=$(cfg_id "$CFG"); [[ -n $BID ]] || die "no battery= line in $CFG"
ALL=(); while IFS= read -r r; do ALL+=("$r"); done < <(cfg_runs "$CFG")
WANT=("$@"); (( ${#WANT[@]} )) || WANT=("${ALL[@]}")
idx_of() { local i; for i in "${!ALL[@]}"; do [[ ${ALL[$i]} == "$1" ]] && { echo $((i + 1)); return; }; done; die "no run $1 in $CFG"; }
for r in "${WANT[@]}"; do idx_of "$r" > /dev/null; done

bname=$(basename "${BUILD%.wuhb}"); bname=${bname#gpudata-}
TAG=${TAG:-$(basename "$CFG" .cfg)-${bname:0:12}-$(date +%m%d-%H%M%S)}
OUT=$RESULTS_DIR/$TAG; RTAG=${TAG//\//-}   # RTAG: the tag in run ids and file names
[[ ! -e $OUT ]] || die "$OUT exists: pick another -t TAG"
mkdir -p "$OUT/attempts"
exec > >(tee -a "$OUT/harness.log") 2>&1
say "battery $BID ($CFG), ${#WANT[@]} of ${#ALL[@]} runs, build $BUILD -> $OUT"

SD=/home/cemu/.local/share/Cemu/sdcard
AZ=$SD/$SD_DATA
BDIR=$AZ/battery/$BID
LOCKED=0
cleanup() {
    if (( LOCKED )); then
        dk 30 exec "$CONTAINER" rm -f "$AZ/battery-norelaunch" > /dev/null || true
        dk 30 exec "$CONTAINER" rm -rf /tmp/azbattery.lock > /dev/null || true
        [[ -n ${KEEP:-} ]] || dk 60 stop -t 5 "$CONTAINER" > /dev/null || true
    fi
    release_claim
}
trap cleanup EXIT
claim cemu "battery $BID $TAG"
[[ -n ${CTX:-} ]] || warn "no CTX and no CLAIM_SH: using docker's current context"

# --- container: create or start it, take the lock -------------------------------------------------------------
if dk 30 inspect "$CONTAINER" > /dev/null 2>&1; then
    dk 60 start "$CONTAINER" > /dev/null
else
    say "creating container $CONTAINER ($CEMU_IMAGE) on ${CTX:-default}"
    dk 300 run -d --name "$CONTAINER" --platform linux/amd64 --shm-size 1g --init "$CEMU_IMAGE" sleep infinity > /dev/null
fi
# mkdir is atomic: the lock holds while another battery runs here (one battery at a time per container)
if ! dk 30 exec "$CONTAINER" sh -c "mkdir /tmp/azbattery.lock && echo '$RTAG $(hostname -s) $$' > /tmp/azbattery.lock/owner" > /dev/null; then
    die "$CONTAINER is busy: $(dk 30 exec "$CONTAINER" cat /tmp/azbattery.lock/owner) (stale? docker exec $CONTAINER rm -rf /tmp/azbattery.lock)"
fi
LOCKED=1

# --- games and save states the chosen runs need, copied when missing or a different size ------------------------
runs_cfg=$(for r in "${WANT[@]}"; do grep -E "^run=$r;" "$CFG"; done)
need() { tr ';' '\n' <<< "$runs_cfg" | grep -E "^$1=" | cut -d= -f2- | sort -u || true; }
src_of() {   # SD path -> host file (GAME_MAP "a.cci=b.cci ..." renames console names to the host's)
    local base m; base=$(basename "$1")
    for m in ${GAME_MAP:-}; do [[ ${m%%=*} == "$base" ]] && base=${m#*=}; done
    case $1 in */games/*) echo "${GAMES_DIR:?set GAMES_DIR in local.env}/$base" ;; *) echo "${STATES_DIR:?set STATES_DIR in local.env}/$base" ;; esac
}
host_size() { stat -L -f %z "$1" 2>/dev/null || stat -L -c %s "$1"; }
for p in $(need game) $(need loadstate); do
    src=$(src_of "$p"); [[ -f $src ]] || die "missing $src (for $p)"
    have=$(dk 30 exec "$CONTAINER" stat -c %s "$SD/$p" 2>/dev/null | tr -d '\r' || true)
    if [[ $have != "$(host_size "$src")" ]]; then
        say "copying $(basename "$src") -> $p"
        dk 60 exec "$CONTAINER" mkdir -p "$(dirname "$SD/$p")" > /dev/null
        # -L: GAMES_DIR entries may be symlinks
        dk 1800 cp -L "$src" "$CONTAINER:$SD/$p" > /dev/null
        dk 60 exec -u root "$CONTAINER" chown cemu:cemu "$SD/$p" > /dev/null || true
    fi
done

# --- the wuhb ------------------------------------------------------------------------------------------------
if [[ $BUILD == *.wuhb ]]; then
    WUHB=$BUILD
else
    RPX=$(build_rpx "$BUILD")
    WUHB=$OUT/$BID.wuhb
    stage_content "$CFG" "$OUT/content"
    say "packing $WUHB from $RPX"
    pack_wuhb "$RPX" "$OUT/content" "$WUHB" "Azahar $BID"
fi
# the tile goes where a card has it (the release zip layout): the tile folder on the SD card
APP=$SD/$SD_APPS/azbat-$RTAG.wuhb
dk 60 exec "$CONTAINER" sh -c "mkdir -p '$SD/$SD_APPS' && rm -f '$SD/$SD_APPS'/azbat-*.wuhb" > /dev/null
dk 300 cp "$WUHB" "$CONTAINER:$APP" > /dev/null
dk 60 exec -u root "$CONTAINER" rm -rf "$BDIR" > /dev/null
dk 60 exec "$CONTAINER" sh -c "mkdir -p '$BDIR' && touch '$AZ/battery-norelaunch'" > /dev/null

# --- one run: launch detached, poll summary.txt, fetch the run folder ------------------------------------------
# run_once N NAME RUN_ID: 0 = the run started as N/M NAME (its result may still be a crash or timeout)
run_once() {
    local n=$1 name=$2 rid=$3 waited=0 limit=$((TIMEOUT + 180)) st app=$APP
    # harness self-test: TEST_FAIL_START=<run> launches that run's first attempt with a missing wuhb
    [[ ${TEST_FAIL_START:-} == "$name" && $rid == *-a1 ]] && app=/apps/missing-$rid.wuhb
    dk 60 exec "$CONTAINER" sh -c "rm -rf '/runs/$rid' && rm -f '$BDIR/pending.txt' && echo $((n - 1)) > '$BDIR/next.txt'" > /dev/null
    dk 60 exec -d "$CONTAINER" cemu-run "$app" --timeout "$TIMEOUT" --until CITRA_EXIT --run-id "$rid" > /dev/null
    while :; do
        sleep 10; waited=$((waited + 10))
        # done = summary.txt written; gone = cemu-run ended without one (e.g. the app file is missing)
        st=$(dk 20 exec "$CONTAINER" sh -c "test -f '/runs/$rid/summary.txt' && echo done || pgrep -f 'cemu-run.*--run-id [${rid:0:1}]${rid:1}' > /dev/null || echo gone" 2>/dev/null | tr -d '\r' || true)
        [[ $st == *done* || $st == *gone* ]] && break
        if (( waited >= limit )); then
            warn "run $n $name: no summary.txt after ${waited}s, stopping Cemu"
            dk 30 exec "$CONTAINER" sh -c "pkill -f cemu-run; pkill -x cemu" > /dev/null || true
            sleep 5; break
        fi
    done
    dk 300 cp "$CONTAINER:/runs/$rid" "$OUT/attempts/$rid" > /dev/null || warn "run $n $name: copying /runs/$rid failed"
    local f=$OUT/attempts/$rid
    mkdir -p "$f"; touch "$f/app-output.txt"
    grep -a -q -E "\[battery\] $BID run $n/${#ALL[@]}: $name " "$f/app-output.txt" && return 0
    local seen; seen=$(grep -a -m1 -o -E "\[battery\] $BID run [0-9]+/[0-9]+: [^ ]+" "$f/app-output.txt" || true)
    warn "run $n $name did not start: ${seen:-no [battery] line}; cemu-run: $(cat "$f/summary.txt" 2>/dev/null | tr '\n' ' ' || true)"
    return 1
}

N=0
: > "$OUT/app-output.txt"
for name in "${WANT[@]}"; do
    n=$(idx_of "$name"); N=$((N + 1)); ok=0
    for a in $(seq 1 "$RETRIES"); do
        rid=$RTAG-r$n-$name-a$a
        say "run $N/${#WANT[@]}: $name (battery index $n, attempt $a, $rid)"
        if run_once "$n" "$name" "$rid"; then ok=1; break; fi
    done
    if (( ! ok )); then
        # the attempts stay in attempts/; the summary gets a line with no hashes, so compare.sh fails the run
        warn "run $name: did not start in $RETRIES attempts"
        echo "[battery] $BID run $n/${#ALL[@]}: $name (not started)" >> "$OUT/app-output.txt"
        continue
    fi
    dir=$OUT/$(printf %02d "$n")-$name
    mv "$OUT/attempts/$rid" "$dir"
    if [[ -n ${DUMPS:-} ]]; then
        dk 600 cp "$CONTAINER:$BDIR/$name" "$dir/dump" > /dev/null || warn "no dumps for $name"
    fi
    cat "$dir/app-output.txt" >> "$OUT/app-output.txt"
    grep -a -h -E "RESULT |HASH " "$dir/app-output.txt" | sed -E 's/^.*(RESULT |HASH )/\1/' | cut -c1-160 ||
        warn "run $name: no RESULT or HASH lines (crash or timeout: $(cat "$dir/summary.txt" 2>/dev/null | tr '\n' ' ' || true))"
done
rmdir "$OUT/attempts" 2>/dev/null || true

to_summary "$OUT/app-output.txt" > "$OUT/summary.txt"
say "done: $OUT/summary.txt"
cat "$OUT/summary.txt"
