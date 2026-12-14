"""Compare native Class reflection against the same fixture on the JDK."""
import argparse
import json
import os
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory
from probe_worker_url_parallel import probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('jdk', 'runtime', 'dll'):
        parser.add_argument(name, type=Path)
    parser.add_argument('--fixture', choices=('ClassShapeSpider', 'BaseConstructorSpider'), default='ClassShapeSpider')
    args = parser.parse_args()
    jdk = args.jdk.resolve() / 'bin'
    runtime = args.runtime.resolve()
    source = Path(__file__).resolve().parent / 'fixtures' / (args.fixture + '.java')
    java = jdk / 'java.exe'
    with TemporaryDirectory(prefix='tvbox-class-shape-') as tmp:
        work = Path(tmp)
        classes = work / 'classes'
        classes.mkdir()
        shims = str(runtime / 'shims/*')
        subprocess.run([jdk / 'javac.exe', '--release', '8', '-Xlint:-options', '-cp', shims, '-d', classes, source], check=True)
        result = subprocess.check_output([java, '-cp', str(classes) + os.pathsep + shims,
                                          'com.github.catvod.spider.' + args.fixture], text=True)
        expected = json.loads(result)
        jar = work / 'fixture.jar'
        subprocess.run([java, '-cp', str(runtime / 'd2j/*'), 'com.android.dx.command.Main', '--dex',
                        '--output=' + str(jar), classes], check=True)
        actual, _ = probe(args.dll.resolve(strict=True), jar, work / 'cache', 0, spider=args.fixture)
        print(json.dumps({'jdk': expected, 'native': actual}, sort_keys=True))
        if args.fixture == 'BaseConstructorSpider':
            log = (work / 'native.log').read_text(encoding='utf-8', errors='replace')
            missing = sorted({line.split('：')[-1] for line in log.splitlines()
                              if '未实现的内置方法' in line and '-><init>()V' in line})
            print('unimplemented constructors:', missing)
            if missing:
                raise SystemExit(1)
        if actual != expected:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
