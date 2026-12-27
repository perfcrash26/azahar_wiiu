#!/usr/bin/env bash
# Unit test of the owner rules, in CMake (CMakeModules/WiiUOwner.cmake, as configure runs it) and in the scripts
# (wiiu/tools/wiiu-owner.sh), on a temporary git repo with no global or system git config:
# option (-DWIIU_OWNER / $WIIU_OWNER) > git config wiiu.owner > the default "dev" (the origin remote plays no part);
# a bad name fails from every source.
# Needs bash, git and cmake. ctest runs it (wiiu/tests/host); by hand: wiiu/tests/release/test-owner.sh
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
unset WIIU_OWNER
git init -q "$T/repo"
printf 'include("%s/CMakeModules/WiiUOwner.cmake")\nmessage("OWNER=${WIIU_OWNER_RESOLVED} ${WIIU_OWNER_SOURCE}")\n' \
    "$ROOT" > "$T/probe.cmake"
fails=0
# cm [-D...]: "<owner> <source>" as CMake resolves it for the temp repo, or FAIL
cm() { cmake -DWIIU_OWNER_GIT_DIR="$T/repo" "$@" -P "$T/probe.cmake" 2>&1 | sed -n 's/^OWNER=//p' | grep . || echo FAIL; }
# scr: "<owner> <source>" as the script resolves it (env as given), or FAIL
scr() { bash "$ROOT/wiiu/tools/wiiu-owner.sh" --source "$T/repo" 2>/dev/null || echo FAIL; }
check() {   # what got want
    if [[ $2 == "$3" ]]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fails=$((fails + 1)); fi
}
both() {    # what want [cmake -D args]: CMake and the script (WIIU_OWNER from the caller) agree on want
    local what=$1 want=$2; shift 2
    check "cmake:  $what" "$(cm "$@")" "$want"
    check "script: $what" "$(scr)" "$want"
}
both "nothing set -> default" "dev default"
git -C "$T/repo" remote add origin https://github.com/someone/azahar.git
both "an origin remote is ignored -> default" "dev default"
git -C "$T/repo" config wiiu.owner cfg-owner_1
both "git config wiiu.owner" "cfg-owner_1 git config"
check "cmake:  -DWIIU_OWNER beats git config" "$(cm -DWIIU_OWNER=explicit)" "explicit option"
check "script: WIIU_OWNER beats git config" "$(WIIU_OWNER=explicit scr)" "explicit option"
check "cmake:  -DWIIU_OWNER= (empty) -> git config" "$(cm -DWIIU_OWNER=)" "cfg-owner_1 git config"
check "cmake:  -DWIIU_OWNER=Bad fails" "$(cm -DWIIU_OWNER=Bad)" FAIL
check "script: WIIU_OWNER='a b' fails" "$(WIIU_OWNER='a b' scr)" FAIL
git -C "$T/repo" config wiiu.owner 'Has.Dot'
both "bad git config fails" "FAIL"
echo "test-owner: $( ((fails)) && echo FAIL || echo PASS) ($fails failures)"
exit $((fails > 0))
