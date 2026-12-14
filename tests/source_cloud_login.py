"""Isolated, opt-in cloud sessions for the Windows analyzer."""

import base64
import ctypes as c
import io
import json
import os
import re
import tempfile
import time
from collections import deque
from ctypes import wintypes as w
from pathlib import Path
from unicodedata import normalize
from urllib.parse import urlsplit


PROVIDERS = {
    'quark': ('夸克网盘', 'https://pan.quark.cn/', ('quark.cn',)),
    'uc': ('UC 网盘', 'https://drive.uc.cn/', ('uc.cn',)),
    'baidu': ('百度网盘', 'https://pan.baidu.com/', ('baidu.com',)),
    '115': ('115 网盘', 'https://115.com/', ('115.com',)),
    'aliyun': ('阿里云盘', 'https://www.alipan.com/', ('alipan.com', 'aliyundrive.com')),
    'guangya': ('光鸭云盘', 'https://www.guangyapan.com/', ('guangyapan.com',)),
    'thunder': ('迅雷云盘', 'https://pan.xunlei.com/', ('xunlei.com',)),
}
PROVIDER_ALIASES = {
    'quark': ('夸克', '夸父', '夸父智', '夸父原'),
    'uc': ('优汐', '优汐无限', '优汐智'),
    'baidu': ('百度', '百度分享', '嘟嘟', '嘟嘟无限'),
    'aliyun': ('阿里', '阿里云', 'alipan', 'aliyundrive', '阿狸', '阿狸智', '阿狸原'),
    'guangya': ('光鸭', '光鸭网盘'),
    'thunder': ('迅雷', '迅雷网盘'),
}


def _provider_label(label):
    return ''.join(normalize('NFKC', label).casefold().split())


_PROVIDER_LABELS = {_provider_label(label): key for key, (title, _, _) in PROVIDERS.items()
                    for label in (key, title, *PROVIDER_ALIASES.get(key, ()))}


def cloud_provider(label):
    """Resolve a channel/line label, never a request URL or a credential scope."""
    if not isinstance(label, str) or not 1 <= len(label) <= 128:
        return None
    name = _provider_label(label)
    for ending in ('扫码登录', '扫码登陆', '扫码', '登录', '登陆'):
        if name.endswith(ending):
            name = name[:-len(ending)]
            break
    key = _PROVIDER_LABELS.get(name)
    if key is not None:
        return key
    quality = re.fullmatch(r'(夸克|摆渡|uc)(?:原|普)[画畫](?:#(?:0[1-9]|[1-9][0-9]?))?', name)
    if quality:
        return {'夸克': 'quark', '摆渡': 'baidu', 'uc': 'uc'}[quality[1]]
    # A Spider may number multiple shares on the same provider and playback route.
    numbered = re.fullmatch(r'(夸父原|夸父智|优汐智|优汐无限|阿狸原|阿狸智)[1-9][0-9]{0,2}', name)
    return _PROVIDER_LABELS.get(numbered[1]) if numbered else None


def same_share_preview(original, candidate):
    """Require matching provider and share suffix, including two unsuffixed lines."""
    provider = cloud_provider(original)
    if not provider or provider != cloud_provider(candidate):
        return False
    source = re.fullmatch(r'(.+)原[画畫](?:#([0-9]+))?', _provider_label(original))
    target = re.fullmatch(r'(.+)普[画畫](?:#([0-9]+))?', _provider_label(candidate))
    return bool(source and target and source.groups() == target.groups())


def provider_key(label):
    key = cloud_provider(label)
    if key is None:
        raise ValueError('不支持的网盘。')
    return key


def line_provider_matches(expected, line, flag):
    keys = {key for label in (line, flag) if (key := cloud_provider(label)) is not None}
    return keys == {expected}


SESSION_NAMES = {
    'quark': ('__pus', '__puus'),
    'uc': ('__pus', '__puus'),
    'baidu': ('BDUSS', 'BDUSS_BFESS', 'STOKEN'),
    '115': ('UID', 'CID', 'SEID'),
}
QR_TARGETS = {
    'quark': ('', 'pan.quark.cn', '.qrcode-display canvas'),
    'uc': ('UC扫码', 'broccoli.uc.cn', '.qrcode canvas'),
    'baidu': ('去登录', 'pan.baidu.com', 'img.tang-pass-qrcode-img'),
    '115': ('', '115.com', '#js_login_qrcode_img'),
    'aliyun': ('登录', 'passport.alipan.com', '#qrcode-img canvas'),
}
SCAN_APPS = {'quark': '夸克网盘 App', 'uc': '手机 UC 浏览器', 'baidu': '百度网盘 App',
             '115': '115 生活 App', 'aliyun': '阿里云盘 App',
             'guangya': '光鸭 App', 'thunder': '手机迅雷 App'}
