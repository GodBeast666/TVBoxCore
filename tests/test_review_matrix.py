from copy import deepcopy
import json
import os
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

from review_cache import checks, observations
from review_matrix import main, parse_args, select
from stage_acceptance import (AOWU, STAGES, native_session, network_metadata, report, run_entry,
                              run_stages, trace_events)


class ReviewTests(unittest.TestCase):
    def test_empty_selection_stops_before_creating_output(self):
        with TemporaryDirectory() as folder:
            out = Path(folder) / 'result'
            args = parse_args([__file__, str(out), '--only', '345', '495'])
            with patch('review_matrix.parse_args', return_value=args), patch.object(
                    Path, 'read_bytes', side_effect=[b'{"channels":[]}', b'{"rows":[{"index":345},{"index":495}]}']):
                with self.assertRaisesRegex(SystemExit, 'Empty selection'):
                    main()
            self.assertFalse(out.exists())

    def test_direct_and_companion_defaults(self):
        with patch.dict(os.environ, {'TVBOX_WINHTTP_DIRECT': '0'}):
            args = parse_args(['sample.dll', 'out', '--network', 'direct'])
            self.assertTrue(args.with_companion)
            self.assertFalse(network_metadata(args)['winhttp_direct_requested'])
            self.assertEqual(args.exclude, [345, 495])
            args = parse_args(['sample.dll', 'out', '--direct', '--no-with-companion'])
            self.assertFalse(args.with_companion)
            self.assertTrue(network_metadata(args)['winhttp_direct_requested'])
            command = [sys.executable, '-B', '-c',
                       'import os, sys; sys.exit(0 if os.environ.get("TVBOX_WINHTTP_DIRECT") == "1" else 1)']
            with TemporaryDirectory() as tmp:
                session = native_session(command, Path(tmp), args)
                try:
                    self.assertEqual(session.process.wait(timeout=5), 0)
                    self.assertIsNone(session.replies.get(timeout=5))
                finally:
                    session.close()
            self.assertEqual(os.environ['TVBOX_WINHTTP_DIRECT'], '0')

    def test_network_metadata_and_partial_reports(self):
        args = parse_args(['sample.dll', 'out'])
        for mode in ('1', 'true', '11', '0'):
            with patch.dict(os.environ, {'TVBOX_WINHTTP_DIRECT': mode}):
                self.assertEqual(network_metadata(args)['winhttp_direct_requested'], mode == '1')
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / 'result.json'
            report(dict(dll_sha256='sample', rows=[], winhttp_direct_requested=True), path)
            self.assertIn('direct requested', path.with_suffix('.md').read_text('utf8'))
            self.assertNotIn('with_companion', json.loads(path.read_text('utf8')))

    def test_propagation_trace_is_bounded_and_omits_detail(self):
        lines = ['[interp] classes.dex: Lexample/Spider;->call([I)V propagated '
                 'Ljava/lang/IllegalStateException; at 28 detail=PRIVATE'] * 20
        lines[0] = lines[0].replace('classes.dex', 'payload/classes.dex')
        frames = []
        self.assertEqual(list(trace_events(lines, frames)), lines)
        self.assertEqual(frames[0]['dex'], 'payload/classes.dex')
        self.assertEqual(len(frames), 16)
        self.assertEqual(frames[0]['pc'], 28)
        self.assertNotIn('PRIVATE', json.dumps(frames))

    def test_select_uses_index_and_checks_carrier(self):
        ref = dict(index=5, key='k', api='csp_Fixture', branch='嗷呜')
        raw = {5: dict(branch=['source', 'example┃嗷呜'], site=dict(type=3, key='k', api='csp_Fixture'))}
        rows = [ref, dict(ref, index=9)]
        self.assertEqual(select(rows, raw, {9}), {5: ('csp_Fixture', AOWU)})
        self.assertEqual(select(rows, raw, {9}, [5, 9]), {5: ('csp_Fixture', AOWU)})
        self.assertEqual(select(rows, raw, {9}, [9]), {})
        with self.assertRaises(ValueError):
            select(rows, raw, {9}, [7])
        with self.assertRaises(ValueError):
            select([ref, ref], raw, set())
        for changes in [{'jar': 'override'}, {'api': 'csp_Other'}, {'key': 'other'}]:
            modified = deepcopy(raw)
            modified[5]['site'].update(changes)
            with self.assertRaises(ValueError):
                select([ref], modified, set())

    def test_cache_signals_are_specific_to_the_call(self):
        lines = ['[loader] JAR index disk sha256=abcdef elapsed_ms=3',
                 '[spider] categoryContent result cache hit']
        self.assertEqual(observations(lines, '__warm__'), {'jar_index': 'disk'})
        self.assertEqual(observations(lines, 'searchContent'), {})
        self.assertEqual(observations(lines, 'categoryContent'), {'cache_hit': True})

    def test_disk_reuse_does_not_imply_same_server_response(self):
        methods = ('home', 'category', 'search')
        phases = {name: {k: dict(ids_sha256='a', response_sha256='b', rows=1) for k in methods}
                  for name in ('cold', 'repeat', 'restart')}
        phases['cold']['init'] = {'jar_index': 'built'}
        phases['restart']['init'] = {'jar_index': 'disk'}
        for k in methods:
            phases['repeat'][k]['cache_hit'] = True
        self.assertTrue(all(checks(phases).values()))
        phases['restart']['search']['ids_sha256'] = 'different'
        self.assertFalse(checks(phases)['restart_same_ids'])
        self.assertTrue(checks(phases)['repeat_identical'])
        phases['repeat']['home']['classes_sha256'] = 'different'
        self.assertFalse(checks(phases)['repeat_identical'])
        self.assertFalse(checks({})['nonempty'])

    def test_invalid_inventory_stops_before_loading(self):
        with TemporaryDirectory() as directory:
            row = run_entry(1, {'api': 'unexpected'}, None, Path(directory), pins={1: ('expected', 'hash')})
        self.assertEqual(list(row['stages']), list(STAGES))
        self.assertEqual(row['stages']['load']['status'], 'FAIL')
        self.assertEqual(row['stages']['search']['status'], 'NOT RUN')

    def test_empty_documents_get_stage_errors(self):
        session = Mock()
        session.call.side_effect = [(True, ''), (True, '{}'), (True, '{}'), (True, '{}')]
        row = dict(stages={}, keyword='sample', quick=1, page='1')
        run_stages(session, {}, Path('.'), row, 1)
        self.assertEqual(row['stages']['home']['error'], 'No category or video IDs')
        self.assertEqual(row['stages']['home']['home_video']['error'], 'Missing or invalid recommendation list')
        self.assertEqual(row['stages']['search']['error'], 'Missing or invalid search list')


if __name__ == '__main__':
    unittest.main()

