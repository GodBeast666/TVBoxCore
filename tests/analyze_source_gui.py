"""Desktop front end for the TVBoxCore subscription analyzer."""

import argparse
import base64
import hashlib
import json
import os
import queue
import re
import threading
import time
import tkinter as tk
from collections import OrderedDict
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from pathlib import Path
from time import perf_counter
from tkinter import filedialog, font, messagebox, ttk

from analyze_source import (DEFAULT_DLL, PREVIEW_FOUND, AnalysisCancelled, channel_latency_runtime, default_output,
                            measure_channel_latency,
                            object_list, positive, run_analysis, run_playback, scrub,
                            search_channel, supports_channel_search)
from source_analyzer_settings import (DEFAULT_CACHE_DIR, DEFAULT_CLOUD_CACHE_DIR, DEFAULT_WORKERS, MAX_WORKERS,
                                      PATH_FIELDS, SETTINGS_PATH, cache_directory, clear_cached_carriers,
                                      read_settings, read_source_history, relativize, resolve_path, worker_count)
from source_cancellation import cancellation_scope
from source_cloud_login import CloudCache, DEVICE_PROVIDERS, PROVIDERS, run_cloud_queue
from source_inventory import atomic_cache_write, discover, remote, resolve
from source_playback import CatalogChoice, episode_display_name, episode_list, item_can_play, locate_potplayer
from source_reference import import_cat


TITLE = 'TVBoxCore 频道分析'
HOME_PRIORITY = {'备用目录': 0, '首页推荐': 1, '首页': 2}
PREVIEW_LABELS = ('上次首页', '上次备用目录')
PREVIEW_TTL = 120
LIGHT_THEME = {
    'bg': '#f1f5f9', 'panel': '#ffffff', 'ink': '#17283a', 'muted': '#45596c',
    'blue': '#1755c3', 'line': '#dce5ef', 'latency_green': '#17633b',
    'button': '#e7edf5', 'button_hover': '#d8e7ff', 'button_disabled': '#cbd5e1',
    'disabled_ink': '#40546a', 'accent': '#1755c3', 'accent_hover': '#12449b',
    'accent_disabled': '#cbd5e1', 'accent_ink': '#ffffff', 'media': '#e9eff6',
    'selection': '#dbeaff', 'selection_ink': '#153664', 'finding': '#844405',
    'issue_bg': '#fff6e9', 'error': '#984304', 'input': '#f6f8fc',
}
DARK_THEME = {
    'bg': '#111820', 'panel': '#1a2530', 'ink': '#e7edf5', 'muted': '#a6b4c3',
    'blue': '#83b4ff', 'line': '#354454', 'latency_green': '#7ee0a3',
    'button': '#293643', 'button_hover': '#37495b', 'button_disabled': '#303c48',
    'disabled_ink': '#98a6b5', 'accent': '#2869c4', 'accent_hover': '#3478d6',
    'accent_disabled': '#394858', 'accent_ink': '#ffffff', 'media': '#222f3b',
    'selection': '#29486a', 'selection_ink': '#f0f6ff', 'finding': '#ffd18a',
    'issue_bg': '#473a25', 'error': '#ffbf91', 'input': '#141e28',
}
THEMES = {'light': LIGHT_THEME, 'dark': DARK_THEME}
# Keep the original light palette constants available to existing test helpers.
BG = LIGHT_THEME['bg']
PANEL = LIGHT_THEME['panel']
INK = LIGHT_THEME['ink']
MUTED = LIGHT_THEME['muted']
BLUE = LIGHT_THEME['blue']
LINE = LIGHT_THEME['line']
LATENCY_GREEN = LIGHT_THEME['latency_green']
REFRESH_ICON = '''#define refresh_width 12
#define refresh_height 12
static unsigned char refresh_bits[] = {
  0x00,0x00, 0x70,0x04, 0x88,0x04, 0x04,0x05, 0x04,0x06, 0x84,0x07,
  0x00,0x00, 0x00,0x02, 0x04,0x02, 0x8c,0x01, 0xf0,0x00, 0x00,0x00};'''
# Rasterized Lucide folder-open (0.289.0), ISC license.
# Copyright (c) for portions of Lucide are held by Cole Bemis 2013-2022 as part
# of Feather (MIT). All other copyright (c) for Lucide are held by Lucide Contributors 2022.
# Permission to use, copy, modify, and/or distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
FOLDER_ICON = '''#define folder_width 18
#define folder_height 18
static unsigned char folder_bits[] = {
  0x00,0x00,0x00, 0x7c,0x00,0x00, 0xfe,0x00,0x00, 0x82,0x01,0x00, 0x82,0x7f,0x00,
  0x02,0xc0,0x00, 0x02,0xc0,0x00, 0xe2,0xff,0x01, 0x62,0x80,0x01, 0x32,0x00,0x01,
  0x12,0x80,0x01, 0x02,0x80,0x01, 0x02,0x80,0x01, 0x02,0xc0,0x00, 0xfe,0xff,0x00,
  0xfc,0x7f,0x00, 0x00,0x00,0x00, 0x00,0x00,0x00};'''
FIELDS = (
    ('dll', '原生 DLL', 'file'),
    ('cache_dir', 'JAR / DEX 缓存目录', 'dir'),
    ('cloud_cache_dir', '网盘缓存目录', 'dir'),
    ('potplayer', 'PotPlayer 程序', 'file'),
    ('jvm_runtime', 'JVM 版本目录', 'dir'),
    ('jvm_trace_java', '追踪用 Java 21', 'file'),
    ('jvm_trace_payloads', '追踪用配套缓存', 'dir'),
    ('jar', '原始 JAR / DEX', 'file'),
    ('jvm_jar', '已转换的 JVM JAR', 'file'),
    ('jvm_companion', 'JVM 配套 JAR', 'file'),
    ('class_name', 'Spider 入口类', ''),
    ('source_ext', '源扩展 ext', ''),
    ('js_engine', 'drpy 引擎地址', ''),
    ('category', '分类 ID（每行一个）', 'multiline'),
    ('page', '页码', ''),
    ('extend', '分类筛选 JSON', ''),
    ('detail_id', '详情 ID', ''),
    ('flag', '播放线路', ''),
    ('timeout', '调用超时（秒）', ''),
    ('workers', '并发线程数', 'workers'),
)
DEFAULT_FIELDS = {'dll': str(DEFAULT_DLL), 'cache_dir': str(DEFAULT_CACHE_DIR),
                  'cloud_cache_dir': str(DEFAULT_CLOUD_CACHE_DIR),
                  'page': '1', 'extend': '{}', 'timeout': '25', 'workers': str(DEFAULT_WORKERS)}
OPTION_GROUPS = (
    ('常用', ('dll', 'cache_dir', 'cache_enabled', 'class_name', 'source_ext', 'js_engine', 'timeout', 'workers')),
    ('调用参数', ('category', 'page', 'extend', 'detail_id', 'flag')),
    ('播放与网盘', ('potplayer', 'cloud_cache_dir', 'auto_cloud_approval', 'remember_cloud_approval')),
    ('JVM 对照', ('jar', 'jvm_runtime', 'jvm_jar', 'jvm_companion', 'jvm_trace_java', 'jvm_trace_payloads')),
)
CLOUD_APPROVAL_LABELS = {'quarkCookie': '夸克网盘', 'ucCookie': 'UC 网盘'}
RUNTIME_REQUIRED = '请选择 JVM环境 或 TVB-Core。'
DEFAULT_WINDOW_SIZE = (1140, 720)
MIN_WINDOW_SIZE = (900, 600)


def channel_jobs(items, workers, cancelled, task, args, check_cancel):
    """Keep only a worker-sized batch in flight and never start another after Stop."""
    items = iter(items)

    def run(channel):
        with cancellation_scope(check_cancel):
            check_cancel()
            return task(channel, args, check_cancel)

    pool = ThreadPoolExecutor(max_workers=workers)
    pending = {}
    try:
        while not cancelled.is_set():
            while len(pending) < workers and not cancelled.is_set():
                entry = next(items, None)
                if entry is None:
                    break
                key, channel = entry
                pending[pool.submit(run, channel)] = key
            if not pending or cancelled.is_set():
                break
            completed, _ = wait(pending, timeout=0.1, return_when=FIRST_COMPLETED)
            for future in completed:
                if cancelled.is_set():
                    break
                yield pending.pop(future), future
    finally:
        pool.shutdown(cancel_futures=True)


def visible_title(root, width, x, y):
    # Tk's Windows screen size covers only the primary display.
    if os.name == 'nt':
        from ctypes import byref, windll
        from ctypes.wintypes import RECT
        title = RECT(x + 32, y + 8, x + width - 32, y + 30)
        return bool(windll.user32.MonitorFromRect(byref(title), 0))
    return x + width - 32 > 0 and x + 32 < root.winfo_screenwidth() and 0 <= y < root.winfo_screenheight()


def bind_tooltip(widget, text):
    timer = tip = None

    def show():
        nonlocal timer, tip
        timer = None
        if widget.instate(('disabled',)):
            return
        tip = tk.Toplevel(widget)
        tip.overrideredirect(True)
        tip.attributes('-topmost', True)
        tip.geometry(f'+{widget.winfo_rootx()}+{widget.winfo_rooty() + widget.winfo_height() + 4}')
        label = text() if callable(text) else text
        ttk.Label(tip, text=label, style='Panel.TLabel', padding=(7, 4), relief='solid').pack()

    def hide(_event):
        nonlocal timer, tip
        if timer is not None:
            widget.after_cancel(timer)
            timer = None
        if tip is not None:
            if tip.winfo_exists():
                tip.destroy()
            tip = None

    def hover(event):
        nonlocal timer
        hide(event)
        timer = widget.after(500, show)

    widget.bind('<Enter>', hover, add='+')
    for event in ('<Leave>', '<ButtonPress-1>', '<Destroy>'):
        widget.bind(event, hide, add='+')


def tree_with_scroll(parent, *, on_scroll=None, **options):
    frame = ttk.Frame(parent, style='Panel.TFrame')
    frame.columnconfigure(0, weight=1)
    frame.rowconfigure(0, weight=1)
    tree = ttk.Treeview(frame, **options)
    scroll = ttk.Scrollbar(frame, command=tree.yview)
    def scrolled(first, last):
        scroll.set(first, last)
        if on_scroll:
            on_scroll()

    tree.configure(yscrollcommand=scrolled)
    tree.grid(row=0, column=0, sticky='nsew')
    scroll.grid(row=0, column=1, sticky='ns')
    return frame, tree


