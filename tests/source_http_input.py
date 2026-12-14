"""HTTP transport shared by subscription discovery and its cancellable worker."""
import gzip
import json
import sys
from dataclasses import dataclass
from email.message import Message
from http.client import HTTPException
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import quote, urljoin, urlsplit, urlunsplit
from urllib.request import Request, url2pathname, urlopen


def remote(value):
    return value.lower().startswith(('https://', 'http://'))


def resolve(base, value):
    if remote(value):
        parts = urlsplit(value)
        host = parts.hostname
        if not host:
            raise ValueError('源地址缺少主机名')
        ascii_host = host.encode('idna').decode('ascii')
        authority = parts.netloc
        if host != ascii_host:
            auth, _, endpoint = authority.rpartition('@')
            authority = (auth + '@' if auth else '') + ascii_host + endpoint[len(host):]
        path = quote(parts.path, safe="/%:@!$&'()*+,;=-._~")
        query = quote(parts.query, safe="/%:@!?$&'()*+,;=-._~[]")
        return urlunsplit((parts.scheme, authority, path, query, ''))
    if base and remote(base):
        target = urljoin(base, value)
        if not remote(target):
            raise ValueError('在线订阅只支持 HTTP(S) 链接')
        return resolve('', target)
    if value.lower().startswith('file://'):
        parts = urlsplit(value)
        authority = '//' + parts.netloc if parts.netloc.lower() not in ('', 'localhost') else ''
        return str(Path(url2pathname(authority + parts.path)).resolve())
    if '://' in value:
        raise ValueError('源地址必须使用 http:// 或 https://')
    if not base or Path(value).is_absolute():
        return str(Path(value).resolve())
    return str((Path(base).parent / value).resolve())


@dataclass(frozen=True)
class CachedCarrier:
    path: Path
    final: str
    status: int | None
    decision: str


@dataclass(frozen=True)
class HttpInput:
    final: str
    data: bytes
    status: int | None
    headers: Message
    cached: CachedCarrier | None = None


def bounded_read(stream, limit):
    data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError(f'载体超过大小上限 {limit} 字节')
    return data


def _http_input(location, timeout, limit, headers=None):
    request = Request(resolve('', location), headers={'User-Agent': 'okhttp/4.12.0',
                                                      'Accept-Encoding': 'gzip', **(headers or {})})
    with urlopen(request, timeout=timeout) as stream:
        if stream.headers.get('Content-Encoding', '').strip().lower() == 'gzip':
            try:
                with gzip.GzipFile(fileobj=stream) as body:
                    data = bounded_read(body, limit)
            except EOFError as error:
                raise ValueError('gzip 响应不完整') from error
        else:
            data = bounded_read(stream, limit)
        return HttpInput(stream.geturl(), data, stream.status, stream.headers)


def http_worker():
    try:
        response = _http_input(*json.load(sys.stdin.buffer))
    except HTTPError as error:
        with error:
            headers = list(error.headers.raw_items()) if error.headers is not None else []
            metadata = ('http_error', error.geturl(), error.code, headers, str(error.reason))
        data = b''
    except (OSError, HTTPException, ValueError) as error:
        metadata = ('invalid' if isinstance(error, ValueError) else 'io', str(error))
        data = b''
    else:
        metadata = ('ok', response.final, response.status, list(response.headers.raw_items()))
        data = response.data
    sys.stdout.buffer.write(json.dumps(metadata).encode() + b'\n')
    sys.stdout.buffer.write(data)


if __name__ == '__main__':
    http_worker()
