"""Read-only audit of resolver-owned UC media: bare access versus authenticated relay."""

import re
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.request import ProxyHandler, Request, build_opener

from source_baidu_throughput import MAX_SUSTAINED_MIB, MIB, measure_range
from source_cloud_transfer import NoRedirect
from source_uc_playback import UcMediaSource


def probe_range(opener, url, offset, size, check_cancel, *, headers=None):
    end = offset + size - 1
    check_cancel()
    try:
        request = Request(url, headers={**(headers or {}), 'Range': f'bytes={offset}-{end}',
                                        'Accept-Encoding': 'identity'})
        with opener.open(request, timeout=8) as response:
            result = {'http': response.status, 'outcome': 'invalid_range'}
            match = re.fullmatch(rf'bytes {offset}-{end}/([1-9][0-9]{{0,19}})',
                                 response.headers.get('Content-Range', ''), re.I)
            if (response.status != 206 or not match or int(match[1]) <= end
                    or response.headers.get('Content-Encoding', 'identity').strip().lower() != 'identity'
                    or len(response.read(size)) != size):
                return result, None
            check_cancel()
            return {'http': 206, 'outcome': 'ok'}, int(match[1])
    except HTTPError as error:
        error.close()
        check_cancel()
        return {'http': error.code, 'outcome': 'redirect' if error.code in (301, 302, 303, 307, 308)
                else 'http_error'}, None
    except (OSError, HTTPException, ValueError):
        check_cancel()
        return {'outcome': 'request_failed'}, None


def uc_throughput(relay, source, mib, check_cancel):
    if not 1 <= mib <= MAX_SUSTAINED_MIB:
        raise ValueError('invalid UC sample size')
    if not isinstance(source, UcMediaSource):
        return {'outcome': 'not_eligible'}
    opener = build_opener(ProxyHandler({}), NoRedirect())
    local = relay.register(*source)
    first, total = probe_range(opener, local, 0, 512, check_cancel)
    bare, bare_total = probe_range(opener, source[0], 0, 512, check_cancel)
    upstream, upstream_total = probe_range(opener, source[0], 0, 512, check_cancel, headers=source[1])
    result = {'outcome': 'relay_first_failed', 'relay_first': first, 'bare_first': bare,
              'upstream_first': upstream}
    if total is None:
        return result
    offset = total // 2
    size = min(mib * MIB, total - offset)
    # A bare 206 on the original host is not enough on its own to enable direct handoff.
    result.update(total_bytes=total, offset=offset, requested_bytes=size,
                  bare_total_matches=bare_total == total if bare_total is not None else None)
    bare_seek, seek_total = probe_range(opener, source[0], offset, min(512, size), check_cancel)
    result.update(bare_seek=bare_seek,
                  bare_seek_total_matches=seek_total == total if seek_total is not None else None,
                  upstream_total_matches=upstream_total == total if upstream_total is not None else None)
    sustained, _ = measure_range(opener, local, offset, size, total, check_cancel, delivery_stats=True)
    result.update(outcome=sustained['outcome'], relay_sustained=sustained)
    return result
