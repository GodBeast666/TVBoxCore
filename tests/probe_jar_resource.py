"""Compare reads of ordinary JAR entries in a real JVM and the native Spider runtime offline."""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import zipfile

from probe_delegate_site_key import read
from probe_split_hook_state import build_archive
from source_probe_runtime import NativeEngine
from source_reference import XIUGOU

SOURCES = {'ResourceReader': '''public class ResourceReader extends com.github.catvod.crawler.Spider {
    public static void main(String[] args) { System.out.print(new ResourceReader().homeContent(true)); }
    public String homeContent(boolean filter) {
        try {
            ClassLoader loader = ResourceReader.class.getClassLoader();
            java.io.InputStream a = loader.getResourceAsStream("sample/data.bin");
            if (a == null) return "missing data";
            java.io.InputStream b = loader.getResourceAsStream("sample/data.bin");
            byte[] buf = new byte[4];
            int first = a.read();
            int count = a.read(buf, 1, 2);
            int end = a.read();
            int other = b.read();
            a.close(); b.close();
            return first + "," + count + "," + buf[1] + "," + buf[2] + "," + end + "," + other + "," +
                loader.getResourceAsStream("empty").read() + "," + (loader.getResourceAsStream("absent") == null) + "," +
                (loader.getResourceAsStream("/sample/data.bin") == null);
        } catch (java.io.IOException e) { throw new RuntimeException(e); }
    }
}'''}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('jdk', 'dx', 'dll'):
        parser.add_argument(arg, type=lambda p: Path(p).resolve(strict=True))
    opts = parser.parse_args()
    with TemporaryDirectory() as temp:
        root = Path(temp)
        jar = build_archive(root / 'fixture', SOURCES, opts.jdk, opts.dx)
        with zipfile.ZipFile(jar, 'a') as archive:
            for cls in (jar.parent / 'classes').rglob('*.class'):
                archive.write(cls, cls.relative_to(jar.parent / 'classes'))
            archive.writestr('sample/data.bin', bytes([255, 0, 128]), zipfile.ZIP_DEFLATED)
            archive.writestr('empty', b'')
        cp = os.pathsep.join(map(str, [jar, XIUGOU / 'dist/companion-service.jar']))
        reference = subprocess.check_output([opts.jdk / 'java.exe', '-cp', cp,
            'com.github.catvod.spider.ResourceReader'], text=True)
        cfg = dict(spider=str(jar), sites=[dict(key='probe', type=3, api='csp_ResourceReader')])
        for run in range(2):
            actual = read(NativeEngine(opts.dll), [cfg, str(root / 'native.log'), 15000,
                str(root / 'cache'), 'debug', '0'], [True])
            print(f'run={run + 1} JVM={reference} native={actual}', flush=True)
            if reference != '255,2,0,-128,-1,255,-1,true,true' or actual != reference:
                raise AssertionError('Resource stream differs')


if __name__ == '__main__':
    main()
