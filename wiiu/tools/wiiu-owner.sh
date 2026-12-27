#!/usr/bin/env bash
# The owner's name for the Wii U SD folders (wiiu/apps/<owner>_azahar/, wiiu/<owner>/azahar/) of ordinary builds, by
# the build's rules (CMakeModules/WiiUOwner.cmake, which also holds the default read here), first found of:
#   option      $WIIU_OWNER
#   git config  git config wiiu.owner of the checkout
#   default     "dev"
#   wiiu/tools/wiiu-owner.sh [--source] [checkout]   (default checkout: the one this script is in)
# Prints the owner (with --source: "<owner> <source>"); a note on stderr for the default. Exits 1 on a name outside
# [a-z0-9_-]. Used by the battery tools (wiiu/tests/battery/lib.sh). Release zips take the publishing account instead
# (wiiu/tools/release-zip.py).
set -euo pipefail
show_source=0; [[ ${1:-} == --source ]] && { show_source=1; shift; }
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
root=${1:-$here}
owner=${WIIU_OWNER:-} from=option
if [[ -z $owner ]]; then
    from="git config"
    if command -v git > /dev/null; then
        owner=$(git -c safe.directory='*' -C "$root" config --get wiiu.owner 2>/dev/null || true)
    fi
fi
if [[ -z $owner ]]; then
    owner=$(sed -n 's/^set(WIIU_OWNER_DEFAULT "\(.*\)")$/\1/p' "$here/CMakeModules/WiiUOwner.cmake") from=default
    echo "wiiu-owner: '$owner' (default$(command -v git > /dev/null || echo ', no git here')); set one with" \
         "\`git config wiiu.owner <name>\` or WIIU_OWNER=<name>" >&2
fi
[[ $owner =~ ^[a-z0-9_-]+$ ]] || { echo "wiiu-owner: '$owner' (from $from): lower-case letters, digits, '_' and '-' only, not empty" >&2; exit 1; }
if (( show_source )); then echo "$owner $from"; else echo "$owner"; fi
