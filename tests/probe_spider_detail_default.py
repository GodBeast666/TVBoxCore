"""Exercise the external and packaged CatVod Spider contracts through the Windows C API."""

import argparse
import ctypes
import json
from pathlib import Path
import subprocess
import tempfile
import zipfile


SPIDER = 'Lcom/github/catvod/crawler/Spider;'
DETAIL = 'detailContent(Ljava/util/List;)Ljava/lang/String;'


CHILD = 'Lcom/github/catvod/spider/Inherited;'
PARENT = 'Lcom/github/catvod/spider/CatalogOnly;'
INHERITED = f"""
.method public homeContent(Z)Ljava/lang/String;
    .locals 3
    sget-object v0, {CHILD}->mContext:Landroid/content/Context;
    if-eqz v0, :fail
    sget-object v1, {SPIDER}->mContext:Landroid/content/Context;
    if-ne v0, v1, :fail
    sget-object v0, {PARENT}->empty:Lorg/json/JSONObject;
    if-eqz v0, :fail
    sget-object v1, {SPIDER}->empty:Lorg/json/JSONObject;
    if-ne v0, v1, :fail
    invoke-super {{p0}}, {CHILD}->homeVideoContent()Ljava/lang/String;
    move-result-object v1
    if-eqz v1, :fail
    invoke-virtual {{v1}}, Ljava/lang/String;->length()I
    move-result v1
    if-nez v1, :fail
    const-string v2, "input"
    invoke-virtual {{p0, v2}}, {CHILD}->action(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    if-nez v1, :fail
    invoke-virtual {{p0, v2}}, {CHILD}->liveContent(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    if-eqz v1, :fail
    invoke-virtual {{p0}}, {CHILD}->manualVideoCheck()Z
    move-result v1
    if-nez v1, :fail
    invoke-static {{}}, {CHILD}->client()Lokhttp3/OkHttpClient;
    move-result-object v1
    if-eqz v1, :fail
    invoke-static {{}}, {SPIDER}->client()Lokhttp3/OkHttpClient;
    move-result-object v2
    if-ne v1, v2, :fail
    invoke-static {{}}, {CHILD}->safeDns()Lokhttp3/Dns;
    move-result-object v1
    if-eqz v1, :fail
    invoke-virtual {{v0}}, Lorg/json/JSONObject;->toString()Ljava/lang/String;
    move-result-object v0
    return-object v0
    :fail
    const-string v0, "bad host state"
    return-object v0
.end method
.method public homeVideoContent(I)Ljava/lang/String;
    .locals 1
    const-string v0, "wrong overload"
    return-object v0
.end method
.method public searchContent(Ljava/lang/String;ZLjava/lang/String;)Ljava/lang/String;
    .locals 1
    invoke-super {{p0, p1, p2, p3}}, {CHILD}->searchContent(Ljava/lang/String;ZLjava/lang/String;)Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method
.method public searchContent(Ljava/lang/String;Z)Ljava/lang/String;
    .locals 1
    if-eqz p2, :bad
    return-object p1
    :bad
    const-string v0, "quick not forwarded"
    return-object v0
.end method
.method public proxyLocal(Ljava/util/Map;)[Ljava/lang/Object;
    .locals 3
    const/4 v0, 0x3
    new-array v0, v0, [Ljava/lang/Object;
    const/16 v1, 0xcc
    invoke-static {{v1}}, Ljava/lang/Integer;->valueOf(I)Ljava/lang/Integer;
    move-result-object v1
    const/4 v2, 0x0
    aput-object v1, v0, v2
    return-object v0
.end method
"""


class ProxyResponse(ctypes.Structure):
    _fields_ = [('status', ctypes.c_int), ('mime', ctypes.c_char_p), ('headers', ctypes.c_char_p),
                ('body', ctypes.c_void_p), ('size', ctypes.c_size_t)]


