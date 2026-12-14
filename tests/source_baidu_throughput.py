"""Bounded, no-player comparison for an already resolved Baidu media entry."""

import hashlib
import time
from collections import deque
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.request import ProxyHandler, Request, build_opener

from source_baidu_playback import BaiduBareRedirect, baidu_direct_handoff
from source_cloud_transfer import NoRedirect


MIB = 1024 * 1024
MAX_MIB = 32
MAX_SUSTAINED_MIB = 256
RATE_WINDOW_SECONDS = 5


class DeliveryRate:
    """Track the lowest complete five-second span, with a one-second step."""

    def __init__(self):
        self.seconds = deque(maxlen=RATE_WINDOW_SECONDS)
        self.index = 0
        self.count = 0
        self.minimum = None

    def record(self, elapsed, size):
        while self.index < int(elapsed):
            self.seconds.append(self.count)
            if len(self.seconds) == RATE_WINDOW_SECONDS:
                span = sum(self.seconds)
                if self.minimum is None or span < self.minimum:
                    self.minimum = span
            self.index += 1
            self.count = 0
        self.count += size

    def summary(self):
        return {'full_seconds': self.index,
                'min_5s_mbps': (None if self.minimum is None else
                                round(self.minimum * 8 / RATE_WINDOW_SECONDS / 1_000_000, 2))}


def measure_range(opener, url, offset, size, total, check_cancel, *, delivery_stats=False):
    """Return sanitized timing data; hash only in comparison mode."""
    end = offset + size - 1
    info = {'bytes': 0, 'outcome': 'invalid_response'}
    digest = None if delivery_stats else hashlib.sha256()
    rate = DeliveryRate() if delivery_stats else None
    started = time.monotonic()
    last_read = None
    longest_gap = 0.0
    try:
        check_cancel()
        request = Request(url, headers={'Range': f'bytes={offset}-{end}', 'Accept-Encoding': 'identity'})
        with opener.open(request, timeout=8) as response:
            check_cancel()
            info['http'] = response.status
            if (response.status != 206 or response.headers.get('Content-Range', '').lower() != f'bytes {offset}-{end}/{total}'
                    or response.headers.get('Content-Encoding', 'identity').strip().lower() != 'identity'
                    or response.headers.get('Content-Length', str(size)) != str(size)):
                return info, None
            read = response.read1
            while info['bytes'] < size:
                check_cancel()
                data = read(min(256 * 1024, size - info['bytes']))
                check_cancel()
                if not data:
                    info['outcome'] = 'short_read'
                    break
                now = time.monotonic()
                if last_read is None:
                    info['first_byte_ms'] = round((now - started) * 1000, 1)
                else:
                    longest_gap = max(longest_gap, now - last_read)
                last_read = now
                if rate is not None:
                    rate.record(now - started, len(data))
                else:
                    digest.update(data)
                info['bytes'] += len(data)
            else:
                info['outcome'] = 'ok'
    except HTTPError as error:
        error.close()
        info.update(http=error.code, outcome='http_error')
    except (OSError, HTTPException, ValueError):
        info['outcome'] = 'read_failed'
    finally:
        elapsed = max(time.monotonic() - started, 0.000001)
        info.update(seconds=round(elapsed, 3), max_read_gap_ms=round(longest_gap * 1000, 1))
        if rate is not None:
            rate.record(elapsed, 0)
            info.update(rate.summary())
    check_cancel()
    if info['outcome'] != 'ok':
        return info, None
    info['mbps'] = round(info['bytes'] * 8 / elapsed / 1_000_000, 2)
    return info, digest.digest() if digest is not None else None


def baidu_throughput(relay, source, mib, check_cancel):
    if not 1 <= mib <= MAX_MIB:
        raise ValueError('invalid throughput sample size')
    decision = baidu_direct_handoff(source, check_cancel)
    if decision is None or decision['mode'] != 'direct':
        return {'outcome': 'not_eligible', 'handoff': decision}
    size = min(mib * MIB, source.total // 2)
    targets = {'direct': (build_opener(ProxyHandler({}), BaiduBareRedirect()), source[0]),
               'relay': (build_opener(ProxyHandler({}), NoRedirect()), relay.register(*source))}
    samples = []
    for phase, offset, order in (('start', 0, ('direct', 'relay')),
                                 ('seek', source.total // 2, ('relay', 'direct'))):
        entry = {'phase': phase, 'offset': offset, 'requested_bytes': size}
        digests = {}
        for mode in order:
            opener, url = targets[mode]
            entry[mode], digests[mode] = measure_range(opener, url, offset, size, source.total, check_cancel)
        entry['same_bytes'] = (digests['direct'] == digests['relay'] if None not in digests.values() else None)
        samples.append(entry)
    passed = all(sample['same_bytes'] is True for sample in samples)
    return {'outcome': 'matched' if passed else 'incomplete_or_mismatch',
            'total_bytes': source.total, 'samples': samples}


def baidu_sustained(source, mib, check_cancel):
    """One longer range on the same header-free route used by real playback."""
    if not 1 <= mib <= MAX_SUSTAINED_MIB:
        raise ValueError('invalid sustained sample size')
    decision = baidu_direct_handoff(source, check_cancel)
    if decision is None or decision['mode'] != 'direct':
        return {'outcome': 'not_eligible', 'handoff': decision}
    offset = source.total // 2
    size = min(mib * MIB, source.total - offset)
    opener = build_opener(ProxyHandler({}), BaiduBareRedirect())
    result, _ = measure_range(opener, source[0], offset, size, source.total, check_cancel, delivery_stats=True)
    return {'mode': 'direct', 'total_bytes': source.total, 'offset': offset, 'requested_bytes': size, **result}
