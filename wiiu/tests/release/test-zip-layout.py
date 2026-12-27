#!/usr/bin/env python3
"""Unit test of the release zip tools: wiiu/tools/zip-layout.py (the layout check) and wiiu/tools/release-zip.py.

    python3 wiiu/tests/release/test-zip-layout.py      (any host with Python 3; on a Mac host in Docker)

zip-layout: a good zip passes; each rule is caught alone (a second top folder, a top folder not named like the zip,
a file outside the two folders, the Exp6-and-older folders, no .wuhb, a big top-level file, SHA256SUMS missing /
short / wrong / naming a file that is not there).
release-zip: a release and a diag zip from a stand-in wuhb pass the check and hold exactly the expected files; the
same input gives the same bytes; a wuhb with the wrong tile, a README for another level or with TODO lines (unless
--draft) and a bad level are refused.
"""
import hashlib
import importlib.util
import os
import shutil
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, "..", "..", "tools")


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), os.path.join(TOOLS, name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


zl, rz = load("zip-layout"), load("release-zip")

TOP = "Azahar-WiiU-Exp9"
GOOD = {
    "wiiu/apps/perfcrash26_azahar/azahar.wuhb": b"tile",
    "wiiu/perfcrash26/azahar/games/readme.txt": b"data",
    "LICENSE.TXT": b"gpl",
}
fails = 0


def sums(files):
    return "".join("%s  %s\n" % (hashlib.sha256(d).hexdigest(), n) for n, d in sorted(files.items())).encode()


def make(d, files, top=TOP, name=None, with_sums=True, extra=None):
    files = dict(files)
    if with_sums:
        files["SHA256SUMS"] = sums(files)
    path = os.path.join(d, (name or top) + ".zip")
    with zipfile.ZipFile(path, "w") as z:
        for n, data in files.items():
            z.writestr(top + "/" + n, data)
        for n, data in (extra or {}).items():
            z.writestr(n, data)
    return path


def check(what, got, want_substr):
    global fails
    ok = (not got) if want_substr is None else any(want_substr in p for p in got)
    if not ok:
        fails += 1
    print("%s %s%s" % ("ok  " if ok else "FAIL", what, "" if ok else ": %r" % got))


def refused(what, fn, want_substr):
    try:
        fn()
        got = ["not refused"]
    except SystemExit as e:
        got = [str(e)]
    check(what, got, want_substr)


with tempfile.TemporaryDirectory() as d:
    p = lambda path: zl.problems(path, "perfcrash26", "azahar")
    check("good zip passes", p(make(d, GOOD)), None)
    check("second top folder", p(make(d, GOOD, extra={"other/x.txt": b"x"})), "not in the top folder")
    check("top not named like the zip", p(make(d, GOOD, name="Azahar-WiiU-Exp8")), "not in the top folder")
    check("file outside the folders", p(make(d, dict(GOOD, **{"wiiu/apps/azahar/x.wuhb": b"x"}))), "outside")
    check("old data folder", p(make(d, dict(GOOD, **{"wiiu/azahar/games/x.cci": b"x"}))), "outside")
    nowuhb = {k: v for k, v in GOOD.items() if not k.endswith(".wuhb")}
    check("no .wuhb", p(make(d, nowuhb)), "no .wuhb")
    check("big top-level file", p(make(d, dict(GOOD, **{"BIG.txt": b"x" * ((1 << 20) + 1)}))), "over 1 MB")
    check("no SHA256SUMS", p(make(d, GOOD, with_sums=False)), "no SHA256SUMS")
    short = dict(GOOD, SHA256SUMS=sums({k: v for k, v in GOOD.items() if k != "LICENSE.TXT"}))
    check("file not in SHA256SUMS", p(make(d, short, with_sums=False)), "not in SHA256SUMS")
    wrong = dict(GOOD, SHA256SUMS=sums(dict(GOOD, **{"LICENSE.TXT": b"other"})))
    check("wrong sha256", p(make(d, wrong, with_sums=False)), "wrong sha256")
    ghost = dict(GOOD, SHA256SUMS=sums(dict(GOOD, **{"gone.txt": b"g"})))
    check("listed file missing", p(make(d, ghost, with_sums=False)), "not in the zip")

    # release-zip.py on a stand-in source tree (home.h, the texts) and stand-in wuhbs
    root = os.path.join(d, "repo")
    os.makedirs(os.path.join(root, "src", "common", "wiiu"))
    os.makedirs(os.path.join(root, "wiiu"))
    real = os.path.join(HERE, "..", "..", "..", "src", "common", "wiiu", "home.h")
    shutil.copy(real, os.path.join(root, "src", "common", "wiiu", "home.h"))
    open(os.path.join(root, "license.txt"), "w").write("GPL\n")
    open(os.path.join(root, "wiiu", "THIRD-PARTY-NOTICES-WiiU.md"), "w").write("notices\n")
    readme = os.path.join(root, "wiiu", "RELEASE-README-WiiU.txt")
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp9 (2027-01)\nbody\n")
    rel, dg = os.path.join(d, "rel.wuhb"), os.path.join(d, "diag.wuhb")
    open(rel, "wb").write(b"WUHB\0name=Azahar Exp9\0rpx")
    open(dg, "wb").write(b"WUHB\0name=Azahar Exp9 diag\0rpx")
    out = os.path.join(d, "out")
    os.makedirs(out)
    z = rz.make(rel, "Exp9", False, out, root)
    names = sorted(zipfile.ZipFile(z).namelist())
    want = sorted(TOP + "/" + n for n in ("wiiu/apps/perfcrash26_azahar/azahar.wuhb", "README.txt", "LICENSE.TXT",
                                          "THIRD-PARTY-NOTICES.txt", "SHA256SUMS"))
    check("release zip: name, files, layout", [] if (os.path.basename(z), names, p(z)) ==
          (TOP + ".zip", want, []) else ["%s %s %s" % (z, names, p(z))], None)
    first = open(z, "rb").read()
    check("release zip: same input, same bytes", [] if open(rz.make(rel, "Exp9", False, out, root), "rb").read()
          == first else ["bytes differ"], None)
    zd = rz.make(dg, "Exp9", True, out, root)
    check("diag zip: azdiag.wuhb in Azahar-WiiU-Exp9-diag", [] if os.path.basename(zd) == TOP + "-diag.zip" and
          TOP + "-diag/wiiu/apps/perfcrash26_azahar/azdiag.wuhb" in zipfile.ZipFile(zd).namelist() and
          not p(zd) else [zd], None)
    refused("diag wuhb as the release", lambda: rz.make(dg, "Exp9", False, out, root), "want 'Azahar Exp9'")
    refused("release wuhb as the diag", lambda: rz.make(rel, "Exp9", True, out, root), "want 'Azahar Exp9 diag'")
    refused("wuhb of another level", lambda: rz.make(rel, "Exp10", False, out, root), "tile")
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp9 (2027-01)\nSPEED\n  TODO Exp9\n")
    refused("README with TODO lines", lambda: rz.make(rel, "Exp9", False, out, root), "TODO")
    check("README with TODO lines, --draft", p(rz.make(rel, "Exp9", False, out, root, draft=True)), None)
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp8 (2026-12)\n")
    refused("README of another level", lambda: rz.make(rel, "Exp9", False, out, root), "does not name Exp9")
    refused("bad level", lambda: rz.make(rel, "7", False, out, root), "want Exp<N>")

print("test-zip-layout: %s (%d failures)" % ("PASS" if not fails else "FAIL", fails))
sys.exit(1 if fails else 0)
