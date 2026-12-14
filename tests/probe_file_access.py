"""Exercise Java File access on private temporary files through the public Spider API."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from probe_delegate_site_key import read
from probe_split_hook_state import build_archive
from source_probe_runtime import NativeEngine
from source_reference import Companion

SOURCES = {'FileAccess': '''public class FileAccess extends com.github.catvod.crawler.Spider {
    java.io.File root;
    public void init(android.content.Context ctx, String ext) { root = new java.io.File(ext); }
    static int bits(java.io.File file) {
        return (file.canRead() ? 4 : 0) | (file.canWrite() ? 2 : 0) | (file.canExecute() ? 1 : 0);
    }
    public String homeContent(boolean filter) {
        java.io.File f = new java.io.File(root, "data");
        java.io.File missing = new java.io.File(root, "absent");
        java.io.File invalid = new java.io.File(f.getPath() + (char)0 + "suffix");
        return bits(f) + "," + f.setWritable(false) + "," + bits(f) + "," + f.setWritable(true,false) + "," + bits(f)
            + "," + bits(root) + "," + root.setWritable(false) + "," + bits(root) + "," + bits(missing)
            + "," + missing.setWritable(true) + "," + bits(invalid) + "," + invalid.setWritable(false) + "," + bits(f);
    }
}'''}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('jdk', 'dx', 'dll'):
        parser.add_argument(arg, type=lambda s: Path(s).resolve(strict=True))
    opts = parser.parse_args()
    with TemporaryDirectory() as folder:
        root = Path(folder)
        jar = build_archive(root / 'fixture', SOURCES, opts.jdk, opts.dx)
        api = 'csp_FileAccess'
        outputs = []
        for side in ('jvm', 'native'):
            work = root / side
            work.mkdir()
            data = work / '样本'
            data.mkdir()
            (data / 'data').write_bytes(b'original')
            if side == 'jvm':
                actual = read(Companion(work, dict(siteKey='test', api=api, jar=str(jar)), 25), [str(data)], ['', True])
            else:
                cfg = dict(spider=str(jar), sites=[dict(key='test', type=3, api=api, ext=str(data))])
                actual = read(NativeEngine(opts.dll), [cfg, str(work/'log'), 15000, str(work/'cache'), 'debug', '0'], [True])
            print(f'{side}={actual}', flush=True)
            assert (data/'data').read_bytes() == b'original' and not (data/'absent').exists()
            outputs.append(actual)
        assert outputs[0] == outputs[1], 'File permission behavior differs'


if __name__ == '__main__':
    main()
