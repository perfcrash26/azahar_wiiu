#!/usr/bin/env bash
# The owner's name for the Wii U SD folders (wiiu/apps/<owner>_azahar/, wiiu/<owner>/azahar/), by the build's rules
# (CMakeModules/WiiUOwner.cmake, which also holds the default and the upstream name read here), first found of:
#   option      $WIIU_OWNER
#   git config  git config wiiu.owner of the checkout
#   origin      the GitHub owner in the origin remote's URL, lower-cased; skipped for the upstream project
#   default     "dev"
#   wiiu/tools/wiiu-owner.sh [--source] [checkout]   (default checkout: the one this script is in)
# Prints the owner (with --source: "<owner> <source>"); a note on stderr for the default. Exits 1 on a name outside
# [a-z0-9_-]. Used by wiiu/tools/release-zip.py and wiiu/tests/battery/lib.sh.
set -euo pipefail
show_source=0; [[ ${1:-} == --source ]] && { show_source=1; shift; }
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
root=${1:-$here}
const() { sed -n "s/^set(WIIU_OWNER_$1 \"\(.*\)\")\$/\1/p" "$here/CMakeModules/WiiUOwner.cmake"; }
owner=${WIIU_OWNER:-} from=option note=
if [[ -z $owner ]]; then
    if ! command -v git > /dev/null; then
        note=" (no git here)"
    else
        g() { git -c safe.directory='*' -C "$root" config --get "$1" 2>/dev/null || true; }
        owner=$(g wiiu.owner) from="git config"
        if [[ -z $owner ]]; then
            url=$(g remote.origin.url)
            if [[ $url =~ ^(https://github\.com/|git@github\.com:)([^/]+)/[^/]+$ ]]; then
                o=$(tr '[:upper:]' '[:lower:]' <<< "${BASH_REMATCH[2]}")
                if [[ $o == "$(const UPSTREAM)" ]]; then note=" (origin is the upstream $o: skipped)"
                else owner=$o from=origin; fi
            fi
        fi
    fi
fi
if [[ -z $owner ]]; then
    owner=$(const DEFAULT) from=default
    echo "wiiu-owner: '$owner' (default$note); set yours with \`git config wiiu.owner <name>\` or WIIU_OWNER=<name>" >&2
fi
[[ $owner =~ ^[a-z0-9_-]+$ ]] || { echo "wiiu-owner: '$owner' (from $from): lower-case letters, digits, '_' and '-' only, not empty" >&2; exit 1; }
if (( show_source )); then echo "$owner $from"; else echo "$owner"; fi
