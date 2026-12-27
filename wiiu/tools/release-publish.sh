#!/usr/bin/env bash
# Publishes a release zip made by wiiu/tools/release-zip.py as a GitHub release. Run it only in the publishing
# container, with the publishing account's token, and only on the maintainer's explicit go.
#   GITHUB_TOKEN=... wiiu/tools/release-publish.sh <zip> <owner>/<repo> <tag> [title]
# Steps: the token's login (gh api user, else GET https://api.github.com/user), lower-cased; then
# release-zip.py --check-publish <zip> <login> <owner>/<repo> (a valid login, not "githubdev"; the repo is the login's; the
# zip's folders and its wuhb's recorded owner are the login): any failure stops here, before anything is sent.
# Then: no release exists for <tag> yet; create it (body: the zip's README.txt; full release, latest) and upload the
# zip. Needs bash, curl and python3. Its checks are unit-tested offline (wiiu/tests/release/test-zip-layout.py).
set -euo pipefail
trap 'echo "!! release-publish.sh failed at line $LINENO: $BASH_COMMAND" >&2' ERR
HERE=$(cd "$(dirname "$0")" && pwd)
(( $# >= 3 )) || { sed -n '2,9p' "$0"; exit 2; }
zip=$1 repo=$2 tag=$3 title=${4:-}
[[ -f $zip ]] || { echo "!! no $zip" >&2; exit 1; }
[[ -n ${GITHUB_TOKEN:-} ]] || { echo "!! no GITHUB_TOKEN: the publishing account's token is needed" >&2; exit 1; }
API=https://api.github.com H="Authorization: Bearer $GITHUB_TOKEN"

login=
if command -v gh > /dev/null; then login=$(GH_TOKEN=$GITHUB_TOKEN gh api user --jq .login 2>/dev/null || true); fi
if [[ -z $login ]]; then
    login=$(curl -sf -H "$H" "$API/user" | python3 -I -c 'import json, sys; print(json.load(sys.stdin).get("login", ""))' || true)
fi
[[ -n $login ]] || { echo "!! no login for the token" >&2; exit 1; }
login=$(tr '[:upper:]' '[:lower:]' <<< "$login")
echo "--> publishing account: $login"
python3 -I "$HERE/release-zip.py" --check-publish "$zip" "$login" "$repo"

name=$(basename "$zip")
code=$(curl -s -o /dev/null -w '%{http_code}' -H "$H" "$API/repos/$repo/releases/tags/$tag")
[[ $code == 404 ]] || { echo "!! a release for $tag already exists in $repo (HTTP $code)" >&2; exit 1; }
body=$(python3 -I - "$zip" "$tag" "${title:-${name%.zip}}" <<'PY'
import json, sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
readme = next((z.read(n).decode("utf-8", "replace") for n in z.namelist() if n.count("/") == 1 and n.endswith("/README.txt")), "")
top = z.namelist()[0].split("/")[0]
text = ("Download **%s.zip**, unzip it and copy the `wiiu` folder inside `%s/` to the root of the SD card.\n\n"
        "```\n%s\n```\n" % (top, top, readme.rstrip()))
print(json.dumps({"tag_name": sys.argv[2], "name": sys.argv[3], "body": text, "draft": False, "prerelease": False,
                  "make_latest": "true"}))
PY
)
echo "--> creating the release $tag in $repo"
id=$(curl -sf -H "$H" -X POST "$API/repos/$repo/releases" --data-binary "$body" |
     python3 -I -c 'import json, sys; print(json.load(sys.stdin)["id"])')
echo "--> uploading $name (release $id)"
curl -sf -H "$H" -H "Content-Type: application/zip" --data-binary @"$zip" \
    "https://uploads.github.com/repos/$repo/releases/$id/assets?name=$name" > /dev/null
echo "--> done: https://github.com/$repo/releases/tag/$tag"
