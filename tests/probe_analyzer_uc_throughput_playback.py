import io
import json
import unittest
from email.message import Message
from unittest.mock import Mock, patch
from urllib.error import HTTPError

from source_cancellation import AnalysisCancelled
from source_uc_playback import UcMediaSource
from source_uc_throughput import probe_range, uc_throughput


class UcThroughputTests(unittest.TestCase):
    def test_range_requires_206_and_exact_size(self):
        opener = Mock()
        for payload, content_range, expected in ((b'xy', 'bytes 3-4/20', 20),
                                                 (b'xy', 'bytes 2-3/20', None),
                                                 (b'x', 'bytes 3-4/20', None)):
            with self.subTest(payload=payload, content_range=content_range):
                reply = io.BytesIO(payload)
                reply.status = 206
                reply.headers = Message()
                reply.headers['Content-Range'] = content_range
                opener.open.return_value = reply
                _, total = probe_range(opener, 'https://test.invalid/file', 3, 2, lambda: None)
                self.assertEqual(total, expected)
                self.assertTrue(reply.closed)

    def test_redirect_code_is_reported_without_location_and_not_followed(self):
        url = 'https://test.invalid/file'
        headers = Message()
        headers['Location'] = 'https://test.invalid/private'
        opener = Mock()
        opener.open.side_effect = HTTPError(url, 302, '', headers, None)
        result = probe_range(opener, url, 0, 512, lambda: None)
        self.assertEqual(result, ({'http': 302, 'outcome': 'redirect'}, None))
        opener.open.assert_called_once()

    def test_bare_403_does_not_prevent_authenticated_midpoint_read(self):
        url = 'https://dl-uf-sz.pds.uc.cn/signed'
        local = 'http://127.0.0.1:1234/fixture'
        source = UcMediaSource((url, {'Cookie': 'secret'}))
        relay = Mock()
        relay.register.return_value = local
        ok = {'http': 206, 'outcome': 'ok'}
        blocked = {'http': 403, 'outcome': 'http_error'}
        check = Mock()
        with (patch('source_uc_throughput.build_opener') as opener,
              patch('source_uc_throughput.probe_range', side_effect=[(ok, 2000), (blocked, None),
                                                                   (ok, 2000), (blocked, None)]) as probe,
              patch('source_uc_throughput.measure_range', return_value=(ok, None)) as measure):
            result = uc_throughput(relay, source, 192, check)
        self.assertEqual(result['outcome'], 'ok')
        self.assertEqual(result['bare_seek'], blocked)
        self.assertTrue(result['upstream_total_matches'])
        relay.register.assert_called_once_with(*source)
        self.assertEqual([(c.args[1], c.args[2], c.kwargs) for c in probe.call_args_list],
                         [(local, 0, {}), (url, 0, {}), (url, 0, {'headers': source[1]}), (url, 1000, {})])
        measure.assert_called_once_with(opener.return_value, local, 1000, 1000, 2000, check, delivery_stats=True)
        self.assertNotIn('secret', json.dumps(result))
        self.assertNotIn(url, json.dumps(result))

    def test_untrusted_source_and_cancel_do_not_make_requests(self):
        url = 'https://dl-uf-sz.pds.uc.cn/signed'
        relay, opener, check = Mock(), Mock(), Mock(side_effect=AnalysisCancelled)
        self.assertEqual(uc_throughput(relay, (url, {}), 192, check), {'outcome': 'not_eligible'})
        relay.register.assert_not_called()
        with self.assertRaises(AnalysisCancelled):
            probe_range(opener, url, 0, 512, check)
        opener.open.assert_not_called()
