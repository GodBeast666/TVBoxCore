"""Check native DexClassLoader resources with an isolated parent and two ZIP archives."""
import argparse
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from probe_worker_url_parallel import probe


CODE = '''.class public Lcom/github/catvod/spider/ResourceLoaderProbe;
.super Ljava/lang/Object;
.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method
.method public homeContent(Z)Ljava/lang/String;
    .registers 8
    new-instance v0, Ldalvik/system/DexClassLoader;
    const-string v1, CHILD_PATH
    const/4 v2, 0
    const-class v3, Lcom/github/catvod/spider/ResourceLoaderProbe;
    invoke-virtual {v3}, Ljava/lang/Class;->getClassLoader()Ljava/lang/ClassLoader;
    move-result-object v3
    invoke-direct {v0,v1,v2,v2,v3}, Ldalvik/system/DexClassLoader;-><init>(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V
    const-string v4, "shared"
    invoke-virtual {v0,v4}, Ljava/lang/ClassLoader;->getResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;
    move-result-object v5
    invoke-virtual {v5}, Ljava/io/InputStream;->read()I
    move-result v5
    const/16 v4, 65
    if-ne v5,v4,:bad
    const-string v4, "child"
    invoke-virtual {v0,v4}, Ljava/lang/ClassLoader;->getResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;
    move-result-object v5
    if-eqz v5,:bad
    invoke-virtual {v5}, Ljava/io/InputStream;->read()I
    move-result v5
    const/16 v1, 66
    if-ne v5,v1,:bad
    invoke-virtual {v3,v4}, Ljava/lang/ClassLoader;->getResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;
    move-result-object v5
    if-nez v5,:bad
    const-string v1, "test.ChildMarker"
    invoke-virtual {v0,v1}, Ljava/lang/ClassLoader;->loadClass(Ljava/lang/String;)Ljava/lang/Class;
    move-result-object v5
    const-string v4, "value"
    invoke-virtual {v5,v4,v2}, Ljava/lang/Class;->getDeclaredMethod(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;
    move-result-object v4
    invoke-virtual {v4,v2,v2}, Ljava/lang/reflect/Method;->invoke(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v4
    const-string v1, "fromChild"
    invoke-virtual {v1,v4}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v4
    if-eqz v4,:bad
    invoke-virtual {v5}, Ljava/lang/Class;->getClassLoader()Ljava/lang/ClassLoader;
    move-result-object v5
    if-ne v0,v5,:bad
    const-string v0, "true"
    return-object v0
    :bad
    const-string v0, "false"
    return-object v0
.end method
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    with TemporaryDirectory() as temp:
        work = Path(temp)
        child = work / 'nested.db'
        marker = work / 'ChildMarker.smali'
        marker.write_text(""".class public Ltest/ChildMarker;
.super Ljava/lang/Object;
.method public static value()Ljava/lang/String;
    .registers 1
    const-string v0, "fromChild"
    return-object v0
.end method
""", encoding='ascii')
        child_dex = work / 'child.dex'
        subprocess.run([args.runtime / 'jre/bin/java.exe', '-cp', str(args.runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', child_dex, marker], check=True)
        with ZipFile(child, 'w') as archive:
            archive.write(child_dex, 'classes.dex')
            archive.writestr('shared', b'C')
            archive.writestr('child', b'B')
        source = work / 'ResourceLoaderProbe.smali'
        source.write_text(CODE.replace('CHILD_PATH', json.dumps(child.as_posix())), encoding='ascii')
        dex = work / 'classes.dex'
        subprocess.run([args.runtime / 'jre/bin/java.exe', '-cp', str(args.runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, source], check=True)
        jar = work / 'fixture.jar'
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
            archive.writestr('shared', b'A')
        result, _ = probe(args.dll.resolve(strict=True), jar, work / 'cache', 0, spider='ResourceLoaderProbe')
        assert result is True, result
        print('PASS parent-first, child-only resource, root isolation and reflected child method execution')


if __name__ == '__main__':
    main()
