"""Measure fresh hidden PotPlayer instances against the same local-only HLS clip."""
import argparse
import json
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import tempfile
import threading
import time

from audit_muted_potplayer import muted_playback
from source_playback import PlaybackRelay


def make_clip(directory):
    import av
    import numpy as np
    with av.open(str(directory/'entry.m3u8'), 'w', format='hls', options={
            'hls_time': '2', 'hls_list_size': '0', 'hls_segment_filename': str(directory/'s%d.ts')}) as out:
        stream = out.add_stream('libx264', rate=25)
        stream.width, stream.height, stream.pix_fmt = 160, 90, 'yuv420p'
        stream.codec_context.gop_size = 50
        for i in range(300):
            frame = av.VideoFrame.from_ndarray(np.full((90,160,3), i % 255, dtype='uint8'), format='rgb24')
            out.mux(stream.encode(frame))
        out.mux(stream.encode())


class LocalOrigin(SimpleHTTPRequestHandler):
    extensions_map = {'.ts':'video/mp2t', '.m3u8':'application/vnd.apple.mpegurl'}

    def do_GET(self):
        if self.path.endswith('.ts'):
            time.sleep(self.server.segment_delay)
        super().do_GET()

    def log_message(self, *_):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--runs', type=int, choices=range(1,11), default=4)
    parser.add_argument('--compare', action='store_true', help='alternate on-demand and early warmup')
    parser.add_argument('--segment-delay-ms', type=int, choices=range(0, 5001), metavar='0-5000', default=0)
    args = parser.parse_args()
    results = []
    with tempfile.TemporaryDirectory() as tmp:
        make_clip(Path(tmp))
        with ThreadingHTTPServer(('127.0.0.1',0), partial(LocalOrigin, directory=tmp)) as server:
            server.segment_delay = args.segment_delay_ms / 1000
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                for index in range(args.runs):
                    relay = PlaybackRelay(workers=2)
                    try:
                        url = relay.register(f'http://127.0.0.1:{server.server_port}/entry.m3u8', {})
                        warm = args.compare and index % 2 == 1
                        if warm:
                            relay.warm_entry(url)
                        result = muted_playback(relay, url, {}, lambda: None, registered=True)
                        result[1].update(early_warmup=warm, segment_delay_ms=args.segment_delay_ms)
                    finally:
                        relay.close()
                    results.append(result)
                    args.output.write_text(json.dumps(results, indent=2), encoding='utf8')
                    print(result, flush=True)
            finally:
                server.shutdown()
    return 0 if all(row[0] == 'muted_playback_verified' for row in results) else 1


if __name__ == '__main__':
    raise SystemExit(main())
