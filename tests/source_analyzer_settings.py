"""Locations shared by the desktop analyzer and its command-line entry point.

所有路径都以本文件所在的项目根为基准解析，不写死盘符；设置文件里项目内/外的
绝对路径在保存时会转成相对路径，因此整个文件夹搬到别的电脑或盘符后仍可运行。
"""

import json
import os
import re
import stat
from pathlib import Path


# 项目根：tests 的上一级。基于本文件定位，不受当前工作目录影响。
PROJECT_DIR = Path(__file__).resolve().parents[1]
DEFAULT_CACHE_DIR = PROJECT_DIR / 'source-analyzer-cache'
DEFAULT_CLOUD_CACHE_DIR = PROJECT_DIR / 'source-analyzer-cloud-cache'
SETTINGS_PATH = PROJECT_DIR / 'source-analyzer-settings.json'
DEFAULT_WORKERS = 4
MAX_WORKERS = 16

# 设置中按路径保存的字段：写出时相对化，读入时按项目根解析。
PATH_FIELDS = ('dll', 'cache_dir', 'jar', 'jvm_runtime', 'jvm_jar', 'jvm_companion',
               'jvm_trace_java', 'jvm_trace_payloads', 'cloud_cache_dir', 'potplayer')


def worker_count(value):
    text = str(value).strip()
    if not re.fullmatch(r'[0-9]{1,2}', text) or not 1 <= int(text) <= MAX_WORKERS:
        raise ValueError(f'并发线程数需为 1–{MAX_WORKERS} 之间的整数。')
    return int(text)


def read_settings(path=SETTINGS_PATH):
    try:
        settings = json.loads(path.read_text(encoding='utf-8-sig'))
    except FileNotFoundError:
        return {}
    if not isinstance(settings, dict):
        raise ValueError('分析工具配置应为 JSON 对象')
    return settings


def read_source_history(settings):
    values = settings.get('source_history', [settings.get('loaded_source')])
    if not isinstance(values, list):
        return []
    return list(dict.fromkeys(value.strip() for value in values if isinstance(value, str) and value.strip()))


def resolve_path(value, base=PROJECT_DIR):
    """把设置中的路径解析为绝对路径；相对路径一律以项目根为基准。"""
    if not value:
        return None
    path = Path(os.path.expandvars(str(value))).expanduser()
    if not path.is_absolute():
        path = base / path
    return path.resolve()


def relativize(value, base=PROJECT_DIR):
    """把绝对路径写成相对项目根的路径，避免把盘符/用户名写死到配置里。"""
    if not value:
        return value
    path = Path(os.path.expandvars(str(value))).expanduser()
    if not path.is_absolute():
        return path.as_posix()
    try:
        return Path(os.path.relpath(path, base)).as_posix()
    except ValueError:
        # 跨盘符无法求相对路径时保留原值。
        return str(value)


def absolutize_settings(settings, base=PROJECT_DIR):
    """把设置里的路径字段按项目根解析成绝对路径（供界面显示与运行使用）。"""
    advanced = settings.get('advanced')
    if not isinstance(advanced, dict):
        return settings
    resolved = dict(advanced)
    for key in PATH_FIELDS:
        value = resolved.get(key)
        if isinstance(value, str) and value:
            path = resolve_path(value, base)
            if path is not None:
                resolved[key] = str(path)
    settings = dict(settings)
    settings['advanced'] = resolved
    return settings


def cache_directory(value, default=DEFAULT_CACHE_DIR):
    if not value:
        return default
    path = resolve_path(value)
    if path.exists() and not path.is_dir():
        raise ValueError(f'缓存路径应为目录：{path}')
    return path


def clear_cached_carriers(root):
    """Remove generated carrier files from a potentially shared directory."""
    if not root.is_dir():
        return 0, 0
    patterns = {
        'http': r'[0-9a-f]{64}\.json',
        'digest': r'(?:spider\.(?:jar|dex)|[0-9a-f]{64}\.(?:jar|dex)|classes\d*\.dex|index-v2(?:-[0-9a-f]{64}|-embedded-v2)?\.idx)',
        'legacy': r'spider\.(?:jar|dex)',
        'payload': r'classes\d*\.dex',
        'sidecar': r'[0-9a-f]{64}\.jar',
    }
    removed = failed = 0

    def clean(directory, kind):
        nonlocal removed, failed
        try:
            if directory.resolve() != directory or not directory.is_relative_to(root):
                return
            for entry in directory.iterdir():
                try:
                    info = entry.lstat()
                    if (getattr(info, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                        continue
                    if stat.S_ISREG(info.st_mode) and re.fullmatch(patterns[kind], entry.name):
                        entry.unlink()
                        removed += 1
                    elif stat.S_ISDIR(info.st_mode):
                        if kind == 'digest' and entry.name == 'payload':
                            clean(entry, 'payload')
                        elif kind == 'legacy' and entry.name == 'payload-dex':
                            clean(entry, 'sidecar')
                except FileNotFoundError:
                    continue
                except OSError:
                    failed += 1
            if not any(directory.iterdir()):
                directory.rmdir()
        except FileNotFoundError:
            pass
        except (OSError, RuntimeError):
            failed += 1

    for entry in root.iterdir():
        try:
            info = entry.lstat()
        except FileNotFoundError:
            continue
        if (not stat.S_ISDIR(info.st_mode) or
                getattr(info, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
            continue
        if entry.name == 'http':
            clean(entry, 'http')
        elif re.fullmatch(r'[0-9a-f]{64}', entry.name):
            clean(entry, 'digest')
        elif re.fullmatch(r'source-[a-z0-9_]{8}', entry.name):
            clean(entry, 'legacy')
    return removed, failed
