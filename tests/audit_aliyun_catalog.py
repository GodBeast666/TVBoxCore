"""Quietly verify an Aliyun share catalog and optionally select one video."""

import argparse
import getpass
import json
import sys

from source_aliyun_catalog import AliyunCatalogError, AliyunShareCatalog


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--episode-index', type=int, help='zero-based index in the full video catalog')
    parser.add_argument('--stdin', action='store_true', help='read the link from a pipe rather than prompting')
    args = parser.parse_args()
    if args.episode_index is not None and args.episode_index < 0:
        parser.error('--episode-index must be non-negative')
    link = sys.stdin.readline(2049).strip() if args.stdin else getpass.getpass('Aliyun share URL: ').strip()
    stages = []
    try:
        videos = AliyunShareCatalog(lambda: None).catalog(link)
        stages.append({'stage': 'share_catalog', 'outcome': 'ok', 'video_count': len(videos)})
        if args.episode_index is not None:
            if args.episode_index >= len(videos):
                raise AliyunCatalogError('selection', 'index_out_of_range')
            stages.append({'stage': 'selection', 'outcome': 'ok', 'episode_index': args.episode_index,
                           'size_bytes': videos[args.episode_index].size})
    except AliyunCatalogError as error:
        stages.append(error.summary)
    print(json.dumps({'provider': 'aliyun', 'stages': stages, 'account_session_used': False,
                      'media_verified': False}, indent=2))
    return int(stages[-1]['outcome'] != 'ok')


if __name__ == '__main__':
    raise SystemExit(main())
