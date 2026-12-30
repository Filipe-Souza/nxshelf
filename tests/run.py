#!/usr/bin/env python3
"""End-to-end tests for the installer core and the UI, run against the host builds.

Builds synthetic packages, serves them over HTTP (with Range support and a
few deliberately misbehaving routes), runs ./nxshelf-host against them and
compares what it "installed" with what the generator says should come out.

Then drives the real UI (./nxshelf-ui) through scripted button presses
against a stand-in for NSP Indexer, checks what it drew and installed, and
leaves the rendered screens in tests/work/shots as PNG files.
"""
import io
import hashlib
import http.server
import json
import os
import shutil
import socketserver
import struct
import subprocess
import sys
import threading
import time
import urllib.parse

import zstandard
from PIL import Image, ImageDraw
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.join(HERE, "work")
WWW = os.path.join(WORK, "www")
BIN = os.path.join(HERE, "nxshelf-host")
UI_BIN = os.path.join(HERE, "nxshelf-ui")
SHOTS = os.path.join(WORK, "shots")
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
HEADER_KEY = bytes(range(0x40, 0x60))  # test key, 32 bytes
WRONG_KEY = bytes(range(0x10, 0x30))
rng_state = [0x1234567]


def rnd(n):
    """Deterministic pseudo-random bytes (fixtures must not change between runs)."""
    out = bytearray()
    while len(out) < n:
        rng_state[0] = (rng_state[0] * 6364136223846793005 + 1442695040888963407) & (2**64 - 1)
        out += hashlib.sha256(struct.pack("<Q", rng_state[0])).digest()
    return bytes(out[:n])


def ecb(key, data, encrypt=True):
    c = Cipher(algorithms.AES(key), modes.ECB())
    op = c.encryptor() if encrypt else c.decryptor()
    return op.update(data) + op.finalize()


def xts_sector(key, sector, data, encrypt=True):
    """AES-128-XTS with the sector number stored big-endian in the tweak."""
    tweak = ecb(key[16:], sector.to_bytes(16, "big"))
    out = bytearray()
    for i in range(0, len(data), 16):
        block = bytes(a ^ b for a, b in zip(data[i:i + 16], tweak))
        block = ecb(key[:16], block, encrypt)
        out += bytes(a ^ b for a, b in zip(block, tweak))
        t = int.from_bytes(tweak, "little") << 1
        if t >> 128:
            t = (t & (2**128 - 1)) ^ 0x87
        tweak = t.to_bytes(16, "little")
    return bytes(out)


def ctr(key, nonce8, offset, data):
    """AES-CTR as used for content sections; offset must be 16-aligned."""
    assert offset % 16 == 0
    iv = nonce8 + (offset >> 4).to_bytes(8, "big")
    c = Cipher(algorithms.AES(key), modes.CTR(iv)).encryptor()
    return c.update(data) + c.finalize()


