"""Compare siteKey on a direct JVM Spider and a native-loader delegate, without network I/O."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from probe_split_hook_state import build_archive
from source_probe_runtime import NativeEngine
from source_reference import Companion

SOURCES = {
    'KeyReader': '''public class KeyReader extends com.github.catvod.crawler.Spider {
        private String keyAtInit;
        public void init(android.content.Context ctx, String ext) { keyAtInit = siteKey; }
        public String homeContent(boolean filter) { return keyAtInit + "|" + siteKey; }
    }''',
    'DexNative': '''public class DexNative {
        public static native Object getSpider(Object context, String name);
    }''',
    'KeyForwarder': '''public class KeyForwarder extends com.github.catvod.crawler.Spider {
        private KeyReader delegate;
        public void init(android.content.Context ctx, String ext) {
            delegate = (KeyReader) DexNative.getSpider(ctx, "com.github.catvod.spider.KeyReader");
            delegate.init(ctx, ext);
        }
        public String homeContent(boolean filter) { return delegate.homeContent(filter); }
    }''',
}


def read(session, warm, home):
    try:
        for method, args in [('__warm__', warm), ('homeContent', home)]:
            if isinstance(session, Companion):
                ok, raw = session.call(method, args, 25)
            else:
                ok, raw = session.call(method, args)
            if not ok:
                raise RuntimeError(raw)
        return raw
    finally:
        if isinstance(session, NativeEngine):
            session.option(session.handle, b"log_file", b"")
        session.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('jdk_bin', 'dx_jar', 'dll'):
        parser.add_argument(name, type=lambda value: Path(value).resolve(strict=True))
    opts = parser.parse_args()
    with TemporaryDirectory() as temp:
        root = Path(temp)
        jar = build_archive(root / 'fixture', SOURCES, opts.jdk_bin, opts.dx_jar)
        for key in ('fixture-A', 'fixture-B'):
            work = root / key
            work.mkdir()
            site = {'api': 'csp_KeyReader', 'siteKey': key, 'jar': str(jar)}
            direct = read(Companion(work, site, 25), [''], ['', True])
            config = dict(spider=str(jar), sites=[dict(key=key, api='csp_KeyForwarder', type=3)])
            delegated = read(NativeEngine(opts.dll), [config, str(work / 'native.log'), 15000,
                             str(work / 'cache'), 'debug', '0'], [True])
            print(f'{key}: JVM={direct} native={delegated}', flush=True)
            if not direct == delegated == key + '|' + key:
                raise AssertionError('siteKey mismatch')


if __name__ == '__main__':
    main()