DEVICE_PROVIDERS = {
    # Public OAuth client IDs. Device authorization does not embed a client secret.
    'guangya': ('https://account.guangyapan.com', 'aMe-8VSlkrbQXpUR', 'user'),
    'thunder': ('https://xluser-ssl.xunlei.com', 'XW5SkOhLDjnOZP7J', 'profile offline pan sso user'),
}
DEVICE_QR_ROUTES = {
    'guangya': ('account.guangyapan.com', '/__/auth/device'),
    # The account center handles the Thunder app handoff; the generic OAuth
    # host's /__/auth/device/ route returns 404, including via its short URL.
    'thunder': ('i.xunlei.com', '/center/account/personal/qrcode-login'),
}
DEVICE_GRANT = 'urn:ietf:params:oauth:grant-type:device_code'
CHECK_URLS = {
    'quark': 'https://drive-pc.quark.cn/1/clouddrive/file/sort?pr=ucpro&fr=pc&pdir_fid=0&_page=1&_size=1',
    'uc': 'https://pc-api.uc.cn/1/clouddrive/file/sort?pr=UCBrowser&fr=pc&pdir_fid=0&_page=1&_size=1',
    'baidu': 'https://pan.baidu.com/api/list?dir=%2F&page=1&num=1&web=1&clienttype=0',
    '115': 'https://passportapi.115.com/app/1.0/web/1.0/check/sso/',
}
NAV_115 = 'https://my.115.com/?ct=ajax&ac=nav'
ALIYUN_ORIGIN = 'https://www.alipan.com'
ALIYUN_DRIVE = ALIYUN_ORIGIN + '/drive'
ALIYUN_USER_HOSTS = ('user.aliyundrive.com', 'user.alipan.com', 'api.aliyundrive.com', 'api.alipan.com')
NAME = re.compile(r"[!#$%&'*+.^_`|~0-9A-Za-z-]+\Z")
VALUE = re.compile(r'[\x21\x23-\x2b\x2d-\x3a\x3c-\x5b\x5d-\x7e]*\Z')
BEARER = re.compile(r'[A-Za-z0-9._~+/=-]{10,32768}\Z')


def provider_cookies(key, rows, *, now=None):
    now = time.time() if now is None else now
    result = []
    for row in rows:
        if not isinstance(row, dict) or row.get('partitionKey'):
            continue
        name, value, domain, path = (row.get(field) for field in ('name', 'value', 'domain', 'path'))
        if not all(isinstance(part, str) for part in (name, value, domain, path)):
            continue
        domain = domain.lower()
        host = domain.removeprefix('.')
        if not re.fullmatch(r'[a-z0-9-]+(?:\.[a-z0-9-]+)+', host) or not any(
                host == root or host.endswith('.' + root) for root in PROVIDERS[key][2]):
            continue
        expires = row.get('expires', -1)
        if (type(expires) not in (int, float) or not -1 <= expires <= 253402300799
                or (expires != -1 and expires <= now)):
            continue
        if (not NAME.fullmatch(name) or not VALUE.fullmatch(value) or len(name) + len(value) > 8192
                or not path.startswith('/') or any(ord(char) < 33 or ord(char) > 126 for char in path)):
            continue
        result.append(dict(name=name, value=value, domain=domain, path=path, expires=expires))
    return result


def browser_session_changed(key, before, after):
    expected = SESSION_NAMES.get(key)
    if not expected:
        return False
    previous = {(row['domain'], row['path'], row['name']): row['value'] for row in before}
    changed = {row['name'] for row in after if row['value'] and
               previous.get((row['domain'], row['path'], row['name'])) != row['value']}
    if key == '115':
        return bool(changed.intersection(expected)) and set(expected).issubset(
            row['name'] for row in after if row['value'])
    return bool(changed.intersection(expected))


