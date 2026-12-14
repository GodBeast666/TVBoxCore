"""Benchmark preparing an already pinned JAR, without HTTP or user cache writes."""
import argparse
import hashlib
import json
from email.message import Message
from pathlib import Path
import statistics
import tempfile
import time
from unittest.mock import patch
import source_inventory as inv


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('jar', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    data = args.jar.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    pin = hashlib.md5(data, usedforsecurity=False).hexdigest()
    url = 'https://bench.invalid/sample.jar'
    channel = inv.Channel((), url, {'key':'bench','api':'csp_Bench','type':3}, url+';md5;'+pin)
    samples = []
    with tempfile.TemporaryDirectory() as temp, patch.object(inv,'http_input',side_effect=AssertionError('unexpected network')):
        cache, output = Path(temp)/'cache', Path(temp)/'work'
        output.mkdir()
        stored = inv.store_http_carrier(url, inv.HttpInput(url,data,200,Message()), sha, cache)
        for i in range(16):
            info = {}
            t = time.perf_counter_ns()
            path, _ = inv.prepare_jar(channel, '', output, 1, info, cache)
            elapsed = (time.perf_counter_ns()-t)/1e6
            assert path.read_bytes()==data and info['SHA256']==sha and info['声明 MD5 一致']
            if i:
                samples.append(round(elapsed,3))
        stored.path.write_bytes(data[:-1]+bytes([data[-1]^1]))
        try:
            inv.prepare_jar(channel, '', output, 1, {}, cache)
        except AssertionError as error:
            assert str(error)=='unexpected network'
        else:
            raise AssertionError('corrupt pinned JAR reused')
    result=dict(sha256=sha, size=len(data), warm_ms=samples, median_ms=statistics.median(samples))
    args.output.write_text(json.dumps(result,indent=2),encoding='utf8'); print(result)


if __name__=='__main__':
    main()
