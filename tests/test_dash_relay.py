"""Offline DASH single-file relay checks, including range and credential scope."""
import io
import unittest
import xml.etree.ElementTree as ET
from urllib.request import Request, urlopen

from source_playback import PlaybackRelay
from audit_analyzer_playback import probe_dash_tracks

NS = '{urn:mpeg:dash:schema:mpd:2011}'
MPD = b'''<MPD xmlns="urn:mpeg:dash:schema:mpd:2011"><Period>
  <AdaptationSet mimeType="video/mp4"><Representation id="video">
    <BaseURL>https://media.example/video.mp4?sig=private</BaseURL>
    <SegmentBase indexRange="10-19"><Initialization range="0-9"/></SegmentBase>
  </Representation></AdaptationSet>
  <AdaptationSet mimeType="audio/mp4"><Representation id="audio">
    <BaseURL>https://manifest.example/audio.m4a</BaseURL>
    <SegmentBase indexRange="20-29"><Initialization range="0-19"/></SegmentBase>
  </Representation></AdaptationSet>
  <AdaptationSet><SegmentTemplate media="$Number$.m4s"/><Representation id="template">
    <BaseURL>https://media.example/root/</BaseURL>
  </Representation></AdaptationSet>
</Period></MPD>'''


class DashRelayTest(unittest.TestCase):
    def test_typed_manifest_routes_ranges_and_headers(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        calls = []

        def fetch(url, headers, byte_range, head, scope):
            calls.append((url, headers, byte_range))
            if url.endswith('/manifest.mpd'):
                return 200, {'content-type': 'application/dash+xml'}, io.BytesIO(MPD), url
            return 206, {'content-type': 'video/mp4', 'content-range': 'bytes 10-19/100',
                         'content-length': '10'}, io.BytesIO(b'0123456789'), url

        relay.remote_response = fetch
        url = relay.register('https://manifest.example/manifest.mpd',
                             {'Authorization': 'fixture', 'Referer': 'https://manifest.example/', 'User-Agent': 'fixture'})
        with urlopen(url, timeout=3) as response:
            data = response.read()
            self.assertEqual(int(response.headers['Content-Length']), len(data))
        self.assertNotIn(b'private', data)
        reps = {r.attrib['id']: r for r in ET.fromstring(data).iter(NS + 'Representation')}
        self.assertEqual(reps['template'].findtext(NS + 'BaseURL'), 'https://media.example/root/')
        self.assertEqual(reps['video'].find(NS + 'SegmentBase').get('indexRange'), '10-19')
        for name in ('video', 'audio'):
            target = reps[name].findtext(NS + 'BaseURL')
            self.assertTrue(target.startswith(f'http://127.0.0.1:{relay.port}/stream/'))
            with urlopen(Request(target, headers={'Range': 'bytes=10-19'}), timeout=3) as response:
                self.assertEqual(response.status, 206)
                self.assertEqual(response.headers['Content-Range'], 'bytes 10-19/100')
                self.assertEqual(response.read(), b'0123456789')
        self.assertNotIn('Authorization', calls[1][1])
        self.assertEqual(calls[2][1]['Authorization'], 'fixture')
        self.assertEqual([call[2] for call in calls], ['', 'bytes=10-19', 'bytes=10-19'])

    def test_probe_verifies_each_track_and_index(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        base = 'https://manifest.example/manifest.mpd'
        manifest = relay.dash_segment_base(MPD, base, {}, ('https','manifest.example',443), None)

        def fetch(url, headers, byte_range, head, scope):
            lo, hi = map(int, byte_range.removeprefix('bytes=').split('-'))
            box = b'ftyp' if lo == 0 else b'sidx'
            data = (hi - lo + 1).to_bytes(4, 'big') + box + bytes(hi - lo - 7)
            return 206, {'content-range': f'bytes {lo}-{hi}/100', 'content-length': str(len(data))}, io.BytesIO(data), url

        relay.remote_response = fetch
        tracks = probe_dash_tracks(relay, manifest, lambda: None)
        self.assertEqual([(t['kind'], t['phase'], t['verified']) for t in tracks],
                         [('video','init',True), ('video','index',True), ('audio','init',True), ('audio','index',True)])

    def test_local_and_entity_targets_unchanged(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        base = 'https://manifest.example/manifest.mpd'
        for data in (MPD.replace(b'https://media.example/video.mp4?sig=private', b'http://127.0.0.1:1234/x')
                        .replace(b'https://manifest.example/audio.m4a', b'relative.m4a'),
                     b'<!DOCTYPE MPD [<!ENTITY x "a">]>' + MPD):
            self.assertEqual(relay.dash_segment_base(data, base, {}, ('https','manifest.example',443), None), data)
        self.assertFalse(relay.routes)


if __name__ == '__main__':
    unittest.main()
