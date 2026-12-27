#!/usr/bin/env python3
"""The release zip of a built Azahar Wii U app (the owner's release layout). Packs only: it publishes nothing.

    release-zip.py <app.wuhb> <level> [--diag] [--draft] [-o <out dir>]   e.g. build-wiiu/azahar_wiiu.wuhb Exp7

Writes <out dir>/Azahar-WiiU-<level>.zip (default out dir: the current one) holding one top folder of the same name:
  wiiu/apps/<owner>_azahar/azahar.wuhb   the app (tile "Azahar <level>"); --diag: Azahar-WiiU-<level>-diag.zip with
                                         azdiag.wuhb (tile "Azahar <level> diag")
  README.txt                             wiiu/RELEASE-README-WiiU.txt (its first line must name the level; no "TODO"
                                         in it unless --draft, for test zips)
  LICENSE.TXT                            license.txt
  THIRD-PARTY-NOTICES.txt                wiiu/THIRD-PARTY-NOTICES-WiiU.md
  SHA256SUMS                             every other file, by its path under the top folder
No data folder (wiiu/<owner>/azahar/): games and system files come from the user. The owner and app names come from
src/common/wiiu/home.h. Same files = same zip bytes (sorted, one fixed date). The zip is checked with zip-layout.py.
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


def home_names(root=ROOT):
    text = open(os.path.join(root, "src", "common", "wiiu", "home.h")).read()
    names = {k: re.search(r'^#define AZAHAR_WIIU_%s "([^"]+)"$' % k, text, re.M) for k in ("OWNER", "APP")}
    if not all(names.values()):
        raise SystemExit("no AZAHAR_WIIU_OWNER / AZAHAR_WIIU_APP in src/common/wiiu/home.h")
    return names["OWNER"].group(1), names["APP"].group(1)


def layout():
    spec = importlib.util.spec_from_file_location("zip_layout", os.path.join(HERE, "zip-layout.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def files_for(wuhb, level, diag, root=ROOT, draft=False):
    """{path under the top folder: bytes}, SHA256SUMS included; raises SystemExit on a wrong input"""
    owner, app = home_names(root)
    tile = "Azahar %s%s" % (level, " diag" if diag else "")
    data = open(wuhb, "rb").read()
    tiles = set(re.findall(rb"Azahar Exp[0-9.]+(?: diag)?", data))
    if tiles != {tile.encode()}:
        raise SystemExit("%s: tile %s, want %r" % (wuhb, sorted(t.decode() for t in tiles) or "none", tile))
    readme = open(os.path.join(root, "wiiu", "RELEASE-README-WiiU.txt"), "rb").read()
    if not re.search(rb"\b%s\b" % re.escape(level.encode()), readme.split(b"\n", 1)[0]):
        raise SystemExit("wiiu/RELEASE-README-WiiU.txt: the first line does not name %s" % level)
    if b"TODO" in readme and not draft:
        raise SystemExit("wiiu/RELEASE-README-WiiU.txt: still has TODO lines (--draft packs it anyway, for test zips)")
    files = {
        "wiiu/apps/%s_%s/%s" % (owner, app, WUHB[diag]): data,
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


def make(wuhb, level, diag=False, out_dir=".", root=ROOT, draft=False):
    if not re.fullmatch(r"Exp[0-9]+(\.[0-9]+)?", level):
        raise SystemExit("level %r: want Exp<N>, e.g. Exp7" % level)
    top = "Azahar-WiiU-%s%s" % (level, "-diag" if diag else "")
    path = os.path.join(out_dir, top + ".zip")
    with open(path + ".tmp", "wb") as f:
        f.write(zip_bytes(top, files_for(wuhb, level, diag, root, draft)))
    os.replace(path + ".tmp", path)
    owner, app = home_names(root)
    problems = layout().problems(path, owner, app)
    if problems:
        raise SystemExit("\n".join("%s: %s" % (os.path.basename(path), p) for p in problems))
    return path


def main(argv):
    args, diag, draft, out_dir = [], False, False, "."
    it = iter(argv[1:])
    for a in it:
        if a == "--draft":
            draft = True
        elif a == "--diag":
            diag = True
        elif a == "-o":
            out_dir = next(it, ".")
        else:
            args.append(a)
    if len(args) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    path = make(args[0], args[1], diag, out_dir, draft=draft)
    print("%s  %s (layout ok)" % (hashlib.sha256(open(path, "rb").read()).hexdigest(), path))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
