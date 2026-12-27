#!/usr/bin/env python3
"""The release zip of a built Azahar Wii U app (the owner's release layout), and the checks before publishing it.
Offline: it never talks to GitHub (wiiu/tools/release-publish.sh does, after --check-publish).

    release-zip.py <app.wuhb> <level> --owner <login> [--diag] [--draft] [-o <out dir>]
        e.g. release-zip.py build-wiiu/azahar_wiiu.wuhb Exp7 --owner perfcrash26
    release-zip.py --check-publish <zip> <login> <owner>/<repo>

The owner of a release is the GitHub account that publishes it (<login>, lower-cased, [a-z0-9_-], never
"githubdev"). The app must be built for it (GH_OWNER=<login>): the wuhb records the owner it was built for
(gh-owner.txt in its content, "AZAHAR_GH_OWNER=<owner>"), and a wuhb built for anyone else is refused.

Writes <out dir>/Azahar-WiiU-<level>.zip (default out dir: the current one) holding one top folder of the same name:
  wiiu/apps/<login>_azahar/azahar.wuhb   the app (tile "Azahar <level>"); --diag: Azahar-WiiU-<level>-diag.zip with
                                         azdiag.wuhb (tile "Azahar <level> diag")
  README.txt                             wiiu/RELEASE-README-WiiU.txt (its first line must name the level; no "TODO"
                                         in it unless --draft, for test zips)
  LICENSE.TXT                            license.txt
  THIRD-PARTY-NOTICES.txt                wiiu/THIRD-PARTY-NOTICES-WiiU.md
  SHA256SUMS                             every other file, by its path under the top folder
No data folder (wiiu/<login>/azahar/): games and system files come from the user. The app name comes from
src/common/wiiu/home.h. Same files = same zip bytes (sorted, one fixed date). The zip is checked with zip-layout.py.

--check-publish: the zip may be published by <login> to <owner>/<repo>: the login is a valid name and not
"githubdev", the repo's owner is the login, the zip has the layout for the login and its wuhb was built for the login.
Exit 1 otherwise.
Run it anywhere with Python 3 (on a Mac host: in Docker, e.g. python:3.12-slim with the repo mounted).
"""
import hashlib
import importlib.util
import io
import os
import re
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
DATE = (1980, 1, 1, 0, 0, 0)   # the earliest date a zip holds: no build time in the archive
WUHB = {False: "azahar.wuhb", True: "azdiag.wuhb"}   # distinct in the first 6 characters (FAT short names)
DEFAULT_OWNER = "githubdev"   # ordinary builds (CMakeModules/GhOwner.cmake); never a release
MARKER = re.compile(rb"AZAHAR_GH_OWNER=([^\r\n\0]*)\r?\n")


def app_name(root=ROOT):
    text = open(os.path.join(root, "src", "common", "wiiu", "home.h")).read()
    app = re.search(r'^#define AZAHAR_WIIU_APP "([^"]+)"$', text, re.M)
    if not app:
        raise SystemExit("no AZAHAR_WIIU_APP in src/common/wiiu/home.h")
    return app.group(1)


def login_problems(login):
    if not login:
        return ["no login: the publishing GitHub account is needed"]
    if not re.fullmatch(r"[a-z0-9_-]+", login):
        return ["login %r: lower-case letters, digits, '_' and '-' only" % login]
    if login == DEFAULT_OWNER:
        return ["owner %r is the ordinary builds' default: a release carries the publishing account" % login]
    return []


def wuhb_owner_problems(data, login, what):
    owners = sorted(set(m.decode("utf-8", "replace") for m in MARKER.findall(data)))
    if owners != [login]:
        return ["%s: built for %s, not for %s (build it with -DGH_OWNER=%s)" % (
            what, owners or "no recorded owner", login, login)]
    return []


