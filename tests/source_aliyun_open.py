"""Aliyun Open Platform: own-app QR/PKCE pairing and read-only original signing."""

import base64
import hashlib
import json
import re
import secrets
import time
from dataclasses import dataclass, field
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_aliyun_original import AliyunOriginalError, AliyunOriginalSource, aliyun_original_url, valid_id
from source_cloud_login import ALIYUN_ORIGIN, CloudCache
from source_cloud_transfer import FOLDER, NoRedirect, transfer_lock


BASE = 'https://openapi.alipan.com'
PAIR = '/oauth/authorize/qrcode'
TOKEN = '/oauth/access_token'
DRIVE = '/adrive/v1.0/user/getDriveInfo'
FILE = '/adrive/v1.0/openFile/get'
DOWNLOAD = '/adrive/v1.0/openFile/getDownloadUrl'
SCOPES = ['user:base', 'file:all:read']


def opaque(value):
    return isinstance(value, str) and re.fullmatch(r'[!-~]{1,8192}', value) is not None


@dataclass(frozen=True)
class Pairing:
    sid: str = field(repr=False)
    verifier: str = field(repr=False)
    url: str = field(repr=False)


class AliyunOpen:
    def __init__(self, directory, check_cancel, *, clock=time.time):
        self.cache = CloudCache(directory)
        self.path = self.cache.aliyun_open_path()
        self.check_cancel, self.clock = check_cancel, clock
        self.transport = build_opener(ProxyHandler({}), NoRedirect())

    def call(self, path, payload=None, *, access=None):
        status = re.fullmatch(r'/oauth/qrcode/[A-Za-z0-9_-]{1,128}/status', path)
        if not status and path not in (PAIR, TOKEN, DRIVE, FILE, DOWNLOAD):
            raise ValueError('unsupported Aliyun Open endpoint')
        self.check_cancel()
        headers = {'Accept': 'application/json'}
        if access is not None:
            if path not in (DRIVE, FILE, DOWNLOAD) or not opaque(access):
                raise AliyunOriginalError('阿里云盘开放授权格式无效。')
            headers['Authorization'] = 'Bearer ' + access
        if not status:
            headers['Content-Type'] = 'application/json'
        request = Request(BASE + path, data=None if status else json.dumps(payload or {}).encode(), headers=headers)
        stage = '扫码状态' if status else {PAIR: '生成二维码', TOKEN: '获取授权', DRIVE: '核对账号',
                                            FILE: '核对转存文件', DOWNLOAD: '签发原文件地址'}[path]
        try:
            with self.transport.open(request, timeout=8) as response:
                raw = response.read(1048577)
        except HTTPError as error:
            error.close()
            raise AliyunOriginalError(f'阿里云盘开放平台{stage}返回 HTTP {error.code}。') from None
        except (OSError, HTTPException):
            raise AliyunOriginalError(f'阿里云盘开放平台{stage}请求失败。') from None
        if len(raw) > 1048576:
            raise AliyunOriginalError(f'阿里云盘开放平台{stage}响应过大。')
        try:
            document = json.loads(raw)
        except (ValueError, RecursionError):
            raise AliyunOriginalError(f'阿里云盘开放平台{stage}响应无效。') from None
        if not isinstance(document, dict) or document.get('code') or document.get('error'):
            raise AliyunOriginalError(f'阿里云盘开放平台未确认{stage}成功。')
        return document

    def start_pairing(self, app_id):
        if not valid_id(app_id):
            raise AliyunOriginalError('需要自己在阿里云盘开放平台获批的应用 App ID。')
        verifier = secrets.token_urlsafe(48)
        challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode('ascii')).digest()).decode('ascii').rstrip('=')
        data = self.call(PAIR, {'client_id': app_id, 'scopes': SCOPES, 'code_challenge': challenge,
                                'code_challenge_method': 'S256'})
        sid, url = data.get('sid'), data.get('qrCodeUrl')
        try:
            parts = urlsplit(url) if opaque(url) else None
            host = parts.hostname if parts else ''
            trusted = (parts and parts.scheme == 'https' and parts.port in (None, 443) and parts.username is None
                       and (host == 'alipan.com' or bool(re.fullmatch(r'(?:[a-z0-9-]+\.)+alipan\.com', host or ''))))
        except ValueError:
            trusted = False
        if not valid_id(sid) or not trusted:
            raise AliyunOriginalError('阿里云盘开放平台未返回有效的官方授权二维码。')
        return Pairing(sid, verifier, url)

    def poll(self, app_id, pairing):
        if not valid_id(app_id) or not valid_id(pairing.sid):
            raise AliyunOriginalError('阿里云盘开放平台扫码会话无效。')
        document = self.call(f'/oauth/qrcode/{pairing.sid}/status')
        state = document.get('status')
        if state in ('WaitLogin', 'ScanSuccess'):
            return state, None
        if state == 'QRCodeExpired':
            raise AliyunPairExpired('阿里云盘开放授权二维码已过期。')
        if state != 'LoginSuccess' or not opaque(document.get('authCode')):
            raise AliyunOriginalError('阿里云盘开放平台未返回有效的授权结果。')
        grant = self.call(TOKEN, {'client_id': app_id, 'grant_type': 'authorization_code',
                                  'code': document['authCode'], 'code_verifier': pairing.verifier})
        return state, self.token_fields(grant)

    def token_fields(self, document):
        access, refresh, ttl = (document.get(n) for n in ('access_token', 'refresh_token', 'expires_in'))
        if (not opaque(access) or not opaque(refresh) or type(ttl) not in (int, float) or not 0 < ttl <= 86400
                or str(document.get('token_type', '')).lower() != 'bearer'):
            raise AliyunOriginalError('阿里云盘开放平台授权响应无效。')
        return {'access_token': access, 'refresh_token': refresh, 'expires_at': int(self.clock() + ttl)}

    def save(self, app_id, token, *, expected_subject=None, expected_drive=None):
        identity = self.call(DRIVE, access=token['access_token'])
        subject = identity.get('user_id')
        if not valid_id(subject) or (expected_subject is not None and subject != expected_subject):
            raise AliyunOriginalError('阿里云盘开放授权账号与网页登录不同，旧授权未更改。')
        if (expected_drive is not None and expected_drive not in
                (identity.get('resource_drive_id'), identity.get('default_drive_id'))):
            raise AliyunOriginalError('阿里云盘开放授权无法读取当前资源盘，旧授权未更改。')
        record = {'v': 1, 'provider': 'aliyun', 'kind': 'open', 'app_id': app_id, 'subject': subject, **token}
        CloudCache._write(self.path, record, lambda path: CloudCache._read_payload('aliyun', path) == record)
        return record, identity

    def load(self):
        record = CloudCache._read_payload('aliyun', self.path)
        if record is None:
            raise AliyunOriginalError('未配置阿里云盘开放平台授权；网页登录缓存不能用于此接口。')
        if (record.get('kind') != 'open' or not valid_id(record.get('app_id')) or not valid_id(record.get('subject'))
                or not opaque(record.get('access_token')) or not opaque(record.get('refresh_token'))
                or type(record.get('expires_at')) is not int):
            raise AliyunOriginalError('阿里云盘开放授权缓存格式无效。')
        return record

    def saved_identity(self, expected_subject):
        record = self.load()
        if record['subject'] != expected_subject:
            raise AliyunOriginalError('阿里云盘开放授权账号与存储目录登记账号不同。')
        if record['expires_at'] <= self.clock() + 60:
            body = {'client_id': record['app_id'], 'grant_type': 'refresh_token',
                    'refresh_token': record['refresh_token']}
            grant = self.token_fields(self.call(TOKEN, body))
            record, identity = self.save(record['app_id'], grant, expected_subject=expected_subject)
        else:
            identity = self.call(DRIVE, access=record['access_token'])
        if identity.get('user_id') != expected_subject:
            raise AliyunOriginalError('阿里云盘开放平台返回了不同账号。')
        return record['access_token'], identity

    def ready(self, subject, drive):
        """Check ownership before modifying the managed workspace; return an in-memory signer."""
        with transfer_lock(self.cache, 'aliyun-open'):
            access, identity = self.saved_identity(subject)
            if drive not in (identity.get('resource_drive_id'), identity.get('default_drive_id')):
                raise AliyunOriginalError('阿里云盘开放授权未识别存放 TVbox-Core 的资源盘。')
        return lambda folder, copy, size=None: self.sign(access, drive, folder, copy, size)

    def sign(self, access, drive, folder, copy, expected_size):
        if not all(valid_id(value) for value in (drive, folder, copy)) or folder == copy:
            raise AliyunOriginalError('阿里云盘转存登记缺少有效的目录或文件 ID。')
        parent = self.call(FILE, {'drive_id': drive, 'file_id': folder}, access=access)
        if (parent.get('file_id'), parent.get('drive_id'), parent.get('parent_file_id'), parent.get('type'),
                parent.get('name')) != (folder, drive, 'root', 'folder', FOLDER):
            raise AliyunOriginalError('阿里云盘开放平台返回的目录与登记不一致。')
        payload = {'drive_id': drive, 'file_id': copy}
        detail = self.call(FILE, payload, access=access)
        size = detail.get('size')
        if ((detail.get('file_id'), detail.get('drive_id'), detail.get('parent_file_id'), detail.get('type'))
                != (copy, drive, folder, 'file') or type(size) is not int or size < 1024
                or (expected_size is not None and size != expected_size)):
            raise AliyunOriginalError('阿里云盘开放平台返回的文件与已转存原文件不一致。')
        signed = self.call(DOWNLOAD, {**payload, 'expire_sec': 7200}, access=access)
        url = signed.get('url')
        if (signed.get('method') != 'GET' or not aliyun_original_url(url)
                or ('size' in signed and signed['size'] != size)
                or ('file_id' in signed and signed['file_id'] != copy)
                or ('drive_id' in signed and signed['drive_id'] != drive)):
            raise AliyunOriginalError('阿里云盘开放平台未签发与选集匹配的受支持原文件地址。')
        return AliyunOriginalSource(url, {'Referer': ALIYUN_ORIGIN + '/'}, size)

    def existing_copy(self):
        with transfer_lock(self.cache, 'aliyun'):
            record = CloudCache._read_payload('aliyun', self.cache.directory / 'aliyun.transfer.dpapi')
            if not record or not all(valid_id(record.get(key)) for key in ('subject', 'drive', 'folder', 'copy')):
                raise AliyunOriginalError('没有可验收的阿里云盘转存登记。')
            signer = self.ready(record['subject'], record['drive'])
            return signer(record['folder'], record['copy'])


