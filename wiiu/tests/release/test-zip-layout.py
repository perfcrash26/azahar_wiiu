#!/usr/bin/env python3
"""Unit test of the release zip tools: wiiu/tools/zip-layout.py (the layout check) and wiiu/tools/release-zip.py.

    python3 wiiu/tests/release/test-zip-layout.py      (any host with Python 3; on a Mac host in Docker)

zip-layout: a good zip passes; each rule is caught alone (a second top folder, a top folder not named like the zip,
a file outside the two folders, the Exp6-and-older folders, no .wuhb, a big top-level file, SHA256SUMS missing /
short / wrong / naming a file that is not there).
release-zip: a release and a diag zip from a stand-in wuhb pass the check and hold exactly the expected files; the
same input gives the same bytes; a wuhb with the wrong tile, a README for another level or with TODO lines (unless
--draft) and a bad level are refused. The owner is the publishing login: missing, "githubdev", a bad name and a wuhb
built for another owner (or recording none) are refused; a fork's login names its folders. --check-publish (the
publish step's checks, with fake logins; nothing talks to GitHub): the login's own zip to the login's repo passes; no
login, "githubdev", another account's zip or wuhb, and another owner's repo fail.
"""
import hashlib
import importlib.util
import os
import shutil
import subprocess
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
    # release-zip.py on a stand-in source tree (home.h, the texts) and stand-in wuhbs that record their owner as the
    # Wii U build does (gh-owner.txt in the content); logins are fake, nothing talks to GitHub
    root = os.path.join(d, "repo")
    real = os.path.join(HERE, "..", "..", "..")
    os.makedirs(os.path.join(root, "src", "common", "wiiu"))
    os.makedirs(os.path.join(root, "wiiu"))
    shutil.copy(os.path.join(real, "src", "common", "wiiu", "home.h"), os.path.join(root, "src", "common", "wiiu"))
    open(os.path.join(root, "license.txt"), "w").write("GPL\n")
    open(os.path.join(root, "wiiu", "THIRD-PARTY-NOTICES-WiiU.md"), "w").write("notices\n")
    readme = os.path.join(root, "wiiu", "RELEASE-README-WiiU.txt")
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp9 (2027-01)\nbody\n")

    def wuhb(name, tile, owner):
        path = os.path.join(d, name)
        marker = b"AZAHAR_GH_OWNER=%s\n" % owner.encode() if owner is not None else b""
        open(path, "wb").write(b"WUHB\0name=" + tile.encode() + b"\0rpx\0" + marker)
        return path

    rel, dg = wuhb("rel.wuhb", "Azahar Exp9", "perfcrash26"), wuhb("diag.wuhb", "Azahar Exp9 diag", "perfcrash26")
    out = os.path.join(d, "out")
    os.makedirs(out)
    mk = lambda w, level="Exp9", owner="perfcrash26", diag=False, draft=False: \
        rz.make(w, level, owner, diag, out, root, draft)
    z = mk(rel)
    names = sorted(zipfile.ZipFile(z).namelist())
    want = sorted(TOP + "/" + n for n in ("wiiu/apps/perfcrash26_azahar/azahar.wuhb", "README.txt", "LICENSE.TXT",
                                          "THIRD-PARTY-NOTICES.txt", "SHA256SUMS"))
    check("release zip: name, files, layout", [] if (os.path.basename(z), names, p(z)) ==
          (TOP + ".zip", want, []) else ["%s %s %s" % (z, names, p(z))], None)
    first = open(z, "rb").read()
    check("release zip: same input, same bytes", [] if open(mk(rel), "rb").read() == first else ["bytes differ"], None)
    check("release zip: --owner is lower-cased", [] if open(mk(rel, owner="PerfCrash26"), "rb").read() == first
          else ["bytes differ"], None)
    zd = mk(dg, diag=True)
    check("diag zip: azdiag.wuhb in Azahar-WiiU-Exp9-diag", [] if os.path.basename(zd) == TOP + "-diag.zip" and
          TOP + "-diag/wiiu/apps/perfcrash26_azahar/azdiag.wuhb" in zipfile.ZipFile(zd).namelist() and
          not p(zd) else [zd], None)
    refused("diag wuhb as the release", lambda: mk(dg), "want 'Azahar Exp9'")
    refused("release wuhb as the diag", lambda: mk(rel, diag=True), "want 'Azahar Exp9 diag'")
    refused("wuhb of another level", lambda: mk(rel, level="Exp10"), "tile")
    refused("bad level", lambda: mk(rel, level="7"), "want Exp<N>")
    # the owner: the publishing login, never "githubdev", and the one the wuhb was built for
    refused("no owner", lambda: mk(rel, owner=""), "no login")
    refused("owner githubdev", lambda: mk(wuhb("dev.wuhb", "Azahar Exp9", "githubdev"), owner="githubdev"), "default")
    refused("owner with a dot", lambda: mk(rel, owner="some.one"), "lower-case letters")
    refused("wuhb built for another owner", lambda: mk(rel, owner="someone"), "built for ['perfcrash26'], not for someone")
    refused("wuhb with no recorded owner", lambda: mk(wuhb("none.wuhb", "Azahar Exp9", None)), "no recorded owner")
    fork = wuhb("fork.wuhb", "Azahar Exp9", "fork-user_2")
    zf = os.path.join(d, "fork")
    os.makedirs(zf)
    zf = rz.make(fork, "Exp9", "fork-user_2", False, zf, root)
    check("a fork's zip: wiiu/apps/fork-user_2_azahar/", [] if TOP + "/wiiu/apps/fork-user_2_azahar/azahar.wuhb" in
          zipfile.ZipFile(zf).namelist() and not zl.problems(zf, "fork-user_2", "azahar") else [zf], None)
    # --check-publish (the publish step's checks, offline; fake logins)
    pp = lambda path, login, repo: rz.publish_problems(path, login, repo, root)
    check("publish: perfcrash26 to perfcrash26/azahar_wiiu", pp(z, "perfcrash26", "perfcrash26/azahar_wiiu"), None)
    check("publish: login case is ignored", pp(z, "PerfCrash26", "PerfCrash26/azahar_wiiu"), None)
    check("publish: no login", pp(z, "", "perfcrash26/azahar_wiiu"), "no login")
    check("publish: login githubdev", pp(z, "githubdev", "githubdev/azahar_wiiu"), "default")
    check("publish: another account's zip", pp(z, "someone", "someone/azahar_wiiu"), "outside")
    check("publish: another account's zip (wuhb)", pp(z, "someone", "someone/azahar_wiiu"), "not for someone")
    check("publish: to another owner's repo", pp(z, "perfcrash26", "azahar-emu/azahar"), "not one of perfcrash26's")
    check("publish: repo without owner", pp(z, "perfcrash26", "azahar_wiiu"), "not one of")
    check("publish: the fork's zip by the fork", pp(zf, "fork-user_2", "fork-user_2/azahar_wiiu"), None)
    # a zip whose folders say perfcrash26 but whose wuhb was built for someone else (made by hand)
    with zipfile.ZipFile(z) as src:
        files = {n[len(TOP) + 1:]: src.read(n) for n in src.namelist()}
    files["wiiu/apps/perfcrash26_azahar/azahar.wuhb"] = open(fork, "rb").read()
    files.pop("SHA256SUMS")
    bad = os.path.join(d, "bad")
    os.makedirs(bad)
    check("publish: wuhb built for another owner", pp(make(bad, files), "perfcrash26", "perfcrash26/azahar_wiiu"),
          "built for ['fork-user_2']")
    # release-publish.sh stops before any network call without a token
    env = {k: v for k, v in os.environ.items() if k not in ("GITHUB_TOKEN", "GH_TOKEN")}
    run = subprocess.run(["bash", os.path.join(TOOLS, "release-publish.sh"), z, "perfcrash26/azahar_wiiu", "t"],
                         env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    check("publish script: no token, stops", [] if run.returncode == 1 and "no GITHUB_TOKEN" in run.stdout
          else [run.stdout], None)
    # the README checks
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp9 (2027-01)\nSPEED\n  TODO Exp9\n")
    refused("README with TODO lines", lambda: mk(rel), "TODO")
    check("README with TODO lines, --draft", p(mk(rel, draft=True)), None)
    open(readme, "w").write("Azahar (Citra) for Wii U - Exp8 (2026-12)\n")
    refused("README of another level", lambda: mk(rel), "does not name Exp9")

print("test-zip-layout: %s (%d failures)" % ("PASS" if not fails else "FAIL", fails))
sys.exit(1 if fails else 0)
