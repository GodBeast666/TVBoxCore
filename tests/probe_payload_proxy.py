"""Verify duplicate bridge classes through the native playback proxy API."""

from hashlib import sha256
from pathlib import Path
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from source_probe_runtime import NativeEngine


WRAPPER = '''.class public Lcom/github/catvod/spider/Proxy;
.super Ljava/lang/Object;
.method public static proxy(Ljava/util/Map;)[Ljava/lang/Object;
    .locals 1
    invoke-static {p0}, Lcom/github/catvod/spider/Proxy;->delegate(Ljava/util/Map;)[Ljava/lang/Object;
    move-result-object v0
    return-object v0
.end method
.method private static delegate(Ljava/util/Map;)[Ljava/lang/Object;
    .locals 1
    const/4 v0, 0
    invoke-static {v0, p0}, Lcom/github/catvod/spider/NativeAmns;->proxyInvoke(Ljava/lang/Object;Ljava/lang/Object;)[Ljava/lang/Object;
    move-result-object v0
    return-object v0
.end method
'''
BRIDGE = '''.class public Lcom/github/catvod/spider/NativeAmns;
.super Ljava/lang/Object;
.method public static native proxyInvoke(Ljava/lang/Object;Ljava/lang/Object;)[Ljava/lang/Object;
.end method
'''
SPIDER = '''.class public Lcom/github/catvod/spider/Fixture;
.super Lcom/github/catvod/crawler/Spider;
.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Lcom/github/catvod/crawler/Spider;-><init>()V
    return-void
.end method
'''
PAYLOAD = '''.class public Lcom/github/catvod/spider/Proxy;
.super Ljava/lang/Object;
.method public static proxy(Ljava/util/Map;)[Ljava/lang/Object;
    .locals 3
    const/4 v0, 3
    new-array v0, v0, [Ljava/lang/Object;
    const/16 v1, 206
    invoke-static {v1}, Ljava/lang/Integer;->valueOf(I)Ljava/lang/Integer;
    move-result-object v1
    const/4 v2, 0
    aput-object v1, v0, v2
    const-string v1, "mime"
    invoke-interface {p0, v1}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v1
    const/4 v2, 1
    aput-object v1, v0, v2
    return-object v0
.end method
'''


def assemble(runtime, folder, files):
    src = folder / 'src'
    src.mkdir(parents=True)
    for name, body in files.items():
        (src / (name + '.smali')).write_text(body, 'ascii')
    dex = folder / 'classes.dex'
    subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                    'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, src], check=True)
    return dex.read_bytes()


def exercise(dll, root, shell, child, expected):
    root.mkdir()
    jar = root / 'sample.jar'
    with ZipFile(jar, 'w') as archive:
        archive.writestr('classes.dex', shell)
    if child:
        folder = root / 'payload-dex'
        folder.mkdir()
        with ZipFile(folder / (sha256(jar.read_bytes()).hexdigest() + '.jar'), 'w') as archive:
            archive.writestr('classes.dex', child)
    engine = NativeEngine(dll)
    try:
        config = dict(spider=str(jar), sites=[dict(key='fixture', type=3, api='csp_Fixture')])
        ok, result = engine.call('__warm__', [config, None, 5000, str(root / 'cache')])
        assert ok, result
        ok, result = engine.call('__playback_proxy__', [{'mime': 'video/test'}])
        print(root.name, ok, result['status'] if ok else result, flush=True)
        if expected:
            assert ok and result['status'] == expected and result['mime'] == 'video/test', result
        else:
            assert not ok and result == 'Spider proxy payload entry unavailable.', result
    finally:
        engine.close()


def main(runtime, dll):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shell = assemble(runtime, root / 'outer', {'Proxy': WRAPPER, 'NativeAmns': BRIDGE, 'Fixture': SPIDER})
        child = assemble(runtime, root / 'child', {'Proxy': PAYLOAD})
        origin = PAYLOAD.replace('/Proxy;', '/ProxyOrigin;').replace('206', '204')
        both = assemble(runtime, root / 'both', {'Proxy': PAYLOAD, 'ProxyOrigin': origin})
        exercise(dll, root / 'missing', shell, None, None)
        exercise(dll, root / 'origin-first', shell, both, 204)
        exercise(dll, root / 'same-name', shell, child, 206)
        exercise(dll, root / 'cycle', shell, shell, None)


if __name__ == '__main__':
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
