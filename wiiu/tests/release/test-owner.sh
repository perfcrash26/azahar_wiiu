#!/usr/bin/env bash
# Unit test of the owner rules, in CMake (CMakeModules/GhOwner.cmake, as configure runs it) and in the scripts
# (wiiu/tools/gh-owner.sh), on a temporary git repo with no global or system git config:
# option (-DGH_OWNER / $GH_OWNER) > git config gh.owner > the default "githubdev" (the origin remote plays no part);
# a bad name fails from every source.
# Needs bash, git and cmake. ctest runs it (wiiu/tests/host); by hand: wiiu/tests/release/test-owner.sh
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
unset GH_OWNER
git init -q "$T/repo"
printf 'include("%s/CMakeModules/GhOwner.cmake")\nmessage("OWNER=${GH_OWNER_RESOLVED} ${GH_OWNER_SOURCE}")\n' \
    "$ROOT" > "$T/probe.cmake"
fails=0
# cm [-D...]: "<owner> <source>" as CMake resolves it for the temp repo, or FAIL
cm() { cmake -DGH_OWNER_GIT_DIR="$T/repo" "$@" -P "$T/probe.cmake" 2>&1 | sed -n 's/^OWNER=//p' | grep . || echo FAIL; }
# scr: "<owner> <source>" as the script resolves it (env as given), or FAIL
scr() { bash "$ROOT/wiiu/tools/gh-owner.sh" --source "$T/repo" 2>/dev/null || echo FAIL; }
check() {   # what got want
    if [[ $2 == "$3" ]]; then echo "ok   $1"; else echo "FAIL $1: got '$2', want '$3'"; fails=$((fails + 1)); fi
}
both() {    # what want [cmake -D args]: CMake and the script (GH_OWNER from the caller) agree on want
    local what=$1 want=$2; shift 2
    check "cmake:  $what" "$(cm "$@")" "$want"
    check "script: $what" "$(scr)" "$want"
}
both "nothing set -> default" "githubdev default"
git -C "$T/repo" remote add origin https://github.com/someone/azahar.git
both "an origin remote is ignored -> default" "githubdev default"
git -C "$T/repo" config gh.owner cfg-owner_1
both "git config gh.owner" "cfg-owner_1 git config"
check "cmake:  -DGH_OWNER beats git config" "$(cm -DGH_OWNER=explicit)" "explicit option"
check "script: GH_OWNER beats git config" "$(GH_OWNER=explicit scr)" "explicit option"
check "cmake:  -DGH_OWNER= (empty) -> git config" "$(cm -DGH_OWNER=)" "cfg-owner_1 git config"
check "cmake:  -DGH_OWNER=Bad fails" "$(cm -DGH_OWNER=Bad)" FAIL
check "script: GH_OWNER='a b' fails" "$(GH_OWNER='a b' scr)" FAIL
git -C "$T/repo" config gh.owner 'Has.Dot'
both "bad git config fails" "FAIL"
echo "test-owner: $( ((fails)) && echo FAIL || echo PASS) ($fails failures)"
exit $((fails > 0))