def assemble(runtime, root, packaged=False):
    classes = root / 'smali'
    classes.mkdir(parents=True)
    if packaged:
        (classes / 'Spider.smali').write_text(f'''.class public {SPIDER}
.super Ljava/lang/Object;
.method public constructor <init>()V
    .locals 0
    invoke-direct {{p0}}, Ljava/lang/Object;-><init>()V
    return-void
.end method
.method public homeVideoContent()Ljava/lang/String;
    .locals 1
    const-string v0, "packaged"
    return-object v0
.end method
''', encoding='ascii')
    for name, parent, body in (
        ('CatalogOnly', SPIDER, ''),
        ('Inherited', PARENT, ''),
        ('DetailOverride', SPIDER, 'const-string v0, "fixture detail"\nreturn-object v0'),
        ('BrokenDetail', SPIDER, 'const/4 v0, 0x0\nthrow v0'),
        ('Unrelated', 'Ljava/lang/Object;', ''),
    ):
        text = f'''.class public Lcom/github/catvod/spider/{name};
.super {parent}
.method public constructor <init>()V
    .locals 0
    invoke-direct {{p0}}, {parent}-><init>()V
    return-void
.end method
'''
        if name == 'Inherited':
            text += INHERITED
        if body:
            text += f'.method public {DETAIL}\n.locals 1\n{body}\n.end method\n'
            text += f'.method public homeVideoContent()Ljava/lang/String;\n.locals 1\n{body}\n.end method\n'
        (classes / f'{name}.smali').write_text(text, encoding='ascii')
    dex = root / 'classes.dex'
    subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                    'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, classes], check=True)
    jar = root / 'fixture.jar'
    with zipfile.ZipFile(jar, 'w') as archive:
        archive.write(dex, dex.name)
    return jar


def probe(path, jar, packaged=False):
    dll = ctypes.CDLL(str(path))
    text, handle = ctypes.c_char_p, ctypes.c_void_p

    def bind(name, result, *params):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, params
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', ctypes.c_int, handle, text)
    detail = bind('detail_content', text, handle, text, text)
    home_video = bind('home_video_content', text, handle, text)
    home = bind('home_content', text, handle, text, ctypes.c_int)
    search = bind('search_content_ex', text, handle, text, text, ctypes.c_int, text)
    proxy = bind('proxy', ctypes.c_int, handle, text, text, ctypes.POINTER(ProxyResponse))
    error = bind('last_error', text, handle)
    engine = create()
    assert engine
    try:
        names = ('Inherited', 'CatalogOnly', 'DetailOverride', 'BrokenDetail', 'Unrelated')
        config = dict(spider=str(jar), sites=[dict(key=name, type=3, api='csp_com.github.catvod.spider.' + name)
                                             for name in names])
        assert load(engine, json.dumps(config).encode()) == 0, error(engine)
        if packaged:
            assert home_video(engine, b'Inherited') == b'packaged', error(engine)
            assert detail(engine, b'CatalogOnly', b'id') is None, error(engine)
            assert b'Spider method not found' in (error(engine) or b''), error(engine)
            return
        assert detail(engine, b'CatalogOnly', b'id') == b'', error(engine)
        assert detail(engine, b'DetailOverride', b'id') == b'fixture detail', error(engine)
        assert detail(engine, b'BrokenDetail', b'id') is None and error(engine), error(engine)
        assert detail(engine, b'Unrelated', b'id') is None, error(engine)
        assert b'Spider method not found' in (error(engine) or b''), error(engine)
        assert detail(engine, b'CatalogOnly', b'id') == b'' and not error(engine), error(engine)
        assert home_video(engine, b'CatalogOnly') == b'', error(engine)
        assert home_video(engine, b'DetailOverride') == b'fixture detail', error(engine)
        assert home_video(engine, b'BrokenDetail') is None and error(engine), error(engine)
        assert home_video(engine, b'Unrelated') is None, error(engine)
        assert b'Spider method not found' in (error(engine) or b''), error(engine)
        assert home_video(engine, b'CatalogOnly') == b'' and not error(engine), error(engine)
        assert home_video(engine, b'Inherited') == b'', error(engine)
        state = home(engine, b'Inherited', 1)
        assert state == b'{}', (state, error(engine))
        assert search(engine, b'Inherited', b'keyword', 1, b'3') == b'keyword', error(engine)
        assert search(engine, b'CatalogOnly', b'keyword', 1, b'3') is None, error(engine)
        assert b'searchContent' in error(engine) and b'not found' not in error(engine), error(engine)
        response = ProxyResponse()
        for key, expected in [(b'Inherited', 204), (b'CatalogOnly', 0)]:
            assert proxy(engine, key, b'{}', ctypes.byref(response)) == 0, error(engine)
            assert response.status == expected, response.status
    finally:
        destroy(engine)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='tvbox-detail-default-') as tmp:
        for packaged in (False, True):
            root = Path(tmp) / ('packaged' if packaged else 'external')
            jar = assemble(args.runtime.resolve(strict=True), root, packaged)
            probe(args.dll.resolve(strict=True), jar, packaged)
    print('Spider base: defaults, overrides, delegation, fields, exceptions and packaged base passed')
