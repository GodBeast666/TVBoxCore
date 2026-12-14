"""The optional reference converter must preserve case and reject failed archives."""
import os
import tempfile
import unittest
import zipfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from source_probe_runtime import jar_entries, prepare_jvm_jar


class ConversionTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.dest = self.root / 'out.jar'
        self.source = self.root / 'source.jar'
        with zipfile.ZipFile(self.source, 'w') as jar:
            jar.writestr('assets/catalog', b'fixture')
        self.converter = self.root / 'converter.exe'
        self.converter.touch()
        self.bridge = self.root / 'bridge.jar'
        self.calls = []
        self.names = ['G/b.class', 'g/b.class']
        self.log = b''

    def fake(self, cmd, folder, log, timeout):
        self.calls.append(cmd[0])
        (folder / log).write_bytes(self.log)
        repair = log.endswith('-repair.log')
        target = cmd[-3] if repair else cmd[-1]
        with zipfile.ZipFile(target, 'w') as jar:
            for name in (self.names[:1] if repair else self.names):
                jar.writestr(name, b'fixture')
        return SimpleNamespace(returncode=0)

    def convert(self):
        with patch.dict(os.environ, TVBOX_D2J_JAVA=str(self.converter)), \
                patch('source_probe_runtime.run_jar_tool', side_effect=self.fake):
            return prepare_jvm_jar(self.source, self.dest, 'host-java', 'tools', self.bridge, self.root, 10)

    def test_failed_conversion_preserves_previous_output(self):
        self.dest.write_bytes(b'previous')
        self.log = b'java.nio.file.ReadOnlyFileSystemException'
        with self.assertRaisesRegex(ValueError, 'ZipFS'):
            self.convert()
        self.names.clear()
        self.log = b''
        with self.assertRaisesRegex(ValueError, 'dex2jar'):
            self.convert()
        self.assertEqual(self.dest.read_bytes(), b'previous')

    def test_converter_override_and_incomplete_repair(self):
        self.bridge.touch()
        self.assertEqual(jar_entries(self.convert()), {'G/b.class', 'g/b.class', 'assets/catalog'})
        self.assertEqual(self.calls, [self.converter, 'host-java'])
