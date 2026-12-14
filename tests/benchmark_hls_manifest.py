"""Offline HLS route-generation benchmark. No player, transfer or origin requests."""
import argparse
import json
from pathlib import Path
import statistics
import time

from source_playback import PlaybackRelay, origin


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    base = 'https://media.example/movie/index.m3u8'
    count = 3000
    text = '#EXTM3U\n' + ''.join(f'#EXTINF:2,\npart/{i}.ts?version=1\n' for i in range(count)) + '#EXT-X-ENDLIST\n'
    samples = []
    for _ in range(7):
        relay = PlaybackRelay()
        try:
            start = time.thread_time_ns()
            relay.playlist(text, base, {}, origin(base))
            samples.append(round((time.thread_time_ns() - start) / 1e6, 2))
            assert len(relay.routes) == count
        finally:
            relay.close()
    result = dict(segments=count, runs=samples, median_ms=statistics.median(samples))
    args.output.write_text(json.dumps(result, indent=2), encoding='utf8')
    print(result)


if __name__ == '__main__':
    main()