class AliyunPairExpired(AliyunOriginalError):
    pass


def pair_in_dialog(adapter, app_id, refresh, submit, stop, emit, *, clock=time.monotonic, render=None):
    """Run the Open authorization worker for the analyzer's existing QR dialog."""
    from source_aliyun_original import aliyun_account
    from source_cloud_login import device_qr_png

    render = render or device_qr_png
    key = 'aliyun'
    emit('open_opening', key, '正在核对网页缓存中的阿里云盘账号…')
    with aliyun_account(adapter.cache, adapter.check_cancel) as auth:
        _, subject, drive = auth
    pairing = None
    next_query = 0
    expires = 0
    while not stop.is_set():
        if pairing is None or refresh.is_set():
            refresh.clear()
            submit.clear()
            pairing = adapter.start_pairing(app_id)
            adapter.check_cancel()
            emit('qr', key, render(pairing.url))
            emit('hint', key, '请用阿里云盘 App 扫码，核对应用名称后确认开放平台只读授权。')
            next_query, expires = clock() + 3, clock() + 180
        now = clock()
        if pairing and now >= expires:
            pairing = False
            emit('qr_expired', key, '开放平台二维码已过期，请换一个。')
        manual = submit.is_set()
        if manual:
            submit.clear()
        if pairing and now >= next_query:
            try:
                state, token = adapter.poll(app_id, pairing)
            except AliyunPairExpired:
                pairing = False
                emit('qr_expired', key, '开放平台二维码已过期，请换一个。')
                continue
            adapter.check_cancel()
            if token is not None:
                emit('hint', key, '已收到授权，正在核对账号和资源盘…')
                with transfer_lock(adapter.cache, 'aliyun-open'):
                    adapter.check_cancel()
                    adapter.save(app_id, token, expected_subject=subject, expected_drive=drive)
                emit('open_saved', key, '开放授权已保存，正在只读验证已转存的原文件…')
                return True
            if state == 'ScanSuccess' or manual:
                emit('submission_pending', key, '等待手机确认开放平台授权；工具会继续自动检测。')
            next_query = clock() + 3
        elif pairing and manual:
            emit('submission_pending', key, '已收到提交，等待下一次官方状态查询。')
        stop.wait(0.15)
    return False