def playback_cookie_header(rows, url, existing=''):
    parts = urlsplit(url)
    if parts.scheme != 'https' or parts.port not in (443, None) or not parts.hostname:
        return ''
    host, path, now = parts.hostname, parts.path or '/', time.time()
    if '\\' in path or '%2e' in path.lower() or set(path.split('/')).intersection(('.', '..')):
        return ''
    names = {field.partition('=')[0].strip() for field in existing.split(';')}
    output = []
    length = len(existing)
    for row in sorted(rows, key=lambda row: -len(row['path'])):
        domain, prefix = row['domain'], row['path']
        if (row['name'] in names or (row['expires'] != -1 and row['expires'] <= now)
                or not (host == domain.removeprefix('.') or (domain.startswith('.') and host.endswith(domain)))
                or not (path == prefix or path.startswith(prefix if prefix.endswith('/') else prefix + '/'))):
            continue
        pair = row['name'] + '=' + row['value']
        length += len(pair) + 2
        if length > 16384:
            break
        output.append(pair)
    return '; '.join(output)


class Blob(c.Structure):
    _fields_ = [('size', w.DWORD), ('data', c.POINTER(c.c_ubyte))]


def protect(data, *, decrypt=False):
    if os.name != 'nt':
        raise OSError('网盘凭据缓存需要 Windows DPAPI。')
    crypt = c.WinDLL('crypt32', use_last_error=True)
    kernel = c.WinDLL('kernel32', use_last_error=True)
    local_free = kernel.LocalFree
    local_free.argtypes, local_free.restype = [c.c_void_p], c.c_void_p
    buf = (c.c_ubyte * len(data)).from_buffer_copy(data)
    source, result = Blob(len(data), buf), Blob()
    function = crypt.CryptUnprotectData if decrypt else crypt.CryptProtectData
    function.argtypes = [c.POINTER(Blob), c.c_void_p, c.c_void_p, c.c_void_p, c.c_void_p,
                         w.DWORD, c.POINTER(Blob)]
    function.restype = w.BOOL
    if not function(c.byref(source), None, None, None, None, 1, c.byref(result)):
        raise OSError('无法用当前 Windows 账户读取或保存网盘凭据。')
    try:
        return c.string_at(result.data, result.size)
    finally:
        c.memset(result.data, 0, result.size)
        local_free(result.data)


class CloudCache:
    def __init__(self, directory):
        self.directory = Path(directory)

    def path(self, key):
        return self.directory / f'{provider_key(key)}.cookies.dpapi'

    def save(self, key, rows):
        key = provider_key(key)
        if key in DEVICE_PROVIDERS:
            raise ValueError('该网盘不使用 Cookie 缓存。')
        rows = provider_cookies(key, rows)
        if not rows:
            raise ValueError('未读取到网盘 Cookie，原缓存未更改。')
        self._write(self.path(key), {'v': 1, 'provider': key, 'cookies': rows},
                    lambda path: self._read(key, path) == rows)

    def aliyun_path(self):
        return self.directory / 'aliyun.web-session.dpapi'

    def aliyun_open_path(self):
        return self.directory / 'aliyun.open-session.dpapi'

    def load_aliyun(self):
        return self._read_aliyun(self.aliyun_path())

    def save_aliyun(self, session):
        session = aliyun_session(session)
        if not session:
            raise ValueError('阿里云盘网页会话无效。')
        self._write(self.aliyun_path(), {'v': 1, 'provider': 'aliyun', 'web_session': session},
                    lambda path: self._read_aliyun(path) == session)

    def session_path(self, key):
        key = provider_key(key)
        if key in DEVICE_PROVIDERS:
            return self.directory / f'{key}.oauth-session.dpapi'
        return self.aliyun_path() if key == 'aliyun' else self.path(key)

    def load_session(self, key):
        key = provider_key(key)
        if key in DEVICE_PROVIDERS:
            return self._read_device(key, self.session_path(key))
        return self.load_aliyun() if key == 'aliyun' else self.load(key)

    def save_device(self, key, session):
        key = provider_key(key)
        if key not in DEVICE_PROVIDERS:
            raise ValueError('不支持的设备授权网盘。')
        session = device_session(session)
        if not session or not session.get('subject'):
            raise ValueError('设备授权未通过账号验证。')
        self._write(self.session_path(key), {'v': 1, 'provider': key, 'oauth_session': session},
                    lambda path: self._read_device(key, path) == session)

    @staticmethod
    def _read_device(key, path):
        data = CloudCache._read_payload(key, path)
        if data is None:
            return None
        session = device_session(data.get('oauth_session'))
        if not session or not session.get('subject'):
            raise ValueError('设备授权缓存格式无效。')
        return session

    @staticmethod
    def _write(target, data, check):
        payload = protect(json.dumps(data).encode())
        if len(payload) > 1_000_000:
            raise ValueError('网盘会话数据过大。')
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as handle:
                temporary = Path(handle.name)
                handle.write(payload)
            if not check(temporary):
                raise ValueError('网盘会话写入校验失败。')
            temporary.replace(target)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)

    def load(self, key):
        key = provider_key(key)
        if key in DEVICE_PROVIDERS:
            return []
        return self._read(key, self.path(key))

    @staticmethod
    def _read(key, path):
        data = CloudCache._read_payload(key, path)
        if data is None:
            return []
        if not isinstance(data.get('cookies'), list):
            raise ValueError('网盘 Cookie 缓存格式无效。')
        return provider_cookies(key, data['cookies'])

    @staticmethod
    def _read_aliyun(path):
        data = CloudCache._read_payload('aliyun', path)
        if data is None:
            return None
        session = aliyun_session(data.get('web_session'))
        if not session:
            raise ValueError('阿里云盘网页会话缓存格式无效。')
        return session

    @staticmethod
    def _read_payload(key, path):
        try:
            with path.open('rb') as handle:
                encrypted = handle.read(1_000_001)
        except FileNotFoundError:
            return None
        if not encrypted or len(encrypted) > 1_000_000:
            raise ValueError('网盘会话缓存格式无效。')
        try:
            data = json.loads(protect(encrypted, decrypt=True))
            if data['v'] != 1 or data['provider'] != key:
                raise ValueError
        except (ValueError, KeyError, TypeError) as error:
            raise ValueError('网盘会话缓存格式无效。') from error
        return data

    def delete(self, key):
        key = provider_key(key)
        if key in DEVICE_PROVIDERS:
            self.session_path(key).unlink(missing_ok=True)
            return
        self.path(key).unlink(missing_ok=True)
        if key == 'aliyun':
            from source_cloud_transfer import transfer_lock
            with transfer_lock(self, 'aliyun-open'):
                self.aliyun_open_path().unlink(missing_ok=True)
                self.aliyun_path().unlink(missing_ok=True)


