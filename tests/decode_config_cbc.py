"""Decode XiugouTV's self-contained 2423 configuration envelope."""

import re
import sys

from Crypto.Cipher import AES
from Crypto.Util.Padding import unpad


def decode(data):
    text = re.sub(rb'\s+', b'', data).lower()
    if not text.startswith(b'2423') or not re.fullmatch(rb'[0-9a-f]+', text):
        raise ValueError('Invalid envelope')
    key_end = text.index(b'2324', 4)
    key = bytes.fromhex(text[4:key_end].decode()).ljust(16, b'0')[:16]
    iv = bytes.fromhex(text[-26:].decode()).ljust(16, b'0')
    body = bytes.fromhex(text[key_end + 4:-26].decode())
    return unpad(AES.new(key, AES.MODE_CBC, iv).decrypt(body), AES.block_size)


if __name__ == '__main__':
    try:
        sys.stdout.buffer.write(decode(sys.stdin.buffer.read()))
    except ValueError:
        raise SystemExit(1) from None
