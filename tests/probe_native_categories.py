"""Probe native home categories and their first pages for selected JAR sites."""

import argparse
import ctypes
import json
import re
import sys
from pathlib import Path

from replay_misatv_channel import site_config


def bind(dll, name, result, *arguments):
    function = getattr(dll, 'tvbox_' + name)
    function.restype = result
    function.argtypes = arguments
    return function


def decode_json(value):
    if value is None:
        return None
    try:
        return json.loads(value.decode('utf-8'))
    except (UnicodeDecodeError, json.JSONDecodeError):
        return None


def is_configuration_category(category):
    text = str(category.get('type_name', '')).lower()
    return any(marker in text for marker in ('config', 'peizhi', '配置', '登录', '登陆'))


def probe(dll_path, jar_path, preferences_path, key, package_name, log_path,
          max_categories):
    name, config = site_config(preferences_path, key, jar_path)
    library = ctypes.CDLL(str(dll_path))
    handle_type = ctypes.c_void_p
    string_type = ctypes.c_char_p
    integer_type = ctypes.c_int

    create = bind(library, 'create', handle_type)
    destroy = bind(library, 'destroy', None, handle_type)
    set_option = bind(library, 'set_option', integer_type, handle_type,
                      string_type, string_type)
    load = bind(library, 'load_config', integer_type, handle_type, string_type)
    home = bind(library, 'home_content', string_type, handle_type,
                string_type, integer_type)
    category = bind(library, 'category_content', string_type, handle_type,
                    string_type, string_type, string_type, integer_type, string_type)
    last_error = bind(library, 'last_error', string_type, handle_type)

    engine = create()
    if not engine:
        raise RuntimeError(f'{key}: tvbox_create returned NULL')

    try:
        set_option(engine, b'log_file', str(log_path).encode('utf-8'))
        set_option(engine, b'log_level', b'debug')
        set_option(engine, b'android.package_name', package_name.encode('utf-8'))
        config_result = load(engine, json.dumps(config, ensure_ascii=False).encode('utf-8'))
        if config_result != 0:
            error = (last_error(engine) or b'').decode('utf-8', errors='replace')
            raise RuntimeError(f'{key}: load_config={config_result}: {error}')

        site_key = config['sites'][0]['key']
        home_bytes = home(engine, site_key.encode('utf-8'), 1)
        home_result = decode_json(home_bytes)
        if not isinstance(home_result, dict):
            error = (last_error(engine) or b'').decode('utf-8', errors='replace')
            return {
                'key': key,
                'api': name,
                'packageName': package_name,
                'homeBytes': 0 if home_bytes is None else len(home_bytes),
                'homeError': error,
                'categories': [],
                'log': str(log_path),
            }

        categories = home_result.get('class')
        categories = categories if isinstance(categories, list) else []
        home_items = home_result.get('list')
        candidates = [item for item in categories
                      if isinstance(item, dict) and not is_configuration_category(item)]
        rows = []
        for item in candidates[:max_categories]:
            category_id = item.get('type_id')
            if category_id is None:
                continue
            raw = category(engine, site_key.encode('utf-8'), str(category_id).encode('utf-8'),
                           b'1', 1, b'{}')
            result = decode_json(raw)
            item_list = result.get('list') if isinstance(result, dict) else None
            rows.append({
                'id': str(category_id),
                'name': item.get('type_name'),
                'responseBytes': 0 if raw is None else len(raw),
                'itemCount': len(item_list) if isinstance(item_list, list) else 0,
                'error': None if raw is not None else
                    (last_error(engine) or b'').decode('utf-8', errors='replace'),
            })

        return {
            'key': key,
            'api': name,
            'packageName': package_name,
            'homeBytes': len(home_bytes) if home_bytes is not None else 0,
            'homeItemCount': len(home_items) if isinstance(home_items, list) else 0,
            'homeCategoryCount': len(categories),
            'categories': rows,
            'log': str(log_path),
        }
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path)
    parser.add_argument('jar', type=Path)
    parser.add_argument('preferences', type=Path)
    parser.add_argument('keys', nargs='+')
    parser.add_argument('--log-dir', type=Path, default=Path('build/native-category-probes'))
    parser.add_argument('--max-categories', type=int, default=2)
    parser.add_argument('--package-name', default='com.github.tvbox.osc')
    args = parser.parse_args()
    if args.max_categories < 1:
        parser.error('--max-categories must be positive')

    dll_path = args.dll.resolve(strict=True)
    jar_path = args.jar.resolve(strict=True)
    preferences_path = args.preferences.resolve(strict=True)
    args.log_dir.mkdir(parents=True, exist_ok=True)

    reports = []
    for index, key in enumerate(args.keys, 1):
        file_key = re.sub(r'[^A-Za-z0-9_-]+', '_', key).strip('_') or 'site'
        reports.append(probe(dll_path, jar_path, preferences_path, key, args.package_name,
                             args.log_dir / f'{index:02d}-{file_key}.log', args.max_categories))

    sys.stdout.reconfigure(encoding='utf-8')
    print(json.dumps(reports, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
