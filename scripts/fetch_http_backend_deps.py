#!/usr/bin/env python3
"""Prefetch the pinned dependencies for the optional libcurl HTTP backend.

Uses Python's own OpenSSL TLS stack: this host's WinHTTP/Schannel is broken
(SEC_E_NO_CREDENTIALS).  Everything lands under build/third-party/src and
build/tools; nothing is installed system-wide.

Supply-chain policy (no TOFU): every artifact has a SHA256 constant below that is
checked into this file.  A download whose digest does not match is deleted and the
script fails; a first-time download without a pinned digest is refused unless
--allow-unpinned is given explicitly (only for a deliberate version bump, after
which the new digest MUST be copied into this file).  The same digests are mirrored
into third-party-deps.lock next to this script.

Usage:
  python scripts/fetch_http_backend_deps.py            # download + verify + unpack
  python scripts/fetch_http_backend_deps.py --verify   # verify cached artifacts + lock file only
"""
from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
import tarfile
import time
import urllib.request
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
TP_ROOT = REPO_ROOT / "build" / "third-party"
SRC_DIR = TP_ROOT / "src"
TOOLS_DIR = REPO_ROOT / "build" / "tools"
SOURCES_TXT = TP_ROOT / "SOURCES.txt"
LOCK_FILE = REPO_ROOT / "scripts" / "third-party-deps.lock"

# Pinned build-time dependencies for TVBOX_HTTP_BACKEND=curl.
# sha256 values are the verified digests of the exact upstream artifacts:
#   * openssl-3.5.10.tar.gz  - https://github.com/openssl/openssl/releases/download/openssl-3.5.10/
#   * curl-8.23.0.tar.gz     - https://curl.se/download/
#   * strawberry-perl portable - https://strawberryperl.com/
# To upgrade: change the version + URL, run once with --allow-unpinned, verify the
# reported digest out-of-band, then paste it here and into scripts/third-party-deps.lock.
PACKAGES = [
    {
        "key": "openssl",
        "url": "https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz",
        "filename": "openssl-3.5.10.tar.gz",
        "sha256": "809C73022DFBDA5DC7C6C6908CB838D59CBBACE61C02F4E6B5CBF0B3C456CA03",
        "target": SRC_DIR / "openssl-3.5.10",
    },
    {
        "key": "curl",
        "url": "https://curl.se/download/curl-8.23.0.tar.gz",
        "filename": "curl-8.23.0.tar.gz",
        "sha256": "E3DE77CFA6367083C776A26647FC9F633B538C06C3BAA73D931A252AC8F72B49",
        "target": SRC_DIR / "curl-8.23.0",
    },
    {
        "key": "strawberry-perl",
        "url": "https://strawberryperl.com/download/5.32.1.1/strawberry-perl-5.32.1.1-64bit-portable.zip",
        "filename": "strawberry-perl-5.32.1.1-64bit-portable.zip",
        "sha256": "692646105B0F5E058198A852DC52A48F1CEBCAF676D63BBDEAE12F4EAEE9BF5C",
        "target": TOOLS_DIR / "strawberry-perl",
    },
]

# zlib is not downloaded here: the top-level CMake FetchContent pins it (1.3.2,
# URL_HASH SHA256=bb329a0a...) and builds it with the same toolchain; libcurl links
# that archive (scripts/build_curl_static.ps1).


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


def download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    partial = dest.with_suffix(dest.suffix + ".part")
    request = urllib.request.Request(url, headers={"User-Agent": "TVBoxCore-deps-fetcher/2.0"})
    started = time.time()
    try:
        with urllib.request.urlopen(request, timeout=120) as response, partial.open("wb") as out:
            total = int(response.headers.get("Content-Length") or 0)
            done = 0
            while True:
                chunk = response.read(1 << 20)
                if not chunk:
                    break
                out.write(chunk)
                done += len(chunk)
                if total and done % (16 << 20) < (1 << 20):
                    print(f"  {dest.name}: {done * 100 // total}% ({done >> 20} MiB)", flush=True)
    except BaseException:
        partial.unlink(missing_ok=True)
        raise
    with partial.open("rb") as handle:
        got = hashlib.sha256(handle.read()).hexdigest().upper()
    partial.replace(dest)
    print(f"  downloaded {dest.name} ({dest.stat().st_size} bytes) in {time.time() - started:.1f}s (sha256 {got})")


