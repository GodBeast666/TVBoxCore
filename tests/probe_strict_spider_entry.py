"""Exercise declared and automatic Spider entry selection on cold, memory and disk indexes."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from probe_split_hook_state import build_archive
from source_probe_runtime import NativeEngine


def probe(dll, jar, cache, folder, name, api, expected, index):
    engine = NativeEngine(dll)
    log = folder / (name + '.log')
    config = {'spider': str(jar), 'sites': [{'key': name, 'api': api, 'type': 3}]}
    try:
        ok, msg = engine.call('__warm__', [config, str(log), 5000, str(cache), 'debug', '0'])
        if expected:
            assert ok, msg
            assert engine.call('homeContent', [False]) == (True, 'selected')
        else:
            assert not ok and 'MissingSpider' in msg, msg
        lines = log.read_text('utf-8')
        assert f'JAR index {index} ' in lines, lines
        assert ('选用' in lines) == expected, lines
        print(name, index, 'loaded' if ok else msg, flush=True)
        engine.option(engine.handle, b"log_file", b"")
        return engine
    except BaseException:
        engine.option(engine.handle, b"log_file", b"")
        engine.close()
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('jdk', 'dx', 'dll'):
        parser.add_argument(arg, type=lambda value: Path(value).resolve(strict=True))
    args = parser.parse_args()
    with TemporaryDirectory() as tmp:
        folder = Path(tmp)
        jar = build_archive(folder/'fixture', {'ChosenSpider': '''public class ChosenSpider {
            public String homeContent(boolean filter) { return "selected"; }
        }'''}, args.jdk, args.dx)
        cache = folder/'cache'
        probe(args.dll, jar, cache, folder, 'cold-missing', 'csp_MissingSpider', False, 'built').close()
        live = probe(args.dll, jar, cache, folder, 'disk-exact', 'csp_ChosenSpider', True, 'disk')
        try:
            for name, api, expected in [('memory-missing','csp_MissingSpider',False),
                                        ('memory-exact','csp_ChosenSpider',True),
                                        ('memory-auto',str(jar),True)]:
                probe(args.dll, jar, cache, folder, name, api, expected, 'memory').close()
        finally:
            live.close()
        probe(args.dll, jar, cache, folder, 'disk-missing', 'csp_MissingSpider', False, 'disk').close()
        probe(args.dll, jar, folder/'fresh', folder, 'cold-auto', str(jar), True, 'built').close()


if __name__ == '__main__':
    main()

