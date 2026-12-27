# Shared helpers for the battery tools (sourced by kit.sh, cemu.sh, compare.sh, ab.sh).
# bash + grep/sed/sort only: the tools also run on macOS hosts where no awk/python/perl is wanted.

BAT_HOME=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BAT_CFG_OWNER=perfcrash26   # the owner whose data folder the batteries' game= / loadstate= paths name
REPO_ROOT=$(cd "$BAT_HOME/../../.." && pwd)

# The SD folders: the tile folder (SD_APPS) and the data folder (SD_DATA), relative to the SD root (the release zip
# layout: wiiu/apps/<owner>_<app>/, wiiu/<owner>/<app>/). The owner by the build's rules (wiiu/tools/wiiu-owner.sh:
# $WIIU_OWNER, e.g. in local.env, else git config wiiu.owner, else origin's GitHub owner, else "dev"); the app name from
# src/common/wiiu/home.h.
sd_dirs() {   # called by load_env, after local.env
    AZ_OWNER=$(WIIU_OWNER=${WIIU_OWNER:-} bash "$REPO_ROOT/wiiu/tools/wiiu-owner.sh") || exit 1
    AZ_APP=$(sed -n 's/^#define AZAHAR_WIIU_APP "\(.*\)"$/\1/p' "$REPO_ROOT/src/common/wiiu/home.h")
    [[ -n $AZ_APP ]] || { echo "!! no AZAHAR_WIIU_APP in src/common/wiiu/home.h" >&2; exit 1; }
    SD_APPS=wiiu/apps/${AZ_OWNER}_$AZ_APP SD_DATA=wiiu/$AZ_OWNER/$AZ_APP
}

say() { echo "--> $(date +%T) $*"; }
warn() { echo "!! $*" >&2; }
die() { warn "$*"; exit 1; }

# local.env: host-specific settings (untracked). AZ_BATTERY_ENV overrides its path.
load_env() {
    local f=${AZ_BATTERY_ENV:-$BAT_HOME/local.env}
    if [[ -f $f ]]; then
        # shellcheck disable=SC1090
        source "$f"
    else
        warn "no $f: copy local.env.example to local.env and fill it in (using defaults)"
    fi
    : "${CEMU_IMAGE:=cemu-headless}" "${PACK_IMAGE:=azahar-wiiu}"
    : "${CONTAINER:=azahar-battery-cemu}" "${TIMEOUT:=900}" "${RETRIES:=3}"
    : "${RESULTS_DIR:=$PWD/battery-results}" "${KIT_DIR:=$PWD/battery-kits}"
    : "${LOG_FILTER:=*:Info}"
    sd_dirs
}

# dk SECONDS docker-args...: docker on $CTX with a bounded wait (macOS has no GNU timeout). A docker CLI call over an
# ssh context can hang forever (seen: exec after the run ended, and the status check itself). Output goes through a
# file, not a pipe, so a killed client's ssh child cannot hold a $(...) open. Returns 124 on timeout.
dk() {
    local secs=$1; shift
    local out; out=$(mktemp "${TMPDIR:-/tmp}/azbat.XXXXXX")
    docker ${CTX:+--context "$CTX"} "$@" > "$out" 2>&1 &
    local pid=$! t=0 rc=0
    while kill -0 "$pid" 2>/dev/null; do
        if (( t >= secs * 5 )); then
            pkill -P "$pid" 2>/dev/null; kill "$pid" 2>/dev/null; sleep 1; kill -9 "$pid" 2>/dev/null
            wait "$pid" 2>/dev/null; cat "$out"; rm -f "$out"
            warn "docker $1 timed out after ${secs}s"; return 124
        fi
        sleep 0.2; t=$((t + 1))
    done
    wait "$pid" || rc=$?
    cat "$out"; rm -f "$out"; return $rc
}

