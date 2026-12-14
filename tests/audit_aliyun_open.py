"""Pair a registered Aliyun Open app, or verify the already registered original copy."""

import argparse
import json
import time

from source_aliyun_open import AliyunOpen
from source_aliyun_original import AliyunOriginalError, aliyun_account, aliyun_original_url, verify_original
from source_analyzer_settings import absolutize_settings, read_settings
from source_cloud_transfer import TransferError, transfer_lock
from source_playback import PlaybackRelay


def authorize(adapter, app_id):
    try:
        import qrcode
    except ImportError:
        raise AliyunOriginalError('请先安装分析工具的 qrcode 依赖。') from None
    with aliyun_account(adapter.cache, adapter.check_cancel) as auth:
        _, subject, drive = auth
    pair = adapter.start_pairing(app_id)
    code = qrcode.QRCode(border=4)
    code.add_data(pair.url)
    code.print_ascii(tty=False)
    print('请用阿里云盘 App 扫码，核对应用名称后确认只读授权；本窗口会自动检测。', flush=True)
    expires, last_state = time.monotonic() + 180, None
    while time.monotonic() < expires:
        state, token = adapter.poll(app_id, pair)
        if state == 'ScanSuccess' and state != last_state:
            print('已检测到扫码，等待手机确认。', flush=True)
        if token is not None:
            with transfer_lock(adapter.cache, 'aliyun-open'):
                adapter.save(app_id, token, expected_subject=subject, expected_drive=drive)
            return {'stage': 'authorize', 'outcome': 'saved'}
        last_state = state
        time.sleep(3)
    raise AliyunOriginalError('阿里云盘开放授权等待超时。')


def verify_existing(adapter):
    source = adapter.existing_copy()
    url, headers = source
    try:
        verify_original(url, {}, source.size, adapter.check_cancel)
        delivery = 'direct'
    except AliyunOriginalError:
        relay = PlaybackRelay()
        try:
            local = relay.register(url, headers, scope=aliyun_original_url)
            verify_original(local, {}, source.size, adapter.check_cancel, scoped=False)
            delivery = 'relay'
        finally:
            relay.close()
    return {'stage': 'verify_existing', 'outcome': 'ok', 'size_bytes': source.size,
            'delivery': delivery, 'ranges_verified': 2, 'player_launched': False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--authorize', metavar='APP_ID', help='your approved Aliyun Open Platform app ID')
    mode.add_argument('--verify-existing', action='store_true', help='verify the existing registered copy without modifying cloud files')
    args = parser.parse_args()
    settings = absolutize_settings(read_settings())
    adapter = AliyunOpen(settings['advanced']['cloud_cache_dir'], lambda: None)
    try:
        outcome = authorize(adapter, args.authorize) if args.authorize else verify_existing(adapter)
    except (AliyunOriginalError, TransferError) as error:
        print(json.dumps({'outcome': 'failed', 'reason': str(error), 'player_launched': False}, ensure_ascii=False))
        return 1
    except KeyboardInterrupt:
        print(json.dumps({'outcome': 'cancelled', 'player_launched': False}))
        return 130
    print(json.dumps(outcome, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
