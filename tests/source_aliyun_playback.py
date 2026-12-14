"""Restore Aliyun web login in isolation and resolve a selected share's HLS preview."""

from collections import deque
from json import JSONDecodeError
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_aliyun_catalog import (AliyunCatalogError, NoRedirect, aliyun_cdn_url,
                                   aliyun_preview_urls, aliyun_share_link)
from source_cloud_login import (ALIYUN_DRIVE, ALIYUN_ORIGIN, CloudCache, aliyun_authenticated, watch_aliyun)
from source_playback import media_prefix


PREVIEW_PATH = '/adrive/v2/file/get_video_preview_play_info_by_share'
PREVIEW_HOSTS = {'api.alipan.com', 'api.aliyundrive.com'}


class AliyunPreviewSource(tuple):
    def __new__(cls, url):
        return super().__new__(cls, (url, {'Referer': ALIYUN_ORIGIN + '/'}))


def aliyun_share_preview(cache_dir, link, video, check_cancel):
    try:
        from playwright.sync_api import Error, sync_playwright
    except ImportError:
        raise ValueError('请安装分析工具的 Playwright 依赖以恢复阿里云盘网页登录。') from None

    share_id, _, password = aliyun_share_link(link)
    session = CloudCache(cache_dir).load_aliyun()
    if not session:
        raise ValueError('没有可复用的阿里云盘登录缓存。')
    url = ALIYUN_ORIGIN + '/s/' + share_id
    if video.parent_id != 'root':
        url += '/folder/' + video.parent_id
    if password:
        url += '?pwd=' + password
    storage = {'cookies': [], 'origins': [{'origin': ALIYUN_ORIGIN,
               'localStorage': [{'name': k, 'value': v} for k, v in session.items()]}]}
    try:
        with sync_playwright() as pw:
            browser = None
            for channel in ('msedge', 'chrome', None):
                check_cancel()
                try:
                    browser = pw.chromium.launch(channel=channel, headless=True, timeout=8000)
                    break
                except Error:
                    continue
            if browser is None:
                raise ValueError('无法启动阿里云盘后台登录环境。')
            try:
                context = browser.new_context(locale='zh-CN', storage_state=storage)
                accounts = watch_aliyun(context)
                previews = deque(maxlen=8)

                def watch(response):
                    parts = urlsplit(response.url)
                    if (parts.scheme == 'https' and parts.netloc in PREVIEW_HOSTS
                            and parts.path == PREVIEW_PATH and response.ok):
                        previews.append(response)

                context.on('response', watch)
                page = context.new_page()
                page.goto(ALIYUN_DRIVE, wait_until='commit', timeout=11000)
                for _ in range(48):
                    check_cancel()
                    if aliyun_authenticated(accounts):
                        break
                    page.wait_for_timeout(250)
                else:
                    raise ValueError('阿里云盘缓存未能恢复登录，请在网盘设置中验证缓存。')
                page.goto(url, wait_until='domcontentloaded', timeout=12000)
                target = page.get_by_text(video.parts[-1], exact=True)
                for _ in range(32):
                    check_cancel()
                    count = target.count()
                    if count > 1:
                        raise ValueError('阿里云盘网页出现同名文件，未打开任何文件。')
                    if count == 1 and target.is_visible():
                        break
                    page.wait_for_timeout(250)
                else:
                    raise ValueError('阿里云盘网页未显示选定的文件。')
                check_cancel()
                target.dblclick(timeout=3500)
                for _ in range(36):
                    check_cancel()
                    while previews:
                        doc = previews.popleft().json()
                        try:
                            urls = aliyun_preview_urls(doc, link, video.file_id)
                        except AliyunCatalogError as error:
                            if error.summary['outcome'] == 'selection_mismatch':
                                continue
                            raise ValueError('阿里云盘未返回可读取的 HLS 预览。') from None
                        return AliyunPreviewSource(urls[0])
                    page.wait_for_timeout(250)
                raise ValueError('阿里云盘预览未返回与选集匹配的媒体。')
            finally:
                browser.close()
    except (Error, UnicodeError, JSONDecodeError):
        raise ValueError('阿里云盘后台网页预览失败。') from None


def verify_aliyun_relay(url, check_cancel):
    """Probe a VOD playlist and sample the first and middle segment through the loopback relay."""
    opener = build_opener(ProxyHandler({}), NoRedirect())
    try:
        check_cancel()
        with opener.open(url, timeout=8) as response:
            raw = response.read(262145)
        if len(raw) > 262144:
            raise ValueError
        lines = raw.decode('utf-8-sig').splitlines()
        if (not lines or lines[0] != '#EXTM3U' or '#EXT-X-ENDLIST' not in lines
                or not any(line.startswith('#EXTINF:') for line in lines)):
            raise ValueError
        parts = urlsplit(url)
        segments = [line for line in lines if line and not line.startswith('#')]
        sample = sorted({0, len(segments) // 2})
        for index in sample:
            check_cancel()
            target = urlsplit(segments[index])
            if ((target.scheme, target.netloc) != (parts.scheme, parts.netloc)
                    or not target.path.startswith('/stream/')):
                raise ValueError
            with opener.open(Request(target.geturl(), headers={'Range': 'bytes=0-1023'}), timeout=8) as response:
                mime = response.headers.get_content_type()
                if (response.status not in (200, 206) or not (mime.startswith('video/') or mime == 'application/octet-stream')
                        or not media_prefix(response.read(1024))):
                    raise ValueError
        check_cancel()
        return {'hls_segments': len(segments), 'sampled_segments': len(sample)}
    except (OSError, ValueError, IndexError):
        raise ValueError('阿里云盘 HLS 清单或分片读取失败，未交给播放器。') from None