# Claims through a host-claim script (CLAIM_SH in local.env; empty = no claims, use CTX as given).
# claim KIND WHAT: sets CTX and CLAIM_ID; waits while no host is free.
CLAIM_ID=
claim() {
    [[ -n ${CLAIM_SH:-} ]] || return 0
    local kind=$1 what=$2 cl
    until cl=$("$CLAIM_SH" claim "${CLAIM_SESSION:-azahar-battery}" "$what" "${CLAIM_HOST:-any}" --kind "$kind" \
        ${CONTAINER:+--container "$CONTAINER"} 2>/dev/null); do
        say "waiting for a ${CLAIM_HOST:-any} $kind claim"; sleep 60
    done
    CTX=${cl%% *}; CLAIM_ID=${cl##* }
    say "claim $CLAIM_ID on context $CTX"
}
release_claim() {
    [[ -n ${CLAIM_SH:-} && -n $CLAIM_ID ]] || return 0
    "$CLAIM_SH" release "$CLAIM_ID" > /dev/null 2>&1 || true
    CLAIM_ID=
}

# battery_file NAME|PATH: the .cfg. Batteries name games and states in perfcrash26's data folder (BAT_CFG_OWNER)
# (wiiu/perfcrash26/azahar/...); for another owner (sd_dirs) a copy with the paths moved to $SD_DATA is used.
battery_file() {
    local b=$1 f def=$BAT_CFG_OWNER
    if [[ -f $b ]]; then f=$b
    elif [[ -f $BAT_HOME/batteries/$b.cfg ]]; then f=$BAT_HOME/batteries/$b.cfg
    else die "no battery $b (batteries/: $(cd "$BAT_HOME/batteries" && ls | sed 's/\.cfg$//' | tr '\n' ' '))"
    fi
    if [[ -n ${SD_DATA:-} && $SD_DATA != "wiiu/$def/$AZ_APP" ]]; then
        local d; d=$(mktemp -d "${TMPDIR:-/tmp}/azbat-cfg.XXXXXX")
        sed "s|wiiu/$def/$AZ_APP/|$SD_DATA/|g" "$f" > "$d/$(basename "$f")"
        f=$d/$(basename "$f")
    fi
    echo "$f"
}
# cfg_meta CFG KEY: values of "#@ KEY: value" lines (harness metadata; the app ignores # lines)
cfg_meta() { { grep -E "^#@ $2:" "$1" || true; } | sed -E "s/^#@ $2: ?//"; }   # no match: empty, not an error
cfg_id() { grep -m1 -E '^battery=' "$1" | cut -d= -f2 | tr -d ' \r'; }
cfg_runs() { grep -E '^run=' "$1" | sed -E 's/^run=//; s/;.*//'; }   # run names in order
cfg_values() {   # CFG KEY: the distinct values of a run key (input, game, loadstate)
    grep -E '^run=' "$1" | tr ';' '\n' | grep -E "^$2=" | cut -d= -f2- | sort -u || true
}

# build_rpx BUILD: the rpx in a build dir (azahar_wiiu.rpx, else the pre-rename citra_wiiu.rpx)
build_rpx() {
    local b=$1
    [[ -f $b/azahar_wiiu.rpx ]] && { echo "$b/azahar_wiiu.rpx"; return; }
    [[ -f $b/citra_wiiu.rpx ]] && { echo "$b/citra_wiiu.rpx"; return; }
    die "no azahar_wiiu.rpx or citra_wiiu.rpx in $b"
}

# stage_content CFG DIR: the wuhb content for a battery (battery.cfg, its input scripts, the log filter, coreinit names)
stage_content() {
    local cfg=$1 dir=$2 f
    rm -rf "${dir:?}"; mkdir -p "$dir"
    cp "$cfg" "$dir/battery.cfg"
    for f in $(cfg_values "$cfg" input); do
        [[ -f $BAT_HOME/inputs/$f ]] || die "input script $f (in $cfg) is not in inputs/"
        cp "$BAT_HOME/inputs/$f" "$dir/"
    done
    cp "$BAT_HOME/data/coreinit-names.txt" "$dir/"
    printf %s "$LOG_FILTER" > "$dir/log_filter.txt"
}

# pack_wuhb RPX CONTENT OUT.wuhb TITLE: wuhbtool in a throwaway $PACK_IMAGE container on $CTX
pack_wuhb() {
    local rpx=$1 content=$2 out=$3 title=$4 p="azbat-pack-$$-$RANDOM"
    dk 120 run -d --name "$p" --platform linux/amd64 "$PACK_IMAGE" sleep 900 > /dev/null || die "pack container"
    local rc=0
    {   dk 60 exec "$p" mkdir -p /k/out > /dev/null &&
        dk 300 cp "$content" "$p:/k/content" > /dev/null &&
        dk 300 cp "$rpx" "$p:/k/app.rpx" > /dev/null &&
        dk 60 cp "$REPO_ROOT/wiiu/azahar-icon-128.png" "$p:/k/icon.png" > /dev/null &&
        dk 300 exec "$p" wuhbtool /k/app.rpx /k/out/b.wuhb --content=/k/content --name="$title" \
            --short-name="$title" --author=Azahar --icon=/k/icon.png > /dev/null &&
        dk 300 cp "$p:/k/out/b.wuhb" "$out" > /dev/null; } || rc=1
    dk 60 rm -f "$p" > /dev/null || true
    (( rc == 0 )) && [[ -s $out ]] || die "wuhbtool failed for $out"
}

# to_summary FILE...: one line per run from app logs (Cemu app-output.txt, the console's azahar_log.txt, a UDP log):
#   name status seconds fps_play frame=video/audio ...
# Files already in that form (a summary.txt) pass through. HASH lines are the source of truth; RESULT lines
# (status, time) may be missing on the console (UDP), then status is "-".
to_summary() {
    local f
    for f in "$@"; do
        if grep -a -q -E 'HASH frame=|RESULT |\[battery\] ' "$f"; then
            summarize_log "$f"
        else
            grep -v -E '^(#|$)' "$f"
        fi
    done
}
summarize_log() {
    local name="" st="-" sec="-" fp="-" hashes="" line re_b re_h re_r
    re_b='\[battery\] [^ ]+ run ([0-9]+/[0-9]+: )?([^ ]+) \('
    re_h='HASH frame=([0-9]+) v=([0-9a-f]+) a=([0-9a-f]+)'
    re_r='RESULT ([^ ]+) status=([^ ]+)'
    flush() { [[ -n $name ]] && echo "$name $st $sec $fp $hashes"; st="-" sec="-" fp="-" hashes=""; }
    while IFS= read -r line; do
        if [[ $line =~ $re_b ]]; then
            flush; name=${BASH_REMATCH[2]}
        elif [[ $line =~ $re_h ]]; then
            hashes+="${BASH_REMATCH[1]}=${BASH_REMATCH[2]}/${BASH_REMATCH[3]} "
        elif [[ $line =~ $re_r ]]; then
            # the console logs a crashed run's "RESULT <name> status=CRASH" at the start of the next run
            if [[ $name != "${BASH_REMATCH[1]}" ]]; then flush; name=${BASH_REMATCH[1]}; fi
            st=${BASH_REMATCH[2]}
            [[ $line =~ \ seconds=([^ ]+) ]] && sec=${BASH_REMATCH[1]}
            [[ $line =~ \ fps_play=([^ ]+) ]] && fp=${BASH_REMATCH[1]}
        fi
    done < <(grep -a -h -E '\[battery\] [^ ]+ run .*\(|HASH frame=|RESULT ' "$1")
    flush
}