def layout():
    spec = importlib.util.spec_from_file_location("zip_layout", os.path.join(HERE, "zip-layout.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def files_for(wuhb, level, diag, owner, root=ROOT, draft=False):
    """{path under the top folder: bytes}, SHA256SUMS included; raises SystemExit on a wrong input"""
    found = login_problems(owner)
    data = open(wuhb, "rb").read()
    found += wuhb_owner_problems(data, owner, wuhb) if not found else []
    if found:
        raise SystemExit("\n".join(found))
    tile = "Azahar %s%s" % (level, " diag" if diag else "")
    tiles = set(re.findall(rb"Azahar Exp[0-9.]+(?: diag)?", data))
    if tiles != {tile.encode()}:
        raise SystemExit("%s: tile %s, want %r" % (wuhb, sorted(t.decode() for t in tiles) or "none", tile))
    readme = open(os.path.join(root, "wiiu", "RELEASE-README-WiiU.txt"), "rb").read()
    if not re.search(rb"\b%s\b" % re.escape(level.encode()), readme.split(b"\n", 1)[0]):
        raise SystemExit("wiiu/RELEASE-README-WiiU.txt: the first line does not name %s" % level)
    if b"TODO" in readme and not draft:
        raise SystemExit("wiiu/RELEASE-README-WiiU.txt: still has TODO lines (--draft packs it anyway, for test zips)")
    files = {
        "wiiu/apps/%s_%s/%s" % (owner, app_name(root), WUHB[diag]): data,
        "README.txt": readme,
        "LICENSE.TXT": open(os.path.join(root, "license.txt"), "rb").read(),
        "THIRD-PARTY-NOTICES.txt": open(os.path.join(root, "wiiu", "THIRD-PARTY-NOTICES-WiiU.md"), "rb").read(),
    }
    files["SHA256SUMS"] = "".join("%s  %s\n" % (hashlib.sha256(d).hexdigest(), n)
                                  for n, d in sorted(files.items())).encode()
    return files


def zip_bytes(top, files):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as z:
        for name in sorted(files):
            info = zipfile.ZipInfo("%s/%s" % (top, name), DATE)
            info.external_attr = 0o644 << 16
            info.create_system = 3   # Unix: the mode above is read
            z.writestr(info, files[name], compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)
    return buf.getvalue()


def make(wuhb, level, owner, diag=False, out_dir=".", root=ROOT, draft=False):
    if not re.fullmatch(r"Exp[0-9]+(\.[0-9]+)?", level):
        raise SystemExit("level %r: want Exp<N>, e.g. Exp7" % level)
    owner = (owner or "").lower()
    top = "Azahar-WiiU-%s%s" % (level, "-diag" if diag else "")
    path = os.path.join(out_dir, top + ".zip")
    data = zip_bytes(top, files_for(wuhb, level, diag, owner, root, draft))
    with open(path + ".tmp", "wb") as f:
        f.write(data)
    os.replace(path + ".tmp", path)
    found = layout().problems(path, owner, app_name(root))
    if found:
        raise SystemExit("\n".join("%s: %s" % (os.path.basename(path), p) for p in found))
    return path


def publish_problems(path, login, repo, root=ROOT):
    """Why <login> may not publish the zip to <repo> ("owner/name"); empty when it may"""
    login = (login or "").lower()
    found = login_problems(login)
    if found:
        return found
    repo_owner = repo.split("/", 1)[0].lower() if repo.count("/") == 1 else None
    if repo_owner != login:
        return ["repo %r: not one of %s's (publish only to %s/<repo>)" % (repo, login, login)]
    found = layout().problems(path, login, app_name(root))
    with zipfile.ZipFile(path) as z:
        for n in [n for n in z.namelist() if n.endswith(".wuhb")]:
            found += wuhb_owner_problems(z.read(n), login, n)
    return found


def main(argv):
    if len(argv) == 5 and argv[1] == "--check-publish":
        found = publish_problems(argv[2], argv[3], argv[4])
        for p in found:
            print("%s: %s" % (os.path.basename(argv[2]), p))
        if not found:
            print("%s: %s may publish it to %s" % (os.path.basename(argv[2]), argv[3].lower(), argv[4]))
        return 1 if found else 0
    args, diag, draft, out_dir, owner = [], False, False, ".", None
    it = iter(argv[1:])
    for a in it:
        if a == "--draft":
            draft = True
        elif a == "--diag":
            diag = True
        elif a == "--owner":
            owner = next(it, None)
        elif a == "-o":
            out_dir = next(it, ".")
        else:
            args.append(a)
    if len(args) != 2 or owner is None:
        print("\n".join(__doc__.strip().splitlines()[3:7]))
        return 2
    path = make(args[0], args[1], owner, diag, out_dir, draft=draft)
    print("%s  %s (layout ok, owner %s)" % (hashlib.sha256(open(path, "rb").read()).hexdigest(), path, owner.lower()))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
