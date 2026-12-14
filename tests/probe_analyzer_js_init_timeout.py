"""Headless regression for independent JS initialization and per-call deadlines."""

from contextlib import ExitStack
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

import analyze_source as analyzer
from source_cancellation import AnalysisCancelled


class CompanionFixture:
    def __init__(self, work, site, timeout):
        self.log = work / 'companion.log'
        self.log.touch()
        self.digest = 'fixture'
        self.start_timeout = timeout
        self.calls = []
        self.closed = False

    def call(self, method, args, timeout):
        self.calls.append((method, timeout))
        if method == 'timeout':
            raise TimeoutError('fixture')
        if method == 'cancel':
            raise AnalysisCancelled()
        return True, '{"list":[]}'

    def close(self):
        self.closed = True


def check(kind, timeout, init_override, expected_warm):
    channel = SimpleNamespace(kind=kind, direct_kind=None, api='https://example.invalid/source.js', key='fixture')
    args = SimpleNamespace(native_only=False, jvm_runtime=None, jvm_jar=None, jvm_companion=None,
                           class_name='', reference='xiugou', timeout=timeout, js_init_timeout=init_override)
    with TemporaryDirectory() as directory, ExitStack() as stack, patch.object(analyzer, 'Companion', CompanionFixture):
        reference, warm = analyzer.start_reference(channel, args, Path(directory), {}, lambda *_: None,
                                                   stack, '', None, '', channel.api)
        session = reference.session
        assert session.start_timeout == timeout
        assert warm['状态'] == '通过'
        assert warm.get('时限 ms') == (expected_warm * 1000 if kind == 'JS' else None)
        for method in ('homeContent', 'categoryContent', 'searchContent'):
            assert reference.call(method, [])[0]['状态'] == 'JSON'
        try:
            reference.call('cancel', [])
        except AnalysisCancelled:
            pass
        else:
            raise AssertionError('Cancellation did not propagate')
        assert reference.call('timeout', [], timeout=7)[0]['原因'] == 'timeout 超过 7 秒'
        assert session.calls == [('__warm__', expected_warm), ('homeContent', timeout),
                                 ('categoryContent', timeout), ('searchContent', timeout),
                                 ('cancel', timeout), ('timeout', 7)]
    assert session.closed


if __name__ == '__main__':
    check('JS', 25, None, 70)
    check('JS', 90, None, 90)
    check('JS', 25, 15, 15)
    check('JAR/DEX', 25, 70, 25)
    print('PASS: JS-only initialization deadline, ordinary calls, overrides, and cancellation')
