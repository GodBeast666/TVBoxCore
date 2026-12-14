import io
import json
import unittest
from unittest.mock import Mock, patch
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlsplit

from source_cancellation import AnalysisCancelled
from source_pan115_preflight import Pan115Error, Pan115Preflight, Pan115Video, pan115_share_link


class Pan115PreflightTests(unittest.TestCase):
    def adapter(self):
        with patch('source_pan115_preflight.CloudCache') as cache:
            cache.return_value.load.return_value = [dict(name=name, value='fixture-secret', domain='.115.com',
                                                          path='/', expires=-1) for name in ('UID', 'CID', 'SEID')]
            adapter = Pan115Preflight(None, Mock())
        adapter.opener = Mock()
        return adapter

    def test_share_parser_does_not_accept_foreign_or_conflicting_links(self):
        url = 'https://115.com/s/fixture?password=x123#'
        self.assertEqual(pan115_share_link(url), {'share_code': 'fixture', 'receive_code': 'x123'})
        self.assertEqual(pan115_share_link(url.replace('115.com', '115cdn.com')),
                         {'share_code': 'fixture', 'receive_code': 'x123'})
        for value in (url.replace('115.com', '115.com.example.test'), url.replace('https:', 'http:'),
                      url.replace('#', '&receive_code=other'), 'https://115.com/login'):
            self.assertIsNone(pan115_share_link(value))

    def test_preflight_uses_exact_endpoints_and_redacts_identifiers(self):
        adapter = self.adapter()
        documents = [{'state': True, 'data': {'user_id': 1234}}, {'state': True, 'data': []},
                     {'state': True, 'data': {'list': [{'fid': 'private-id', 'n': 'private.mp4'},
                                                      {'cid': 'private-folder', 'n': 'folder'}]}}]
        adapter.opener.open.side_effect = [io.BytesIO(json.dumps(d).encode()) for d in documents]
        link = {'share_code': 'fixture', 'receive_code': 'pw123'}
        result = [adapter.account(), adapter.root(), adapter.share(link)]
        self.assertFalse(result[1]['has_entries'])
        self.assertEqual(result[2], {'stage': 'share', 'outcome': 'ok', 'entries_on_first_page': 2,
                                     'videos_on_first_page': 1})
        sent = [c.args[0] for c in adapter.opener.open.call_args_list]
        self.assertEqual([urlsplit(r.full_url).hostname for r in sent],
                         ['my.115.com', 'webapi.115.com', 'webapi.115.com'])
        self.assertIn('SEID=fixture-secret', sent[-1].get_header('Cookie'))
        self.assertEqual(parse_qs(urlsplit(sent[-1].full_url).query)['receive_code'], ['pw123'])
        for private in ('1234', 'private', 'fixture', 'pw123'):
            self.assertNotIn(private, json.dumps(result))

    def test_missing_credential_and_redirect_fail_closed(self):
        adapter = self.adapter()
        original = adapter.rows
        adapter.rows = original[:1]
        with self.assertRaises(Pan115Error) as result:
            adapter.root()
        self.assertEqual(result.exception.summary['outcome'], 'missing_cookie')
        adapter.opener.open.assert_not_called()
        adapter.rows = original
        adapter.opener.open.side_effect = HTTPError('https://webapi.115.com/files', 302, '', {}, None)
        with self.assertRaises(Pan115Error) as result:
            adapter.root()
        self.assertEqual(result.exception.summary, {'stage': 'root', 'outcome': 'http_error', 'http': 302})


    def test_catalog_paginates_and_retains_exact_file_id_for_same_names(self):
        adapter = self.adapter()
        adapter._get = Mock(side_effect=[
            {'data': {'list': [{'fid': '111', 'n': '同名.mp4', 's': '10'}], 'count': '3'}},
            {'data': {'list': [{'cid': '55', 'n': '子目录'}, {'fid': '140', 'n': '文档.txt'}], 'count': 3}},
            {'data': {'list': [{'fid': 112, 'n': '同名.mp4', 's': 11}], 'count': 1}},
        ])
        link = {'share_code': 'fixture', 'receive_code': ''}
        self.assertEqual(adapter.share_catalog(link), [Pan115Video('111', ('同名.mp4',), 10),
                                                       Pan115Video('112', ('子目录', '同名.mp4'), 11)])
        self.assertEqual([(call.args[1]['cid'], call.args[1]['offset']) for call in adapter._get.call_args_list],
                         [('0', 0), ('0', 1), ('55', 0)])

    def test_catalog_rejects_partial_pages_duplicate_rows_and_cycles(self):
        entry = {'fid': '111', 'n': 'video.mp4'}
        folder = {'cid': '55', 'n': 'folder'}
        for pages, outcome in (([([entry], 2), ([], 2)], 'incomplete_catalog'),
                               ([([entry], 2), ([entry], 2)], 'duplicate_entry'),
                               ([([entry], 2), ([{'fid': '222', 'n': 'other.mp4'}], 3)], 'catalog_changed'),
                               ([([folder], 1), ([folder], 1)], 'duplicate_entry')):
            with self.subTest(outcome=outcome):
                adapter = self.adapter()
                adapter._share_page = Mock(side_effect=pages)
                with self.assertRaises(Pan115Error) as result:
                    adapter.share_catalog({})
                self.assertEqual(result.exception.summary['outcome'], outcome)

    def test_catalog_enforces_request_budget_and_cancellation(self):
        adapter = self.adapter()
        adapter._share_page = Mock(return_value=([{'cid': '55', 'n': 'folder'}], 1))
        with patch('source_pan115_preflight.MAX_REQUESTS', 1), self.assertRaises(Pan115Error) as result:
            adapter.share_catalog({})
        self.assertEqual(result.exception.summary['outcome'], 'catalog_limit')
        adapter._share_page.assert_called_once()
        adapter._share_page.reset_mock()
        adapter.check_cancel.side_effect = AnalysisCancelled
        with self.assertRaises(AnalysisCancelled):
            adapter.share_catalog({})
        adapter._share_page.assert_not_called()
