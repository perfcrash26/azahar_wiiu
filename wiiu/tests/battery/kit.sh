#!/usr/bin/env bash
# kit.sh: stage a console kit for a battery. Never writes to an SD card: it makes a folder and a COPY.txt that says
# what to copy; copying is done by hand.
#   kit.sh <battery> <build> [kit dir]
#     battery  name in batteries/ (e4c, fx2, nslong, ...) or a .cfg path
#     build    a build dir (azahar_wiiu.rpx, else citra_wiiu.rpx)
#     kit dir  default $KIT_DIR/<battery>
#   Kit: sd/wiiu/apps/azahar/<wuhb>.wuhb (the battery, its input scripts and log filter in the content),
#   sd/wiiu/azahar/states/ (only with STATES=1 and runs that loadstate), battery.cfg, build.txt, COPY.txt.
#   The wuhb file name and tile title come from the battery's "#@ wuhb:" and "#@ title:" lines, COPY.txt's run notes
#   from its "#@ copy:" lines. wuhbtool runs in Docker ($PACK_IMAGE on $CTX, claimed as kind pack).
set -eEuo pipefail
trap 'warn "kit.sh failed at line $LINENO: $BASH_COMMAND"' ERR
source "$(dirname "$0")/lib.sh"
load_env

(( $# >= 2 )) || die "usage: kit.sh <battery> <build> [kit dir]"
CFG=$(battery_file "$1"); BUILD=$2
BID=$(cfg_id "$CFG"); [[ -n $BID ]] || die "no battery= line in $CFG"
RPX=$(build_rpx "$BUILD")
KIT=${3:-$KIT_DIR/$(basename "$CFG" .cfg)}
case $KIT in /Volumes/SD*|/media/*|/mnt/sd*) die "kit dir $KIT looks like an SD card: kits are staged elsewhere and copied by hand" ;; esac
NAME=$(cfg_meta "$CFG" wuhb | head -1); NAME=${NAME:-${BID}bat}
TITLE=$(cfg_meta "$CFG" title | head -1); TITLE=${TITLE:-Azahar $BID}
N=$(cfg_runs "$CFG" | wc -l | tr -d ' ')

trap 'release_claim' EXIT
claim pack "kit $BID"
rm -rf "${KIT:?}"; mkdir -p "$KIT/sd/wiiu/apps/azahar"
stage_content "$CFG" "$KIT/content"
say "packing $NAME.wuhb ($N runs) from $RPX"
pack_wuhb "$RPX" "$KIT/content" "$KIT/sd/wiiu/apps/azahar/$NAME.wuhb" "$TITLE"
release_claim
cp "$CFG" "$KIT/battery.cfg"; basename "$BUILD" > "$KIT/build.txt"; rm -rf "$KIT/content"

STATES_NOTE=""
states=$(cfg_values "$CFG" loadstate)
if [[ -n $states ]]; then
    if [[ -n ${STATES:-} ]]; then
        mkdir -p "$KIT/sd/wiiu/azahar/states"
        for s in $states; do cp -L "${STATES_DIR:?set STATES_DIR in local.env}/$(basename "$s")" "$KIT/sd/wiiu/azahar/states/"; done
        STATES_NOTE="Copy: sd/wiiu/azahar/states/* -> sd:/wiiu/azahar/states/ (skip files already on the card with the same size)"
    else
        STATES_NOTE="Needs on the card (not staged; STATES=1 stages them): $(sed "s|^|sd:/|" <<< "$states" | tr "\n" " ")"
    fi
fi
games=$(cfg_values "$CFG" game | sed 's|^|sd:/|' | tr '\n' ' ')
{
    echo "Azahar for Wii U: $TITLE ($BID). Build $(basename "$BUILD"). $N runs, press nothing."
    cfg_meta "$CFG" copy | sed 's/^/  /'
    echo "Copy: sd/wiiu/apps/azahar/$NAME.wuhb -> sd:/wiiu/apps/azahar/"
    [[ -z $STATES_NOTE ]] || echo "$STATES_NOTE"
    echo "Games it needs on the card: $games"
    echo "Before a rerun: delete sd:/wiiu/azahar/battery/$BID/ (the battery's state). No settings.txt in sd:/wiiu/azahar/."
    echo "Results: sd:/wiiu/azahar/battery/$BID/<run>/ (the run log: HASH and RESULT lines); read them with"
    echo "  wiiu/tests/battery/compare.sh -c $(basename "$CFG" .cfg) <folder A> <folder B>"
} > "$KIT/COPY.txt"
ls -la "$KIT/sd/wiiu/apps/azahar"
cat "$KIT/COPY.txt"
say "done: $KIT (copy to the SD card by hand)"
