"""Verify 115 cache and a share directory without writing to the cloud drive."""

import argparse
import getpass
import json

from source_analyzer_settings import absolutize_settings, read_settings
from source_pan115_preflight import Pan115Error, Pan115Preflight, pan115_share_link


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--share', action='store_true', help='prompt for the share URL without echo')
    parser.add_argument('--episode-index', type=int, help='check a zero-based video index in the complete share catalog')
    parser.add_argument('--catalog', action='store_true', help='read all share pages and subdirectories without transfer')
    parser.add_argument('--cache-dir', help='override the configured cloud cache directory')
    args = parser.parse_args()
    if (args.catalog or args.episode_index is not None) and not args.share:
        parser.error('--catalog and --episode-index require --share')
    if args.episode_index is not None and args.episode_index < 0:
        parser.error('--episode-index must be non-negative')
    link = None
    if args.share:
        if not (link := pan115_share_link(getpass.getpass('115 share URL: '))):
            parser.error('expected an HTTPS 115 share URL')
    settings = absolutize_settings(read_settings())
    adapter = Pan115Preflight(args.cache_dir or settings['advanced'].get('cloud_cache_dir'), lambda: None)
    stages = []
    try:
        stages.append(adapter.account())
        stages.append(adapter.root())
        if link:
            if args.catalog or args.episode_index is not None:
                videos = adapter.share_catalog(link)
                stages.append({'stage': 'share_catalog', 'outcome': 'ok', 'video_count': len(videos)})
                if args.episode_index is not None:
                    if args.episode_index >= len(videos):
                        raise Pan115Error('selection', 'index_out_of_range')
                    video = videos[args.episode_index]
                    stages.append({'stage': 'selection', 'outcome': 'ok', 'episode_index': args.episode_index,
                                   'size_bytes': video.size})
            else:
                stages.append(adapter.share(link))
    except Pan115Error as error:
        stages.append(error.summary)
    print(json.dumps({'provider': '115', 'stages': stages, 'media_verified': False}, indent=2))
    return int(stages[-1]['outcome'] != 'ok')


if __name__ == '__main__':
    raise SystemExit(main())
