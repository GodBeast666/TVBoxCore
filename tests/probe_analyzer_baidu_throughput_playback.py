import io
import json
import unittest
from email.message import Message
from unittest.mock import Mock, patch
from urllib.error import HTTPError

from source_baidu_throughput import DeliveryRate, baidu_sustained, baidu_throughput, measure_range
from source_cancellation import AnalysisCancelled


class RangeResponse(io.BytesIO):
    def __init__(self, data, content_range, *, status=206):
        super().__init__(data)
        self.status = status
        self.headers = Message()
        self.headers['Content-Range'] = content_range


class ThroughputTests(unittest.TestCase):
    def test_range_records_exact_bytes_and_measurement(self):
        response = RangeResponse(b'x' * 600000, 'bytes 200-600199/1000000')
        opener = Mock()
        opener.open.return_value = response
        info, digest = measure_range(opener, 'https://test.invalid/private', 200, 600000, 1000000, lambda: None)
        self.assertEqual((info['outcome'], info['bytes'], info['http']), ('ok', 600000, 206))
        self.assertGreater(info['mbps'], 0)
        self.assertGreaterEqual(info['first_byte_ms'], 0)
        self.assertGreaterEqual(info['max_read_gap_ms'], 0)
        self.assertEqual(len(digest), 32)
        self.assertEqual(opener.open.call_args.args[0].get_header('Range'), 'bytes=200-600199')
        self.assertTrue(response.closed)

    def test_wrong_range_and_truncated_data_and_http_errors_do_not_pass(self):
        opener = Mock()
        url = 'https://test.invalid/private'
        for response, expected in ((RangeResponse(b'xx', 'bytes 3-4/10'), 'invalid_response'),
                                   (RangeResponse(b'x', 'bytes 2-3/10'), 'short_read'),
                                   (HTTPError(url, 403, '', None, None), 'http_error')):
            with self.subTest(expected=expected):
                opener.open.side_effect = [response]
                info, digest = measure_range(opener, url, 2, 2, 10, lambda: None)
                self.assertEqual(info['outcome'], expected)
                self.assertNotIn('mbps', info)
                self.assertIsNone(digest)
                self.assertNotIn(url, json.dumps(info))

    def test_cancel_while_reading_closes_response(self):
        response = RangeResponse(b'xxxx', 'bytes 0-3/10')
        opener = Mock()
        opener.open.return_value = response

        def check():
            if not response.closed and response.tell() > 0:
                raise AnalysisCancelled

        with self.assertRaises(AnalysisCancelled):
            measure_range(opener, 'https://test.invalid/media', 0, 4, 10, check)
        self.assertTrue(response.closed)

    def test_comparison_alternates_order_and_rejects_mismatched_bytes(self):
        class Source(tuple):
            total = 11

        source = Source(('https://test.invalid/signed', {'Cookie': 'fixture'}))
        direct, proxied, relay = Mock(), Mock(), Mock()
        relay.register.return_value = 'http://127.0.0.1:3456/private'
        with (patch('source_baidu_throughput.baidu_direct_handoff', return_value={'mode': 'direct'}),
              patch('source_baidu_throughput.build_opener', side_effect=[direct, proxied]),
              patch('source_baidu_throughput.measure_range', side_effect=[({}, d) for d in (b'a', b'a', b'b', b'c')])
              as measure):
            result = baidu_throughput(relay, source, 1, lambda: None)
        self.assertEqual(result['outcome'], 'incomplete_or_mismatch')
        self.assertEqual([sample['same_bytes'] for sample in result['samples']], [True, False])
        self.assertEqual([(call.args[0], call.args[2:5]) for call in measure.call_args_list],
                         [(direct, (0, 5, 11)), (proxied, (0, 5, 11)),
                          (proxied, (5, 5, 11)), (direct, (5, 5, 11))])
        relay.register.assert_called_once_with(*source)
        self.assertNotIn('private', json.dumps(result))

    def test_ordinary_spider_does_not_trigger_downloads(self):
        relay = Mock()
        with patch('source_baidu_throughput.build_opener') as opener:
            result = baidu_throughput(relay, ('https://d.pcs.baidu.com/media', {}), 1, lambda: None)
        self.assertEqual(result['outcome'], 'not_eligible')
        opener.assert_not_called()
        relay.register.assert_not_called()


    def test_rate_reports_lowest_full_window_including_stalls(self):
        rate = DeliveryRate()
        for second in range(5):
            rate.record(second + 0.125, 1_000_000)
        self.assertEqual(rate.summary(), {'full_seconds': 4, 'min_5s_mbps': None})
        rate.record(5.0, 0)
        self.assertEqual(rate.summary(), {'full_seconds': 5, 'min_5s_mbps': 8.0})
        rate.record(6.0, 0)
        self.assertEqual(rate.summary(), {'full_seconds': 6, 'min_5s_mbps': 6.4})
        rate.record(11.0, 250_000)
        self.assertEqual(rate.summary(), {'full_seconds': 11, 'min_5s_mbps': 0.0})

    def test_sustained_reads_one_bounded_range_from_the_midpoint(self):
        class Source(tuple):
            total = 101

        source = Source(('https://test.invalid/signed', {'Cookie': 'fixture'}))
        check = Mock()
        with (patch('source_baidu_throughput.baidu_direct_handoff', return_value={'mode': 'direct'}),
              patch('source_baidu_throughput.build_opener') as opener,
              patch('source_baidu_throughput.measure_range', return_value=({'outcome': 'ok'}, None)) as measure):
            result = baidu_sustained(source, 256, check)
        measure.assert_called_once_with(opener.return_value, source[0], 50, 51, 101, check, delivery_stats=True)
        self.assertEqual(result, {'mode': 'direct', 'total_bytes': 101, 'offset': 50,
                                  'requested_bytes': 51, 'outcome': 'ok'})
        with self.assertRaises(ValueError):
            baidu_sustained(source, 257, check)

    def test_sustained_does_not_download_if_handoff_falls_back_to_proxy(self):
        decision = {'mode': 'relay', 'reason': 'http', 'http_status': 403}
        check = Mock()
        with (patch('source_baidu_throughput.baidu_direct_handoff', return_value=decision),
              patch('source_baidu_throughput.build_opener') as opener):
            result = baidu_sustained(('https://test.invalid/signed', {}), 192, check)
        self.assertEqual(result, {'outcome': 'not_eligible', 'handoff': decision})
        opener.assert_not_called()
