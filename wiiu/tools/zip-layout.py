#!/usr/bin/env python3
"""Check a release zip against the owner's release layout (what the Wii U GitHub client installs).

    zip-layout.py <zip> <owner> <app>

The layout: exactly one top folder, named like the zip without .zip; in it only
  wiiu/apps/<owner>_<app>/...   the tile (at least one .wuhb), installed to sd:/wiiu/apps/<owner>_<app>/
  wiiu/<owner>/<app>/...        data, installed to sd:/wiiu/<owner>/<app>/
  plain files                   small text files (at most 1 MB each), one of them SHA256SUMS
SHA256SUMS lists every other file of the zip, by its path under the top folder, with its right sha256.
Prints each problem; "<zip>: layout ok" and exit 0 when there are none.
"""
import hashlib
import os
import sys
import zipfile

TEXT_MAX = 1 << 20


def problems(path, owner, app):
    top = os.path.basename(path)[:-len(".zip")] if path.endswith(".zip") else None
    if top is None:
        return ["the name does not end in .zip"]
    out, files = [], {}
    app_dir, data_dir = "wiiu/apps/%s_%s/" % (owner, app), "wiiu/%s/%s/" % (owner, app)
    with zipfile.ZipFile(path) as z:
        for info in z.infolist():
            name = info.filename
            if not name.startswith(top + "/"):
                out.append("%s: not in the top folder %s/" % (name, top))
                continue
            rel = name[len(top) + 1:]
            if not rel or rel.endswith("/"):
                continue                                    # folder entries
            if "/" not in rel:
                if info.file_size > TEXT_MAX:
                    out.append("%s: a top-level file over 1 MB" % rel)
            elif not (rel.startswith(app_dir) or rel.startswith(data_dir)):
                out.append("%s: outside %s and %s" % (rel, app_dir, data_dir))
            files[rel] = z.read(info)
    if not any(r.startswith(app_dir) and r.endswith(".wuhb") for r in files):
        out.append("no .wuhb in %s" % app_dir)
    out += sums_problems(files)
    return out


def sums_problems(files):
    if "SHA256SUMS" not in files:
        return ["no SHA256SUMS"]
    out, listed = [], {}
    for line in files["SHA256SUMS"].decode("utf-8", "replace").splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2:
            listed[parts[1].lstrip("*")] = parts[0]
    for rel, data in sorted(files.items()):
        if rel == "SHA256SUMS":
            continue
        if rel not in listed:
            out.append("%s: not in SHA256SUMS" % rel)
        elif listed[rel] != hashlib.sha256(data).hexdigest():
            out.append("%s: wrong sha256 in SHA256SUMS" % rel)
    out += ["%s: in SHA256SUMS, not in the zip" % r for r in sorted(set(listed) - set(files))]
    return out


def main(argv):
    if len(argv) != 4:
        print(__doc__.strip().splitlines()[2])
        return 2
    found = problems(argv[1], argv[2], argv[3])
    for p in found:
        print("%s: %s" % (os.path.basename(argv[1]), p))
    if not found:
        print("%s: layout ok" % os.path.basename(argv[1]))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
