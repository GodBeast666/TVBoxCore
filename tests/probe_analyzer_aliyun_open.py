import base64
import hashlib
import io
import json
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from source_aliyun_open import BASE, DOWNLOAD, DRIVE, FILE, PAIR, TOKEN, AliyunOpen
from source_aliyun_original import AliyunOriginalError


def grant():
    return {'access_token': 'access-fixture', 'refresh_token': 'refresh-fixture', 'expires_in': 7200,
            'token_type': 'Bearer'}


def local_record():
    return {'kind': 'open', 'subject': 'owner', 'app_id': 'app1', 'access_token': 'access-fixture',
            'refresh_token': 'old-fixture', 'expires_at': 999}


def identity():
    return {'user_id': 'owner', 'resource_drive_id': 'drive1'}


class AliyunOpenTests(unittest.TestCase):
    def adapter(self):
        return AliyunOpen(Path('fixture'), lambda: None, clock=lambda: 1000)

    def test_qr_pairing_binds_code_to_local_verifier(self):
        adapter = self.adapter()
        adapter.call = Mock(side_effect=[{'sid': 'sid1', 'qrCodeUrl': 'https://www.alipan.com/authorize'},
                                         {'status': 'WaitLogin'}, {'status': 'ScanSuccess'},
                                         {'status': 'LoginSuccess', 'authCode': 'auth-fixture'}, grant()])
        pair = adapter.start_pairing('app1')
        self.assertEqual(adapter.poll('app1', pair), ('WaitLogin', None))
        self.assertEqual(adapter.poll('app1', pair), ('ScanSuccess', None))
        state, data = adapter.poll('app1', pair)
        self.assertEqual((state, data['expires_at']), ('LoginSuccess', 8200))
        challenge = base64.urlsafe_b64encode(hashlib.sha256(pair.verifier.encode()).digest()).decode().rstrip('=')
        self.assertEqual(adapter.call.call_args_list[0].args, (PAIR, {'client_id': 'app1',
                         'scopes': ['user:base', 'file:all:read'], 'code_challenge': challenge, 'code_challenge_method': 'S256'}))
        self.assertEqual(adapter.call.call_args.args, (TOKEN, {'client_id': 'app1', 'code': 'auth-fixture',
                         'grant_type': 'authorization_code', 'code_verifier': pair.verifier}))

    def test_rejects_foreign_qr_without_polling_or_saving(self):
        adapter = self.adapter()
        adapter.call = Mock(return_value={'sid': 'sid1', 'qrCodeUrl': 'https://www.alipan.com.evil/authorize'})
        with self.assertRaises(AliyunOriginalError):
            adapter.start_pairing('app1')
        adapter.call.assert_called_once()

    def test_access_token_only_targets_fixed_open_platform_paths(self):
        adapter = self.adapter()
        adapter.transport = Mock()
        adapter.transport.open.return_value = io.BytesIO(json.dumps(identity()).encode())
        self.assertEqual(adapter.call(DRIVE, access='fixture'), identity())
        request = adapter.transport.open.call_args.args[0]
        self.assertEqual(request.full_url, BASE + DRIVE)
        self.assertEqual(request.get_header('Authorization'), 'Bearer fixture')
        with self.assertRaises(AliyunOriginalError):
            adapter.call(PAIR, access='fixture')
        with self.assertRaises(ValueError):
            adapter.call('https://outside.invalid/', access='fixture')
        adapter.transport.open.assert_called_once()

    def test_same_account_refresh_replaces_cached_token(self):
        adapter = self.adapter()
        adapter.call = Mock(side_effect=[grant(), identity()])
        adapter.load = Mock(return_value=local_record())
        with patch('source_aliyun_open.CloudCache._write') as save:
            self.assertEqual(adapter.saved_identity('owner'), ('access-fixture', identity()))
        doc = save.call_args.args[1]
        self.assertEqual(doc['refresh_token'], 'refresh-fixture')
        self.assertEqual(doc['subject'], 'owner')
        self.assertEqual(adapter.call.call_args_list[0].args[1]['refresh_token'], 'old-fixture')

    def test_wrong_account_or_disk_never_replaces_authorization(self):
        adapter = self.adapter()
        adapter.call = Mock(return_value=identity())
        with patch('source_aliyun_open.CloudCache._write') as write:
            for subject, drive in (('other', 'drive1'), ('owner', 'different')):
                with self.assertRaises(AliyunOriginalError):
                    adapter.save('app1', adapter.token_fields(grant()), expected_subject=subject, expected_drive=drive)
            write.assert_not_called()

    def test_binds_managed_folder_exact_copy_and_size_before_signing(self):
        parent = {'file_id': 'folder1', 'name': 'TVbox-Core', 'drive_id': 'drive1', 'parent_file_id': 'root', 'type': 'folder'}
        detail = {'file_id': 'copy1', 'drive_id': 'drive1', 'parent_file_id': 'folder1', 'type': 'file', 'size': 4096}
        endpoint = 'https://dl1.aliyundrive.cloud/clip?sig=fixture'
        adapter = self.adapter()
        adapter.call = Mock(side_effect=[parent, detail, {'url': endpoint, 'method': 'GET'}])
        source = adapter.sign('fixture', 'drive1', 'folder1', 'copy1', 4096)
        self.assertEqual(source.size, 4096)
        self.assertEqual(source[0], endpoint)
        self.assertNotIn('Authorization', source[1])
        self.assertEqual([call.args[0] for call in adapter.call.call_args_list], [FILE, FILE, DOWNLOAD])
        adapter.call = Mock(side_effect=[parent, {**detail, 'parent_file_id': 'foreign'}])
        with self.assertRaises(AliyunOriginalError):
            adapter.sign('fixture', 'drive1', 'folder1', 'copy1', 4096)
        self.assertEqual(adapter.call.call_count, 2)

    def test_missing_open_cache_does_not_read_web_session(self):
        adapter = self.adapter()
        with (patch('source_aliyun_open.CloudCache._read_payload', return_value=None) as load,
              patch.object(adapter.cache, 'load_aliyun') as web):
            with self.assertRaises(AliyunOriginalError):
                adapter.load()
            self.assertEqual(load.call_args.args[1].name, 'aliyun.open-session.dpapi')
            web.assert_not_called()