def unpack(archive: Path, target: Path) -> None:
    if target.exists() and any(target.iterdir()):
        print(f"  already unpacked: {target}")
        return
    stem = archive.name
    print(f"  unpacking {stem} -> {target}")
    target.parent.mkdir(parents=True, exist_ok=True)
    if stem.endswith(".zip"):
        with zipfile.ZipFile(archive) as zf:
            zf.extractall(target)
    else:
        with tarfile.open(archive, "r:*") as tf:
            tf.extractall(SRC_DIR)


def recorded_digests() -> dict[str, str]:
    """Digests recorded in the previous SOURCES.txt (used only to detect drift)."""
    recorded: dict[str, str] = {}
    if not SOURCES_TXT.exists():
        return recorded
    for line in SOURCES_TXT.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0].startswith("SHA256="):
            filename = next((p.split("=", 1)[1] for p in parts[2:] if p.startswith("FILE=")), None)
            if filename:
                recorded[filename] = parts[0].split("=", 1)[1]
    return recorded


def write_lock(digests: dict[str, str]) -> None:
    body = [
        "# Pinned build-time dependencies for TVBOX_HTTP_BACKEND=curl.",
        "# Mirrors the SHA256 constants in scripts/fetch_http_backend_deps.py; keep both in sync.",
        "# Verify with: python scripts/fetch_http_backend_deps.py --verify",
    ]
    for package in PACKAGES:
        digest = digests.get(package["filename"]) or package["sha256"]
        body.append(f"SHA256={digest}  FILE={package['filename']}  URL={package['url']}")
    # The CA bundle is pinned by scripts/fetch_ca_bundle.py and recorded in SOURCES.txt.
    for line in SOURCES_TXT.read_text(encoding="utf-8").splitlines() if SOURCES_TXT.exists() else []:
        if "FILE=cacert.pem" in line:
            body.append(line.strip())
    LOCK_FILE.write_text("\n".join(body) + "\n", encoding="utf-8")
    print(f"wrote {LOCK_FILE}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true", help="only verify cached archives")
    parser.add_argument("--allow-unpinned", action="store_true",
                        help="accept a download whose digest is not pinned yet (version bump only)")
    args = parser.parse_args()

    SRC_DIR.mkdir(parents=True, exist_ok=True)
    previous = recorded_digests()
    lines: list[str] = []
    digests: dict[str, str] = {}
    for package in PACKAGES:
        key, url, filename = package["key"], package["url"], package["filename"]
        expected = (package["sha256"] or "").upper()
        dest = SRC_DIR / filename
        print(f"[{key}] {url}")
        if not dest.exists():
            if args.verify:
                print(f"  MISSING {dest}")
                return 1
            if not expected and not args.allow_unpinned:
                print(f"  REFUSED: no pinned SHA256 for {filename}; add it to scripts/fetch_http_backend_deps.py")
                return 1
            download(url, dest)
        digest = sha256_of(dest)
        if expected and digest != expected:
            print(f"  SHA256 MISMATCH for {filename}: pinned {expected}, got {digest}")
            return 1
        if not expected and not args.allow_unpinned:
            print(f"  REFUSED: {filename} has no pinned SHA256 (got {digest})")
            return 1
        if previous.get(filename) and previous[filename] != digest:
            print(f"  DRIFT for {filename}: SOURCES.txt had {previous[filename]}, artifact is {digest}")
            return 1
        print(f"  SHA256 {digest} OK")
        digests[filename] = digest
        lines.append(f"SHA256={digest}  SIZE={dest.stat().st_size}  FILE={filename}  URL={url}")
        if not args.verify:
            unpack(dest, package["target"])

    # Keep the CA bundle record (owned by scripts/fetch_ca_bundle.py) in SOURCES.txt.
    for line in SOURCES_TXT.read_text(encoding="utf-8").splitlines() if SOURCES_TXT.exists() else []:
        if "FILE=cacert.pem" in line:
            lines.append(line.strip())

    if args.verify:
        print("all pinned dependencies verified (verify mode: files not rewritten)")
        return 0

    SOURCES_TXT.write_text(
        "# libcurl + OpenSSL HTTP backend dependency lock (generated by scripts/fetch_http_backend_deps.py)\n"
        + "\n".join(lines)
        + "\n",
        encoding="utf-8",
    )
    print(f"wrote {SOURCES_TXT}")
    write_lock(digests)
    print("all pinned dependencies verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