def browser_cookies(rows):
    return [{**row, 'httpOnly': True, 'secure': True, 'sameSite': 'Lax'} for row in rows]


def authenticated_reply(key, data):
    if not isinstance(data, dict):
        return False
    if key in ('quark', 'uc'):
        return (data.get('status') == 200 and type(data.get('code')) is int and data['code'] == 0
                and isinstance(data.get('data'), dict) and isinstance(data['data'].get('list'), list))
    if key == 'baidu':
        return type(data.get('errno')) is int and data['errno'] == 0 and isinstance(data.get('list'), list)
    if key == '115':
        account = data.get('data')
        return (type(data.get('state')) is int and data['state'] == 0 and isinstance(account, dict)
                and account_id(account.get('user_id')))
    return False


def account_id(value):
    return (type(value) is int and value > 0) or (isinstance(value, str) and bool(value.strip()))


def device_session(data):
    if not isinstance(data, dict) or str(data.get('token_type', 'Bearer')).lower() != 'bearer':
        return None
    access = data.get('access_token')
    if not isinstance(access, str) or not BEARER.fullmatch(access):
        return None
    session = {'access_token': access}
    refresh = data.get('refresh_token')
    if isinstance(refresh, str) and BEARER.fullmatch(refresh):
        session['refresh_token'] = refresh
    expiry = data.get('expires_at')
    if type(expiry) is int and 0 < expiry <= 253402300799:
        session['expires_at'] = expiry
    subject = data.get('subject', data.get('sub'))
    if account_id(subject) and len(str(subject)) <= 256:
        session['subject'] = str(subject)
    return session


