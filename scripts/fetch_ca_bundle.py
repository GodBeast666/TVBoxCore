#!/usr/bin/env python3
"""Fetch the Mozilla CA bundle (PEM) that ships inside TVBoxCore.dll.

Trust model (B2): this host's Windows certificate stores cannot be opened
(CertOpenSystemStoreW -> GLE 5), so libcurl's CURLSSLOPT_NATIVE_CA cannot import
trust anchors.  The curl backend therefore uses an **embedded Mozilla CA bundle**
(repository data, linked into the DLL as a read-only string table by
scripts/embed_ca_bundle.py).  Certificate verification stays ON:
CURLOPT_SSL_VERIFYPEER=1 / CURLOPT_SSL_VERIFYHOST=2 whenever the caller asks for it.
The bundle is not equivalent to the Windows/enterprise trust store (private CAs
deployed by group policy are absent), and updating it is the project's job.

Supply chain: the bundle digest is pinned in PINNED_SHA256 below (also mirrored to
scripts/third-party-deps.lock).  Downloads are verified before the file is accepted,
so a first fetch is not trust-on-first-use.  To refresh the bundle: run once with
--allow-unpinned, verify the reported digest out-of-band, then pin the new value.

Usage:
  python scripts/fetch_ca_bundle.py             # download + verify + write
  python scripts/fetch_ca_bundle.py --verify    # verify the cached bundle only
Output:
  build/third-party/ca/cacert.pem   (SHA256 recorded in build/third-party/SOURCES.txt)
  build/<build>/generated/tvbox_ca_bundle.inc  (embedded by CMake)
"""
from __future__ import annotations

import argparse
import hashlib
import re
import sys
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
TP_ROOT = REPO_ROOT / "build" / "third-party"
OUT = TP_ROOT / "ca" / "cacert.pem"
SOURCES = TP_ROOT / "SOURCES.txt"
URLS = [
    "https://curl.se/ca/cacert.pem",
    "https://raw.githubusercontent.com/curl/curl/master/scripts/cacert.pem",
]

# curl.se ships this snapshot; 113 anchors, Mozilla as of 2026-12-03.
PINNED_SHA256 = "E356A5219F234DA64B8589947E3A6F1ED9FC0906358C8D354D804BF3C0FF2F12"


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


def fetch() -> bytes:
    last_error: Exception | None = None
    for url in URLS:
        try:
            request = urllib.request.Request(url, headers={"User-Agent": "TVBoxCore-deps-fetcher/2.0"})
            with urllib.request.urlopen(request, timeout=60) as response:
                data = response.read()
            if b"BEGIN CERTIFICATE" not in data:
                raise ValueError(f"{url}: not a PEM bundle")
            digest = hashlib.sha256(data).hexdigest().upper()
            print(f"downloaded {len(data)} bytes from {url} (sha256 {digest})")
            return data
        except Exception as exc:  # noqa: BLE001 - report and try the next mirror
            print(f"  FAILED {url}: {exc}")
            last_error = exc
    raise SystemExit(f"could not fetch the CA bundle: {last_error}")


def main() -> int:
    global PINNED_SHA256  # noqa: PLW0603 - deliberately updated on an explicit --allow-unpinned refresh
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--allow-unpinned", action="store_true",
                        help="accept a bundle whose digest is not pinned yet (bundle refresh only)")
    args = parser.parse_args()

    if args.verify:
        if not OUT.exists():
            print(f"MISSING {OUT}")
            return 1
        data = OUT.read_bytes()
        digest = sha256(OUT)
        if digest != PINNED_SHA256:
            print(f"SHA256 MISMATCH for {OUT}: pinned {PINNED_SHA256}, got {digest}")
            return 1
        count = len(re.findall(rb"^-----BEGIN CERTIFICATE-----", data, re.MULTILINE))
        print(f"CA bundle: {OUT} ({len(data)} bytes, {count} certificates) SHA256 {digest} OK")
        return 0 if count > 0 else 1

    OUT.parent.mkdir(parents=True, exist_ok=True)
    data = fetch()
    digest = hashlib.sha256(data).hexdigest().upper()
    if len(re.findall(rb"^-----BEGIN CERTIFICATE-----", data, re.MULTILINE)) == 0:
        print("REJECTED: downloaded bundle contains no certificates")
        return 1
    if digest != PINNED_SHA256:
        if not args.allow_unpinned:
            print(f"REJECTED: SHA256 mismatch (pinned {PINNED_SHA256}, got {digest}). "
                  "Update PINNED_SHA256 after an out-of-band verification, or pass --allow-unpinned.")
            return 1
        print(f"ACCEPTED (--allow-unpinned): new bundle SHA256 {digest}; pin this value now")
        PINNED_SHA256 = digest
    OUT.write_bytes(data)

    data = OUT.read_bytes()
    count = len(re.findall(rb"^-----BEGIN CERTIFICATE-----", data, re.MULTILINE))
    digest = sha256(OUT)
    print(f"CA bundle: {OUT} ({len(data)} bytes, {count} certificates)")
    print(f"SHA256 {digest}")

    lines = SOURCES.read_text(encoding="utf-8").splitlines() if SOURCES.exists() else []
    lines = [line for line in lines if "FILE=cacert.pem" not in line]
    lines.append(
        f"SHA256={digest}  SIZE={len(data)}  FILE=cacert.pem  URL={' '.join(URLS)}"
        f"  CERTS={count}  NOTE=build-time data file linked into TVBoxCore.dll"
    )
    SOURCES.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0 if count > 0 else 1


if __name__ == "__main__":
    sys.exit(main())