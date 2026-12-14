"""Offline java.io.File directory-listing contract on the bundled JVM and the native DLL."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from probe_delegate_site_key import read
from probe_split_hook_state import build_archive
from source_probe_runtime import NativeEngine
from source_reference import Companion

SOURCES = {'Listing': '''public class Listing extends com.github.catvod.crawler.Spider {
    java.io.File dir;
    public void init(android.content.Context ctx, String ext) { dir = new java.io.File(ext); }
    public String homeContent(boolean filter) {
        final java.io.File parent = dir;
        java.io.FilenameFilter keep = new java.io.FilenameFilter() {
            public boolean accept(java.io.File p, String name) { return p == parent && name.endsWith(".ok"); }
        };
        java.io.File[] select = dir.listFiles(keep);
        if (select == null) return "unexpected null";
        int dirs = 0, files = 0;
        for (java.io.File f : select) {
            if (f.isDirectory()) dirs++; else files++;
        }
        boolean caught = false;
        try {
            dir.listFiles(new java.io.FilenameFilter() {
                public boolean accept(java.io.File d, String n) { throw new IllegalStateException(); }
            });
        } catch (IllegalStateException expected) { caught = true; }
        return dirs + "," + files + "," + dir.listFiles((java.io.FilenameFilter)null).length + "," +
            dir.listFiles().length + "," + new java.io.File(dir, "folder.ok").listFiles(keep).length + "," +
            (new java.io.File(dir, "file.ok").listFiles(keep) == null) + "," +
            (new java.io.File(dir, "missing").listFiles(keep) == null) + "," + caught;
    }
}'''}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('jdk', 'dx', 'dll'):
        parser.add_argument(name, type=lambda v: Path(v).resolve(strict=True))
    args = parser.parse_args()
    with TemporaryDirectory() as temp:
        work = Path(temp)
        directory = work / '样本'
        directory.mkdir()
        (directory / 'folder.ok').mkdir()
        (directory / 'file.ok').touch()
        (directory / 'other').touch()
        jar = build_archive(work / 'fixture', SOURCES, args.jdk, args.dx)
        api = 'csp_Listing'
        jvm = read(Companion(work, dict(siteKey='probe', api=api, jar=str(jar)), 25), [str(directory)], ['', True])
        cfg = dict(spider=str(jar), sites=[dict(key='probe', type=3, api=api, ext=str(directory))])
        native = read(NativeEngine(args.dll), [cfg, str(work / 'native.log'), 15000, str(work / 'cache'), 'debug', '0'], [True])
        print(f'JVM={jvm} native={native}', flush=True)
        if jvm != '1,1,3,3,0,true,true,true' or native != jvm:
            raise AssertionError('Directory listing differs')


if __name__ == '__main__':
    main()