class AliyunOpenDialogTests(unittest.TestCase):
    class Timer:
        now = 0
        ended = False

        def is_set(self):
            return self.ended

        def wait(self, _):
            self.now += 1

    def test_manual_submit_uses_official_poll_and_saves_only_matching_account(self):
        from contextlib import nullcontext
        from threading import Event
        from source_aliyun_open import Pairing, pair_in_dialog

        refresh, submit, stop = Event(), Event(), self.Timer()
        adapter = Mock()
        adapter.start_pairing.return_value = Pairing('sid', 'verifier', 'https://www.alipan.com/oauth')
        token = {'access_token': 'fixture'}
        adapter.poll.side_effect = [('ScanSuccess', None), ('LoginSuccess', token)]
        events = []

        def emit(phase, key, detail):
            events.append((phase, key, detail, stop.now))
            if phase == 'qr':
                submit.set()

        with (patch('source_aliyun_original.aliyun_account', return_value=nullcontext((None, 'owner', 'drive1'))),
              patch('source_aliyun_open.transfer_lock', return_value=nullcontext())):
            self.assertTrue(pair_in_dialog(adapter, 'app1', refresh, submit, stop, emit,
                                            clock=lambda: stop.now, render=lambda _: b'png'))
        self.assertEqual([ev[0] for ev in events], ['open_opening', 'qr', 'hint', 'submission_pending',
                                                   'submission_pending', 'hint', 'open_saved'])
        self.assertGreaterEqual(events[-1][-1], 6)
        adapter.save.assert_called_once_with('app1', token, expected_subject='owner', expected_drive='drive1')

    def test_expired_qr_can_refresh_without_saving_rejected_grant(self):
        from contextlib import nullcontext
        from threading import Event
        from source_aliyun_open import AliyunPairExpired, Pairing, pair_in_dialog

        refresh, submit, stop = Event(), Event(), self.Timer()
        adapter = Mock()
        adapter.start_pairing.side_effect = [Pairing('first', 'a', 'https://www.alipan.com/a'),
                                            Pairing('second', 'b', 'https://www.alipan.com/b')]
        adapter.poll.side_effect = AliyunPairExpired()
        phases = []

        def emit(phase, _key, _detail):
            phases.append(phase)
            if phase == 'qr_expired':
                refresh.set()
            if phases.count('qr') == 2:
                stop.ended = True

        with patch('source_aliyun_original.aliyun_account', return_value=nullcontext((None, 'owner', 'drive1'))):
            self.assertFalse(pair_in_dialog(adapter, 'app1', refresh, submit, stop, emit,
                                             clock=lambda: stop.now, render=lambda _: b'png'))
        self.assertIn('qr_expired', phases)
        self.assertEqual(adapter.start_pairing.call_count, 2)
        adapter.save.assert_not_called()

    def test_read_only_verifier_reads_real_range_requests_through_relay(self):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        from threading import Thread
        from audit_aliyun_open import verify_existing
        from source_aliyun_original import AliyunOriginalSource

        payload = b'\x00\x00\x00\x20ftyp' + b'z' * 8184
        seen = []

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                range_header = self.headers.get('Range')
                referer = self.headers.get('Referer')
                seen.append((range_header, referer, self.headers.get('Authorization')))
                if not referer:
                    self.send_error(403)
                    return
                start, end = map(int, range_header.removeprefix('bytes=').split('-'))
                self.send_response(206)
                self.send_header('Content-Range', f'bytes {start}-{end}/{len(payload)}')
                self.send_header('Content-Type', 'video/mp4')
                self.send_header('Content-Length', str(end - start + 1))
                self.end_headers()
                self.wfile.write(payload[start:end + 1])

        with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as upstream:
            thread = Thread(target=upstream.serve_forever, daemon=True, kwargs={'poll_interval': .05})
            thread.start()
            url = f'http://127.0.0.1:{upstream.server_port}/fixture.mp4'
            ref = 'https://www.alipan.com/'
            adapter = Mock()
            adapter.existing_copy.return_value = AliyunOriginalSource(url, {'Referer': ref}, len(payload))
            try:
                with (patch('source_aliyun_original.aliyun_original_url', lambda target: target == url),
                      patch('audit_aliyun_open.aliyun_original_url', lambda target: target == url)):
                    result = verify_existing(adapter)
            finally:
                upstream.shutdown()
                thread.join()
        self.assertEqual(result, {'stage': 'verify_existing', 'outcome': 'ok', 'size_bytes': 8192,
                                  'delivery': 'relay', 'ranges_verified': 2, 'player_launched': False})
        self.assertEqual(seen, [('bytes=0-1023', None, None), ('bytes=0-1023', ref, None),
                                ('bytes=4096-5119', ref, None)])