class AnalyzerWindow:
    def __init__(self, root, settings_path=SETTINGS_PATH):
        self.root = root
        self.settings_path = settings_path
        self.save_timer = None
        status = '就绪'
        try:
            saved = read_settings(settings_path)
        except (OSError, ValueError) as error:
            saved = {}
            status = f'配置读取失败，已使用默认值 · {error}'

        def setting(key, default):
            value = saved.get(key)
            return value if isinstance(value, type(default)) else default

        self.events = queue.Queue()
        self.cancel = threading.Event()
        self.running = False
        self.active_jobs = {}
        self.analysis_allowed = threading.Event()
        self.analysis_allowed.set()
        self.job_started_at = None
        self.active_relay = None
        self.episode_dialog = None
        self.spider_dialog = None
        self.card_buttons = []
        self.card_items = []
        self.card_batch_job = None
        self.card_context = None
        self.card_heading = None
        self.cloud_window = None
        self.cloud_status = {}
        self.cloud_refresh = threading.Event()
        self.cloud_submit = threading.Event()
        self.closing = False
        self.channels = []
        self.channel_latencies = {}
        self.latency_pending = set()
        self.latency_controls = {}
        self.latency_redraw = None
        self.subscriptions = []
        self.loaded_source = ''
        self.notes = []
        self.stages = {}
        self.output = None
        self.displayed_item = None
        self.detail_context = None
        advanced = setting('advanced', {})
        self.options = {key: advanced[key] if isinstance(advanced.get(key), str) else DEFAULT_FIELDS.get(key, '')
                        for key, _, _ in FIELDS}
        try:
            self.options['workers'] = str(worker_count(advanced.get('workers', DEFAULT_WORKERS)))
        except ValueError:
            self.options['workers'] = str(DEFAULT_WORKERS)
        self.options['cache_dir'] = self.options['cache_dir'] or str(DEFAULT_CACHE_DIR)
        self.options['cloud_cache_dir'] = self.options['cloud_cache_dir'] or str(DEFAULT_CLOUD_CACHE_DIR)
        for key in PATH_FIELDS:
            value = self.options.get(key)
            if value:
                resolved = resolve_path(value)
                if resolved is not None:
                    self.options[key] = str(resolved)
        self.last_loaded = setting('loaded_source', '').strip()
        self.source_history = read_source_history(saved)
        self.forgotten_source = ''
        self.last_selection = setting('selection', {})
        self.source = tk.StringVar(value=setting('source', ''))
        self.filter = tk.StringVar(value=setting('filter', ''))
        self.keyword = tk.StringVar(value=setting('keyword', ''))
        self.jvm = tk.BooleanVar(value=setting('jvm', False))
        self.tvb_core = tk.BooleanVar(value=setting('tvb_core', True))
        self.cache_enabled = tk.BooleanVar(value=setting('cache_enabled', True))
        self.cloud_reuse = tk.BooleanVar(value=setting('cloud_reuse', True))
        self.auto_cloud_approval = tk.BooleanVar(value=setting('auto_cloud_approval', False) is True)
        self.remember_cloud_approval = tk.BooleanVar(value=setting('remember_cloud_approval', True))
        self.cloud_approvals = {grant for grant in setting('cloud_approvals', [])
                                if isinstance(grant, str) and len(grant) == 64}
        self.layout = setting('window_layout', {})
        self.dark_mode = setting('dark_mode', False)
        self.palette = THEMES['dark' if self.dark_mode else 'light']
        self.layout_ready = False
        self.layout_restore_timer = None
        self.selection = tk.StringVar(value='选择频道')
        self.description = tk.StringVar(value='加载源后，在左栏选择要分析的频道。')
        self.count = tk.StringVar(value='0 个频道')
        self.finding = tk.StringVar()
        self.content_group = tk.StringVar()
        self.content_side = tk.StringVar(value='原生 DLL')
        self.content_documents = {}
        self.search_rows_pending = None
        self.source_search_items = {}
        self.source_search_errors = {}
        self.source_search_summary = tk.StringVar(value='尚未搜索')
        self.source_search_error = tk.StringVar()
        self.source_search_counts = None
        self.home_previews = OrderedDict()
        self.home_preview_key = None
        self.status = tk.StringVar(value=status)
        self.footer_status = tk.StringVar(value=status)
        self.status.trace_add('write', self.render_footer_status)
        self.styles()
        self.restore_window_geometry()
        self.build()
        for variable in (self.source, self.filter, self.keyword, self.jvm, self.tvb_core):
            variable.trace_add('write', self.schedule_save)
        for variable in (self.jvm, self.tvb_core):
            variable.trace_add('write', self.runtime_changed)
        self.cache_enabled.trace_add('write', self.cache_changed)
        self.keyword.trace_add('write', lambda *_: self.refresh_actions())
        root.bind('<Configure>', self.window_configured, add='+')
        root.bind('<Map>', self.window_mapped, add='+')
        if root.winfo_ismapped():
            root.after_idle(self.restore_layout)
        if not settings_path.exists():
            self.save_settings()
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.poll_timer = root.after(80, self.poll)

    def schedule_save(self, *_):
        if self.save_timer is not None:
            self.root.after_cancel(self.save_timer)
        self.save_timer = self.root.after(350, self.save_settings)

    def save_settings(self):
        if self.save_timer is not None:
            self.root.after_cancel(self.save_timer)
            self.save_timer = None
        self.capture_layout()
        advanced = {key: (relativize(value) if key in PATH_FIELDS and isinstance(value, str) else value)
                    for key, value in self.options.items()}
        source = self.source.get()
        settings = {'source': '' if source.strip() == self.forgotten_source else source,
                    'filter': self.filter.get(), 'keyword': self.keyword.get(),
                    'jvm': self.jvm.get(), 'tvb_core': self.tvb_core.get(), 'cloud_reuse': self.cloud_reuse.get(),
                    'auto_cloud_approval': self.auto_cloud_approval.get(),
                    'remember_cloud_approval': self.remember_cloud_approval.get(),
                    'cloud_approvals': sorted(self.cloud_approvals),
                    'cache_enabled': self.cache_enabled.get(), 'dark_mode': self.dark_mode,
                    'window_layout': self.layout,
                    'loaded_source': self.last_loaded, 'source_history': self.source_history,
                    'selection': self.last_selection, 'advanced': advanced}
        try:
            atomic_cache_write(self.settings_path, (json.dumps(settings, ensure_ascii=False, indent=2) + '\n').encode())
        except OSError as error:
            self.status.set(f'配置保存失败 · {error}')
            return False
        return True

    def restore_window_geometry(self):
        bounds = self.layout.get('bounds')
        if not (isinstance(bounds, list) and len(bounds) == 4
                and all(type(value) is int and abs(value) <= 32767 for value in bounds)):
            return
        width, height, x, y = bounds
        if width < MIN_WINDOW_SIZE[0] or height < MIN_WINDOW_SIZE[1]:
            return
        geometry = f'{width}x{height}'
        if visible_title(self.root, width, x, y):
            # A leading '+' makes a negative coordinate a literal value, not a trailing-edge offset.
            geometry += f'+{x}+{y}'
        else:
            width = max(MIN_WINDOW_SIZE[0], min(width, self.root.winfo_screenwidth() - 48))
            height = max(MIN_WINDOW_SIZE[1], min(height, self.root.winfo_screenheight() - 96))
            geometry = f'{width}x{height}'
            geometry += f'+{max(0, (self.root.winfo_screenwidth() - width) // 2)}'
            geometry += f'+{max(0, (self.root.winfo_screenheight() - height) // 2 - 24)}'
        self.root.geometry(geometry)

    def layout_columns(self):
        return {'channels': (self.channel_tree, self.channel_tree['columns']),
                'stages': (self.stage_tree, self.stage_tree['columns']),
                'cloud': (self.cloud_tree, self.cloud_tree['columns']),
                'search': (self.source_search_tree, ('#0', *self.source_search_tree['columns']))}

    def window_mapped(self, event):
        if event.widget is self.root and not self.layout_ready:
            self.root.after_idle(self.restore_layout)

    def workspace_configured(self, _event):
        if self.layout_restore_timer is not None:
            self.root.after_idle(self.restore_layout)

    def restore_layout(self):
        if self.layout_ready or not self.root.winfo_ismapped():
            return
        if self.layout.get('maximized') is True and self.root.state() != 'zoomed':
            self.root.state('zoomed')
            # Windows resizes the paned window after the zoom request returns.
            self.layout_restore_timer = self.root.after(100, self.restore_layout)
            return
        if self.layout_restore_timer is not None:
            self.root.after_cancel(self.layout_restore_timer)
            self.layout_restore_timer = None
        self.layout_ready = True
        self.capture_window()
        saved = self.layout.get('columns')
        for key, (tree, columns) in self.layout_columns().items():
            widths = saved.get(key) if isinstance(saved, dict) else None
            for col in columns:
                width = widths.get(col) if isinstance(widths, dict) else None
                if type(width) is int and tree.column(col, 'minwidth') <= width <= 32767:
                    tree.column(col, width=width)
        sash = self.layout.get('sash', 330)
        if type(sash) is not int:
            sash = 330
        self.workspace.sashpos(0, max(160, min(sash, self.workspace.winfo_width() - 160)))
        self.schedule_latency_controls()

    def layout_adjusted(self, _event):
        if self.capture_layout():
            self.schedule_save()

    def window_configured(self, event):
        if event.widget is self.root and self.capture_window():
            self.schedule_save()

    def capture_window(self):
        root = self.root
        if not self.layout_ready or not root.winfo_ismapped() or root.state() not in ('normal', 'zoomed'):
            return False
        maximized = root.state() == 'zoomed'
        changed = self.layout.get('maximized') is not maximized
        self.layout['maximized'] = maximized
        if not maximized:
            bounds = [root.winfo_width(), root.winfo_height(), root.winfo_x(), root.winfo_y()]
            changed |= self.layout.get('bounds') != bounds
            self.layout['bounds'] = bounds
        return changed

    def capture_layout(self):
        if not self.layout_ready or self.root.state() not in ('normal', 'zoomed'):
            return False
        changed = self.capture_window()
        layout = {'sash': self.workspace.sashpos(0),
                  'columns': {key: {col: tree.column(col, 'width') for col in cols}
                              for key, (tree, cols) in self.layout_columns().items()}}
        changed |= any(self.layout.get(key) != value for key, value in layout.items())
        self.layout.update(layout)
        return changed

    def cache_changed(self, *_):
        self.home_previews.clear()
        self.schedule_save()

    def styles(self):
        root = self.root
        root.title(TITLE)
        root.geometry('%dx%d' % DEFAULT_WINDOW_SIZE)
        root.minsize(*MIN_WINDOW_SIZE)
        for name in ('TkDefaultFont', 'TkTextFont', 'TkHeadingFont'):
            font.nametofont(name).configure(family='Microsoft YaHei UI', size=10)
        self.style = ttk.Style(root)
        self.style.theme_use('clam')
        self.apply_theme()

    def apply_theme(self):
        colors = self.palette
        root = self.root
        root.configure(background=colors['bg'])
        style = self.style
        style.configure('.', background=colors['bg'], foreground=colors['ink'])
        style.configure('TFrame', background=colors['bg'])
        style.configure('TLabel', background=colors['bg'], foreground=colors['ink'])
        style.configure('Panel.TFrame', background=colors['panel'])
        style.configure('Panel.TLabel', background=colors['panel'], foreground=colors['ink'])
        style.configure('Muted.TLabel', background=colors['panel'], foreground=colors['muted'])
        style.configure('Status.TLabel', background=colors['bg'], foreground=colors['muted'])
        style.configure('Title.TLabel', background=colors['bg'], foreground=colors['ink'],
                        font=('Microsoft YaHei UI', 20, 'bold'))
        style.configure('Section.TLabel', background=colors['panel'], foreground=colors['ink'],
                        font=('Microsoft YaHei UI', 13, 'bold'))
        style.configure('Finding.TLabel', background=colors['panel'], foreground=colors['finding'])
        style.configure('Panel.TCheckbutton', background=colors['panel'], foreground=colors['ink'],
                        padding=(0, 4))
        style.map('Panel.TCheckbutton', background=[('active', colors['panel'])],
                  foreground=[('disabled', colors['muted'])])
        style.configure('TButton', padding=(10, 7), background=colors['button'],
                        foreground=colors['ink'], bordercolor=colors['line'], focuscolor=colors['blue'])
        style.map('TButton', background=[('disabled', colors['button_disabled']),
                                        ('active', colors['button_hover'])],
                  foreground=[('disabled', colors['disabled_ink'])],
                  bordercolor=[('focus', colors['blue'])])
        style.configure('ThemeIcon.TButton', padding=(5, 5), focuscolor=colors['blue'])
        style.configure('Accent.TButton', background=colors['accent'], foreground=colors['accent_ink'],
                        bordercolor=colors['accent'], focuscolor=colors['blue'])
        style.map('Accent.TButton', background=[('disabled', colors['accent_disabled']),
                                                ('active', colors['accent_hover'])],
                  foreground=[('disabled', colors['disabled_ink'])])
        style.configure('TEntry', padding=(7, 6), fieldbackground=colors['input'],
                        foreground=colors['ink'], bordercolor=colors['line'])
        style.map('TEntry', fieldbackground=[('disabled', colors['bg'])],
                  foreground=[('disabled', colors['muted'])])
        style.configure('TCombobox', fieldbackground=colors['input'], background=colors['button'],
                        foreground=colors['ink'], arrowcolor=colors['ink'], bordercolor=colors['line'])
        style.map('TCombobox', fieldbackground=[('readonly', colors['input']),
                                                ('disabled', colors['bg'])],
                  foreground=[('readonly', colors['ink']), ('disabled', colors['muted'])])
        style.configure('TSpinbox', fieldbackground=colors['input'], background=colors['button'],
                        foreground=colors['ink'], arrowcolor=colors['ink'], bordercolor=colors['line'])
        style.configure('TNotebook', background=colors['bg'], bordercolor=colors['line'])
        style.configure('TNotebook.Tab', background=colors['button'], foreground=colors['muted'],
                        bordercolor=colors['line'], padding=(10, 6))
        style.map('TNotebook.Tab', background=[('selected', colors['panel']),
                                               ('active', colors['button_hover'])],
                  foreground=[('selected', colors['ink'])])
        style.configure('TSeparator', background=colors['line'])
        style.configure('TScrollbar', background=colors['button'], troughcolor=colors['bg'],
                        arrowcolor=colors['muted'], bordercolor=colors['line'])
        style.configure('Compact.TEntry', padding=(6, 4))
        style.configure('Compact.TButton', padding=(8, 4))
        style.configure('Folder.TButton', padding=(6, 3))
        style.configure('Gear.TButton', font=('Segoe UI Symbol', 16), padding=(8, 3))
        style.configure('Media.TFrame', background=colors['media'])
        style.configure('Media.TLabel', background=colors['media'], foreground=colors['ink'])
        style.configure('MediaNote.TLabel', background=colors['media'], foreground=colors['muted'])
        style.configure('Treeview', rowheight=29, background=colors['panel'],
                        fieldbackground=colors['panel'], bordercolor=colors['line'],
                        foreground=colors['ink'])
        style.configure('Treeview.Heading', padding=(6, 6), background=colors['media'],
                        foreground=colors['ink'])
        style.configure('LatencyRefresh.TButton', padding=(2, 0), font=('Microsoft YaHei UI', 9))
        style.map('Treeview', background=[('selected', colors['selection'])],
                  foreground=[('selected', colors['selection_ink'])])
        style.configure('Horizontal.TProgressbar', background=colors['blue'],
                        troughcolor=colors['line'], bordercolor=colors['line'])
        self.update_tree_theme()
        self.update_native_theme(root)
        self.update_theme_button()
        if hasattr(self, 'channel_tree'):
            self.refresh_icon = tk.BitmapImage(master=self.channel_tree, data=REFRESH_ICON,
                                               foreground=colors['muted'])
            for _, button in self.latency_controls.values():
                button.configure(image=self.refresh_icon)
            self.schedule_latency_controls()

    def update_tree_theme(self):
        colors = self.palette
        for name in ('channel_tree', 'stage_tree', 'source_search_tree'):
            tree = getattr(self, name, None)
            if tree is None or not tree.winfo_exists():
                continue
            tree.tag_configure('branch', foreground=colors['muted'])
            tree.tag_configure('branch-error', foreground=colors['error'])
            tree.tag_configure('issue', foreground=colors['error'], background=colors['issue_bg'])

    def update_native_theme(self, parent):
        colors = self.palette
        qr_image = getattr(self, 'cloud_qr_image', None)
        for widget in parent.winfo_children():
            if isinstance(widget, tk.Toplevel):
                widget.configure(background=colors['bg'])
            elif isinstance(widget, tk.Canvas):
                widget.configure(background=colors['panel'])
            elif isinstance(widget, tk.Text):
                widget.configure(background=colors['input'], foreground=colors['ink'],
                                 insertbackground=colors['ink'], selectbackground=colors['selection'],
                                 selectforeground=colors['selection_ink'],
                                 highlightbackground=colors['line'], highlightcolor=colors['blue'])
            elif isinstance(widget, tk.Frame):
                widget.configure(background=colors['panel'])
            elif isinstance(widget, tk.Label) and widget is not qr_image:
                widget.configure(background=colors['panel'], foreground=colors['ink'])
            self.update_native_theme(widget)

    def update_theme_button(self):
        button = getattr(self, 'theme_button', None)
        if button is not None and button.winfo_exists():
            icon_name = 'theme-sun.png' if self.dark_mode else 'theme-moon.png'
            icon_path = Path(__file__).resolve().parent / 'assets' / icon_name
            icon = tk.PhotoImage(master=button, file=str(icon_path))
            label = '切换到浅色模式' if self.dark_mode else '切换到夜间模式'
            button.configure(text=label, image=icon, compound='image')
            button.theme_icon = icon

    def toggle_theme(self):
        self.dark_mode = not self.dark_mode
        self.palette = THEMES['dark' if self.dark_mode else 'light']
        self.apply_theme()
        self.save_settings()

    def build(self):
        root = self.root
        root.columnconfigure(0, weight=1)
        root.rowconfigure(2, weight=1)
        ttk.Label(root, text=TITLE, style='Title.TLabel').grid(row=0, column=0, sticky='w',
                                                               padx=22, pady=(14, 10))
        header_actions = ttk.Frame(root, name='header_actions')
        header_actions.grid(row=0, column=0, sticky='e', padx=22, pady=(14, 10))
        self.cache_check = ttk.Checkbutton(header_actions, text='启用 JAR 缓存', variable=self.cache_enabled)
        self.cache_check.grid(row=0, column=0, padx=(0, 8))
        self.clear_cache_button = ttk.Button(header_actions, text='清理缓存…', style='Compact.TButton',
                                             command=self.clear_cache)
        self.clear_cache_button.grid(row=0, column=1, padx=(0, 14))
        self.theme_button = ttk.Button(header_actions, style='ThemeIcon.TButton',
                                        command=self.toggle_theme)
        self.update_theme_button()
        bind_tooltip(self.theme_button, lambda: self.theme_button.cget('text'))
        self.theme_button.grid(row=0, column=2, padx=(0, 8))
        self.settings = ttk.Button(header_actions, text='⚙', width=3, style='Gear.TButton', command=self.edit_options)
        self.settings.grid(row=0, column=3)

        source_bar = ttk.Frame(root, style='Panel.TFrame', padding=(14, 10))
        source_bar.grid(row=1, column=0, sticky='ew', padx=22, pady=(0, 12))
        source_bar.columnconfigure(1, weight=1)
        ttk.Label(source_bar, text='源地址或文件', style='Panel.TLabel').grid(row=0, column=0, padx=(0, 10))
        self.source_picker = ttk.Frame(source_bar, style='Panel.TFrame')
        self.source_picker.grid(row=0, column=1, sticky='ew')
        self.source_picker.columnconfigure(0, weight=1)
        self.source_entry = ttk.Entry(self.source_picker, textvariable=self.source)
        self.source_entry.grid(row=0, column=0, sticky='ew')
        self.source_entry.bind('<Return>', lambda _: self.load_source())
        self.source_entry.bind('<Down>', self.toggle_source_history)
        self.history_button = ttk.Button(self.source_picker, text='▾', width=3, command=self.toggle_source_history)
        self.history_button.grid(row=0, column=1, sticky='ns')
        self.build_source_history()
        self.browse = ttk.Button(source_bar, text='本地文件…', command=self.browse_source)
        self.load = ttk.Button(source_bar, text='加载源', style='Accent.TButton', command=self.load_source)
        for index, button in enumerate((self.browse, self.load), 2):
            button.grid(row=0, column=index, padx=(8, 0))

        self.workspace = workspace = ttk.Panedwindow(root, orient='horizontal')
        workspace.grid(row=2, column=0, sticky='nsew', padx=22)
        workspace.bind('<Configure>', self.workspace_configured, add='+')
        left = ttk.Frame(workspace, style='Panel.TFrame', padding=14)
        right = ttk.Frame(workspace, style='Panel.TFrame', padding=14)
        workspace.add(left, weight=1)
        workspace.add(right, weight=3)
        left.columnconfigure(0, weight=1)
        left.rowconfigure(2, weight=1)
        channel_header = ttk.Frame(left, style='Panel.TFrame')
        channel_header.grid(row=0, column=0, sticky='ew')
        channel_header.columnconfigure(0, weight=1)
        ttk.Label(channel_header, text='频道清单', style='Section.TLabel').grid(row=0, column=0, sticky='w')
        self.measure_all = ttk.Button(channel_header, text='全频道测速', command=self.run_channel_speed)
        self.measure_all.grid(row=0, column=1, sticky='e')
        filter_bar = ttk.Frame(left, style='Panel.TFrame')
        filter_bar.grid(row=1, column=0, sticky='ew', pady=(10, 7))
        filter_bar.columnconfigure(1, weight=1)
        ttk.Label(filter_bar, text='筛选', style='Muted.TLabel').grid(row=0, column=0, padx=(0, 8))
        self.search_entry = ttk.Entry(filter_bar, textvariable=self.filter)
        self.search_entry.grid(row=0, column=1, sticky='ew')
        ttk.Label(left, textvariable=self.count, style='Muted.TLabel').grid(row=3, column=0,
                                                                           sticky='w', pady=(7, 0))
        self.filter.trace_add('write', lambda *_: self.fill_channels())
        self.search_entry.bind('<Escape>', lambda _: self.filter.set(''))
        holder, self.channel_tree = tree_with_scroll(left, columns=('latency', 'kind', 'refresh'),
                                                  selectmode='browse', on_scroll=self.schedule_latency_controls)
        holder.configure(width=286)
        holder.grid_propagate(False)
        self.channel_tree.heading('#0', text='订阅 / 频道', anchor='w')
        self.channel_tree.heading('latency', text='延迟')
        self.channel_tree.heading('kind', text='类型 / 状态')
        self.channel_tree.column('#0', width=122, minwidth=50, stretch=False)
        self.channel_tree.column('latency', width=64, minwidth=64, stretch=False)
        self.channel_tree.column('kind', width=62, minwidth=62, stretch=False, anchor='center')
        self.channel_tree.column('refresh', width=32, minwidth=32, stretch=False)
        self.refresh_icon = tk.BitmapImage(master=self.channel_tree, data=REFRESH_ICON,
                                               foreground=self.palette['muted'])
        self.channel_tree.tag_configure('branch', foreground=self.palette['muted'])
        self.channel_tree.tag_configure('branch-error', foreground=self.palette['error'])
        self.channel_tree.bind('<<TreeviewSelect>>', self.channel_selected)
        self.channel_tree.bind('<ButtonPress-1>', self.prevent_selection_during_job)
        self.channel_tree.bind('<KeyPress>', self.prevent_selection_during_job)
        self.channel_tree.bind('<Double-1>', self.channel_double_clicked)
        for event in ('<Configure>', '<ButtonRelease-1>', '<<TreeviewOpen>>', '<<TreeviewClose>>'):
            self.channel_tree.bind(event, self.schedule_latency_controls, add='+')
        self.channel_tree.bind('<F5>', self.measure_selected_channel)
        holder.grid(row=2, column=0, sticky='nsew')

        right.columnconfigure(0, weight=1)
        right.rowconfigure(4, weight=1)
        ttk.Label(right, textvariable=self.selection, style='Section.TLabel').grid(row=0, column=0, sticky='w')
        ttk.Label(right, textvariable=self.description, style='Muted.TLabel').grid(row=1, column=0,
                                                                                 sticky='ew', pady=(2, 2))
        controls = ttk.Frame(right, style='Panel.TFrame')
        controls.grid(row=2, column=0, sticky='ew', pady=(0, 8))
        controls.columnconfigure(1, weight=1)
        runtimes = ttk.Frame(controls, style='Panel.TFrame')
        runtimes.grid(row=0, column=0, columnspan=5, sticky='e', pady=(0, 12))
        ttk.Label(runtimes, text='JAR 解析', style='Panel.TLabel').pack(side='left', padx=(0, 10))
        self.jvm_check = ttk.Checkbutton(runtimes, text='JVM环境', variable=self.jvm, style='Panel.TCheckbutton')
        self.jvm_check.pack(side='left', padx=(0, 12))
        self.tvb_core_check = ttk.Checkbutton(runtimes, text='TVB-Core', variable=self.tvb_core, style='Panel.TCheckbutton')
        self.tvb_core_check.pack(side='left')
        ttk.Label(controls, text='搜索词', style='Panel.TLabel').grid(row=1, column=0, padx=(0, 7))
        self.keyword_entry = ttk.Entry(controls, textvariable=self.keyword, width=13)
        self.keyword_entry.grid(row=1, column=1, sticky='ew')
        self.keyword_entry.bind('<Return>', lambda _: self.search.invoke() if self.search.instate(('!disabled',))
                                else self.search_all.invoke())
        self.search = ttk.Button(controls, text='本频道搜索', command=lambda: self.run_channel(search=True))
        self.search.grid(row=1, column=2, padx=(7, 0))
        self.search_all = ttk.Button(controls, text='全频道搜索', command=self.run_source_search)
        self.search_all.grid(row=1, column=3, padx=(7, 0))
        self.run = ttk.Button(controls, text='分析频道', style='Accent.TButton', command=self.run_channel)
        self.run.grid(row=1, column=4, padx=(8, 0))
        ttk.Label(right, textvariable=self.finding, style='Finding.TLabel').grid(
            row=3, column=0, sticky='ew', pady=(0, 5))

        # Channel-only controls otherwise consume the login table's viewport in a short window.
        self.channel_header_widgets = tuple(right.grid_slaves())
        self.notebook = notebook = ttk.Notebook(right)
        notebook.grid(row=4, column=0, sticky='nsew')
        self.content_panel = self.build_content(notebook)
        notebook.add(self.content_panel, text='频道内容')
        self.result_panel = result_panel = ttk.Frame(notebook, style='Panel.TFrame', padding=8)
        report_panel = ttk.Frame(notebook, style='Panel.TFrame', padding=8)
        notebook.add(result_panel, text='阶段对照')
        notebook.add(report_panel, text='完整报告')
        self.cloud_panel = self.build_cloud(notebook)
        notebook.add(self.cloud_panel, text='网盘登录')
        self.source_search_panel = self.build_source_search(notebook)
        notebook.add(self.source_search_panel, text='全频道结果')
        notebook.bind('<<NotebookTabChanged>>', self.notebook_changed)
        result_panel.columnconfigure(0, weight=1)
        result_panel.rowconfigure(1, weight=1)
        table, self.stage_tree = tree_with_scroll(
            result_panel, columns=('stage', 'dll', 'jvm', 'speed', 'diff'), show='headings',
            selectmode='browse', height=5)
        for key, label, width in [('stage', '阶段', 102), ('dll', '原生 DLL', 112),
                                  ('jvm', '参考运行时', 112), ('speed', '耗时对比', 110), ('diff', '差分', 105)]:
            self.stage_tree.heading(key, text=label, anchor='w')
            self.stage_tree.column(key, width=width, minwidth=90, anchor='w')
        self.stage_tree.tag_configure('issue', foreground=self.palette['error'],
                                       background=self.palette['issue_bg'])
        self.stage_tree.bind('<<TreeviewSelect>>', self.stage_selected)
        table.grid(row=0, column=0, sticky='ew', pady=(0, 8))
        self.details = self.text_panel(result_panel, 1)
        report_panel.columnconfigure(0, weight=1)
        report_panel.rowconfigure(0, weight=1)
        self.report_text = self.text_panel(report_panel, 0)
        self.show_text(self.details, '点击阶段查看调用参数、运行时结果、错误和字段差异。')

        footer = ttk.Frame(root)
        footer.grid(row=3, column=0, sticky='ew', padx=22, pady=10)
        footer.columnconfigure(0, weight=1)
        self.status_label = ttk.Label(footer, textvariable=self.footer_status, style='Status.TLabel',
                                      width=1, wraplength=0)
        self.status_label.grid(row=0, column=0, sticky='ew')
        self.status_label.bind('<Configure>', self.wrap_footer_status)
        self.progress = ttk.Progressbar(footer, mode='indeterminate', length=125)
        self.progress.grid(row=0, column=1, padx=8)
        self.progress.grid_remove()
        self.stop = ttk.Button(footer, text='停止任务', command=self.stop_task)
        self.stop.grid(row=0, column=2, padx=(0, 8))
        self.open_report = ttk.Button(footer, text='打开报告目录', command=self.open_output)
        self.open_report.grid(row=0, column=3)
        for widget in (workspace, *(tree for tree, _ in self.layout_columns().values())):
            widget.bind('<ButtonRelease-1>', self.layout_adjusted, add='+')
        self.refresh_actions()
        self.source.trace_add('write', lambda *_: self.refresh_actions())
        self.source_entry.focus_set()

    def build_source_history(self):
        menu = self.history_menu = ttk.Frame(self.root, style='Panel.TFrame', padding=5, relief='solid', borderwidth=1)
        menu.columnconfigure(0, weight=1)
        self.history_list, self.history_tree = tree_with_scroll(
            menu, columns=('address', 'remove'), show='', selectmode='browse')
        self.history_list.grid(row=0, column=0, sticky='ew')
        tree = self.history_tree
        tree.column('address', minwidth=48, width=240)
        tree.column('remove', width=32, minwidth=32, stretch=False, anchor='center')
        tree.bind('<Button-1>', self.click_source_history)
        tree.bind('<Return>', lambda _: self.use_source_history(tree.focus()))
        tree.bind('<Delete>', lambda _: self.remove_source_history(tree.focus()))
        self.history_empty = ttk.Label(menu, text='暂无历史源', style='Muted.TLabel', padding=5)
        self.history_empty.grid(row=0, column=0, sticky='w')
        self.history_save = ttk.Button(menu, text='保存当前源', style='Compact.TButton', command=self.save_current_source)
        self.history_save.grid(row=1, column=0, sticky='e', pady=(5, 0))
        self.root.bind('<Button-1>', self.dismiss_source_history, add='+')
        self.root.bind('<Escape>', self.dismiss_source_history, add='+')

    def toggle_source_history(self, _event=None):
        if not self.running:
            if self.history_menu.winfo_manager():
                self.history_menu.place_forget()
                self.source_entry.focus_set()
            else:
                self.refresh_source_history()
                self.history_menu.place(in_=self.source_picker, rely=1, relwidth=1, y=2)
                self.history_menu.lift()
                rows = self.history_tree.get_children()
                if rows:
                    self.history_tree.focus_set()
                    self.history_tree.focus(rows[0])
                    self.history_tree.selection_set(rows[0])
                elif self.history_save.instate(('!disabled',)):
                    self.history_save.focus_set()
        return 'break'

    def dismiss_source_history(self, event):
        if not self.history_menu.winfo_manager():
            return
        if event.keysym == 'Escape':
            self.history_menu.place_forget()
            self.source_entry.focus_set()
            return 'break'
        widget = event.widget
        while widget is not None:
            if widget in (self.source_picker, self.history_menu):
                return
            widget = widget.master
        self.history_menu.place_forget()

    def refresh_source_history(self):
        tree = self.history_tree
        tree.delete(*tree.get_children())
        for source in self.source_history:
            tree.insert('', 'end', values=(source, '×'))
        self.layout_source_history()

    def layout_source_history(self):
        if self.source_history:
            self.history_tree.configure(height=min(7, len(self.source_history)))
            self.history_empty.grid_remove()
            self.history_list.grid()
        else:
            self.history_list.grid_remove()
            self.history_empty.grid()

    def click_source_history(self, event):
        row = self.history_tree.identify_row(event.y)
        column = self.history_tree.identify_column(event.x)
        if column == '#2':
            return self.remove_source_history(row)
        if column == '#1':
            return self.use_source_history(row)

    def use_source_history(self, row):
        if row:
            self.source.set(self.history_tree.set(row, 'address'))
            self.history_menu.place_forget()
            self.source_entry.focus_set()
            self.source_entry.icursor('end')
        return 'break'

    def save_current_source(self):
        source = self.source.get().strip()
        if not source or self.running:
            return
        if source in self.source_history:
            self.status.set('此源已在历史记录中。')
        elif self.remember_source(source):
            self.refresh_source_history()
            self.status.set('已保存当前源。')

    def remember_source(self, source, loaded=False):
        previous = self.source_history, self.last_loaded, self.forgotten_source
        if source not in self.source_history:
            self.source_history = [source, *self.source_history]
        if loaded:
            self.last_loaded = source
        if source == self.forgotten_source:
            self.forgotten_source = ''
        if previous == (self.source_history, self.last_loaded, self.forgotten_source) or self.save_settings():
            return True
        self.source_history, self.last_loaded, self.forgotten_source = previous
        return False

    def remove_source_history(self, row):
        if row:
            tree = self.history_tree
            source = tree.set(row, 'address')
            previous = self.source_history, self.last_loaded, self.forgotten_source
            self.source_history = [value for value in self.source_history if value != source]
            if self.last_loaded == source:
                self.last_loaded = ''
            # Keep the active entry and channels, but don't restore the removed address on restart.
            if self.source.get().strip() == source:
                self.forgotten_source = source
            if self.save_settings():
                next_row = tree.next(row) or tree.prev(row)
                tree.delete(row)
                self.layout_source_history()
                if next_row:
                    tree.focus(next_row)
                    tree.selection_set(next_row)
                else:
                    self.source_entry.focus_set()
                self.status.set('已从历史记录删除。')
            else:
                self.source_history, self.last_loaded, self.forgotten_source = previous
        return 'break'

    def build_content(self, notebook):
        panel = ttk.Frame(notebook, style='Panel.TFrame', padding=8)
        panel.columnconfigure(0, weight=1)
        panel.rowconfigure(1, weight=1)
        toolbar = ttk.Frame(panel, style='Panel.TFrame')
        toolbar.grid(row=0, column=0, columnspan=2, sticky='ew', pady=(0, 8))
        self.groups = ttk.Combobox(toolbar, state='readonly', textvariable=self.content_group, width=25)
        self.groups.pack(side='left', padx=(0, 8))
        self.sides = ttk.Combobox(toolbar, state='readonly', textvariable=self.content_side, width=14)
        self.sides.pack(side='left')
        for picker in (self.groups, self.sides):
            picker.bind('<<ComboboxSelected>>', lambda _: self.render_content())
        self.media_canvas = tk.Canvas(panel, background=self.palette['panel'], highlightthickness=0, height=200)
        scroll = ttk.Scrollbar(panel, command=self.media_canvas.yview)
        self.media_canvas.configure(yscrollcommand=scroll.set)
        self.media_canvas.grid(row=1, column=0, sticky='nsew')
        scroll.grid(row=1, column=1, sticky='ns')
        self.media_grid = ttk.Frame(self.media_canvas, style='Panel.TFrame')
        self.media_canvas.bind('<MouseWheel>', self.scroll_content)
        for column in range(2):
            self.media_grid.columnconfigure(column, weight=1, uniform='media')
        window = self.media_canvas.create_window(0, 0, window=self.media_grid, anchor='nw')
        self.media_grid.bind('<Configure>', lambda _: self.media_canvas.configure(
            scrollregion=self.media_canvas.bbox(window)))
        self.media_canvas.bind('<Configure>', lambda event: self.media_canvas.itemconfigure(window, width=event.width))
        self.render_content()
        return panel

    def current_preview(self):
        key = self.home_preview_key
        preview = self.home_previews.get(key)
        if preview and time.monotonic() - preview[0] >= PREVIEW_TTL:
            del self.home_previews[key]
            return None
        return preview

    def remove_preview_groups(self):
        for label in PREVIEW_LABELS:
            self.content_documents.pop(label, None)

    def add_content(self, label, documents):
        if not any(isinstance(doc, dict) for doc in documents):
            return
        native_home = label in HOME_PRIORITY and bool(object_list(documents[0], 'list'))
        if native_home and self.home_preview_key is not None:
            key = self.home_preview_key
            previous = self.current_preview()
            if not previous or HOME_PRIORITY[label] >= HOME_PRIORITY[previous[1]]:
                self.home_previews[key] = (time.monotonic(), label, documents[0])
                self.home_previews.move_to_end(key)
                if len(self.home_previews) > 8:
                    self.home_previews.popitem(last=False)
        if label == '详情':
            self.detail_context = (self.chosen_channel(), self.options.copy(), time.monotonic())
        self.content_documents[label] = documents
        current = self.content_group.get()
        if native_home:
            self.remove_preview_groups()
            if current in PREVIEW_LABELS or (current == '备用目录' and HOME_PRIORITY[label] > 0):
                current = ''
        self.groups.configure(values=list(self.content_documents))
        empty_home = current == '首页' and not any(
            object_list(doc, 'list') for doc in self.content_documents[current])
        if not current or label in ('搜索结果', '目录片名匹配') or (empty_home and label in ('首页推荐', '备用目录') and any(
                object_list(doc, 'list') for doc in documents)):
            self.content_group.set(label)
        if self.content_group.get() == label:
            self.render_content()

    def scroll_content(self, event):
        self.media_canvas.yview_scroll(-int(event.delta / 120), 'units')

    def render_content(self):
        if self.card_batch_job is not None:
            self.root.after_cancel(self.card_batch_job)
            self.card_batch_job = None
        documents = self.content_documents.get(self.content_group.get(), (None, None))
        available = {side: doc for side, doc in zip(('原生 DLL', '参考侧'), documents) if isinstance(doc, dict)}
        self.sides.configure(values=list(available))
        if self.content_side.get() not in available:
            self.content_side.set(next(iter(available), ''))
        document = available.get(self.content_side.get())
        categories = object_list(document, 'class')
        items = object_list(document, 'list')
        side = self.content_side.get()
        group = self.content_group.get()
        channel = self.chosen_channel() if items else None
        # Cached and live home lists share a view; other groups start at the top.
        family = '首页' if group in HOME_PRIORITY or group in PREVIEW_LABELS else group
        context = (id(channel), side, family)
        reuse = bool(items and self.card_items and self.card_context == context)
        if not reuse:
            for widget in self.media_grid.winfo_children():
                widget.destroy()
            self.card_buttons.clear()
            self.card_items.clear()
            self.card_heading = None
            self.media_canvas.yview_moveto(0)
        self.card_context = context
        names = '  ·  '.join(scrub(row.get('type_name') or '') for row in categories)
        if names:
            if self.card_heading is None:
                self.card_heading = ttk.Label(self.media_grid, wraplength=430, style='Muted.TLabel')
                self.card_heading.grid(row=0, column=0, columnspan=2, sticky='w', padx=5, pady=(2, 8))
            self.card_heading.configure(text=names)
        elif self.card_heading is not None:
            self.card_heading.destroy()
            self.card_heading = None
        if not items:
            text = '选择频道后点击「分析频道」或「搜索」。' if document is None else '此分组暂无条目。'
            ttk.Label(self.media_grid, text=text, style='Muted.TLabel').grid(row=1, column=0, padx=5, pady=8)
            return
        for button, _, _ in self.card_buttons[len(items):]:
            button.master.destroy()
        del self.card_buttons[len(items):]
        del self.card_items[len(items):]
        # Reconcile existing buttons synchronously so a refresh cannot leave an
        # old playback command clickable. Defer only cards that do not yet exist.
        stop = min(len(items), max(4, len(self.card_items)))
        self.render_card_batch(items, side, 0, stop)

    def render_card_batch(self, items, side, start, stop):
        self.card_batch_job = None
        for index in range(start, stop):
            item = items[index]
            replacing = index < len(self.card_items)
            if replacing:
                if item == self.card_items[index]:
                    continue
                self.card_buttons[index][0].master.destroy()
            row, column = divmod(index, 2)
            card = ttk.Frame(self.media_grid, padding=(12, 9), style='Media.TFrame')
            card.grid(row=row + 1, column=column, sticky='nsew', padx=4, pady=4)
            title = scrub(item.get('vod_name') or item.get('name') or item.get('vod_id') or '未命名条目')
            subtitle = '  ·  '.join(scrub(item[key]) for key in ('vod_year', 'vod_area', 'vod_remarks') if item.get(key))
            widgets = [ttk.Label(card, text=title, style='Media.TLabel', wraplength=180)]
            if subtitle:
                widgets.append(ttk.Label(card, text=subtitle, style='MediaNote.TLabel', wraplength=180))
            for widget in widgets:
                widget.pack(anchor='w')
                widget.bind('<MouseWheel>', self.scroll_content)
            card.bind('<MouseWheel>', self.scroll_content)
            button = ttk.Button(card, text='PotPlayer 播放', style='Compact.TButton',
                                command=lambda entry=item, engine=side: self.play_item(entry, engine))
            button.pack(anchor='w', pady=(5, 0))
            button.bind('<MouseWheel>', self.scroll_content)
            binding = (button, side, item_can_play(item))
            if replacing:
                self.card_items[index] = item
                self.card_buttons[index] = binding
            else:
                self.card_items.append(item)
                self.card_buttons.append(binding)
        self.refresh_card_buttons(start)
        if stop < len(items):
            self.card_batch_job = self.root.after(1, self.render_card_batch, items, side,
                                                  stop, min(stop + 16, len(items)))

    def can_start_card_playback(self):
        return not self.running or (self.active_jobs.keys() == {'analysis'} and not self.cancel.is_set())

    def refresh_card_buttons(self, start=0):
        ready = self.can_start_card_playback() and self.source.get().strip() == self.loaded_source
        channel = self.chosen_channel()
        for button, side, playable in self.card_buttons[start:]:
            enabled = ready and playable and self.playback_side_enabled(channel, side)
            if button.instate(('disabled',)) == bool(enabled):
                button.configure(state='normal' if enabled else 'disabled')

    def build_source_search(self, notebook):
        panel = ttk.Frame(notebook, style='Panel.TFrame', padding=8)
        panel.columnconfigure(0, weight=1)
        panel.rowconfigure(1, weight=1)
        ttk.Label(panel, textvariable=self.source_search_summary, style='Muted.TLabel').grid(row=0, sticky='w')
        table, self.source_search_tree = tree_with_scroll(panel, columns=('engine', 'remarks'), selectmode='browse')
        table.grid(row=1, column=0, sticky='nsew', pady=(7, 0))
        tree = self.source_search_tree
        for key, label, width, stretch in (('#0', '频道 / 片名', 230, True), ('engine', '来源 / 状态', 100, False),
                                           ('remarks', '备注', 95, True)):
            tree.heading(key, text=label, anchor='w')
            tree.column(key, width=width, minwidth=75, stretch=stretch)
        tree.tag_configure('issue', foreground=self.palette['error'],
                           background=self.palette['issue_bg'])
        tree.bind('<<TreeviewSelect>>', lambda _: self.refresh_source_search_play())
        tree.bind('<Return>', lambda _: self.play_source_search_item())
        tree.bind('<Double-1>', lambda event: self.play_source_search_item(tree.identify_row(event.y)))
        footer = ttk.Frame(panel, style='Panel.TFrame')
        footer.grid(row=2, column=0, sticky='ew', pady=(7, 0))
        self.source_search_play = ttk.Button(footer, text='PotPlayer 播放', style='Compact.TButton',
                                             command=self.play_source_search_item)
        self.source_search_play.pack(side='right')
        detail = ttk.Label(footer, textvariable=self.source_search_error, style='Muted.TLabel', wraplength=275)
        detail.pack(side='left', fill='x', expand=True)
        footer.bind('<Configure>', lambda event: detail.configure(
            wraplength=max(120, event.width - self.source_search_play.winfo_reqwidth() - 12)))
        return panel

    def refresh_source_search_play(self):
        selected = self.source_search_tree.selection()
        row = selected[0] if selected else ''
        self.source_search_error.set(self.source_search_errors.get(row, ''))
        can_play = (not self.running or self.search_play_ready()) and self.loaded_source and self.source.get().strip() == self.loaded_source
        result = self.source_search_items.get(row)
        self.source_search_play.configure(
            state='normal' if can_play and result and self.playback_side_enabled(result[0], result[2]) else 'disabled')

    def search_play_ready(self):
        return self.active_jobs.keys() == {'source_search_done'} and not self.cancel.is_set()

    def play_source_search_item(self, row=None):
        if row is None:
            selected = self.source_search_tree.selection()
            row = selected[0] if selected else ''
        if result := self.source_search_items.get(row):
            channel, item, side = result
            self.play_item(item, side, channel=channel)

    def clear_source_search(self):
        self.source_search_tree.delete(*self.source_search_tree.get_children())
        self.search_rows_pending = None
        self.source_search_items.clear()
        self.source_search_errors.clear()
        self.source_search_counts = None
        self.source_search_summary.set('尚未搜索')
        self.refresh_source_search_play()

    def update_source_search_summary(self, state):
        scanned, total, items, failed, skipped = self.source_search_counts
        summary = f'{scanned}/{total} 个频道 · {items} 条结果 · {failed} 个失败 · {skipped} 个跳过'
        self.source_search_summary.set(f'{state} · {summary}')
        if 'playback' not in self.active_jobs:
            self.status.set(f'全频道搜索{state} · {summary}')

    def add_source_search_results(self, channel, documents, error):
        rows = [(side, item) for side, doc in zip(('原生 DLL', '参考侧'), documents)
                for item in object_list(doc, 'list')]
        if rows or error:
            tree = self.source_search_tree
            branch = ' / '.join(map(scrub, channel.branch))
            group = tree.insert('', 'end', text=scrub(channel.name), open=True,
                                values=('失败' if error else f'{len(rows)} 条', branch),
                                tags=('issue',) if error else ())
            if error:
                self.source_search_errors[group] = error
            for index, (side, item) in enumerate(rows, 1):
                name = scrub(item.get('vod_name') or item.get('name') or item.get('vod_id') or '未命名条目')
                remarks = ' · '.join(scrub(item[key]) for key in ('vod_year', 'vod_remarks') if item.get(key))
                row = tree.insert(group, 'end', text=name, values=(side, remarks))
                if item_can_play(item):
                    self.source_search_items[row] = (channel, item, side)
                scanned, total, items, failed, skipped = self.source_search_counts
                self.source_search_counts = scanned, total, items + 1, failed, skipped
                if index % 16 == 0 and index < len(rows):
                    tree.set(group, 'engine', f'{index}/{len(rows)} 条')
                    yield
            if rows and not error:
                tree.set(group, 'engine', f'{len(rows)} 条')
        scanned, total, items, failed, skipped = self.source_search_counts
        self.source_search_counts = scanned + 1, total, items, failed + bool(error), skipped
        if not self.cancel.is_set():
            self.update_source_search_summary('进行中')

    def build_cloud(self, notebook):
        panel = ttk.Frame(notebook, style='Panel.TFrame', padding=12)
        panel.columnconfigure(0, weight=1)
        panel.rowconfigure(2, weight=1)
        self.cloud_directory = tk.StringVar()
        self.cloud_hint = tk.StringVar()
        self.cloud_switch = ttk.Checkbutton(panel, text='各频道自动复用网盘 Cookie', variable=self.cloud_reuse,
                                            command=self.update_cloud_reuse, style='Panel.TCheckbutton')
        self.cloud_switch.grid(row=0, column=0, sticky='w', pady=(0, 7))
        self.cloud_path_label = ttk.Label(panel, textvariable=self.cloud_directory, style='Muted.TLabel', wraplength=410)
        self.cloud_path_label.grid(row=1, column=0, sticky='w', pady=(0, 8))
        table, self.cloud_tree = tree_with_scroll(panel, columns=('provider', 'state'), show='headings', selectmode='browse')
        for key, title, width in [('provider', '网盘', 120), ('state', '登录缓存', 200)]:
            self.cloud_tree.heading(key, text=title, anchor='w')
            self.cloud_tree.column(key, width=width, minwidth=100, anchor='w')
        table.grid(row=2, column=0, sticky='nsew')
        for key, (title, _, _) in PROVIDERS.items():
            self.cloud_tree.insert('', 'end', iid=key, values=(title, ''))
        self.cloud_tree.selection_set(next(iter(PROVIDERS)))
        self.cloud_tree.bind('<<TreeviewSelect>>', lambda _: self.refresh_cloud_actions())
        controls = ttk.Frame(panel, style='Panel.TFrame')
        controls.grid(row=3, column=0, sticky='ew', pady=(9, 0))
        self.cloud_queue = ttk.Button(controls, text='扫码待登录网盘', style='Accent.TButton',
                                      command=self.open_cloud_queue)
        self.cloud_open = ttk.Button(controls, text='扫码所选网盘', command=self.open_cloud_login)
        self.cloud_clear = ttk.Button(controls, text='移除缓存…', command=self.remove_cloud_login)
        for button in (self.cloud_queue, self.cloud_open, self.cloud_clear):
            button.pack(side='left', padx=(0, 6))
        ttk.Label(panel, textvariable=self.cloud_hint, style='Muted.TLabel', wraplength=405).grid(
            row=4, column=0, sticky='w', pady=(8, 0))
        self.refresh_cloud_cache()
        return panel

    def notebook_changed(self, _event):
        cloud_selected = self.notebook.select() == str(self.cloud_panel)
        for widget in self.channel_header_widgets:
            if cloud_selected:
                widget.grid_remove()
            else:
                widget.grid()
        if cloud_selected and not self.running:
            self.refresh_cloud_cache()

    def cloud_cache(self):
        return CloudCache(cache_directory(self.options['cloud_cache_dir'], DEFAULT_CLOUD_CACHE_DIR))

    def refresh_cloud_cache(self):
        try:
            cache = self.cloud_cache()
            self.cloud_directory.set(f'缓存目录：{cache.directory}')
        except (OSError, ValueError):
            cache = None
            self.cloud_directory.set('网盘缓存目录无效，请检查高级参数。')
        self.has_cloud_file = set()
        self.cloud_cache_ok = cache is not None
        for key, (title, _, _) in PROVIDERS.items():
            state = '未保存'
            if cache is not None:
                try:
                    path = cache.session_path(key)
                    if path.is_file():
                        self.has_cloud_file.add(key)
                        cached = cache.load_session(key)
                        state = self.cloud_status.get((cache.directory, key), '已保存 · 待验证') if cached else '已过期'
                    elif key == 'aliyun' and cache.path(key).is_file():
                        self.has_cloud_file.add(key)
                        state = '旧 Cookie · 需重扫'
                    if key == 'aliyun' and cache.aliyun_open_path().is_file():
                        self.has_cloud_file.add(key)
                        state += ' · 开放授权已保存'
                except (ValueError, OSError):
                    state = '读取失败'
            self.cloud_tree.item(key, values=(title, state))
        self.refresh_cloud_actions()

    def refresh_cloud_actions(self):
        chosen = self.cloud_tree.selection()
        available = not self.running and self.cloud_cache_ok
        idle = available and bool(chosen)
        self.cloud_queue.configure(state='normal' if available else 'disabled')
        self.cloud_open.configure(state='normal' if idle else 'disabled')
        self.cloud_clear.configure(state='normal' if idle and chosen[0] in self.has_cloud_file else 'disabled')
        self.cloud_switch.configure(state='disabled' if self.running else 'normal')

    def update_cloud_reuse(self):
        self.home_previews.clear()
        self.schedule_save()

    def open_cloud_login(self):
        if self.cloud_open.instate(('disabled',)):
            return
        self.start_cloud_login((self.cloud_tree.selection()[0],), check_existing=False)

    def open_cloud_queue(self):
        if self.cloud_queue.instate(('disabled',)):
            return
        self.start_cloud_login(tuple(PROVIDERS), check_existing=True)

    def start_cloud_login(self, keys, *, check_existing, open_app_id=None):
        cache = self.cloud_cache()
        self.notebook.select(self.cloud_panel)
        self.cloud_refresh.clear()
        self.cloud_submit.clear()
        self.cloud_hint.set('正在准备阿里云盘开放授权…' if open_app_id else
                            '正在检查网盘登录状态…' if check_existing else '正在获取官网二维码…')

        dialog = self.cloud_window = tk.Toplevel(self.root)
        dialog.title('网盘扫码登录')
        dialog.resizable(False, False)
        dialog.protocol('WM_DELETE_WINDOW', self.stop_cloud_login)
        dialog.bind('<Escape>', lambda _: self.stop_cloud_login())
        panel = ttk.Frame(dialog, style='Panel.TFrame', padding=18)
        panel.pack(fill='both', expand=True)
        self.cloud_qr_title = ttk.Label(panel, text='网盘扫码登录', style='Section.TLabel')
        self.cloud_qr_title.pack(anchor='w')
        slot = tk.Frame(panel, width=370, height=378, background=self.palette['panel'])
        slot.pack(pady=(8, 6))
        slot.pack_propagate(False)
        self.cloud_qr_image = tk.Label(slot, background='white', borderwidth=0, padx=0, pady=0)
        self.cloud_qr_image.pack(fill='both', expand=True)
        hint = tk.Frame(panel, width=370, height=45, background=self.palette['panel'])
        hint.pack(fill='x')
        hint.pack_propagate(False)
        ttk.Label(hint, textvariable=self.cloud_hint, style='Muted.TLabel', wraplength=365).pack(anchor='w')
        controls = ttk.Frame(panel, style='Panel.TFrame')
        controls.pack(fill='x', pady=(6, 0))
        self.cloud_retry = ttk.Button(controls, text='换一个二维码', state='disabled',
                                      command=self.refresh_cloud_qr)
        self.cloud_retry.pack(side='left')
        self.cloud_submit_button = ttk.Button(controls, text='已扫码', style='Accent.TButton',
                                              state='disabled', command=self.submit_cloud_scan)
        self.cloud_submit_button.pack(side='right')
        ttk.Button(controls, text='停止扫码', command=self.stop_cloud_login).pack(side='right', padx=(0, 8))
        self.cloud_photo = None

        def work():
            try:
                if open_app_id:
                    from audit_aliyun_open import verify_existing
                    from source_aliyun_open import AliyunOpen, pair_in_dialog
                    adapter = AliyunOpen(cache.directory, self.check_cancel)
                    done = pair_in_dialog(adapter, open_app_id, self.cloud_refresh, self.cloud_submit, self.cancel,
                                          lambda *event: self.post('cloud_progress', event))
                    if not done:
                        return False, ''
                    try:
                        check = verify_existing(adapter)
                    except (OSError, RuntimeError, ValueError) as error:
                        return True, f'开放授权已保存；原画验证未通过：{scrub(error)}'
                    mode = '直连' if check['delivery'] == 'direct' else '本地中继'
                    return True, f'开放授权已保存；原文件首读和中点验证通过（{mode}）。'
                done = run_cloud_queue(keys, cache, self.cloud_refresh, self.cloud_submit, self.cancel,
                                       lambda *event: self.post('cloud_progress', event),
                                       check_existing=check_existing)
            except (OSError, RuntimeError, ValueError) as error:
                return False, scrub(error)
            return done, ''

        self.start_job('cloud_done', '准备网盘扫码登录…', work)

    def refresh_cloud_qr(self):
        self.set_cloud_qr_actions(False)
        self.cloud_qr_image.configure(image='')
        self.cloud_photo = None
        self.cloud_hint.set('正在获取新二维码…')
        self.cloud_refresh.set()

    def submit_cloud_scan(self):
        self.set_cloud_qr_actions(False)
        self.cloud_hint.set('正在验证登录会话…')
        self.cloud_submit.set()

    def set_cloud_qr_actions(self, enabled):
        state = ['!disabled'] if enabled else ['disabled']
        self.cloud_retry.state(state)
        self.cloud_submit_button.state(state)

    def stop_cloud_login(self):
        self.close_cloud_dialog()
        self.stop_task()

    def close_cloud_dialog(self):
        if self.cloud_window is not None:
            self.cloud_window.destroy()
            self.cloud_window = None
            self.cloud_photo = None

    def update_cloud_login(self, phase, key, detail):
        title = PROVIDERS[key][0]
        if phase in ('verified', 'saved'):
            state = ('设备会话 · 已验证' if key in DEVICE_PROVIDERS else
                     '网页会话 · 已验证' if key == 'aliyun' else '已验证 · 可复用')
            self.cloud_status[(self.cloud_cache().directory, key)] = state
            if phase == 'saved':
                self.home_previews.clear()
            self.cloud_tree.item(key, values=(title, state))
        if self.cancel.is_set() or self.cloud_window is None:
            return
        if phase in ('opening', 'open_opening'):
            if phase == 'open_opening':
                title = '阿里云盘开放平台'
            self.cloud_tree.selection_set(key)
            self.cloud_tree.see(key)
            self.cloud_window.title(f'{title}扫码登录')
            self.cloud_qr_title.configure(text=f'{title}扫码登录')
            self.cloud_qr_image.configure(image='')
            self.cloud_photo = None
            self.set_cloud_qr_actions(False)
            self.cloud_hint.set(detail)
        elif phase == 'qr':
            photo = tk.PhotoImage(master=self.cloud_window, data=base64.b64encode(detail).decode('ascii'), format='png')
            width = max(photo.width(), photo.height())
            factor = 340 // max(1, width)
            if width > 340:
                photo = photo.subsample((width + 339) // 340)
            self.cloud_photo = photo.zoom(factor) if factor > 1 else photo
            self.cloud_qr_image.configure(image=self.cloud_photo)
            self.set_cloud_qr_actions(True)
            self.cloud_window.deiconify()
            self.cloud_window.lift()
            self.status.set(f'等待{title}扫码…')
        elif phase == 'hint':
            self.cloud_hint.set(detail)
        elif phase == 'submission_pending':
            self.cloud_hint.set(detail)
            self.set_cloud_qr_actions(True)
        elif phase == 'qr_expired':
            self.cloud_qr_image.configure(image='')
            self.cloud_photo = None
            self.set_cloud_qr_actions(False)
            self.cloud_retry.state(['!disabled'])
            self.cloud_hint.set(detail)
        elif phase in ('saved', 'open_saved'):
            self.cloud_qr_image.configure(image='')
            self.cloud_photo = None
            self.set_cloud_qr_actions(False)
            self.cloud_hint.set(detail if phase == 'open_saved' else f'{title}登录缓存已保存。')

    def remove_cloud_login(self):
        if self.cloud_clear.instate(('disabled',)):
            return
        key = self.cloud_tree.selection()[0]
        title = PROVIDERS[key][0]
        if not messagebox.askyesno('移除登录缓存', f'移除{title}的本机登录缓存？', parent=self.root):
            return
        try:
            self.cloud_cache().delete(key)
        except (OSError, ValueError):
            self.cloud_hint.set('移除失败，请检查缓存目录权限。')
        else:
            self.cloud_status.pop((self.cloud_cache().directory, key), None)
            self.cloud_hint.set(f'已移除{title}缓存。')
            self.home_previews.clear()
        self.refresh_cloud_cache()

    def text_panel(self, parent, row):
        colors = self.palette
        frame = ttk.Frame(parent, style='Panel.TFrame')
        frame.columnconfigure(0, weight=1)
        frame.rowconfigure(0, weight=1)
        widget = tk.Text(frame, wrap='word', height=5, padx=8, pady=7, font='TkDefaultFont',
                         relief='flat', background=colors['input'], foreground=colors['ink'],
                         insertbackground=colors['ink'], selectbackground=colors['selection'],
                         selectforeground=colors['selection_ink'], highlightthickness=1,
                         highlightbackground=colors['line'], highlightcolor=colors['blue'], borderwidth=0)
        scrollbar = ttk.Scrollbar(frame, command=widget.yview)
        widget.configure(yscrollcommand=scrollbar.set, state='disabled')
        widget.grid(row=0, column=0, sticky='nsew')
        scrollbar.grid(row=0, column=1, sticky='ns')
        frame.grid(row=row, column=0, sticky='nsew')
        return widget

    @staticmethod
    def show_text(widget, text):
        widget.configure(state='normal')
        widget.delete('1.0', 'end')
        widget.insert('1.0', text)
        widget.configure(state='disabled')

    def chosen_channel(self):
        nodes = self.channel_tree.selection()
        if nodes and nodes[0].startswith('site-'):
            return self.channels[int(nodes[0][5:])]
        return None

    def runtime_changed(self, *_):
        self.refresh_actions()
        if not (self.tvb_core.get() or self.jvm.get()):
            self.status.set(RUNTIME_REQUIRED)
        elif self.status.get() == RUNTIME_REQUIRED:
            self.status.set('就绪')

    def can_search_channel(self, channel):
        return supports_channel_search(channel, native=self.tvb_core.get(), jvm=self.jvm.get())

    def playback_side_enabled(self, channel, side):
        if channel and channel.direct_kind == 'CMS' and not remote(channel.api):
            return self.tvb_core.get() or self.jvm.get()
        return self.tvb_core.get() if side == '原生 DLL' else self.jvm.get()

    def refresh_actions(self):
        for button in (self.browse, self.load, self.settings, self.clear_cache_button, self.history_button):
            button.configure(state='disabled' if self.running else 'normal')
        for checkbox in (self.jvm_check, self.tvb_core_check, self.cache_check):
            checkbox.configure(state='disabled' if self.running else 'normal')
        self.history_save.configure(state='normal' if not self.running and self.source.get().strip() else 'disabled')
        if self.running:
            self.history_menu.place_forget()
        source_loaded = self.source.get().strip() == self.loaded_source
        channel = self.chosen_channel()
        ready = not self.running and source_loaded and channel is not None and (self.tvb_core.get() or self.jvm.get())
        self.run.configure(state='normal' if ready else 'disabled')
        speed_ready = not self.running and source_loaded and self.channels and (self.tvb_core.get() or self.jvm.get())
        self.measure_all.configure(state='normal' if speed_ready else 'disabled')
        self.schedule_latency_controls()
        keyword_ready = not self.running and source_loaded and bool(self.keyword.get().strip())
        self.search.configure(state='normal' if keyword_ready and channel and self.can_search_channel(channel)
                              else 'disabled')
        self.search_all.configure(state='normal' if keyword_ready and any(map(self.can_search_channel, self.channels))
                                  else 'disabled')
        for widget in (self.search_entry, self.source_entry, self.keyword_entry):
            widget.configure(state='disabled' if self.running else 'normal')
        self.stop.configure(state='normal' if self.running and not self.cancel.is_set() else 'disabled')
        self.open_report.configure(state='normal' if self.output else 'disabled')
        self.refresh_card_buttons()
        self.refresh_source_search_play()
        self.refresh_cloud_actions()

    def browse_source(self):
        path = filedialog.askopenfilename(
            parent=self.root, title='选择源文件',
            filetypes=[('源文件', '*.json *.txt *.xml *.jar *.dex *.js *.mjs *.py *.php'),
                       ('全部文件', '*.*')])
        if path:
            self.source.set(path)
            self.load_source()

    def clear_cache(self):
        if self.running:
            return
        try:
            directory = cache_directory(self.options['cache_dir'])
        except (OSError, RuntimeError, ValueError) as error:
            self.status.set('缓存目录不可用 · ' + scrub(error))
            return
        if messagebox.askokcancel('清理缓存', f'清理此目录中的 JAR、DEX 和对应索引？\n\n{directory}\n\n'
                                 '已生成报告中的缓存路径可能失效。', parent=self.root):
            self.home_previews.clear()
            self.start_job('cache_cleared', '正在清理缓存…', lambda: clear_cached_carriers(directory))

    def restore_source(self, initial_source=None):
        if initial_source:
            self.source.set(initial_source)
        if initial_source or (self.last_loaded and self.source.get().strip() == self.last_loaded):
            self.load_source()

    def load_source(self):
        if self.running:
            return
        value = self.source.get().strip()
        if not value:
            self.status.set('请输入 URL 或本地路径，或点击「本地文件」。')
            self.source_entry.focus_set()
            return

        try:
            cache_dir = cache_directory(self.options['cache_dir']) if self.cache_enabled.get() else None
            workers = worker_count(self.options['workers'])
        except (OSError, ValueError, RuntimeError) as error:
            self.status.set(scrub(error))
            return

        def work():
            return value, discover(
                resolve('', value), 20, 8, 80, check_cancel=self.check_cancel, cat_import=import_cat,
                cache_dir=cache_dir, workers=workers,
                on_visit=lambda branch: self.post('subscription', '正在读取 ' + ' / '.join(map(scrub, branch)) + '…'),
            )

        self.loaded_source = ''
        self.clear_source_search()
        self.home_previews.clear()
        self.channel_latencies.clear()
        self.channels.clear()
        self.subscriptions.clear()
        self.notes.clear()
        self.fill_channels()
        self.start_job('inventory', '正在读取源地址…' if remote(value) else '正在读取文件…', work)

    @staticmethod
    def branch_row(path):
        return 'branch-' + '.'.join(map(str, path))

    def fill_channels(self):
        self.channel_tree.delete(*self.channel_tree.get_children())
        needle = self.filter.get().strip().casefold()
        visible = []
        visible_branches = set()
        for index, channel in enumerate(self.channels):
            searchable = ' '.join([*channel.branch, channel.name, channel.key, channel.kind])
            if needle and needle not in searchable.casefold():
                continue
            visible.append((index, channel))
            visible_branches.update(channel.branch_id[:depth]
                                    for depth in range(1, len(channel.branch_id) + 1))
        restore = None
        for node in self.subscriptions:
            if needle and node.path not in visible_branches:
                continue
            status = f'HTTP {node.http_status}' if node.http_status is not None else node.transport
            if node.error and node.http_status is None:
                status = '读取失败'
            self.channel_tree.insert(
                self.branch_row(node.path[:-1]) if len(node.path) > 1 else '',
                'end', iid=self.branch_row(node.path), text=scrub(node.branch[-1]),
                values=('', status), open=True, tags=('branch-error' if node.error else 'branch',),
            )
            if self.last_selection == self.item_identity(node):
                restore = self.branch_row(node.path)
        for index, channel in visible:
            parent = self.branch_row(channel.branch_id)
            self.channel_tree.insert(parent, 'end', iid=f'site-{index}',
                                     text=scrub(channel.name), values=('', channel.kind))
            if self.last_selection == self.item_identity(channel):
                restore = f'site-{index}'
        count = len(self.channels)
        self.count.set(f'{len(visible)} / {count} 个频道' if needle else f'{count} 个频道')
        if restore:
            self.channel_tree.selection_set(restore)
            self.channel_tree.see(restore)
        self.channel_selected()

    def schedule_latency_controls(self, _event=None):
        if self.latency_redraw is None:
            self.latency_redraw = self.root.after_idle(self.render_latency_controls)

    def render_latency_controls(self):
        self.latency_redraw = None
        tree = self.channel_tree
        width = tree.winfo_width()
        columns = ('latency', 'kind', 'refresh') if width >= 286 else ('latency', 'refresh')
        if tree.cget('displaycolumns') != columns:
            tree.configure(displaycolumns=columns)
        name_width = max(50, width - sum(tree.column(col, 'width') for col in columns) - 4)
        if tree.column('#0', 'width') != name_width:
            tree.column('#0', width=name_width)
        visible = dict.fromkeys(tree.identify_row(y) for y in range(0, tree.winfo_height(), 10))
        rows = {row: int(row[5:]) for row in visible if row.startswith('site-')}
        # Treeview tags style whole rows, so use cell widgets on visible rows only.
        for row in self.latency_controls.keys() - rows.keys():
            for widget in self.latency_controls.pop(row):
                widget.destroy()
        enabled = not self.measure_all.instate(('disabled',))
        selected = set(tree.selection())
        for row, index in rows.items():
            if row not in self.latency_controls:
                label = tk.Label(tree, borderwidth=0, padx=0, font=('Microsoft YaHei UI', 9))
                label.bind('<Button-1>', lambda _, row=row: self.select_latency_row(row))
                button = ttk.Button(tree, text='刷新', image=self.refresh_icon, compound='image',
                                    style='LatencyRefresh.TButton', takefocus=False,
                                    command=lambda index=index: self.run_channel_speed(index))
                self.latency_controls[row] = label, button
            label, button = self.latency_controls[row]
            result = self.channel_latencies.get(index)
            millis = result[0] if result else None
            text = (f'{millis} ms' if millis < 10000 else f'{millis / 1000:.1f} s') if millis is not None else ''
            if index in self.latency_pending:
                text = '测速中'
            elif result and millis is None:
                text = '未测' if not result[1] else ('超时' if '超过' in result[1] or '超时' in result[1] else '失败')
            label.configure(text=text,
                            background=self.palette['selection'] if row in selected else self.palette['panel'],
                            foreground=(self.palette['latency_green']
                                        if millis is not None and index not in self.latency_pending
                                        else self.palette['muted']))
            button.configure(state='normal' if enabled else 'disabled')
            for name, widget in (('latency', label), ('refresh', button)):
                box = tree.bbox(row, name)
                if box and box[0] + box[2] <= width:
                    x, y, cell_width, cell_height = box
                    widget.place(x=x + 1, y=y + 2, width=cell_width - 2, height=cell_height - 4)
                else:
                    widget.place_forget()

    def select_latency_row(self, row):
        if not self.running and self.channel_tree.exists(row):
            self.channel_tree.selection_set(row)
            self.channel_tree.focus(row)
            self.channel_tree.focus_set()

    def measure_selected_channel(self, _event):
        row = self.channel_tree.focus()
        if row.startswith('site-'):
            self.run_channel_speed(int(row[5:]))
        return 'break'

    def run_channel_speed(self, index=None):
        if self.measure_all.instate(('disabled',)) or (index is not None and not 0 <= index < len(self.channels)):
            return
        try:
            args = self.source_search_arguments() if index is None else self.arguments(self.options)
        except (OSError, RuntimeError, ValueError, argparse.ArgumentTypeError) as error:
            self.status.set(scrub(error))
            return
        requested = list(enumerate(self.channels)) if index is None else [(index, self.channels[index])]
        native, jvm = not args.jvm_only, not args.native_only
        eligible = {i: channel for i, channel in requested if channel_latency_runtime(channel, native=native, jvm=jvm)}
        skipped = len(requested) - len(eligible)
        for i, _ in requested:
            if i not in eligible:
                self.channel_latencies[i] = None, ''
        self.latency_pending = set(eligible)
        label = '全频道测速' if index is None else scrub(self.channels[index].name)
        if not eligible:
            self.status.set(f'{label} · 跳过 {skipped} 个：所选运行时不支持或为本地快照。')
            self.schedule_latency_controls()
            return

        def work():
            passed = failed = 0
            last_error = ''
            workers = min(args.workers, len(eligible))
            for i, future in channel_jobs(eligible.items(), workers, self.cancel, measure_channel_latency,
                                          args, self.check_cancel):
                try:
                    millis, error = future.result()
                except AnalysisCancelled:
                    continue
                except Exception as exc:
                    millis, error = None, scrub(str(exc) or type(exc).__name__)
                if millis is None:
                    failed += 1
                    error = last_error = error or '未取得有效的首页响应。'
                else:
                    passed += 1
                self.post('latency_result', (i, (millis, error), label, passed + failed, len(eligible)))
            return label, passed, failed, skipped, last_error if index is not None else ''

        self.start_job('latency_done', f'正在测速 · {label}', work)

    def item_identity(self, item):
        identity = {'source': self.loaded_source, 'branch': list(item.branch)}
        if hasattr(item, 'site'):
            identity.update(key=item.key, base=item.base)
        return identity

    def channel_selected(self, _event=None):
        if not self.running:
            channel = self.chosen_channel()
            selected = self.channel_tree.selection()
            node = next((item for item in self.subscriptions
                         if selected and self.branch_row(item.path) == selected[0]), None) if not channel else None
            item = channel or node
            if item is not None and self.last_selection != self.item_identity(item):
                self.last_selection = self.item_identity(item)
                self.schedule_save()
            item_changed = item is not self.displayed_item
            if item_changed:
                self.clear_result()
                self.displayed_item = item
            if node:
                self.notebook.select(self.result_panel)
                self.selection.set(scrub(node.branch[-1]))
                self.description.set(' / '.join(map(scrub, node.branch)))
                fields = [f'来源  ·  {node.transport}']
                if node.host:
                    fields.append(f'主机  ·  {scrub(node.host)}')
                if node.http_status is not None:
                    fields.append(f'HTTP 状态  ·  {node.http_status}')
                if node.redirected:
                    fields.append('已跟随 HTTP 重定向')
                if node.size is not None:
                    fields.append(f'响应正文  ·  {node.size:,} 字节')
                fields.append(f'本层频道  ·  {node.channel_count}')
                if node.live_count:
                    fields.append(f'直播配置  ·  {node.live_count}')
                if node.error:
                    fields.append('读取异常  ·  ' + scrub(node.error))
                self.show_text(self.details, '\n'.join(fields))
            elif channel:
                if item_changed:
                    self.notebook.select(self.content_panel)
                self.selection.set(scrub(channel.name))
                self.description.set(
                    f"{scrub(channel.key)}  ·  {channel.kind}  ·  {' / '.join(map(scrub, channel.branch))}"
                )
            else:
                self.selection.set('选择频道')
                self.description.set('在左栏选择要分析的频道。')
        self.refresh_actions()

    def prevent_selection_during_job(self, _event):
        return 'break' if self.running else None

    def channel_double_clicked(self, event):
        row = self.channel_tree.identify_row(event.y)
        if row.startswith('site-'):
            self.channel_tree.selection_set(row)
            self.run_channel()

    def arguments(self, options, *, require_runtime=True, cache_enabled=None):
        native, jvm = self.tvb_core.get(), self.jvm.get()
        if require_runtime and not (native or jvm):
            raise ValueError(RUNTIME_REQUIRED)
        extend = json.loads(options.get('extend') or '{}')
        if not isinstance(extend, dict) or any(not isinstance(v, str) for v in extend.values()):
            raise ValueError('分类筛选需要字符串键值对 JSON。')
        args = argparse.Namespace(**{name: options.get(name, '') for name, _, _ in FIELDS})
        args.dll = Path(args.dll or DEFAULT_DLL)
        if cache_enabled is None:
            cache_enabled = self.cache_enabled.get()
        args.cache_dir = cache_directory(args.cache_dir) if cache_enabled else None
        args.cloud_cache_dir = cache_directory(args.cloud_cache_dir, DEFAULT_CLOUD_CACHE_DIR)
        args.reuse_cloud_cookies = self.cloud_reuse.get()
        args.jvm_runtime = Path(args.jvm_runtime) if args.jvm_runtime else None
        args.jvm_jar = Path(args.jvm_jar) if args.jvm_jar else None
        for name in ('jar', 'jvm_companion', 'jvm_trace_java', 'jvm_trace_payloads'):
            value = getattr(args, name, '')
            setattr(args, name, str(resolve_path(value)) if value else '')
        args.category = [part.strip() for part in args.category.splitlines() if part.strip()]
        args.categories = 3
        args.page = args.page or '1'
        args.extend = extend
        args.keyword = ''
        args.native_only = not jvm
        args.jvm_only = not native
        args.jvm_trace = native and jvm
        args.preview_native_home = native
        args.reference = 'auto'
        args.search_disabled = False
        args.timeout = positive(args.timeout or '25')
        args.workers = worker_count(args.workers)
        return args

    def edit_options(self):
        dialog = tk.Toplevel(self.root)
        dialog.title('高级参数')
        dialog.transient(self.root)
        dialog.resizable(True, False)
        outer = ttk.Frame(dialog, padding=12)
        outer.pack(fill='both', expand=True)
        notebook = ttk.Notebook(outer, name='parameters')
        notebook.pack(fill='both', expand=True)
        folder_icon = tk.BitmapImage(master=dialog, data=FOLDER_ICON, foreground=self.palette['muted'])
        folder_disabled = tk.BitmapImage(master=dialog, data=FOLDER_ICON, foreground=self.palette['disabled_ink'])
        dialog.folder_icons = (folder_icon, folder_disabled)
        entries = {}
        cache_enabled = tk.BooleanVar(master=dialog, value=self.cache_enabled.get())
        auto_cloud_approval = tk.BooleanVar(master=dialog, value=self.auto_cloud_approval.get())
        remember_cloud_approval = tk.BooleanVar(master=dialog, value=self.remember_cloud_approval.get())
        definitions = {key: (label, kind) for key, label, kind in FIELDS}

        def choose(variable, kind, label):
            picker = filedialog.askdirectory if kind == 'dir' else filedialog.askopenfilename
            path = picker(parent=dialog, title=label)
            if path:
                variable.set(path)

        def open_folder(variable, kind):
            value = variable.get().strip()
            if not value:
                return
            try:
                path = resolve_path(value)
                if kind == 'file':
                    path = path.parent
                if not path.is_dir():
                    raise ValueError(f'目录不存在或不是文件夹：\n{path}')
                os.startfile(path)
            except (OSError, ValueError, RuntimeError) as error:
                messagebox.showerror('打开目录', scrub(error), parent=dialog)

        for title, keys in OPTION_GROUPS:
            panel = ttk.Frame(notebook, style='Panel.TFrame', padding=10)
            panel.columnconfigure(1, weight=1)
            panel.columnconfigure(2, minsize=36)
            notebook.add(panel, text=title)
            for row, key in enumerate(keys):
                if key == 'cache_enabled':
                    check = ttk.Checkbutton(panel, name=key, text='启用频道 JAR / DEX 缓存',
                                            variable=cache_enabled, style='Panel.TCheckbutton')
                    check.grid(row=row, column=1, columnspan=3, sticky='w')
                    bind_tooltip(check, '关闭后不再复用持久缓存；不会删除既有缓存或影响网盘 Cookie。')
                    continue
                if key == 'auto_cloud_approval':
                    check = ttk.Checkbutton(panel, name=key, text='默认授权所有频道（不再询问）',
                                            variable=auto_cloud_approval, style='Panel.TCheckbutton')
                    check.grid(row=row, column=1, columnspan=3, sticky='w')
                    bind_tooltip(check, '需同时启用网盘 Cookie 复用。频道代码可读取本次提供的登录 Cookie，仅对信任的订阅开启。')
                    continue
                if key == 'remember_cloud_approval':
                    check = ttk.Checkbutton(panel, name=key, text='记住手动确认的频道（默认授权关闭时）',
                                            variable=remember_cloud_approval, style='Panel.TCheckbutton')
                    check.grid(row=row, column=1, columnspan=3, sticky='w')
                    bind_tooltip(check, '首次授权、频道配置变更或新增网盘时，仍会确认。关闭后每次确认。')
                    continue
                label, kind = definitions[key]
                ttk.Label(panel, text=label, style='Panel.TLabel').grid(
                    row=row, column=0, sticky='w', padx=(0, 9), pady=3)
                if kind == 'multiline':
                    widget = tk.Text(panel, name=key, width=30, height=3, relief='solid', borderwidth=1)
                    widget.insert('1.0', self.options[key])
                    entries[key] = (widget, 'text')
                else:
                    variable = tk.StringVar(value=self.options[key])
                    if kind == 'workers':
                        widget = ttk.Spinbox(panel, name=key, textvariable=variable, from_=1, to=MAX_WORKERS, width=7)
                    else:
                        widget = ttk.Entry(panel, name=key, textvariable=variable, width=30, style='Compact.TEntry')
                    entries[key] = (variable, 'var')
                    if kind in ('file', 'dir'):
                        ttk.Button(panel, text='浏览…', style='Compact.TButton',
                                   command=lambda v=variable, k=kind, t=label: choose(v, k, t)).grid(
                                       row=row, column=3, padx=(6, 0))
                        caption = '打开所在目录' if kind == 'file' else '打开目录'
                        folder = ttk.Button(panel, name=f'open_{key}', text=caption, compound='image',
                                            image=(folder_icon, 'disabled', folder_disabled), style='Folder.TButton',
                                            command=lambda v=variable, k=kind: open_folder(v, k))
                        folder.grid(row=row, column=2, padx=(6, 0))

                        def update_folder(*_, v=variable, button=folder):
                            button.state(('!disabled',) if v.get().strip() else ('disabled',))

                        trace = variable.trace_add('write', update_folder)
                        folder.bind('<Destroy>', lambda _, v=variable, t=trace: v.trace_remove('write', t), add='+')
                        bind_tooltip(folder, caption)
                        update_folder()
                span = 1 if kind in ('file', 'dir') else 3
                widget.grid(row=row, column=1, sticky='w' if kind == 'workers' else 'ew', pady=3, columnspan=span)

        def save():
            values = {key: (field.get('1.0', 'end-1c') if kind == 'text' else field.get()).strip()
                      for key, (field, kind) in entries.items()}
            try:
                args = self.arguments(values, require_runtime=False, cache_enabled=cache_enabled.get())
                directory = args.cache_dir if args.cache_dir is not None else cache_directory(values['cache_dir'])
            except (OSError, RuntimeError, ValueError, argparse.ArgumentTypeError) as error:
                messagebox.showerror('高级参数', scrub(error), parent=dialog)
                return
            self.options = values
            self.options['workers'] = str(args.workers)
            self.options['cache_dir'] = str(directory)
            self.options['cloud_cache_dir'] = str(args.cloud_cache_dir)
            if self.cache_enabled.get() != cache_enabled.get():
                self.cache_enabled.set(cache_enabled.get())
            self.auto_cloud_approval.set(auto_cloud_approval.get())
            self.remember_cloud_approval.set(remember_cloud_approval.get())
            self.save_settings()
            self.refresh_cloud_cache()
            dialog.destroy()

        buttons = ttk.Frame(outer, name='actions')
        buttons.pack(anchor='e', pady=(9, 0))
        ttk.Button(buttons, text='取消', style='Compact.TButton', command=dialog.destroy).pack(side='left', padx=(0, 8))
        ttk.Button(buttons, text='应用', style='Accent.TButton', command=save).pack(side='left')
        dialog.bind('<Escape>', lambda _: dialog.destroy())
        notebook.enable_traversal()
        dialog.update_idletasks()
        x = max(0, self.root.winfo_rootx() + (self.root.winfo_width() - dialog.winfo_reqwidth()) // 2)
        y = max(0, self.root.winfo_rooty() + (self.root.winfo_height() - dialog.winfo_reqheight()) // 2)
        dialog.geometry(f'+{x}+{y}')
        dialog.grab_set()

    def clear_result(self, *, keep_content=False):
        self.stages.clear()
        self.detail_context = None
        if keep_content:
            self.content_documents.pop('搜索结果', None)
            self.content_documents.pop('目录片名匹配', None)
        else:
            self.content_documents.clear()
            self.content_side.set('原生 DLL')
        if self.content_group.get() not in self.content_documents:
            self.content_group.set(next(iter(self.content_documents), ''))
        self.groups.configure(values=list(self.content_documents))
        self.render_content()
        self.stage_tree.delete(*self.stage_tree.get_children())
        self.finding.set('')
        self.show_text(self.details, '点击阶段查看调用参数、运行时结果、错误和字段差异。')
        self.show_text(self.report_text, '')

    def run_channel(self, *, search=False):
        channel = self.chosen_channel()
        if self.running or not channel or self.source.get().strip() != self.loaded_source:
            return
        if search and self.search.instate(('disabled',)):
            return
        try:
            args = self.arguments(self.options)
        except (OSError, RuntimeError, ValueError, argparse.ArgumentTypeError) as error:
            self.status.set(scrub(error))
            return
        args.search_only = search
        args.search_catalog_fallback = search
        if search:
            args.keyword = self.keyword.get().strip()
        output = default_output()
        notes = list(self.notes)
        self.output = None
        self.clear_result(keep_content=search)
        self.notebook.select(self.content_panel)
        self.home_preview_key = ((id(channel), tuple(sorted(self.options.items())))
                                 if args.cache_dir is not None and not search and not args.jvm_only else None)
        if self.home_preview_key is not None:
            preview = self.current_preview()
            if preview:
                self.home_previews.move_to_end(self.home_preview_key)
                label = '上次备用目录' if preview[1] == '备用目录' else '上次首页'
                self.add_content(label, (preview[2], None))
        self.show_text(self.details, '正在搜索…' if search else '正在运行频道分析…')

        cached_start = self.content_group.get() in PREVIEW_LABELS and not search

        args.race_home_preview = not cached_start and not search

        def work():
            # On a cached reopen the card already exists. Give the click a short
            # head start before launching a competing DLL and network requests.
            if cached_start:
                self.cancel.wait(.35)
            self.wait_for_playback_priority()

            def report_progress(event, data):
                if event == 'phase':
                    self.wait_for_playback_priority()
                self.post('analysis_phase' if event == 'phase' else event, data)

            report = run_analysis(channel, args, notes, output, report_progress, self.check_cancel)
            return report, output, (output / 'report.md').read_text(encoding='utf-8')

        action = '正在搜索' if search else '正在分析'
        self.start_job('analysis', f'{action} {scrub(channel.name)}…', work)

    def source_search_arguments(self):
        options = self.options.copy()
        if len(self.channels) > 1:
            for field in ('jar', 'class_name', 'source_ext', 'jvm_jar', 'jvm_companion'):
                options[field] = ''
        return self.arguments(options)

    def run_source_search(self):
        if self.search_all.instate(('disabled',)):
            return
        try:
            args = self.source_search_arguments()
        except (OSError, RuntimeError, ValueError, argparse.ArgumentTypeError) as error:
            self.status.set(scrub(error))
            return
        args.keyword = self.keyword.get().strip()
        args.search_only = True
        args.jvm_trace = False
        channels = tuple(filter(self.can_search_channel, self.channels))
        if not channels:
            return
        self.clear_source_search()
        self.source_search_counts = 0, len(channels), 0, 0, len(self.channels) - len(channels)
        self.notebook.select(self.source_search_panel)
        self.update_source_search_summary('进行中')

        def work():
            workers = min(args.workers, len(channels))
            for channel, future in channel_jobs(((c, c) for c in channels), workers, self.cancel, search_channel,
                                                args, self.check_cancel):
                try:
                    documents, error = future.result()
                except AnalysisCancelled:
                    continue
                except Exception as exc:
                    documents, error = (None, None), scrub(str(exc) or type(exc).__name__)
                self.post('source_search_result', (channel, documents, error))

        self.start_job('source_search_done', self.status.get(), work)

    def play_item(self, item, side, *, channel=None):
        source_search = channel is not None
        channel = channel if source_search else self.chosen_channel()
        ready = (not self.running or self.search_play_ready()) if source_search else self.can_start_card_playback()
        if not ready:
            return
        if not channel or self.source.get().strip() != self.loaded_source:
            return
        if not self.playback_side_enabled(channel, side):
            return
        try:
            args = self.source_search_arguments() if source_search else self.arguments(self.options)
            executable = locate_potplayer(resolve_path(self.options['potplayer']))
        except (OSError, RuntimeError, ValueError, argparse.ArgumentTypeError) as error:
            self.status.set(scrub(error))
            return
        args.native_only = side == '原生 DLL'
        args.allow_quality_fallback = args.native_only
        args.jvm_only = not args.native_only
        args.jvm_trace = False
        title = scrub(item.get('vod_name') or item.get('name') or '选择剧集')

        # Reuse only the current analysis' exact detail row, equivalent to clicking
        # the detail card. playerContent still runs in the selected runtime.
        ctx = self.detail_context
        if (not args.native_only and not source_search and self.cache_enabled.get() and ctx and ctx[0] is channel
                and ctx[1] == self.options and time.monotonic() - ctx[2] < 30
                and item.get('vod_id') and not episode_list([item])):
            docs = self.content_documents.get('详情', (None, None))
            matches = [r for r in object_list(docs[0 if args.native_only else 1], 'list')
                       if r.get('vod_id') == item['vod_id'] and episode_list([r])]
            if len(matches) == 1:
                item = matches[0]

        def choose(episodes):
            if len(episodes) == 1:
                return episodes[0]
            choice = queue.Queue(maxsize=1)
            self.post('choose_episode', (title, episodes, choice))
            while True:
                self.check_cancel()
                try:
                    return choice.get(timeout=.15)
                except queue.Empty:
                    pass

        def approve_cloud(digest, fields):
            answer = queue.Queue(maxsize=1)
            self.post('approve_spider_cloud', (channel, digest, fields, answer))
            while True:
                self.check_cancel()
                try:
                    return answer.get(timeout=.15)
                except queue.Empty:
                    pass

        def work():
            return run_playback(channel, args, executable, item, choose, self.post, self.check_cancel,
                                approval=approve_cloud,
                                dialog_handler=show_spider_dialog,
                                diagnostic_path=self.settings_path.parent / 'build/source-analysis/latest-playback.json')

        def show_spider_dialog(spec):
            answer = queue.Queue(maxsize=1)
            self.post('spider_dialog', (channel.name, spec, answer))
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                self.check_cancel()
                try:
                    return answer.get(timeout=.15)
                except queue.Empty:
                    pass
            self.post('spider_dialog_close', None)
            return None

        self.playback_preview = False
        self.start_job('playback', f'正在准备播放 · {title}', work)

    def approve_spider_cloud(self, channel, digest, fields):
        if (self.cancel.is_set() or not self.cloud_reuse.get() or not fields
                or any(field not in CLOUD_APPROVAL_LABELS for field in fields)):
            return False
        if self.auto_cloud_approval.get():
            return True
        identity = (channel.base, channel.branch_id, channel.key, channel.api, channel.site.get('ext'),
                    self.options['class_name'], self.options['source_ext'], digest)
        grants = {hashlib.sha256(json.dumps((*identity, field), ensure_ascii=False).encode()).hexdigest()
                  for field in fields}
        remember = self.remember_cloud_approval.get()
        if remember and grants.issubset(self.cloud_approvals):
            return True
        providers = '、'.join(CLOUD_APPROVAL_LABELS[field] for field in fields)
        action = '允许后会记住这个频道和当前 JAR。' if remember else '授权仅用于本次播放。'
        approved = messagebox.askyesno(
            '授权频道读取网盘登录凭据',
            f'{scrub(channel.name)} 请求读取 {providers} 的登录 Cookie。\n\n'
            f'频道代码会接触登录凭据。仅在信任此频道时允许。{action}',
            detail=f'JAR SHA-256：{digest}', default='no', parent=self.root)
        if not approved or self.cancel.is_set():
            return False
        if remember:
            self.cloud_approvals.update(grants)
            self.save_settings()
        return True

    def show_spider_dialog(self, source, spec, answer):
        self.close_spider_dialog()
        if self.cancel.is_set():
            answer.put_nowait(None)
            return
        dialog = self.spider_dialog = tk.Toplevel(self.root)
        dialog.title('频道扫码登录')
        dialog.transient(self.root)
        dialog.resizable(False, False)
        panel = ttk.Frame(dialog, padding=16)
        panel.pack(fill='both', expand=True)
        ttk.Label(panel, text=f'来自频道：{scrub(source)[:100]}', wraplength=360).pack(anchor='w', pady=(0, 8))
        ttk.Label(panel, text=scrub(spec.get('title', ''))[:160] or '网盘扫码', wraplength=360).pack(anchor='w')
        if spec.get('androidChoice') is True:
            items = spec.get('items')
            if not isinstance(items, list) or not 1 <= len(items) <= 100:
                self.close_spider_dialog()
                answer.put_nowait(None)
                return
            values = [f'{i + 1}. {scrub(str(text))[:80]}' for i, text in enumerate(items)]
            choice = ttk.Combobox(panel, values=values, width=38, state='readonly')
            choice.pack(fill='x', pady=(12, 0))
            selected = spec.get('selected')
            if isinstance(selected, int) and 0 <= selected < len(values):
                choice.current(selected)

            def finish(action=None):
                self.close_spider_dialog()
                answer.put_nowait(action)

            def select(_event=None):
                if choice.current() >= 0:
                    finish({'button': 'select', 'values': {'index': choice.current()}})

            buttons = ttk.Frame(panel)
            buttons.pack(anchor='e', pady=(12, 0))
            ttk.Button(buttons, text='取消', command=finish).pack(side='left', padx=(0, 6))
            next_button = ttk.Button(buttons, text='获取二维码', command=select, style='Accent.TButton')
            next_button.pack(side='left')
            if choice.current() < 0:
                next_button.state(('disabled',))
            choice.bind('<<ComboboxSelected>>', lambda _event: next_button.state(('!disabled',)))
            dialog.bind('<Return>', select)
            dialog.bind('<Escape>', lambda _event: finish())
            dialog.protocol('WM_DELETE_WINDOW', finish)
            choice.focus_set()
        else:
            try:
                width, height, rgb = spec['width'], spec['height'], spec['rgb']
                if (type(width) is not int or type(height) is not int or not 1 <= width <= 1024
                        or not 1 <= height <= 1024 or len(rgb) != ((width * height * 3 + 2) // 3) * 4):
                    raise ValueError('invalid bitmap shape')
                pixels = base64.b64decode(rgb, validate=True)
                if len(pixels) != width * height * 3:
                    raise ValueError('invalid bitmap length')
                photo = tk.PhotoImage(master=dialog, data=f'P6\n{width} {height}\n255\n'.encode() + pixels, format='PPM')
            except (KeyError, TypeError, ValueError, tk.TclError):
                self.close_spider_dialog()
                self.status.set('频道未提供可显示的二维码。')
                answer.put_nowait(None)
                return
            size = max(width, height)
            if size > 340:
                photo = photo.subsample((size + 339) // 340)
            elif size <= 170:
                photo = photo.zoom(340 // size)
            dialog.qr_photo = photo
            ttk.Label(panel, image=photo).pack(pady=12)
            hint = ttk.Label(panel, text='等待扫码确认')
            hint.pack(anchor='w')
            buttons = ttk.Frame(panel)
            buttons.pack(anchor='e', pady=(12, 0))
            ttk.Button(buttons, text='取消播放', command=self.stop_task).pack(side='left', padx=(0, 6))
            submitted = ttk.Button(buttons, text='已扫码', style='Accent.TButton')
            submitted.configure(command=lambda: (hint.configure(text='等待频道确认登录'), submitted.state(('disabled',))))
            submitted.pack(side='left')
            dialog.bind('<Escape>', lambda _event: self.stop_task())
            dialog.protocol('WM_DELETE_WINDOW', self.stop_task)
            self.status.set('等待频道扫码确认…')
            answer.put_nowait(None)

    def close_spider_dialog(self):
        if self.spider_dialog is not None:
            self.spider_dialog.destroy()
            self.spider_dialog = None

    def show_episodes(self, title, episodes, choice):
        if self.cancel.is_set():
            return
        catalog = isinstance(episodes[0], CatalogChoice)
        self.status.set('请选择目录中的条目。' if catalog else '请选择播放线路和剧集。')
        dialog = self.episode_dialog = tk.Toplevel(self.root)
        dialog.title('选择目录条目' if catalog else '选择剧集')
        dialog.transient(self.root)
        dialog.minsize(360, 240)
        dialog.geometry(f'460x320+{self.root.winfo_rootx() + 120}+{self.root.winfo_rooty() + 105}')
        outer = ttk.Frame(dialog, padding=12)
        outer.pack(fill='both', expand=True)
        ttk.Label(outer, text=title, wraplength=410).pack(anchor='w', pady=(0, 7))
        table, tree = tree_with_scroll(outer, columns=('line', 'episode'), show='headings', selectmode='browse')
        table.pack(fill='both', expand=True)
        for key, label, width in [('line', '类型' if catalog else '线路', 146),
                                  ('episode', '名称' if catalog else '剧集', 243)]:
            tree.heading(key, text=label, anchor='w')
            tree.column(key, width=width, minwidth=95, anchor='w')
        for index, episode in enumerate(episodes):
            label = episode.name if catalog else episode_display_name(episode)
            tree.insert('', 'end', iid=str(index), values=(scrub(episode.line) or '默认', scrub(label)))
        tree.selection_set('0')
        tree.focus('0')
        tree.focus_set()

        def open_selected(_event=None):
            selection = tree.selection()
            if selection:
                choice.put_nowait(episodes[int(selection[0])])
                self.close_episodes()

        actions = ttk.Frame(outer)
        actions.pack(anchor='e', pady=(8, 0))
        ttk.Button(actions, text='取消', command=self.stop_task).pack(side='left', padx=(0, 6))
        ttk.Button(actions, text='打开' if catalog else 'PotPlayer 播放',
                   style='Accent.TButton', command=open_selected).pack(side='left')
        tree.bind('<Return>', open_selected)
        tree.bind('<Double-1>', lambda event: open_selected() if tree.identify_row(event.y) else None)
        dialog.bind('<Escape>', lambda _: self.stop_task())
        dialog.protocol('WM_DELETE_WINDOW', self.stop_task)
        dialog.grab_set()

    def close_episodes(self):
        if self.episode_dialog is not None:
            self.episode_dialog.destroy()
            self.episode_dialog = None

    def replace_relay(self, relay):
        previous, self.active_relay = self.active_relay, relay
        if previous is not None:
            threading.Thread(target=previous.close).start()

    def wrap_footer_status(self, event):
        if int(self.status_label.cget('wraplength')) != event.width:
            self.status_label.configure(wraplength=event.width)

    def render_footer_status(self, *_):
        text = self.status.get()
        if self.job_started_at is not None:
            elapsed = time.monotonic() - self.job_started_at
            text = f'{text} · 已用 {int(elapsed)} 秒'
        if text != self.footer_status.get():
            self.footer_status.set(text)

    def start_job(self, kind, label, work):
        if not self.running:
            self.cancel.clear()
        self.running = True
        self.job_started_at = time.monotonic()
        self.active_jobs[kind] = self.job_started_at
        if kind in ('analysis', 'source_search_done'):
            self.root.after_cancel(self.poll_timer)
            self.poll_timer = self.root.after(1, self.poll)
        if kind == 'playback':
            self.analysis_allowed.clear()
        self.status.set(label)
        self.progress.grid()
        if len(self.active_jobs) == 1:
            self.progress.start(12)
        self.refresh_actions()

        def worker():
            try:
                with cancellation_scope(self.check_cancel):
                    result = work()
                self.post('finished', (kind, kind, result))
            except AnalysisCancelled:
                self.post('finished', (kind, 'cancelled', None))
            except Exception as error:
                self.post('finished', (kind, 'error', scrub(error)))

        threading.Thread(target=worker, daemon=True).start()

    def post(self, event, data):
        self.events.put((event, data))

    def wait_for_playback_priority(self):
        self.check_cancel()
        while not self.analysis_allowed.wait(.05):
            self.check_cancel()
        self.check_cancel()

    def check_cancel(self):
        if self.cancel.is_set():
            raise AnalysisCancelled()

    def stop_task(self):
        if self.running:
            self.cancel.set()
            self.close_episodes()
            self.close_spider_dialog()
            self.close_cloud_dialog()
            self.status.set('正在停止任务并释放运行资源…')
            self.refresh_actions()

    def close(self):
        if self.card_batch_job is not None:
            self.root.after_cancel(self.card_batch_job)
            self.card_batch_job = None
        self.save_settings()
        self.replace_relay(None)
        if self.running:
            self.closing = True
            self.stop_task()
            self.root.withdraw()
        else:
            self.root.destroy()

    def poll(self):
        # Return control to Tk between batches so Stop stays clickable even
        # when several channels finish and queue results at the same time.
        searching = 'source_search_done' in self.active_jobs
        deadline = perf_counter() + (.004 if searching else .03)
        while perf_counter() < deadline:
            if self.search_rows_pending is not None:
                if self.cancel.is_set() or self.closing:
                    self.search_rows_pending = None
                else:
                    if next(self.search_rows_pending, False) is False:
                        self.search_rows_pending = None
                    continue
            try:
                event, data = self.events.get_nowait()
            except queue.Empty:
                break
            if event in ('phase', 'analysis_phase'):
                if event == 'phase' and data == PREVIEW_FOUND:
                    self.playback_preview = True
                if not self.cancel.is_set() and not (event == 'analysis_phase' and 'playback' in self.active_jobs):
                    self.status.set(f'正在执行 {data}…')
            elif event == 'subscription':
                if not self.cancel.is_set():
                    self.status.set(data)
            elif event == 'stage':
                self.add_stage(data)
            elif event == 'content':
                self.add_content(*data)
            elif event == 'source_search_result':
                if not self.closing and not self.cancel.is_set():
                    self.search_rows_pending = self.add_source_search_results(*data)
            elif event == 'latency_result':
                index, result, label, completed, total = data
                self.channel_latencies[index] = result
                self.latency_pending.discard(index)
                self.schedule_latency_controls()
                if not self.cancel.is_set():
                    self.status.set(f'正在测速 · {label} · {completed}/{total}')
            elif event == 'choose_episode':
                self.show_episodes(*data)
            elif event == 'spider_dialog':
                self.show_spider_dialog(*data)
            elif event == 'spider_dialog_close':
                self.close_spider_dialog()
            elif event == 'approve_spider_cloud':
                channel, digest, fields, answer = data
                answer.put_nowait(self.approve_spider_cloud(channel, digest, fields))
            elif event == 'cloud_progress':
                self.update_cloud_login(*data)
            else:
                kind = event
                if event == 'finished':
                    kind, event, data = data
                if kind == 'playback':
                    self.analysis_allowed.set()
                started_at = self.active_jobs.pop(kind, self.job_started_at)
                self.running = bool(self.active_jobs)
                self.job_started_at = next(iter(self.active_jobs.values()), None)
                previous_status = self.status.get()
                self.latency_pending.clear()
                self.close_cloud_dialog()
                if 'playback' not in self.active_jobs:
                    self.close_episodes()
                    self.close_spider_dialog()
                if 'analysis' not in self.active_jobs:
                    self.home_preview_key = None
                if 'analysis' not in self.active_jobs and any(label in self.content_documents for label in PREVIEW_LABELS):
                    self.remove_preview_groups()
                    self.groups.configure(values=list(self.content_documents))
                    if self.content_group.get() in PREVIEW_LABELS:
                        self.content_group.set(next(iter(self.content_documents), ''))
                        self.render_content()
                if self.closing:
                    if event == 'playback':
                        self.replace_relay(data)
                        self.replace_relay(None)
                    if not self.running:
                        self.root.destroy()
                        return
                    continue
                if not self.running:
                    self.progress.stop()
                    self.progress.grid_remove()
                if event == 'inventory':
                    self.loaded_source, (self.channels, issues, self.subscriptions) = data
                    self.notes = [' / '.join(map(scrub, branch)) + ' · ' + scrub(note)
                                  for branch, note in issues]
                    self.fill_channels()
                    self.status.set(f'已加载 {len(self.channels)} 个频道'
                                    + (f' · {len(self.notes)} 个订阅分支有异常' if self.notes else ''))
                    if (self.subscriptions and not self.channels and not self.channel_tree.selection()
                            and self.channel_tree.exists(self.branch_row(self.subscriptions[0].path))):
                        self.channel_tree.selection_set(self.branch_row(self.subscriptions[0].path))
                        self.channel_selected()
                    if not self.cancel.is_set() and (self.channels or any(node.live_count for node in self.subscriptions)):
                        self.remember_source(self.loaded_source, loaded=True)
                elif event == 'analysis':
                    self.finish_report(*data)
                elif event == 'source_search_done':
                    self.update_source_search_summary('已停止' if self.cancel.is_set() else '完成')
                elif event == 'latency_done':
                    label, passed, failed, skipped, error = data
                    state = '已停止' if self.cancel.is_set() else '完成'
                    self.status.set(f'{label} · 测速{state} · {passed} 成功 / {failed} 失败 / {skipped} 跳过'
                                    + (f' · {error}' if error else ''))
                elif event == 'playback':
                    self.replace_relay(data)
                    self.status.set('已用同一文件的普画线路启动 PotPlayer。'
                                    if self.playback_preview else '已启动 PotPlayer。')
                elif event == 'cloud_done':
                    done, error = data
                    self.status.set('网盘登录完成' if done else ('扫码已暂停' if error else '已停止扫码'))
                    self.cloud_hint.set(error or ('本轮网盘登录缓存均已验证。' if done else '未完成的网盘可继续扫码。'))
                    self.refresh_cloud_cache()
                elif event == 'cache_cleared':
                    removed, failed = data
                    status = f'已清理 {removed} 个缓存文件' if removed else '没有可清理的缓存文件'
                    self.status.set(status + (f' · {failed} 项清理失败' if failed else ''))
                elif event == 'cancelled':
                    self.status.set('已停止任务。')
                elif event == 'error':
                    self.status.set(f'任务失败 · {data}')
                if 'playback' in self.active_jobs:
                    self.status.set(previous_status)
                elif started_at is not None:
                    elapsed = time.monotonic() - started_at
                    self.status.set(f'{self.status.get()} · 用时 {elapsed:.2f} 秒')
                self.refresh_actions()
        if self.job_started_at is not None:
            self.render_footer_status()
        delay = 10 if not self.events.empty() else 80
        if 'source_search_done' in self.active_jobs:
            delay = 1 if self.search_rows_pending is not None or not self.events.empty() else 16
        elif 'analysis' in self.active_jobs and not self.card_buttons:
            # Keep first-card delivery responsive; revert to idle cadence once populated.
            delay = 1 if not self.events.empty() else 16
        self.poll_timer = self.root.after(delay, self.poll)

    def add_stage(self, row):
        dll, reference = (row[name] for name in ('DLL', 'JVM'))
        dll_ms, reference_ms = (item.get('耗时 ms') for item in (dll, reference))
        times = [f"{item['状态']} · {ms:g} ms" if ms is not None else item['状态']
                 for item, ms in ((dll, dll_ms), (reference, reference_ms))]
        speed = '—'
        if (dll_ms is not None and reference_ms is not None and
                all(item['状态'] in ('通过', 'JSON', '空字符串', '返回非 JSON') for item in (dll, reference))):
            difference = reference_ms - dll_ms
            if difference == 0:
                speed = '持平'
            else:
                faster = 'DLL' if difference > 0 else '参考侧'
                speed = f'{faster}快 {abs(difference):g} ms'
        issue = any(item['状态'] == '失败' for item in (dll, reference)) or row['差分'] not in ('一致', '单侧或未执行')
        node = self.stage_tree.insert('', 'end', values=(row['阶段'], *times, speed, row['差分']),
                                      tags=('issue',) if issue else ())
        self.stages[node] = row
        if not self.stage_tree.selection():
            self.stage_tree.selection_set(node)
        self.stage_tree.see(node)

    def stage_selected(self, _event=None):
        nodes = self.stage_tree.selection()
        if not nodes or nodes[0] not in self.stages:
            return
        row = self.stages[nodes[0]]
        lines = [f"{row['阶段']}  ·  {row['方法']}"]
        if row.get('输入'):
            lines.append('输入  ' + json.dumps(row['输入'], ensure_ascii=False))
        for name in ('DLL', 'JVM'):
            result = row[name]
            lines.append('')
            label = '参考运行时' if name == 'JVM' else name
            lines.append(f"{label}  ·  {result['状态']}"
                         + (f"  ·  {result['耗时 ms']} ms" if '耗时 ms' in result else ''))
            if result.get('原因'):
                lines.append(result['原因'])
            lines.extend(result.get('证据', []))
            if result.get('结果'):
                lines.append(json.dumps(result['结果'], ensure_ascii=False))
        if row.get('字段差异'):
            lines.extend(['', '字段差异'])
            lines.extend(json.dumps(item, ensure_ascii=False) for item in row['字段差异'])
        self.show_text(self.details, '\n'.join(lines))

    def finish_report(self, report, output, text):
        self.output = output
        self.show_text(self.report_text, text)
        focus = report.get('首个需要检查的阶段')
        if focus:
            self.finding.set(f"首个需检查  {focus['阶段']}  ·  {focus['差分']}")
            for node, row in self.stages.items():
                if row['阶段'] == focus['阶段'] and row['差分'] == focus['差分']:
                    self.stage_tree.selection_set(node)
                    self.stage_tree.see(node)
                    break
        if report.get('已停止'):
            self.status.set('已停止，已保存已完成的阶段。')
        elif not self.stages:
            reason = report['说明'][-1] if report['说明'] else '没有可用的阶段结果。'
            self.show_text(self.details, reason)
            self.status.set('已保存报告 · 未执行频道调用')
        else:
            init = next((row for row in report['阶段'] if row['方法'] == 'load_config / __warm__'), None)
            if init and all(init[side]['状态'] != '通过' for side in ('DLL', 'JVM')):
                self.status.set('频道初始化未通过 · 未请求频道内容 · 已保存报告')
            else:
                self.status.set(f'已保存报告 · {len(self.stages)} 个阶段')

    def open_output(self):
        if self.output:
            try:
                os.startfile(self.output)
            except OSError as error:
                self.status.set(f'打开报告目录失败 · {scrub(error)}')


def main():
    parser = argparse.ArgumentParser(description=TITLE)
    parser.add_argument('source', nargs='?', help='启动时载入的源地址或文件')
    startup = parser.add_mutually_exclusive_group()
    startup.add_argument('--aliyun-open-app-id', metavar='APP_ID',
                         help='显示阿里云盘开放平台授权二维码；授权后只读验证已转存原文件')
    startup.add_argument('--cloud-scan', action='store_true', help='启动时检查缓存并显示待登录网盘二维码')
    startup.add_argument('--cloud-provider', action='append', choices=PROVIDERS,
                         help='启动时显示指定网盘的二维码，可重复指定多个')
    args = parser.parse_args()
    if args.aliyun_open_app_id and not re.fullmatch(r'[A-Za-z0-9_-]{1,128}', args.aliyun_open_app_id):
        parser.error('--aliyun-open-app-id requires the approved application App ID')
    root = tk.Tk()
    app = AnalyzerWindow(root)
    if args.aliyun_open_app_id:
        root.after_idle(lambda: app.start_cloud_login(('aliyun',), check_existing=False, open_app_id=args.aliyun_open_app_id))
    elif args.cloud_provider:
        keys = tuple(dict.fromkeys(args.cloud_provider))
        app.cloud_tree.selection_set(keys[0])
        root.after_idle(lambda: app.start_cloud_login(keys, check_existing=len(keys) > 1))
    elif args.cloud_scan:
        root.after_idle(app.open_cloud_queue)
    else:
        root.after_idle(app.restore_source, args.source)
    root.mainloop()


if __name__ == '__main__':
    main()

