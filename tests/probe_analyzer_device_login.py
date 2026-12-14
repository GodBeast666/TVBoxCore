import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import Mock

from source_cloud_login import (DEVICE_GRANT, DEVICE_PROVIDERS, CloudCache, DeviceLogin,
                                process_cloud_queue, wait_for_device_save)


SESSION = {'access_token': 'test-access-token', 'refresh_token': 'test-refresh-token', 'subject': 'account-1'}


class FakeClock:
    def __init__(self):
        self.now = 0
        self.stop = False

    def is_set(self):
        return self.stop

    def set(self):
        self.stop = True

    def wait(self, _):
        self.now += 1
        if self.now >= 30:
            raise AssertionError('mock device loop did not complete')


class DeviceLoginTests(unittest.TestCase):
    def test_device_configuration_binds_qr_and_poll_to_each_official_origin(self):
        for key, (origin, client, scope) in DEVICE_PROVIDERS.items():
            with self.subTest(key=key):
                route = {'guangya': 'https://account.guangyapan.com/__/auth/device/',
                         'thunder': 'https://i.xunlei.com/center/account/personal/qrcode-login/'}[key]
                uri = route + '?user_code=fixture'
                request = Mock(side_effect=[(200, {'device_code': 'device-fixture', 'interval': 2, 'expires_in': 120,
                                                   'verification_uri_complete': uri,
                                                   'short_uri_complete': origin + '/api/v1/reurl?action=fixture'}),
                                            (400, {'error': 'authorization_pending'})])
                flow = DeviceLogin(key, request)
                self.assertEqual(flow.begin(), ('device-fixture', uri, 2, 120))
                self.assertEqual(flow.token(DEVICE_GRANT, device_code='device-fixture'), ('authorization_pending', None))
                request.assert_any_call('POST', origin + '/v1/auth/device/code', key,
                                        body={'client_id': client, 'scope': scope})
                request.assert_called_with('POST', origin + '/v1/auth/token', key,
                                           body={'client_id': client, 'grant_type': DEVICE_GRANT, 'device_code': 'device-fixture'})
                request.side_effect = None
                request.return_value = (200, {'device_code': 'device-fixture', 'expires_in': 120,
                                              'verification_uri_complete': 'https://example.com/__/auth/device/'})
                with self.assertRaises(RuntimeError):
                    flow.begin()

    def test_thunder_does_not_render_the_404_route_even_with_an_official_short_link(self):
        origin = 'https://xluser-ssl.xunlei.com'
        request = Mock(return_value=(200, {'device_code': 'device-fixture', 'expires_in': 120,
                                           'short_uri_complete': origin + '/api/v1/reurl?code=fixture',
                                           'verification_uri_complete': origin + '/__/auth/device/?user_code=fixture'}))
        with self.assertRaises(RuntimeError):
            DeviceLogin('thunder', request).begin()

    def test_restore_refresh_rejects_different_account(self):
        for reply, expected, new_session in [('account-1', True, {**SESSION, 'access_token': 'new-access-token'}),
                                             ('another', False, None)]:
            request = Mock(side_effect=[(401, {}), (200, {'access_token': 'new-access-token'}),
                                        (200, {'sub': reply})])
            flow = DeviceLogin('thunder', request)
            self.assertEqual(flow.restore(SESSION, threading.Event()), (expected, new_session))
            request.assert_called_with('GET', flow.origin + '/v1/user/me', 'thunder', bearer='new-access-token')

    def test_submit_respects_poll_interval_and_save_waits_for_account(self):
        refresh, submit, clock = threading.Event(), threading.Event(), FakeClock()
        flow, cache = Mock(), Mock()
        flow.begin.return_value = ('device-fixture', 'url', 2, 10)
        flow.token.side_effect = [('authorization_pending', None), ('ok', SESSION)]
        flow.identity.side_effect = [(None, None), (True, SESSION)]
        events = []

        def emit(phase, key, detail):
            events.append((phase, clock.now))
            if phase == 'qr':
                submit.set()
            cache.save_device.assert_not_called()

        self.assertTrue(wait_for_device_save('guangya', cache, flow, refresh, submit, clock, emit,
                                             render=lambda _: b'png', clock=lambda: clock.now))
        self.assertIn(('submission_pending', 0), events)
        self.assertIn(('submission_pending', 4), events)
        self.assertEqual(flow.token.call_count, 2)
        cache.save_device.assert_called_once_with('guangya', SESSION)

    def test_expired_qr_can_refresh_and_cancel_without_saving(self):
        refresh, submit, clock = threading.Event(), threading.Event(), FakeClock()
        flow, cache = Mock(), Mock()
        flow.begin.side_effect = [('old', 'url1', 2, 1), ('new', 'url2', 2, 10)]

        def emit(phase, key, detail):
            if phase == 'qr_expired':
                refresh.set()
            elif detail == b'url2':
                clock.set()

        self.assertFalse(wait_for_device_save('thunder', cache, flow, refresh, submit, clock, emit,
                                              render=str.encode, clock=lambda: clock.now))
        self.assertEqual(flow.begin.call_count, 2)
        flow.token.assert_not_called()
        cache.save_device.assert_not_called()

    def test_queue_advances_only_after_verified_save(self):
        cache, emit, verify, verify_device = Mock(), Mock(), Mock(), Mock()
        cache.load_session.side_effect = [SESSION, None]
        verify_device.return_value = (True, SESSION)
        scan = Mock(return_value=False)
        self.assertFalse(process_cloud_queue(('guangya', 'thunder'), cache, threading.Event(), emit,
                                             verify, scan, check_existing=True, verify_device=verify_device))
        scan.assert_called_once_with('thunder')
        verify.assert_not_called()
        self.assertEqual([call.args[:2] for call in emit.call_args_list],
                         [('hint', 'guangya'), ('verified', 'guangya'), ('opening', 'thunder')])

        cache.reset_mock()
        emit.reset_mock()
        scan.side_effect = RuntimeError('write failed')
        with self.assertRaisesRegex(RuntimeError, 'write failed'):
            process_cloud_queue(('guangya', 'thunder'), cache, threading.Event(), emit,
                                verify, scan, check_existing=False)
        emit.assert_called_once()

    @unittest.skipUnless(sys.platform == 'win32', 'requires Windows DPAPI')
    def test_device_cache_cross_process_and_separate_from_cookie_path(self):
        with tempfile.TemporaryDirectory() as folder:
            cache = CloudCache(folder)
            for key in DEVICE_PROVIDERS:
                with self.assertRaises(ValueError):
                    cache.save_device(key, {'access_token': 'unconfirmed-token'})
                cache.save_device(key, SESSION)
                self.assertNotIn(SESSION['access_token'].encode(), cache.session_path(key).read_bytes())
                self.assertFalse(cache.path(key).exists())
                self.assertEqual(cache.load(key), [])
            subprocess.run([sys.executable, '-c',
                            'from source_cloud_login import CloudCache; import sys; '
                            'cache = CloudCache(sys.argv[1]); '
                            'assert cache.load_session("guangya") == cache.load_session("thunder"); '
                            'assert cache.load_session("thunder")["subject"] == "account-1"', folder],
                           cwd=Path(__file__).parent, check=True, timeout=10)
            cache.delete('thunder')
            self.assertIsNone(cache.load_session('thunder'))
            self.assertEqual(cache.load_session('guangya'), SESSION)


if __name__ == '__main__':
    unittest.main()
