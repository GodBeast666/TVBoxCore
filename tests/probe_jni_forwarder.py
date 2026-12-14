"""Offline single-DLL test: JNI forwarding to verified DEX and host constructors."""
from pathlib import Path
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from probe_payload_proxy import assemble, SPIDER
from source_probe_runtime import NativeEngine

PARENT = '''.class public Lprobe/Parent;
.super Ljava/lang/Object;
.field public number:I
.method public constructor <init>()V
    .locals 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    const/4 v0, 7
    iput v0, p0, Lprobe/Parent;->number:I
    return-void
.end method
.method public constructor <init>(I)V
    .locals 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    if-gez p1, :valid
    new-instance v0, Ljava/lang/IllegalArgumentException;
    invoke-direct {v0}, Ljava/lang/IllegalArgumentException;-><init>()V
    throw v0
  :valid
    iput p1, p0, Lprobe/Parent;->number:I
    return-void
.end method
'''
CHILD = '''.class public Lprobe/Child_Name$Inner;
.super Lprobe/Parent;
.method public native constructor <init>()V
.end method
.method public native constructor <init>(I)V
.end method
'''
CALLER = SPIDER + '''
.method public homeContent(Z)Ljava/lang/String;
    .locals 3
    const v1, 65535
  :loop
    new-instance v0, Lprobe/Child_Name$Inner;
    invoke-direct {v0, v1}, Lprobe/Child_Name$Inner;-><init>(I)V
    iget v2, v0, Lprobe/Parent;->number:I
    if-ne v1, v2, :bad
    if-eqz v1, :negative
    const/4 v1, 0
    goto :loop
  :negative
    new-instance v0, Lprobe/Child_Name$Inner;
    const/4 v1, -1
  :start
    invoke-direct {v0, v1}, Lprobe/Child_Name$Inner;-><init>(I)V
  :end
    .catch Ljava/lang/IllegalArgumentException; {:start .. :end} :caught
  :bad
    const-string v0, "bad"
    return-object v0
  :caught
    move-exception v1
    const-string v0, "ok"
    return-object v0
.end method
'''

EMPTY_CALL = '''
    new-instance v0, Lprobe/Child_Name$Inner;
    invoke-direct {v0}, Lprobe/Child_Name$Inner;-><init>()V
'''
OVERLOADS = CALLER.replace('  :negative', '''  :negative
''' + EMPTY_CALL + '''
    iget v2, v0, Lprobe/Parent;->number:I
    const/4 v1, 7
    if-ne v1, v2, :bad''')
HOST_CALL = SPIDER + '''
.method public homeContent(Z)Ljava/lang/String;
    .locals 1
''' + EMPTY_CALL + '''
    const-string v0, "ok"
    return-object v0
.end method
'''


def main(runtime, dll, clang, linker):
    template = (Path(__file__).parent / 'fixtures/JniIntForwarder.S').read_text('ascii')
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        caller = assemble(runtime, root / 'caller', {'Fixture': CALLER, 'Child': CHILD})
        overloads = assemble(runtime, root / 'overloads', {'Fixture': OVERLOADS, 'Child': CHILD})
        host = assemble(runtime, root / 'host', {'Fixture': HOST_CALL, 'Child': CHILD.replace(
            'probe/Parent', 'com/github/catvod/crawler/Spider')})
        parent = assemble(runtime, root / 'parent', {'Parent': PARENT})
        paired = '#define PAIRED\n' + template
        cases = {'forward': template, 'missing': '', 'owner': template.replace('probe/Parent', 'probe/Other'),
                 'signature': template.replace('(I)V', '(J)V'), 'constant': template.replace('mov w20, w2', 'mov w20, wzr'),
                 'resolver': template.replace('bl resolver', 'bl other'),
                 'paired': paired, 'paired_signature': paired.replace('"()V"', '"(I)V"'),
                 'paired_store': paired.replace('str w20, [sp, #16]', 'str wzr, [sp, #16]'),
                 'paired_resolver': paired.replace('mov w9, #264', 'mov w9, #272'),
                 'paired_branch': paired.replace('tbnz w0, #0, 1f', 'tbnz w0, #0, 2f'),
                 'host': '#define HOST_PARENT\n' + paired, 'host_wrong_owner': paired}
        for case, source in cases.items():
            jar = root / (case + '.jar')
            with ZipFile(jar, 'w') as archive:
                dex = host if case.startswith('host') else overloads if case.startswith('paired') else caller
                archive.writestr('classes.dex', dex)
                archive.writestr('classes2.dex', parent)
                if source:
                    (root / 'fixture.S').write_text(source, 'ascii')
                    subprocess.run([clang, '--target=aarch64-linux-android', '-c', 'fixture.S', '-o', 'fixture.o'],
                                   cwd=root, check=True)
                    subprocess.run([linker, '-m', 'aarch64elf', '-shared', '--hash-style=sysv', '--no-relax',
                                    'fixture.o', '-o', 'fixture.so'], cwd=root, check=True)
                    archive.write(root / 'fixture.so', 'lib/arm64-v8a/fixture.so')
            engine = NativeEngine(dll)
            try:
                config = dict(spider=str(jar), sites=[dict(key='test', type=3, api='csp_Fixture')])
                ok, text = engine.call('__warm__', [config, None, 5000, str(root / 'cache')])
                assert ok, (case, text)
                ok, text = engine.call('homeContent', [1])
                if case in ('forward', 'paired', 'host'):
                    assert ok and text == 'ok', (case, text)
                else:
                    failed = '<init>()V' if case in ('paired_signature', 'host_wrong_owner') else '<init>(I)V'
                    assert not ok and 'UnsatisfiedLinkError' in text and failed in text, (case, text)
                print(case, 'PASS')
            finally:
                engine.close()


if __name__ == '__main__':
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