def device_qr_png(url):
    try:
        import qrcode
    except ImportError:
        raise RuntimeError('设备扫码需安装 tests/requirements-analyzer.txt 中的 qrcode。') from None
    qr = qrcode.QRCode(border=4)
    qr.add_data(url)
    qr.make(fit=True)
    qr.box_size = min(7, 336 // (qr.modules_count + 8))
    output = io.BytesIO()
    qr.make_image().save(output, format='PNG')
    return output.getvalue()


class DeviceLogin:
    def __init__(self, key, request):
        self.key = key
        self.origin, self.client_id, self.scope = DEVICE_PROVIDERS[key]
        self.request = request

    def begin(self):
        status, data = self.request('POST', self.origin + '/v1/auth/device/code', self.key,
                                    body={'client_id': self.client_id, 'scope': self.scope})
        code = data.get('device_code')
        qr = ''
        url = data.get('verification_uri_complete')
        if isinstance(url, str) and 0 < len(url) <= 768 and not any(ord(c) <= 32 for c in url):
            try:
                parts = urlsplit(url)
                if (parts.scheme == 'https' and (parts.netloc, parts.path.rstrip('/')) == DEVICE_QR_ROUTES[self.key]
                        and parts.query and not parts.fragment):
                    qr = url
            except ValueError:
                pass
        interval, expires = data.get('interval', 5), data.get('expires_in')
        if (status != 200 or not isinstance(code, str) or not BEARER.fullmatch(code) or not qr
                or type(expires) is not int or not 1 <= expires <= 1800
                or type(interval) is not int or not 1 <= interval <= 60):
            raise RuntimeError('官网未返回可用的设备登录二维码，请重试。')
        return code, qr, interval, expires

    def token(self, grant, **fields):
        status, data = self.request('POST', self.origin + '/v1/auth/token', self.key,
                                    body={'grant_type': grant, 'client_id': self.client_id, **fields})
        if status != 200:
            error = data.get('error')
            return (error if error in ('authorization_pending', 'slow_down', 'access_denied',
                                       'expired_token', 'invalid_grant') else 'retry'), None
        lifetime = data.get('expires_in')
        if type(lifetime) is int and 0 < lifetime <= 31536000:
            data = {**data, 'expires_at': int(time.time()) + lifetime}
        session = device_session(data)
        return ('ok', session) if session else ('retry', None)

    def identity(self, session):
        status, data = self.request('GET', self.origin + '/v1/user/me', self.key,
                                    bearer=session['access_token'])
        if status in (401, 403):
            return False, None
        if status != 200:
            return None, None
        subject = next((str(data[field]) for field in ('sub', 'user_id', 'id')
                        if account_id(data.get(field)) and len(str(data[field])) <= 256), None)
        if not subject:
            return None, None
        if session.get('subject') not in (None, subject):
            return False, None
        return True, {**session, 'subject': subject}

    def restore(self, session, cancelled):
        if cancelled.is_set():
            return False, None
        result, verified = self.identity(session)
        if result is not False or cancelled.is_set() or not session.get('refresh_token'):
            return result, verified
        state, renewed = self.token('refresh_token', refresh_token=session['refresh_token'])
        if not renewed or cancelled.is_set():
            return (False if state == 'invalid_grant' else None), None
        renewed.setdefault('refresh_token', session['refresh_token'])
        if renewed.get('subject') not in (None, session['subject']):
            return False, None
        return self.identity({**renewed, 'subject': session['subject']})


def device_request(playwright, method, url, key, *, body=None, bearer=None):
    from playwright.sync_api import Error
    headers = {'Accept': 'application/json', 'Referer': PROVIDERS[key][1]}
    if bearer:
        headers['Authorization'] = 'Bearer ' + bearer
    # Independent requests make the validation use the candidate token alone.
    context = playwright.request.new_context()
    try:
        params = {} if body is None else {'data': body}
        response = context.fetch(url, method=method, headers=headers, timeout=5000,
                                 max_redirects=0, **params)
        try:
            data = response.json()
        except (Error, ValueError):
            data = None
        return response.status, data if isinstance(data, dict) else {}
    except Error:
        return 0, {}
    finally:
        context.dispose()


def wait_for_device_save(key, cache, flow, refresh, submit, cancelled, emit, *,
                         render=device_qr_png, clock=time.monotonic):
    attempt = None
    session = None
    next_check = next_expiry = interval = 0
    while not cancelled.is_set():
        if attempt is None or refresh.is_set():
            refresh.clear()
            submit.clear()
            code, url, interval, expires = flow.begin()
            if cancelled.is_set():
                return False
            now = clock()
            attempt, session = code, None
            next_check, next_expiry = now + interval, now + expires
            emit('qr', key, render(url))
            emit('hint', key, f'等待使用{SCAN_APPS[key]}扫码并确认授权…')
        now = clock()
        if attempt and session is None and now >= next_expiry:
            attempt = ''
            emit('qr_expired', key, '二维码已过期，请换一个二维码。')
        manual = submit.is_set()
        if manual:
            submit.clear()
        if attempt and now >= next_check:
            state = 'ok'
            if session is None:
                state, session = flow.token(DEVICE_GRANT, device_code=attempt)
                if state == 'slow_down':
                    interval += 5
            if cancelled.is_set():
                return False
            if state in ('expired_token', 'invalid_grant', 'access_denied'):
                attempt = ''
                emit('qr_expired', key, '授权已失效或取消，请换一个二维码。')
            elif session is not None:
                emit('hint', key, '已收到设备授权，正在独立验证账号…')
                verified, confirmed = flow.identity(session)
                if cancelled.is_set():
                    return False
                if verified is True:
                    try:
                        cache.save_device(key, confirmed)
                    except (OSError, ValueError):
                        raise RuntimeError('设备授权已验证，但写入缓存失败；请检查高级参数中的目录。') from None
                    return True
                if verified is False or now >= next_expiry + 60:
                    attempt, session = '', None
                    emit('qr_expired', key, '账号会话未通过复用验证，请重新扫码。')
                else:
                    emit('submission_pending', key, '已收到授权，暂未通过账号验证，仍会自动重试。')
            elif manual:
                emit('submission_pending', key, '尚未确认扫码授权，仍会自动检测。')
            next_check = clock() + interval
        elif attempt and manual:
            emit('submission_pending', key, '正在等待官网允许的下次查询，请在手机上确认授权。')
        cancelled.wait(0.2)
    return False


def aliyun_session(data):
    if not isinstance(data, dict):
        return None
    raw = data.get('token')
    if not isinstance(raw, str) or not 1 <= len(raw) <= 32768:
        return None
    try:
        token = json.loads(raw)
    except (ValueError, RecursionError):
        return None
    if not isinstance(token, dict) or not all(isinstance(token.get(key), str) and token[key].strip()
                                              for key in ('access_token', 'refresh_token')):
        return None
    state = {'token': raw}
    device = data.get('cna')
    if isinstance(device, str) and 1 <= len(device) <= 512 and VALUE.fullmatch(device):
        state['cna'] = device
    return state


def read_aliyun_session(context):
    from playwright.sync_api import Error
    for page in reversed(context.pages):
        for frame in page.frames:
            parts = urlsplit(frame.url)
            if f'{parts.scheme}://{parts.netloc}' != ALIYUN_ORIGIN:
                continue
            try:
                state = frame.evaluate('''origin => {
                    if (location.origin !== origin) return null;
                    return {token: sessionStorage.getItem('token') || localStorage.getItem('token'),
                            cna: localStorage.getItem('cna')};
                }''', ALIYUN_ORIGIN)
            except Error:
                continue
            session = aliyun_session(state)
            if session:
                return session
    return None


def watch_aliyun(context):
    responses = deque(maxlen=6)

    def watch(response):
        url = urlsplit(response.url)
        if (response.ok and url.scheme == 'https' and url.netloc in ALIYUN_USER_HOSTS
                and url.path.rstrip('/') == '/v2/user/get'):
            responses.append(response)

    context.on('response', watch)
    return responses


def aliyun_authenticated(responses):
    from playwright.sync_api import Error
    while responses:
        try:
            data = responses.popleft().json()
        except (Error, ValueError):
            continue
        if isinstance(data, dict) and account_id(data.get('user_id')):
            return True
    return False


def verify_aliyun_session(session, browser, cancelled):
    from playwright.sync_api import Error
    if not session or cancelled.is_set():
        return False, None
    # Restore only the two known keys into the official origin. Never import a
    # whole browser profile or expose authorization data to native requests.
    storage_state = {'cookies': [], 'origins': [{'origin': ALIYUN_ORIGIN,
                     'localStorage': [{'name': name, 'value': value} for name, value in session.items()]}]}
    isolated = browser.new_context(locale='zh-CN', storage_state=storage_state)
    try:
        responses = watch_aliyun(isolated)
        page = isolated.new_page()
        page.goto(ALIYUN_DRIVE, wait_until='commit', timeout=10500)
        for _ in range(52):
            if cancelled.is_set() or urlsplit(page.url).path.rstrip('/') == '/sign/in':
                return False, None
            if aliyun_authenticated(responses):
                # The official page may have rotated the token during restore.
                verified = read_aliyun_session(isolated)
                return (True, verified) if verified else (None, None)
            page.wait_for_timeout(250)
        return None, None
    except Error:
        return None, None
    finally:
        isolated.close()


def verify_cookies(key, rows, playwright, cancelled):
    from playwright.sync_api import Error
    if not rows or cancelled.is_set():
        return False
    # Validate exactly the candidate cookies without login-page storage or redirects.
    context = playwright.request.new_context(storage_state={'origins': [], 'cookies': browser_cookies(rows)})
    try:
        response = context.get(CHECK_URLS[key], headers={'Accept': 'application/json',
                               'Referer': PROVIDERS[key][1]}, timeout=4500, max_redirects=0)
        if response.status in (401, 403):
            return False
        if not response.ok:
            return None
        if authenticated_reply(key, response.json()):
            return True
        if key == '115' and not cancelled.is_set():
            nav = context.get(NAV_115, headers={'Accept': 'application/json', 'Referer': PROVIDERS[key][1]},
                              timeout=3500, max_redirects=0)
            if not nav.ok:
                return None
            data = nav.json()
            account = data.get('data') if isinstance(data, dict) and data.get('state') is True else None
            return isinstance(account, dict) and account_id(account.get('user_id'))
        return False
    except (Error, ValueError):
        return None
    finally:
        context.dispose()


def capture_login_qr(key, page, cancelled):
    from playwright.sync_api import Error
    entry, host, selector = QR_TARGETS[key]
    page.goto(PROVIDERS[key][1], wait_until='commit', timeout=16000)
    if entry and not cancelled.is_set():
        page.get_by_text(entry, exact=True).first.click(timeout=6500)
    until = time.monotonic() + 16
    while not cancelled.is_set() and time.monotonic() < until:
        for frame in page.frames:
            parts = urlsplit(frame.url)
            if parts.scheme != 'https' or parts.netloc != host:
                continue
            target = frame.locator(selector).first
            try:
                if not target.is_visible():
                    continue
                image = target.evaluate('''e => e.tagName === 'IMG'
                    ? (e.complete && e.naturalWidth >= 64)
                    : e.width >= 64 && e.height >= 64
                      && e.getContext('2d').getImageData(0,0,e.width,e.height).data.some(x => x > 0)
                      && e.toDataURL('image/png').split(',')[1]''', timeout=1500)
                if isinstance(image, str):
                    return base64.b64decode(image)
                if image is True:
                    return target.screenshot(timeout=2200, scale='css', animations='disabled')
            except Error:
                pass
        page.wait_for_timeout(250)
    if not cancelled.is_set():
        raise RuntimeError('官网没有返回可显示的二维码，请重试。')
    return None


def wait_for_cloud_save(key, cache, context, page, verify, refresh, cancelled, notify, qr_ready,
                        *, submit=None, submission_pending=None, capture=capture_login_qr,
                        verify_aliyun=None, timeout=600, poll_interval=5):
    png = capture(key, page, cancelled)
    if png is None or cancelled.is_set():
        return False
    qr_ready(png)
    notify(f'等待使用{SCAN_APPS[key]}扫码…')
    deadline = time.monotonic() + timeout
    next_check = 0
    checked = []
    network_failed = False
    aliyun_detected = False
    while not cancelled.is_set():
        now = time.monotonic()
        if now >= deadline:
            raise RuntimeError('检测到阿里云盘登录，但未通过网页会话复用验证；旧缓存未更改。' if aliyun_detected else
                               '登录复用验证超时，请重试。' if network_failed else
                               '扫码已超时，请重试。')
        page.wait_for_timeout(200)
        if cancelled.is_set():
            return False
        if refresh.is_set():
            notify('正在获取新二维码…')
            refresh.clear()
            png = capture(key, page, cancelled)
            if png and not cancelled.is_set():
                qr_ready(png)
                notify(f'等待使用{SCAN_APPS[key]}扫码…')
                deadline = time.monotonic() + timeout
            continue
        manual = submit is not None and submit.is_set()
        if manual:
            submit.clear()
            notify('正在验证登录会话…')
        if key == 'aliyun':
            if not manual and now < next_check:
                continue
            session = read_aliyun_session(context)
            if not session:
                next_check = now + 1
                if manual and submission_pending:
                    submission_pending('尚未收到阿里云盘登录会话，请在手机上确认扫码。')
                continue
            aliyun_detected = True
            next_check = now + poll_interval
            notify('已检测到扫码登录，正在验证阿里云盘会话…')
            verified, renewed = verify_aliyun(session, cancelled)
            if cancelled.is_set():
                return False
            if verified is True:
                try:
                    cache.save_aliyun(renewed)
                except (OSError, ValueError):
                    raise RuntimeError('会话已验证，但阿里云盘缓存写入失败；请检查高级参数中的目录。') from None
                return True
            message = '已检测到登录，但网页会话尚未通过复用验证，正在自动重试。'
            (submission_pending if manual and submission_pending else notify)(message)
            continue
        rows = provider_cookies(key, context.cookies())
        session_changed = browser_session_changed(key, checked, rows)
        if not manual and (not rows or (now < next_check and not session_changed)):
            continue
        if not manual and session_changed:
            notify('正在验证登录 Cookie…')
        next_check = now + poll_interval
        checked = rows
        result = verify(key, rows, cancelled) if rows else False
        if cancelled.is_set():
            return False
        if result is True:
            try:
                cache.save(key, rows)
            except (OSError, ValueError):
                raise RuntimeError('已验证登录，但 Cookie 缓存写入失败；请检查高级参数中的目录。') from None
            return True
        network_failed = network_failed or result is None
        if manual and submission_pending is not None:
            submission_pending('暂时无法访问验证服务，仍会自动检测。' if result is None else
                               '尚未确认登录，请在手机上确认扫码；仍会自动检测。')
        elif browser_session_changed(key, [], rows):
            notify('尚未确认 Cookie 可复用，正在重试…')
    return False


def run_cloud_queue(keys, cache, refresh, submit, cancelled, emit, *, check_existing):
    try:
        from playwright.sync_api import Error, sync_playwright
    except ImportError as error:
        raise RuntimeError('扫码登录需安装 Playwright：python -m pip install -r tests/requirements-analyzer.txt') from error
    with sync_playwright() as playwright:
        browser = None

        def get_browser():
            nonlocal browser
            if browser is not None:
                return browser
            for channel in ('msedge', 'chrome', None):
                if cancelled.is_set():
                    return None
                try:
                    browser = playwright.chromium.launch(channel=channel, headless=True, timeout=8000)
                    return browser
                except Error:
                    pass
            raise RuntimeError('无法启动二维码所需的 Edge、Chrome 或 Playwright Chromium。')

        def device(key):
            return DeviceLogin(key, lambda *args, **kwargs: device_request(playwright, *args, **kwargs))

        try:
            def verify(key, rows, stop):
                return verify_cookies(key, rows, playwright, stop)

            def verify_aliyun(session, stop):
                active = get_browser()
                return verify_aliyun_session(session, active, stop) if active else (False, None)

            def verify_device(key, session, stop):
                return device(key).restore(session, stop)

            def scan(key):
                refresh.clear()
                submit.clear()
                if key in DEVICE_PROVIDERS:
                    return wait_for_device_save(key, cache, device(key), refresh, submit, cancelled, emit)
                active = get_browser()
                if active is None:
                    return False
                context = active.new_context(locale='zh-CN')
                try:
                    return wait_for_cloud_save(key, cache, context, context.new_page(), verify,
                                               refresh, cancelled, lambda text: emit('hint', key, text),
                                               lambda png: emit('qr', key, png), submit=submit,
                                               submission_pending=lambda text: emit('submission_pending', key, text),
                                               verify_aliyun=verify_aliyun)
                finally:
                    if active.is_connected():
                        context.close()

            return process_cloud_queue(keys, cache, cancelled, emit, verify, scan,
                                       check_existing=check_existing, verify_aliyun=verify_aliyun,
                                       verify_device=verify_device)
        except Error:
            raise RuntimeError('官网扫码会话连接失败，请重试。') from None
        finally:
            if browser is not None:
                browser.close()


def process_cloud_queue(keys, cache, cancelled, emit, verify, scan, *, check_existing,
                        verify_aliyun=None, verify_device=None):
    for key in dict.fromkeys(map(provider_key, keys)):
        if cancelled.is_set():
            return False
        if check_existing:
            try:
                if key in DEVICE_PROVIDERS:
                    rows = cache.load_session(key)
                else:
                    rows = cache.load_aliyun() if key == 'aliyun' else cache.load(key)
            except (ValueError, OSError):
                rows = None
            if rows:
                emit('hint', key, '正在验证已有网盘会话…')
                if key in DEVICE_PROVIDERS:
                    verified, renewed = verify_device(key, rows, cancelled)
                    if verified is True and renewed != rows and not cancelled.is_set():
                        try:
                            cache.save_device(key, renewed)
                        except (OSError, ValueError):
                            raise RuntimeError('设备会话已续期，但更新缓存失败；请检查缓存目录。') from None
                elif key == 'aliyun':
                    verified, renewed = verify_aliyun(rows, cancelled)
                    if verified is True and renewed != rows and not cancelled.is_set():
                        try:
                            cache.save_aliyun(renewed)
                        except (OSError, ValueError):
                            raise RuntimeError('阿里云盘会话已续期，但更新缓存失败；请检查缓存目录。') from None
                else:
                    verified = verify(key, rows, cancelled)
                if verified is True and not cancelled.is_set():
                    emit('verified', key, None)
                    continue
        if cancelled.is_set():
            return False
        emit('opening', key, '正在获取官网二维码…')
        if not scan(key):
            return False
        emit('saved', key, None)
    return not cancelled.is_set()
