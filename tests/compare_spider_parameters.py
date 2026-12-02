"""Compare SpiderHost and TVBoxCore business calls using the same fixture."""

import argparse
import json
import subprocess
from pathlib import Path


def run(command, input_text=None):
    result = subprocess.run(command, input=input_text, capture_output=True, text=True,
                            encoding='utf-8', timeout=20)
    if result.returncode:
        raise RuntimeError(f'{command[0]} exited with {result.returncode}\n'
                           f'{result.stdout}\n{result.stderr}')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'converted_jar', 'dex_jar', 'probe'):
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()

    requests = [
        ('homeVideoContent', 'ContractSpider', 'homeVideoContent', []),
        ('liveContent', 'ContractSpider', 'liveContent',
         ['http://fixture.invalid/list.m3u?channel=a%2Fb&quality=hd']),
        ('liveContentEmpty', 'ContractSpider', 'liveContent', []),
        ('liveContentNull', 'ContractSpider', 'liveContent', ['null']),
        ('messageDigest', 'ContractSpider', 'liveContent', ['digest']),
        ('fileReaders', 'ContractSpider', 'liveContent',
         ['file:tests/fixtures/reader_fixture.txt']),
        ('calendarAndLogger', 'ContractSpider', 'liveContent', ['calendarLogger']),
        ('collectionRetainAll', 'ContractSpider', 'liveContent', ['retainAll']),
        ('hashSet', 'ContractSpider', 'liveContent', ['hashSet']),
        ('requestValueTypes', 'ContractSpider', 'liveContent', ['requestValueTypes']),
        ('gzipOutputStream', 'ContractSpider', 'liveContent', ['gzip']),
        ('aesAndRandom', 'ContractSpider', 'liveContent', ['aes']),
        ('jsonAndDigit', 'ContractSpider', 'liveContent', ['jsonDigit']),
        ('stringRegex', 'ContractSpider', 'liveContent', ['regex']),
        ('collectionsSort', 'ContractSpider', 'liveContent', ['sort']),
        ('executor', 'ContractSpider', 'liveContent', ['executor']),
        ('initApi', 'ContractSpider', 'liveContent', ['api']),
        ('initApiRepeated', 'ContractSpider', 'liveContent', ['api']),
        ('homeAfterInitApiError', 'ContractSpider', 'homeContent', []),
        ('liveContentError', 'ContractSpider', 'liveContent', ['fail']),
        ('liveContentMissing', 'LegacySearchSpider', 'liveContent', []),
        ('homeVideoContentMissing', 'LegacySearchSpider', 'homeVideoContent', []),
        ('searchContent', 'ContractSpider', 'searchContent', ['Blender']),
        ('searchContentPage', 'ContractSpider', 'searchContent', ['Blender', '3']),
        ('searchContentEmptyPage', 'ContractSpider', 'searchContent', ['Blender', '']),
        ('searchContentLegacy', 'LegacySearchSpider', 'searchContent', ['Blender', '3']),
        ('playerContent', 'ContractSpider', 'playerContent', ['bilibili', 'sample']),
        ('playerContentVip', 'ContractSpider', 'playerContent',
         ['bilibili', 'sample', ' , hd\x1f,\t4k , , hd, ']),
        ('playerContentEmptyVip', 'ContractSpider', 'playerContent',
         ['bilibili', 'sample', ' ,\t, ']),
    ]
    stdin_lines = [json.dumps(dict(id=key, className='com.github.catvod.spider.' + cls,
                                  method=method,
                                  args=['configApiFail' if key == 'homeAfterInitApiError' else 'config',
                                        *params]))
                   for key, cls, method, params in requests]
    classpath = ';'.join(str(jar) for jar in sorted(args.runtime.glob('shims/*.jar')) +
                         sorted(args.runtime.glob('libs/*.jar')))
    jvm = run([args.runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow',
               '-Dfile.encoding=UTF-8', '-cp', classpath, 'SpiderHost', '--serve',
               args.converted_jar], '\n'.join([*stdin_lines, 'quit', '']))
    replies = {reply['id']: reply for reply in map(json.loads, jvm.stdout.splitlines())}
    if '[SpiderRunner.initApi]' not in jvm.stderr:
        raise RuntimeError('SpiderHost did not log the optional initApi failure')
    native = run([args.probe, args.dex_jar])
    outputs = dict(line.split('\t', 1) for line in native.stdout.splitlines())
    expected_errors = {
        'liveContentError': ('java.lang.IllegalStateException: fixture live failure',
                             'Ljava/lang/IllegalStateException;: fixture live failure'),
        'liveContentMissing': ('java.lang.NoSuchMethodException',
                               'liveContent(Ljava/lang/String;)Ljava/lang/String;'),
        'homeVideoContentMissing': ('java.lang.NoSuchMethodException',
                                    'homeVideoContent()Ljava/lang/String;'),
    }
    for key, _, method, _ in requests:
        reply = replies.get(key)
        if not reply:
            raise RuntimeError(f'SpiderHost {key}: {reply}\n{jvm.stderr}')
        if key in expected_errors:
            jvm_error, native_error = expected_errors[key]
            if reply['ok'] or jvm_error not in reply['data'] or native_error not in outputs[key]:
                raise RuntimeError(f'{key}: JVM={reply!r}, TVBoxCore={outputs[key]!r}')
            print(f'{key}\t{outputs[key]}')
            continue
        if not reply['ok']:
            raise RuntimeError(f'SpiderHost {key}: {reply}\n{jvm.stderr}')
        expected = reply['data'] if method == 'liveContent' else json.loads(reply['data'])
        actual = json.loads(outputs[key])
        if actual != expected:
            raise RuntimeError(f'{key}: JVM={expected!r}, TVBoxCore={actual!r}')
        print(f'{key}\t{json.dumps(actual, separators=(",", ":"))}')
    print(f'{len(requests)} JVM/TVBoxCore comparisons passed')


if __name__ == '__main__':
    main()