class Content:
    """One content file ("NCA") plus what is needed to compress it."""

    def __init__(self, size, ctype, distribution=0, sections=True):
        self.type = ctype
        body = bytearray(rnd(size))
        # Sector 1 of the header: magic, distribution type, ...
        plain = bytearray(rnd(0x200))
        plain[0:4] = b"NCA3"
        plain[4] = distribution
        body[0x200:0x400] = xts_sector(HEADER_KEY, 1, bytes(plain))
        self.sections = []
        self.plain_tail = None
        if sections and size > 0x4000:
            # Three sections: one starting inside the uncompressed header
            # (CTR), one BKTR-style (also CTR), one unencrypted; then a gap.
            a = 0xC00
            b = 0x4000 + ((size - 0x4000) // 3 // 16) * 16
            c = b + ((size - b) // 2 // 16) * 16
            d = c + ((size - c) * 3 // 4)
            self.sections = [
                (a, b - a, 3, rnd(16), rnd(16)),
                (b, c - b, 4, rnd(16), rnd(16)),
                (c, d - c, 1, bytes(16), bytes(16)),
            ]
            # Compressible plaintext from 0x4000 on; the file holds it encrypted.
            tail = bytearray()
            while len(tail) < size - 0x4000:
                tail += rnd(64) * 12 + b"\0" * 300
            tail = bytearray(tail[:size - 0x4000])
            self.plain_tail = bytes(tail)
            enc = bytearray(tail)
            for off, length, crypto, key, counter in self.sections:
                if crypto not in (3, 4):
                    continue
                lo, hi = max(off, 0x4000), off + length
                enc[lo - 0x4000:hi - 0x4000] = ctr(key, counter[:8], lo, bytes(tail[lo - 0x4000:hi - 0x4000]))
            body[0x4000:] = enc
        self.data = bytes(body)
        self.hash = hashlib.sha256(self.data).digest()
        self.id = self.hash[:16]

    def as_download(self):
        """The same file with the distribution type switched to 'download'."""
        plain = bytearray(xts_sector(HEADER_KEY, 1, self.data[0x200:0x400], False))
        plain[4] = 0
        return self.data[:0x200] + xts_sector(HEADER_KEY, 1, bytes(plain)) + self.data[0x400:]

    def info(self, ctype=None):
        size = len(self.data)
        return self.id + struct.pack("<IBBBB", size & 0xFFFFFFFF, size >> 32, 0, self.type if ctype is None else ctype, 0)

    def _section_table(self):
        out = b"NCZSECTN" + struct.pack("<Q", len(self.sections))
        for off, length, crypto, key, counter in self.sections:
            out += struct.pack("<QQQQ", off, length, crypto, 0) + key + counter
        return out

    def ncz_stream(self, frames=1):
        tail = self.plain_tail
        step = (len(tail) + frames - 1) // frames
        z = b"".join(zstandard.ZstdCompressor(level=3).compress(tail[i:i + step]) for i in range(0, len(tail), step))
        return self.data[:0x4000] + self._section_table() + z

    def ncz_blocks(self, exponent=16):
        tail = self.plain_tail
        size = 1 << exponent
        blocks = []
        for i in range(0, len(tail), size):
            raw = tail[i:i + size]
            # Every third block is stored raw, like incompressible data would be.
            comp = zstandard.ZstdCompressor(level=3).compress(raw)
            blocks.append(raw if (i // size) % 3 == 2 or len(comp) >= len(raw) else comp)
        hdr = b"NCZBLOCK" + struct.pack("<BBBBIQ", 2, 1, 0, exponent, len(blocks), len(tail))
        hdr += b"".join(struct.pack("<I", len(b)) for b in blocks)
        return self.data[:0x4000] + self._section_table() + hdr + b"".join(blocks)


class Title:
    def __init__(self, title_id, version, mtype, app_id, contents, deltas=0):
        self.title_id, self.version, self.type, self.app_id = title_id, version, mtype, app_id
        self.contents = contents
        if mtype == 0x80:
            ext = struct.pack("<QII", title_id + 0x800, 0, 0)
            ext_data = b""
        elif mtype == 0x81:
            ext_data = rnd(0x90)
            ext = struct.pack("<QII8x", app_id, 0, len(ext_data))
        else:
            ext = struct.pack("<QIB3xQ", app_id, 0, 0, 0)
            ext_data = b""
        self.ext = ext
        self.meta_infos = struct.pack("<QIBB2x", 0x0100000000000816, 0x100, 1, 0) if mtype == 0x80 else b""
        # Delta fragments are listed in the meta but are not shipped or installed.
        self.delta_infos = [rnd(32) + rnd(16) + struct.pack("<IBBBB", 0x1000, 0, 0, 6, 0) for _ in range(deltas)]
        packaged = struct.pack("<QIBBHHHB3xI4x", title_id, version, mtype, 0, len(ext), len(contents) + deltas,
                               len(self.meta_infos) // 0x10, 0, 0)
        packaged += ext
        for c in contents:
            packaged += c.hash + c.info()
        packaged += b"".join(self.delta_infos)
        packaged += self.meta_infos + ext_data + rnd(0x20)
        distribution = 1 if any(xts_sector(HEADER_KEY, 1, c.data[0x200:0x400], False)[4] for c in contents) else 0
        self.meta = Content(0xC00, 0, distribution=distribution, sections=False)
        self.meta.data += packaged
        self.meta.hash = hashlib.sha256(self.meta.data).digest()
        self.meta.id = self.meta.hash[:16]

    def record(self):
        ext = bytearray(self.ext)
        if self.type == 0x81:
            ext[0x0C:0x10] = b"\0\0\0\0"
        out = struct.pack("<HHHBB", len(ext), len(self.contents) + 1, len(self.meta_infos) // 0x10, 0, 0) + bytes(ext)
        out += self.meta.info(0)
        for c in self.contents:
            out += c.info()
        return out + self.meta_infos

    def record_name(self):
        return "%016x_v%d.record" % (self.title_id, self.version)


def table(magic, entry_size, files):
    names = b"".join(n.encode() + b"\0" for n, _ in files)
    names += b"\0" * (-(0x10 + len(files) * entry_size + len(names)) % 0x20 or 0x20)
    out = magic + struct.pack("<III", len(files), len(names), 0)
    off = name_off = 0
    for name, data in files:
        out += struct.pack("<QQI", off, len(data), name_off)
        out += b"\0" * (entry_size - 20)
        off += len(data)
        name_off += len(name) + 1
    return out + names + b"".join(d for _, d in files)


def nsp(files):
    return table(b"PFS0", 0x18, files)


def xci(files):
    filler = [("dummy", rnd(0x200))]
    root = table(b"HFS0", 0x40, [("update", table(b"HFS0", 0x40, filler)), ("normal", table(b"HFS0", 0x40, filler)),
                                 ("secure", table(b"HFS0", 0x40, files))])
    head = bytearray(rnd(0xF000))
    head[0x100:0x104] = b"HEAD"
    head[0x130:0x138] = struct.pack("<Q", 0xF000)
    return bytes(head) + root


def package_files(titles, compress=None, ticket=True):
    """File list of a package. compress maps a content index to 'stream'/'blocks'/'frames'."""
    files, seen = [], set()
    index = 0
    for t in titles:
        for c in t.contents:
            if c.id in seen:
                continue
            seen.add(c.id)
            mode = (compress or {}).get(index)
            index += 1
            if mode == "stream":
                files.append((c.id.hex() + ".ncz", c.ncz_stream()))
            elif mode == "frames":
                files.append((c.id.hex() + ".ncz", c.ncz_stream(frames=3)))
            elif mode == "blocks":
                files.append((c.id.hex() + ".ncz", c.ncz_blocks()))
            else:
                files.append((c.id.hex() + ".nca", c.data))
    if ticket:
        rights = rnd(16).hex()
        files.append((rights + ".tik", rnd(0x2C0)))
        files.append((rights + ".cert", rnd(0x700)))
    # Meta files last, like most real packages: the installer has to seek for them.
    for t in titles:
        files.append((t.meta.id.hex() + ".cnmt.nca", t.meta.data))
    return files


# ------------------------------------------------------------------ server

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    flaky_budget = 300 * 1024
    stats = {"requests": 0, "flaky_cuts": 0, "thumbs": 0}
    titles = {}  # what the stand-in indexer answers to ?titles
    content_url = "/content"
    art = {}     # title id -> bytes served for ?thumb=<id>

    # /locked/ is the same indexer behind an access token, as NSP Indexer
    # does it: POST ?auth trades the token for a session, everything else
    # wants "Authorization: Bearer <session>".
    token = "nsp_0123456789abcdef_" + "S" * 43
    sessions = {}           # session -> requests it is still good for
    session_uses = None     # how many requests a new session is good for (None: no limit)
    locked_storage = False  # files are not sent, but pointed to on the second server (/store/)
    store_origin = ""
    links = {}              # storage link signature -> requests it is still good for
    link_uses = None
    auth_stats = {}

    @staticmethod
    def reset_auth(session_uses=None, locked_storage=False, link_uses=None):
        Handler.sessions, Handler.links = {}, {}
        Handler.session_uses, Handler.locked_storage, Handler.link_uses = session_uses, locked_storage, link_uses
        # Emptied in place: the tests keep hold of this dictionary.
        Handler.auth_stats.clear()
        Handler.auth_stats.update({"logins": 0, "refused_logins": 0, "refused": 0, "lookups": 0, "store": 0,
                                   "store_with_session": 0, "store_refused": 0, "locked": 0})

    def send_json(self, status, data):
        return self.send_body(json.dumps(data).encode(), "application/json", status=status)

    def do_POST(self):
        parsed = urllib.parse.urlsplit(self.path)
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if parsed.path != "/locked/" or parsed.query != "auth":
            return self.send_error(404)
        try:
            token = json.loads(body).get("token")
        except ValueError:
            token = None
        if token != Handler.token:
            Handler.auth_stats["refused_logins"] += 1
            return self.send_json(401, {"error": "Invalid token."})
        Handler.auth_stats["logins"] += 1
        session = os.urandom(18).hex() + "." + os.urandom(18).hex()
        Handler.sessions[session] = float("inf") if Handler.session_uses is None else Handler.session_uses
        return self.send_json(200, {"ok": True, "session": session, "expires": int(time.time()) + 43200})

    def session_ok(self):
        header = self.headers.get("Authorization", "")
        session = header[7:] if header.startswith("Bearer ") else None
        if Handler.sessions.get(session, 0) <= 0:
            Handler.auth_stats["refused"] += 1
            return False
        Handler.sessions[session] -= 1
        return True

    def log_message(self, *args):
        pass

    def do_GET(self):
        Handler.stats["requests"] += 1
        parsed = urllib.parse.urlsplit(self.path)
        path = urllib.parse.unquote(parsed.path)
        flaky = norange = slow = False
        if path.startswith("/slow/"):
            slow, path = True, path[5:]
        if path.startswith("/flaky/"):
            flaky, path = True, path[6:]
        if path.startswith("/norange/"):
            norange, path = True, path[8:]
        host = self.headers.get("Host", "localhost")
        if path.startswith("/store/"):
            # The storage behind the locked indexer. It knows nothing of
            # sessions: a link is good by its signature alone.
            Handler.auth_stats["store"] += 1
            if self.headers.get("Authorization"):
                Handler.auth_stats["store_with_session"] += 1
            sig = urllib.parse.parse_qs(parsed.query).get("sig", [""])[0]
            if Handler.links.get(sig, 0) <= 0:
                Handler.auth_stats["store_refused"] += 1
                return self.send_json(403, {"error": "link expired"})
            Handler.links[sig] -= 1
            path = path[6:]
        locked = path == "/locked/" or path.startswith("/locked/files/")
        if locked and (path != "/locked/" or parsed.query):
            Handler.auth_stats["locked"] += 1
            if not self.session_ok():
                return self.send_json(401, {"error": "An access token is required.", "auth": "token"})
        if path.startswith("/locked/files/"):
            Handler.auth_stats["lookups"] += 1
            path = path[len("/locked/files"):]
            if Handler.locked_storage:
                sig = os.urandom(8).hex()
                Handler.links[sig] = float("inf") if Handler.link_uses is None else Handler.link_uses
                self.send_response(302)
                self.send_header("Location", Handler.store_origin + "/store" + urllib.parse.quote(path) + "?sig=" + sig)
                self.send_header("Content-Length", "0")
                return self.end_headers()
        if path == "/indexer/" or locked and path == "/locked/":
            # Stand-in for NSP Indexer: same queries, files under /content.
            query = parsed.query
            if query == "config":
                content_url = "/locked/files" if locked else Handler.content_url
                return self.send_body(json.dumps({"contentUrl": content_url, "version": "test", "switchIp": ""}).encode(),
                                      "application/json")
            if query == "titles":
                body = json.dumps({"titles": Handler.titles, "unmatched": ["stray.nsp"]}).encode()
                return self.send_body(body, "application/json", chunked=True)
            if query.startswith("thumb="):
                Handler.stats["thumbs"] += 1
                data = Handler.art.get(query[6:])
                return self.send_body(data, "image/jpeg") if data else self.send_error(404)
            if query == "tinfoil":
                return self.send_index(host, "/content/")
            return self.send_body(b"<html><body>NSP Indexer</body></html>", "text/html")
        if path.startswith("/content/"):
            path = path[8:]
        if path == "/index.json":
            return self.send_index(host, "/")
        if path == "/plain.txt":
            lines = []
            for root, dirs, names in os.walk(WWW):
                dirs[:] = [d for d in dirs if not d.startswith(".")]
                for n in sorted(names):
                    rel = os.path.relpath(os.path.join(root, n), WWW)
                    lines.append("http://" + host + "/" + urllib.parse.quote(rel))
            return self.send_body(("\n".join(lines) + "\n").encode(), "text/plain")
        if path == "/frontend/" and parsed.query == "tinfoil":
            self.path = "/index.json"
            return self.do_GET()
        if path == "/frontend/":
            return self.send_body(b"<html><body><a href=\"https://example.org/\">about</a></body></html>", "text/html")
        full = os.path.normpath(os.path.join(WWW, path.lstrip("/")))
        if not full.startswith(WWW):
            return self.send_error(403)
        if os.path.isdir(full):
            if not path.endswith("/"):
                self.send_response(301)
                self.send_header("Location", urllib.parse.quote(path) + "/")
                self.send_header("Content-Length", "0")
                return self.end_headers()
            rows = ['<a href="?C=N;O=D">Name</a>', '<a href="../">Parent Directory</a>']
            for n in sorted(x for x in os.listdir(full) if not x.startswith(".")):
                slash = "/" if os.path.isdir(os.path.join(full, n)) else ""
                rows.append('<a href="%s%s">%s%s</a>' % (urllib.parse.quote(n).replace("&", "&amp;"), slash, n, slash))
            return self.send_body(("<html><body>" + "<br>\n".join(rows) + "</body></html>").encode(), "text/html")
        if not os.path.isfile(full):
            return self.send_error(404)
        size = os.path.getsize(full)
        start, end = 0, size - 1
        rng = self.headers.get("Range")
        partial = bool(rng) and not norange
        if partial:
            a, b = rng.split("=")[1].split("-")
            start = int(a)
            end = int(b) if b else size - 1
        self.send_response(206 if partial else 200)
        self.send_header("Content-Length", str(end - start + 1))
        if partial:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
        self.end_headers()
        left = end - start + 1
        budget = Handler.flaky_budget if flaky else None
        with open(full, "rb") as f:
            f.seek(start)
            while left > 0:
                chunk = f.read(min(65536, left))
                if slow:
                    time.sleep(0.02)  # about 3 MB/s, so progress can be watched
                if budget is not None:
                    chunk = chunk[:budget]
                    budget -= len(chunk)
                try:
                    self.wfile.write(chunk)
                except (BrokenPipeError, ConnectionResetError):
                    self.close_connection = True
                    return
                left -= len(chunk)
                if budget == 0 and left > 0:
                    Handler.stats["flaky_cuts"] += 1
                    self.close_connection = True  # drop the connection mid-file
                    return

    def send_index(self, host, prefix):
        # Like NSP Indexer's ?tinfoil output: absolute URLs without the port.
        files = []
        for root, dirs, names in os.walk(WWW):
            dirs[:] = [d for d in dirs if not d.startswith(".")]
            for n in sorted(names):
                rel = os.path.relpath(os.path.join(root, n), WWW)
                files.append({"url": "http://" + host.split(":")[0] + prefix + urllib.parse.quote(rel),
                              "size": os.path.getsize(os.path.join(root, n))})
        body = json.dumps({"total": len(files), "files": files, "success": "test"}).encode()
        return self.send_body(body, "application/json", chunked=True)

    def send_body(self, body, ctype, chunked=False, status=200):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(0, len(body), 1000):
                part = body[i:i + 1000]
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass  # clients hanging up mid-response is part of the tests


# ------------------------------------------------------------------- tests

failures = []
checks = 0


def check(cond, what):
    global checks
    checks += 1
    if not cond:
        failures.append(what)
        print("  FAIL:", what)


def run(*args):
    p = subprocess.run([BIN, *args], capture_output=True, text=True, timeout=180)
    if p.stderr.strip():
        print(p.stderr)
    return p.returncode, p.stdout, p.stderr


def install(name, url, expect_ok=True, extra=(), outdir=None):
    out = outdir or os.path.join(WORK, "out", name)
    if outdir is None:
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
    rc, stdout, stderr = run("install", url, out, *extra)
    print("[%s] %s" % (name, stdout.strip().splitlines()[-1] if stdout.strip() else "(no output)"))
    check((rc == 0) == expect_ok, "%s: expected %s, got rc=%d\n%s" % (name, "success" if expect_ok else "failure", rc, stdout))
    check("Sanitizer" not in stderr and "runtime error" not in stderr, name + ": sanitizer report")
    return out, stdout


def expect_contents(name, out, titles, patched=False):
    for t in titles:
        for c in [t.meta] + t.contents:
            path = os.path.join(out, c.id.hex() + ".nca")
            want = c.as_download() if patched else c.data
            got = open(path, "rb").read() if os.path.exists(path) else None
            check(got == want, "%s: content %s differs or is missing" % (name, c.id.hex()[:8]))
        path = os.path.join(out, t.record_name())
        got = open(path, "rb").read() if os.path.exists(path) else None
        check(got == t.record(), "%s: database record for %016x is wrong" % (name, t.title_id))
    check(not [f for f in os.listdir(out) if f.endswith(".tmp")], name + ": placeholder left behind")


def cover_jpeg(color, size=(1024, 1024)):
    """A stand-in cover: flat colour (so tests can find it on screen) with a darker frame."""
    img = Image.new("RGB", size, color)
    d = ImageDraw.Draw(img)
    w, h = size
    d.rectangle([0, 0, w - 1, h - 1], outline=tuple(c // 2 for c in color), width=min(w, h) // 12)
    out = io.BytesIO()
    img.save(out, "JPEG", quality=90)
    return out.getvalue()


def near(pixel, color, tolerance=10):
    return all(abs(a - b) <= tolerance for a, b in zip(pixel[:3], color))


def ui(name, steps, url=None, extra=(), fresh=True):
    """Runs the UI through the given steps. Returns (work dir, stdout, {shot name: image})."""
    d = os.path.join(WORK, "ui", name)
    if fresh:
        shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d, exist_ok=True)
    os.makedirs(SHOTS, exist_ok=True)
    args = [UI_BIN, "--dir", d, "--font", FONT] + (["--url", url] if url else []) + list(extra) + list(steps)
    p = subprocess.run(args, capture_output=True, text=True, timeout=300)
    if p.stderr.strip():
        print(p.stderr)
    check(p.returncode == 0, "ui %s: exit code %d" % (name, p.returncode))
    check("Sanitizer" not in p.stderr and "runtime error" not in p.stderr, "ui %s: sanitizer report" % name)
    shots = {}
    for f in sorted(os.listdir(d)):
        if f.endswith(".ppm"):
            img = Image.open(os.path.join(d, f)).convert("RGB")
            img.save(os.path.join(SHOTS, "%s-%s.png" % (name.replace(" ", "-"), f[:-4])))
            shots[f[:-4]] = img
            os.remove(os.path.join(d, f))
    print("[ui: %s] %d screens" % (name, len(shots)))
    return d, p.stdout, shots


# Where the UI puts things (see the layout constants in source/ui.c).
def tile_centre(index, scroll_rows=0):
    return 49 + (index % 6) * 202 + 86, 90 + (index // 6 - scroll_rows) * 250 + 86


BACKGROUND = (18, 20, 26)
ACCENT = (72, 184, 240)


def ui_tests(root, base, patch, dlc, card, put):
    q = urllib.parse.quote
    os.makedirs(os.path.join(WWW, ".extra"))
    put(".extra/Game One DLC [0100AAAABBBB3001][v65536].nsp", nsp(package_files([dlc])))
    base_path = "Games/Game One [0100AAAABBBB2000][v0].nsp"
    base_size = os.path.getsize(os.path.join(WWW, base_path))

    def game(name, path=base_path, thumb="https://img.example/i/x.jpg", updates=(), dlcs=()):
        return {"path": path, "fileType": "NSP", "name": name, "thumb": thumb, "banner": thumb,
                "intro": "A short description of %s, long enough that it has to wrap over more than one line "
                         "on the game page so the layout gets exercised properly." % name if name else None,
                "latest_version": 131072 if updates else 0, "latest_date": "2026-01-01", "size": 1,
                "size_real": os.path.getsize(os.path.join(WWW, path)),
                "updates": dict(updates) if updates else [], "dlc": dict(dlcs) if dlcs else []}

    # Sorted by name these come out in the order listed.
    names = ["Alpha Quest", "Bravo Racing\u2122", "Castle of \u00c9lan",
             "Delta Force Zero: An Unreasonably Long Subtitle for Wrapping", None, "Game One: Deluxe Edition",
             "Harbor Lights", "Iron Garden", "Jelly Jam", "Kite Season", "Lumen", "Moss & Stone", "Night Ferry",
             "Pok\u00e9 Game"]
    colors = [(200, 60, 60), None, None, None, None, (70, 90, 210), (210, 160, 40), (150, 70, 170),
              (40, 170, 170), (220, 110, 50), (100, 100, 100), (180, 200, 60), (60, 60, 140), (230, 90, 150)]
    titles, art = {}, {}
    for i, name in enumerate(names):
        tid = "0100F0000%03d0000" % i
        g = game(name)
        if name is None:  # unknown to the metadata: only the file is known
            g = game(None, path="Games/Game One [0100AAAABBBB2000][v0].nsz", thumb=None)
        if i == 3:
            g["thumb"] = None  # no artwork on offer
        if i == 5:
            tid = "0100AAAABBBB2000"
            upd_path = "Updates & DLC/Game One [0100AAAABBBB2800][v131072].nsp"
            dlc_path = ".extra/Game One DLC [0100AAAABBBB3001][v65536].nsp"
            g = game(name, updates={"131072": {"path": upd_path, "date": "2026-01-01",
                                               "size_real": os.path.getsize(os.path.join(WWW, upd_path))}},
                     dlcs={"0100AAAABBBB3001": {"path": dlc_path, "name": "Extra Stage Pack", "size": 1,
                                                "size_real": os.path.getsize(os.path.join(WWW, dlc_path))}})
        if i == 13:
            tid = "0100CCCCDDDD4000"
            g = game(name, path="Games/Sub Folder/Pok\u00e9 Game 10 [0100CCCCDDDD4000][v0].xci")
        titles[tid] = g
        if colors[i]:
            art[tid] = cover_jpeg(colors[i], (1920, 1080) if i == 6 else (1024, 1024))
    art["0100F00000020000"] = rnd(5000)  # "Castle": the server sends something that is no picture
    Handler.titles, Handler.art = titles, art
    indexer = root + "/indexer/"

    # --- the games view, a game page, and an install of game + update + DLC
    Handler.stats["thumbs"] = 0
    Handler.content_url = "/slow/content"
    d, out, shots = ui("games", ["idle:900", "shot:grid", "right", "right", "right", "right", "right", "shot:grid-moved",
                                 "a", "idle:5", "shot:page", "a", "shot:confirm", "a", "shot:summary", "a", "b",
                                 "down", "down", "idle:30", "shot:grid-scrolled", "y", "shot:files", "a", "shot:files-folder",
                                 "b", "y", "minus", "down", "down", "a", "shot:options", "b", "plus"],
                       url=indexer, extra=("--during-install", "progress", "--free", "%d,%d" % (200 * 2**20, 23 * 2**30)))
    for want in ("grid", "grid-moved", "page", "confirm", "progress", "summary", "grid-scrolled", "files",
                 "files-folder", "options"):
        check(want in shots, "ui games: screen '%s' was not captured" % want)
    if len(shots) == 10:
        grid = shots["grid"]
        for i, color in enumerate(colors[:12]):
            if color:
                check(near(grid.getpixel(tile_centre(i)), color), "grid: cover %d not shown (%s)" % (i, grid.getpixel(tile_centre(i))))
            else:
                check(not any(near(grid.getpixel(tile_centre(i)), c) for c in colors if c) and
                      not near(grid.getpixel((tile_centre(i)[0] - 60, tile_centre(i)[1] - 60)), BACKGROUND),
                      "grid: game %d should show a placeholder tile" % i)
        # The highlight frame sits just outside the tile.
        x, y = tile_centre(0)
        check(near(grid.getpixel((x, y - 86 - 5)), ACCENT), "grid: first game is not highlighted")
        x, y = tile_centre(5)
        check(near(shots["grid-moved"].getpixel((x, y - 86 - 5)), ACCENT), "grid: highlight did not move to game 5")
        check(near(shots["grid-scrolled"].getpixel(tile_centre(13, 1)), colors[13]), "grid: last row not scrolled into view")
        check(near(shots["grid-scrolled"].getpixel(tile_centre(6, 1)), colors[6]), "grid: wide picture not centre-cropped")
        check(near(shots["page"].getpixel((48 + 128, 92 + 128)), colors[5]), "page: large cover missing")
        # Free space sits at the right of the title bar and is read again after an install.
        bar = (640, 0, 1280 - 48, 64)
        check(shots["grid"].crop(bar) == shots["grid-moved"].crop(bar), "title bar changed without an install")
        check(shots["grid"].crop(bar) != shots["grid-scrolled"].crop(bar), "free space was not updated after the install")
        check(shots["page"] != shots["confirm"] and shots["summary"] != shots["confirm"], "ui games: screens did not change")
        bar = [shots["progress"].getpixel((x, 480)) for x in (48 + 20, 48 + 300, 1280 - 48 - 20)]
        check(near(bar[0], ACCENT) and near(bar[1], ACCENT) and near(bar[2], (36, 40, 52)), "progress bar not partly filled: %s" % bar)
        check(near(shots["summary"].getpixel((48 + 10, 88 + 16)), (96, 204, 126)), "summary: first file not marked done")
        check(near(shots["summary"].getpixel((48 + 10, 88 + 2 * 70 + 16)), (96, 204, 126)), "summary: third file not marked done")
    Handler.content_url = "/content"
    # 14 games: 2 have no picture on offer, 1 answers 404, 1 sends junk.
    check(Handler.stats["thumbs"] == 12, "expected 12 picture requests, saw %d" % Handler.stats["thumbs"])
    cached = sorted(os.listdir(os.path.join(d, "config", "covers")))
    check(len(cached) == 10, "expected 10 cached covers, found %d" % len(cached))
    expect_contents("ui games", os.path.join(d, "installed-sd"), [base, patch, dlc])
    check(out.count("working: on") == 1 and out.count("working: off") == 1, "ui games: console not kept awake exactly once")
    check("storage=nand" in open(os.path.join(d, "config", "config.ini")).read().replace(" ", ""),
          "options: install target was not saved")

    # --- second start: pictures come from the cache folder
    Handler.stats["thumbs"] = 0
    d, out, shots = ui("games", ["idle:900", "shot:grid-cached", "zr", "a", "a", "a", "shot:card-summary", "a", "b", "plus"],
                       url=None, extra=("--key", HEADER_KEY.hex()), fresh=False)
    check(Handler.stats["thumbs"] == 2, "cached start: only the 2 failed pictures should be asked for again, saw %d"
          % Handler.stats["thumbs"])
    if "grid-cached" in shots:
        check(near(shots["grid-cached"].getpixel(tile_centre(0)), colors[0]), "cached start: cover 0 not shown")
    expect_contents("ui card image", os.path.join(d, "installed-nand"), [card], patched=True)

    # --- a server that only lists files
    d, out, shots = ui("files only", ["shot:top", "a", "down", "x", "x", "shot:picked", "a", "shot:confirm", "a",
                                      "shot:summary", "a", "plus"], url=root + "/index.json")
    check(len(shots) == 4, "ui files only: expected 4 screens, got %d" % len(shots))
    expect_contents("ui files only", os.path.join(d, "installed-sd"), [base])

    # --- first start without an address, then typing one in
    d, out, shots = ui("first start", ["shot:empty", "minus", "type:" + indexer, "a", "shot:options", "b", "idle:300",
                                       "shot:after", "plus"])
    check(len(shots) == 3, "ui first start: expected 3 screens, got %d" % len(shots))
    if len(shots) == 3:
        check(near(shots["after"].getpixel(tile_centre(0)), colors[0]), "first start: games not shown after entering the address")
    check(indexer in open(os.path.join(d, "config", "config.ini")).read(), "first start: address was not saved")

    # --- an address that does not answer
    d, out, shots = ui("unreachable", ["shot:down", "plus"], url="http://127.0.0.1:9/")
    check(len(shots) == 1, "ui unreachable: expected 1 screen")

    # --- a library behind an access token
    locked = root + "/locked/"
    stats = Handler.auth_stats
    install_game = ["idle:900", "shot:grid", "right", "right", "right", "right", "right", "a", "idle:5", "a", "a",
                    "shot:summary", "a", "plus"]
    quiet_spot = tile_centre(7)  # a tile's place in the second row, clear of any text on the message screens

    def no_session_on_disk(name, d):
        for folder, _, files in os.walk(d):
            for f in files:
                data = open(os.path.join(folder, f), "rb").read()
                check(not any(s.encode() in data for s in Handler.sessions), "%s: a session was written to %s" % (name, f))

    # the right token: games, covers, and an install of game + update + DLC
    Handler.reset_auth()
    d, out, shots = ui("token", install_game, url=locked, extra=("--token", Handler.token))
    check(len(shots) == 2 and near(shots["grid"].getpixel(tile_centre(0)), colors[0]), "token: the games and covers must show")
    expect_contents("ui token", os.path.join(d, "installed-sd"), [base, patch, dlc])
    check(stats["logins"] == 1 and stats["refused_logins"] == 0, "token: expected one sign-in, got %s" % stats)
    check(stats["refused"] == 1, "token: only the first request may go out without a session, got %s" % stats)
    check(stats["lookups"] >= 3, "token: the files must come through the locked route")
    no_session_on_disk("token", d)

    # no token: says so, shows nothing, and does not go looking for files
    Handler.reset_auth()
    d, out, shots = ui("token missing", ["shot:locked", "minus", "down", "type:  " + Handler.token + " ", "a",
                                         "shot:options", "b", "idle:300", "shot:after", "plus"], url=locked)
    check(len(shots) == 3, "token missing: expected 3 screens, got %d" % len(shots))
    if len(shots) == 3:
        check(near(shots["locked"].getpixel(quiet_spot), BACKGROUND), "token missing: nothing may be shown without a token")
        check(near(shots["after"].getpixel(tile_centre(0)), colors[0]), "token missing: games not shown after entering the token")
    saved = open(os.path.join(d, "config", "config.ini")).read()
    check("token=" + Handler.token + "\n" in saved, "token missing: the token was not saved (trimmed) to the settings")
    check(stats["logins"] == 1 and stats["refused_logins"] == 0, "token missing: must not sign in before a token is set: %s" % stats)

    # a wrong token: refused once, said once, no hammering
    Handler.reset_auth()
    d, out, shots = ui("token wrong", ["idle:200", "shot:refused", "plus"], url=locked,
                       extra=("--token", Handler.token[:-1] + "x"))
    check(len(shots) == 1 and near(shots["refused"].getpixel(quiet_spot), BACKGROUND), "token wrong: nothing may be shown")
    check(stats["refused_logins"] == 1 and stats["logins"] == 0, "token wrong: expected exactly one refused sign-in, got %s" % stats)
    check(stats["locked"] == 1, "token wrong: no further requests after the refusal, got %s" % stats)

    # sessions that end all the time: sign in again and carry on, in every kind of request
    Handler.reset_auth(session_uses=3)
    d, out, shots = ui("token short sessions", install_game, url=locked, extra=("--token", Handler.token))
    check(len(shots) == 2 and near(shots["grid"].getpixel(tile_centre(11)), colors[11]), "short sessions: covers must still arrive")
    expect_contents("ui token short sessions", os.path.join(d, "installed-sd"), [base, patch, dlc])
    check(stats["logins"] > 3 and stats["refused_logins"] == 0, "short sessions: expected repeated sign-ins, got %s" % stats)
    no_session_on_disk("token short sessions", d)

    # files kept in separate storage: the session stays with the indexer
    Handler.reset_auth(locked_storage=True)
    d, out, shots = ui("token storage", install_game, url=locked, extra=("--token", Handler.token))
    expect_contents("ui token storage", os.path.join(d, "installed-sd"), [base, patch, dlc])
    check(stats["store"] >= 3 and stats["store_refused"] == 0, "storage: files must come from the storage: %s" % stats)
    check(stats["store_with_session"] == 0, "storage: the session was sent to the storage %d times" % stats["store_with_session"])
    check(stats["lookups"] == 3, "storage: each file should be looked up once, got %d" % stats["lookups"])
    check(stats["logins"] == 1, "storage: expected one sign-in, got %s" % stats)

    # storage links that run out, and sessions too: both are renewed
    Handler.reset_auth(locked_storage=True, link_uses=2, session_uses=4)
    d, out, shots = ui("token storage expiring", install_game, url=locked, extra=("--token", Handler.token))
    expect_contents("ui token storage expiring", os.path.join(d, "installed-sd"), [base, patch, dlc])
    check(stats["store_refused"] > 0 and stats["lookups"] > 3, "expiring links: expected renewals, got %s" % stats)
    check(stats["store_with_session"] == 0, "expiring links: the session was sent to the storage")
    Handler.reset_auth()


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(os.path.join(WWW, "Games", "Sub Folder"))
    os.makedirs(os.path.join(WWW, "Updates & DLC"))

    base = Title(0x0100AAAABBBB2000, 0, 0x80, 0x0100AAAABBBB2000,
                 [Content(3 * 1024 * 1024 + 123, 1), Content(700 * 1024 + 5, 3), Content(90 * 1024, 5)])
    patch = Title(0x0100AAAABBBB2800, 0x20000, 0x81, 0x0100AAAABBBB2000,
                  [Content(1024 * 1024 + 77, 1), base.contents[2]], deltas=2)  # shares one file with the game
    dlc = Title(0x0100AAAABBBB3001, 0x10000, 0x82, 0x0100AAAABBBB2000, [Content(400 * 1024, 2)])
    card_contents = [Content(2 * 1024 * 1024 + 9, 1, distribution=1), Content(300 * 1024, 3, distribution=1)]
    card = Title(0x0100CCCCDDDD4000, 0, 0x80, 0x0100CCCCDDDD4000, card_contents)
    system = Title(0x0100000000000809, 5, 0x03, 0, [Content(64 * 1024, 2)])

    def put(rel, data):
        with open(os.path.join(WWW, rel), "wb") as f:
            f.write(data)

    put("Games/Game One [0100AAAABBBB2000][v0].nsp", nsp(package_files([base])))
    put("Games/Game One [0100AAAABBBB2000][v0].nsz", nsp(package_files([base], {0: "stream", 1: "blocks", 2: None})))
    put("Games/Sub Folder/Pok\u00e9 Game 10 [0100CCCCDDDD4000][v0].xci", xci(package_files([card], ticket=False)))
    put("Games/Sub Folder/Pok\u00e9 Game 2 [0100CCCCDDDD4000][v0].xcz", xci(package_files([card], {0: "frames"}, ticket=False)))
    put("Updates & DLC/Game One [0100AAAABBBB2800][v131072].nsp", nsp(package_files([patch], ticket=False)))
    put("Updates & DLC/Bundle [0100AAAABBBB2000][multi].nsz", nsp(package_files([base, patch, dlc], {0: "blocks", 3: "stream"})))
    put("readme.txt", b"not a package")

    # Broken variants (kept out of the browsable tree).
    os.makedirs(os.path.join(WWW, ".bad"))
    good = nsp(package_files([base]))
    flipped = bytearray(good)
    flipped[len(good) // 3] ^= 0x40  # inside the first (largest) content file
    put(".bad/flipped.nsp", bytes(flipped))
    put(".bad/truncated.nsp", good[:len(good) // 2])
    put(".bad/system.nsp", nsp(package_files([system], ticket=False)))
    incomplete = [f for f in package_files([base]) if f[0] != base.contents[1].id.hex() + ".nca"]
    put(".bad/incomplete.nsp", nsp(incomplete))
    bad_z = bytearray(nsp(package_files([base], {0: "stream"}, ticket=False)))
    bad_z[0x9000] ^= 0xFF
    put(".bad/corrupt.nsz", bytes(bad_z))
    put(".bad/garbage.nsp", rnd(100000))

    Handler.reset_auth()
    # A second address for the same handler: the "storage" of the locked indexer.
    store = Server(("127.0.0.1", 0), Handler)
    Handler.store_origin = "http://127.0.0.1:%d" % store.server_address[1]
    threading.Thread(target=store.serve_forever, daemon=True).start()
    server = Server(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    root = "http://127.0.0.1:%d" % server.server_port
    q = urllib.parse.quote
    key = ("--key", HEADER_KEY.hex())

    # --- listings
    expected_tree = None
    for name, url in [("json index", root + "/index.json"), ("text index", root + "/plain.txt"),
                      ("html folders", root + "/"), ("html without slash", root + "/Games"),
                      ("front end fallback", root + "/frontend/"), ("no scheme", root[7:] + "/index.json")]:
        rc, out, _ = run("list", url)
        lines = out.strip().splitlines()
        print("[list: %s] %d lines" % (name, len(lines)))
        check(rc == 0, "list %s failed: %s" % (name, out))
        check(not any("readme" in l or ".bad" in l for l in lines), "list %s shows non-package files" % name)
        check(all((root + "/") in l for l in lines if " | " in l), "list %s: file URL does not use the server's port" % name)
        if name == "html without slash":
            check(len(lines) == 6 and "[Sub Folder]" in lines[1], "list %s: unexpected tree\n%s" % (name, out))
            continue
        names = [l.split(" | ")[0] for l in lines[1:]]
        if expected_tree is None:
            expected_tree = names
            check(names == ["[Games]", "  [Sub Folder]", "    Pok\u00e9 Game 2 [0100CCCCDDDD4000][v0].xcz",
                            "    Pok\u00e9 Game 10 [0100CCCCDDDD4000][v0].xci", "  Game One [0100AAAABBBB2000][v0].nsp",
                            "  Game One [0100AAAABBBB2000][v0].nsz", "[Updates & DLC]",
                            "  Bundle [0100AAAABBBB2000][multi].nsz", "  Game One [0100AAAABBBB2800][v131072].nsp"],
                  "list %s: unexpected tree\n%s" % (name, out))
        else:
            check(names == expected_tree, "list %s differs from the json index tree\n%s" % (name, out))
        if name == "json index":
            check("| %d |" % os.path.getsize(os.path.join(WWW, "Games/Game One [0100AAAABBBB2000][v0].nsp")) in out,
                  "json index: sizes missing")
    rc, out, _ = run("list", root + "/nothing-here")
    check(rc != 0 and "404" in out, "list of a missing URL should report HTTP 404: " + out)

    # --- installs that must work
    g = root + "/Games/" + q("Game One [0100AAAABBBB2000][v0]")
    out, log = install("nsp", g + ".nsp")
    expect_contents("nsp", out, [base])
    check("titles=1 written=3 skipped=0 tickets=1" in log, "nsp: unexpected summary: " + log)

    out, log = install("nsz", g + ".nsz")
    expect_contents("nsz", out, [base])

    out, log = install("nsp again", g + ".nsp", outdir=out)  # everything is already there
    check("written=0 skipped=3" in log, "reinstall should skip existing files: " + log)

    cardurl = root + "/Games/" + q("Sub Folder") + "/" + q("Pok\u00e9 Game 10 [0100CCCCDDDD4000][v0].xci")
    out, log = install("xci", cardurl, extra=key)
    expect_contents("xci", out, [card], patched=True)
    check("does not match" not in log, "xci: correct key reported as wrong: " + log)
    xczurl = root + "/Games/" + q("Sub Folder") + "/" + q("Pok\u00e9 Game 2 [0100CCCCDDDD4000][v0].xcz")
    out, log = install("xcz", xczurl, extra=key)
    expect_contents("xcz", out, [card], patched=True)
    out, log = install("xci without key", cardurl, expect_ok=False)
    check("header_key" in log, "xci without a key should say what is missing: " + log)
    check(not os.listdir(out), "xci without key: nothing may be written")
    out, log = install("xci wrong key", cardurl, extra=("--key", WRONG_KEY.hex()))
    expect_contents("xci wrong key", out, [card], patched=False)  # left untouched, with a note
    check("does not match" in log, "wrong key should be reported: " + log)

    u = root + "/" + q("Updates & DLC") + "/"
    out, log = install("update", u + q("Game One [0100AAAABBBB2800][v131072].nsp"))
    expect_contents("update", out, [patch])
    out, log = install("bundle", u + q("Bundle [0100AAAABBBB2000][multi].nsz"))
    expect_contents("bundle", out, [base, patch, dlc])
    check("titles=3 written=5" in log, "bundle: unexpected summary: " + log)

    # --- network trouble
    before = Handler.stats["flaky_cuts"]
    out, log = install("flaky connection", root + "/flaky/Games/" + q("Game One [0100AAAABBBB2000][v0].nsp"))
    expect_contents("flaky connection", out, [base])
    check(Handler.stats["flaky_cuts"] - before >= 5, "flaky route was not exercised")
    out, log = install("no range support", root + "/norange/Games/" + q("Game One [0100AAAABBBB2000][v0].nsp"), expect_ok=False)
    check("range" in log, "missing range support should be named: " + log)
    out, log = install("missing file", root + "/Games/nope.nsp", expect_ok=False)
    check("404" in log, "missing file should report HTTP 404: " + log)
    out, log = install("server down", "http://127.0.0.1:9/x.nsp", expect_ok=False)

    # --- damaged or unsuitable packages
    bad = root + "/.bad/"
    out, log = install("flipped bit", bad + "flipped.nsp", expect_ok=False)
    check("hecksum" in log, "flipped bit should be a checksum failure: " + log)
    check(not os.path.exists(os.path.join(out, base.contents[0].id.hex() + ".nca")), "flipped bit: bad file was registered")
    check(not [f for f in os.listdir(out) if f.endswith((".tmp", ".record"))], "flipped bit: leftovers")
    out, log = install("flipped bit, forced", bad + "flipped.nsp", extra=("--yes",))
    out, log = install("flipped bit, unverified", bad + "flipped.nsp", extra=("--no-verify",))
    out, log = install("truncated", bad + "truncated.nsp", expect_ok=False)
    check(not [f for f in os.listdir(out) if f.endswith(".record")], "truncated: title must not be registered")
    out, log = install("system title", bad + "system.nsp", expect_ok=False)
    check("unsupported title type" in log, "system titles must be refused: " + log)
    check(not [f for f in os.listdir(out) if f.endswith(".record")], "system title: must not be registered")
    out, log = install("incomplete", bad + "incomplete.nsp", expect_ok=False)
    check("missing" in log, "incomplete package should name the problem: " + log)
    check(not [f for f in os.listdir(out) if f.endswith(".record")], "incomplete: title must not be registered")
    out, log = install("corrupt nsz", bad + "corrupt.nsz", expect_ok=False)
    check(not [f for f in os.listdir(out) if f.endswith((".tmp", ".record"))], "corrupt nsz: leftovers")
    out, log = install("garbage", bad + "garbage.nsp", expect_ok=False)
    out, log = install("no space", g + ".nsp", expect_ok=False, extra=("--free", "1000000"))
    check("free space" in log, "low space should be reported: " + log)

    ui_tests(root, base, patch, dlc, card, put)

    server.shutdown()
    print("\n%d checks, %d failed" % (checks, len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
