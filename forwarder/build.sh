#!/usr/bin/env bash
# Builds build_results/nxshelf-forwarder.nsp: a title for the HOME Menu that starts NX Shelf
# from the SD card, with poster.png as its icon.
#
#   ./forwarder/build.sh [path to prod.keys]
#
# The keys file is the one dumped from your own console (default:
# ~/.switch/prod.keys, or $KEYS). The NSP is encrypted with keys from it, so
# it is for your own use: build it yourself, do not pass it on. The file is
# only read, inside a container that has no network.
#
# Settings, all optional:
#   TITLE_ID  the title's ID, 16 hex digits (default 014e5853484c0000)
#   VERSION   the version shown on the console (default 1.0.0)
set -euo pipefail
cd "$(dirname "$0")/.."

TITLE_ID="${TITLE_ID:-014e5853484c0000}"
VERSION="${VERSION:-1.0.0}"
OUT=build_results/nxshelf-forwarder.nsp

if [ -z "${IN_CONTAINER:-}" ]; then
    KEYS="${1:-${KEYS:-$HOME/.switch/prod.keys}}"
    if [ ! -r "$KEYS" ]; then
        echo "No keys file at $KEYS. Give the path to your console's prod.keys:" >&2
        echo "  ./forwarder/build.sh /path/to/prod.keys" >&2
        exit 1
    fi
    docker build -q -t nxshelf-forwarder -f docker/forwarder.Dockerfile docker >/dev/null
    exec docker run --rm --network none -u "$(id -u):$(id -g)" \
        -e IN_CONTAINER=1 -e TITLE_ID="$TITLE_ID" -e VERSION="$VERSION" -e HOME=/tmp \
        -v "$PWD":/src -v "$(realpath "$KEYS")":/keys/prod.keys:ro -w /src \
        nxshelf-forwarder ./forwarder/build.sh
fi

TITLE_ID="${TITLE_ID,,}"
# An application's ID is 16 hex digits in the range hacBrewPack accepts, and
# ends in 000 with an even digit before it (the IDs after it belong to its
# updates and add-on content).
if [[ ! "$TITLE_ID" =~ ^0[1-9a-f][0-9a-f]{10}[02468ace]000$ ]]; then
    echo "TITLE_ID '$TITLE_ID' is not an application ID: 16 hex digits," \
         "0100000000000000 to 0fffffffffffe000, ending in 000" >&2
    exit 1
fi

work=build/forwarder
rm -rf "$work"
mkdir -p "$work/exefs" "$work/control"

# The loader: nx-hbloader, patched to start NX Shelf and to leave to the HOME
# Menu when it ends, built under the forwarder's own title ID.
cp -R /opt/nx-hbloader "$work/loader"
patch -s -d "$work/loader" -p1 < forwarder/nx-hbloader.patch
# Its permissions file is written for the loader as the Homebrew Menu runs
# it, in place of the Album. Here it is a title of its own, started from the
# HOME Menu as an application, and has to say so: declared as an applet, the
# program it loads asks the system for the wrong kind of session and is
# closed with an error. The debug permissions go too. Nothing here uses
# them, and consoles before and after system version 19 disagree about which
# bit means what, so leaving them out is what works on both.
python3 - "$work/loader/hbl.json" "$TITLE_ID" <<'PY'
import json
import sys

path, title_id = sys.argv[1], sys.argv[2]
meta = json.load(open(path))
meta["name"] = "nxshelf"
for field in ("title_id", "title_id_range_min", "title_id_range_max"):
    if field not in meta:
        sys.exit("hbl.json has no " + field)
    meta[field] = "0x" + title_id
done = set()
for cap in meta["kernel_capabilities"]:
    if cap["type"] == "application_type":
        cap["value"] = 1               # 1 application, 2 applet
        done.add("application_type")
    elif cap["type"] == "debug_flags":
        cap["value"] = {name: False for name in cap["value"]}
        done.add("debug_flags")
if done != {"application_type", "debug_flags"}:
    sys.exit("hbl.json is not laid out as expected")
json.dump(meta, open(path, "w"), indent=4)
PY
make -s -C "$work/loader" RELEASE=1 > "$work/loader.log" 2>&1 || { cat "$work/loader.log" >&2; exit 1; }
cp "$work/loader/hbl.nso" "$work/exefs/main"
cp "$work/loader/hbl.npdm" "$work/exefs/main.npdm"

# The icon: 256x256 baseline JPEG with nothing but the picture in it (the
# HOME Menu shows a placeholder for anything else).
python3 - poster.png "$work/control/icon_AmericanEnglish.dat" <<'PY'
import os
import sys
from PIL import Image

src, dst = sys.argv[1], sys.argv[2]
im = Image.open(src).convert("RGB")
if im.size != (256, 256):
    side = min(im.size)
    left, top = (im.width - side) // 2, (im.height - side) // 2
    im = im.crop((left, top, left + side, top + side)).resize((256, 256), Image.LANCZOS)
for quality in (95, 90, 85, 80, 70):
    im.save(dst, "JPEG", quality=quality, progressive=False, optimize=False)
    if os.path.getsize(dst) <= 0x20000:
        break
else:
    sys.exit("the icon does not fit in 128 KiB as a JPEG")
PY

# The title record. nacptool fills it in the way the Homebrew Menu wants it,
# which would make the console ask who is playing and set aside 62 MB of save
# data for that user. A forwarder needs neither.
nacptool --create "NX Shelf" "nxshelf" "$VERSION" "$work/control/control.nacp" --titleid="$TITLE_ID"
python3 - "$work/control/control.nacp" <<'PY'
import sys

path = sys.argv[1]
nacp = bytearray(open(path, "rb").read())
if len(nacp) != 0x4000:
    sys.exit("control.nacp is not 0x4000 bytes long")
nacp[0x3025] = 0                       # StartupUserAccount: none
nacp[0x3036] = 0                       # DataLossConfirmation: none
nacp[0x3080:0x3090] = bytes(16)        # user account save data: size, journal
open(path, "wb").write(nacp)
PY

hacbrewpack -k /keys/prod.keys --titleid "$TITLE_ID" \
    --exefsdir "$work/exefs" --controldir "$work/control" --noromfs --nologo \
    --nspdir "$work/nsp" --ncadir "$work/nca" --tempdir "$work/temp" --backupdir "$work/backup" \
    > "$work/hacbrewpack.log" 2>&1 || { cat "$work/hacbrewpack.log" >&2; exit 1; }

mkdir -p "$(dirname "$OUT")"
mv "$work/nsp/$TITLE_ID.nsp" "$OUT"
# Only the NSP is kept; the rest was scaffolding.
rm -rf "$work"
echo "$OUT: title $TITLE_ID, version $VERSION, $(stat -c %s "$OUT") bytes"
