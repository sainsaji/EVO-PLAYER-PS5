#!/usr/bin/env python3
"""Fetch BrowserPS5 RN's engine into projects/evoplayer/assets/bps5.

EVO's Web section runs BrowserPS5 RN (github.com/ramalhoboss/BrowserPS5,
GPL-3.0-or-later) with EVO in the place of BrowserPS5's own title
(src/evo_browser_bps5.c). This takes a release's one-file installer apart and
keeps what the payload side needs:

  assets/bps5/browser.elf     the UIProcess, sent to elfldr by EVO
  assets/bps5/root/...        files EVO copies to their fixed paths on the
                              console the first time the browser opens
  assets/bps5/manifest.txt    "<o|s> <bytes> <path>" per file (o: BrowserPS5's
                              own, s: shared with other homebrew, kept if there)
  assets/bps5/LICENSE, THIRD-PARTY-NOTICES.md, SOURCE.txt

BrowserPS5's title (eboot.bin, sce_sys) is left out: EVO is the title.
package-app.sh copies assets/ into the image as it is.

  python3 tools/fetch_browserps5.py [--tag v1.0.0-rc17]
"""
import argparse
import hashlib
import io
import lzma
import os
import shutil
import sys
import tarfile
import urllib.request
import zipfile

REPO = "ramalhoboss/BrowserPS5"
DEFAULT_TAG = "v1.0.0-rc17"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "projects", "evoplayer", "assets", "bps5")
CACHE = os.path.join(ROOT, "output", "bps5")

TITLE = "data/homebrew/PPSA97024/"


def keep(name):
    """'o', 's' or None for a path in the pack (no leading slash)."""
    if name.startswith("user/homebrew/browserps5-rn/"):
        return "o"
    if name == "user/homebrew/lib/libWebKitFull.so.SOVERSION":
        return "o"
    if name.startswith(("user/homebrew/lib/", "user/homebrew/etc/", "user/homebrew/share/")):
        return "s"
    if name.startswith(TITLE + "fonts/"):  # the ask box's fonts (main.cpp ask_box_draw)
        return "s"
    return None


def download(url, path):
    if os.path.exists(path):
        return
    os.makedirs(os.path.dirname(path), exist_ok=True)
    print("downloading", url)
    req = urllib.request.Request(url, headers={"User-Agent": "fetch-browserps5"})
    with urllib.request.urlopen(req, timeout=120) as r, open(path + ".part", "wb") as f:
        shutil.copyfileobj(r, f, 1 << 20)
    os.replace(path + ".part", path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default=DEFAULT_TAG)
    args = ap.parse_args()
    version = args.tag.lstrip("v")
    zname = "BrowserPS5-%s.zip" % version
    zpath = os.path.join(CACHE, zname)
    download("https://github.com/%s/releases/download/%s/%s" % (REPO, args.tag, zname), zpath)

    with zipfile.ZipFile(zpath) as z:
        names = z.namelist()

        def member(base):
            for n in names:
                if n.rsplit("/", 1)[-1] == base:
                    return z.read(n)
            return None

        elf = member("BrowserPS5.elf")
        sums = member("SHA256SUMS.txt")
        lic = member("LICENSE")
        notices = member("THIRD-PARTY-NOTICES.md")
    if elf is None or sums is None:
        sys.exit("the release zip has no BrowserPS5.elf or SHA256SUMS.txt")
    want = None
    for line in sums.decode("utf-8", "replace").splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[-1].lstrip("*") == "BrowserPS5.elf":
            want = parts[0].lower()
    got = hashlib.sha256(elf).hexdigest()
    if want != got:
        sys.exit("BrowserPS5.elf sha256 %s does not match SHA256SUMS.txt (%s)" % (got, want))
    print("BrowserPS5.elf sha256 ok", got)

    at = elf.find(b"\xfd7zXZ\x00")
    if at < 0:
        sys.exit("no xz pack inside BrowserPS5.elf")
    raw = lzma.LZMADecompressor(format=lzma.FORMAT_XZ).decompress(elf[at:])
    tf = tarfile.open(fileobj=io.BytesIO(raw), mode="r:")

    if os.path.isdir(OUT):
        shutil.rmtree(OUT)
    os.makedirs(os.path.join(OUT, "root"))
    manifest = []
    total = 0
    for m in tf.getmembers():
        name = m.name.lstrip("./")
        if not m.isfile():
            continue
        if name == TITLE + "browser.elf":
            data = tf.extractfile(m).read()
            with open(os.path.join(OUT, "browser.elf"), "wb") as f:
                f.write(data)
            continue
        mode = keep(name)
        if not mode:
            continue
        dest = os.path.join(OUT, "root", *name.split("/"))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with tf.extractfile(m) as src, open(dest, "wb") as f:
            shutil.copyfileobj(src, f, 1 << 20)
        manifest.append("%s %d /%s" % (mode, m.size, name))
        total += m.size
    if not os.path.exists(os.path.join(OUT, "browser.elf")):
        sys.exit("no browser.elf in the pack")
    # The engine first: a failed copy then fails early.
    manifest.sort(key=lambda l: (0 if "libWebKitFull" in l else 1, l))
    with open(os.path.join(OUT, "manifest.txt"), "w", newline="\n") as f:
        f.write("\n".join(manifest) + "\n")
    if lic:
        open(os.path.join(OUT, "LICENSE"), "wb").write(lic)
    if notices:
        open(os.path.join(OUT, "THIRD-PARTY-NOTICES.md"), "wb").write(notices)
    with open(os.path.join(OUT, "SOURCE.txt"), "w", newline="\n") as f:
        f.write("BrowserPS5 RN %s, GPL-3.0-or-later\n" % args.tag)
        f.write("source: https://github.com/%s/tree/%s\n" % (REPO, args.tag))
        f.write("installer sha256: %s\n" % got)
    print("assets/bps5: browser.elf + %d files, %d MB" % (len(manifest), total >> 20))


if __name__ == "__main__":
    main()
