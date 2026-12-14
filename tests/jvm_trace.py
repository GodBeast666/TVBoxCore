"""Build and export metadata-only traces for the analyzer's reference JVMs."""

import hashlib
import os
import shutil
import subprocess
from pathlib import Path

from source_cancellation import run_command

ROOT = Path(__file__).resolve().parents[1]
ASM_EXPORT = 'java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED'
TRACE_PREFIX = 'TVBOX_JVM_TRACE '


def trace_compiler(trace_java=None):
    if trace_java is not None:
        suffix = trace_java.suffix
        compiler = trace_java.with_name(f'javac{suffix}')
        if compiler.is_file() and trace_java.with_name(f'jar{suffix}').is_file():
            return compiler
    candidates = [ROOT / 'analyzer-runtime/misatv/jvm', ROOT.parent / 'MisaTV-main/build/channel-jvm-check-data/jvm']
    for directory in candidates:
        for compiler in sorted(directory.glob('*/jre/bin/javac.exe'), reverse=True):
            if compiler.with_name('jar.exe').is_file():
                return compiler
    compiler = shutil.which('javac')
    if compiler:
        return Path(compiler)
    raise ValueError('JVM 调用追踪需要可用的 JDK 17 编译工具（javac 和 jar）')


def xiugou_trace_java(override=None):
    java = Path(override or ROOT / 'analyzer-runtime/xiugou-trace-jre/bin/java.exe')
    if not java.is_file():
        raise ValueError('修狗 TV JVM 调用追踪需要含 java.instrument 的 Java 21，可用 --jvm-trace-java 指定')
    return java.resolve()


def matching_payloads(carrier, override=None):
    cache = Path(override or ROOT / 'analyzer-runtime/xiugou-trace-payloads')
    if not carrier or not cache.is_dir():
        return ()
    with carrier.open('rb') as source:
        digest = hashlib.file_digest(source, 'md5').hexdigest()
    return tuple(path for path in sorted(cache.glob(f'payload-{digest}*.jar')) if path.is_file())


def build_agent(work, javac, target='com.github.catvod.spider.AiDj'):
    work.mkdir(parents=True, exist_ok=True)
    classes = work / 'classes'
    classes.mkdir()
    source = Path(__file__).resolve().parent / 'fixtures/RegisterShape.java'
    companion = ROOT / 'analyzer-runtime/xiugou/dist/companion-service.jar'
    jar_tool = javac.with_name('jar.exe' if javac.suffix == '.exe' else 'jar')
    command = [javac, '--add-exports', ASM_EXPORT, '-cp', companion, '-d', classes, source]
    run_command(list(map(str, command)), check=True, timeout=30, capture_output=True,
                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
    manifest = work / 'manifest.mf'
    manifest.write_text('Premain-Class: RegisterShape\n', encoding='ascii')
    agent = work / 'spider-trace.jar'
    run_command([str(jar_tool), 'cfm', str(agent), str(manifest), '-C', str(classes), '.'],
                   check=True, timeout=30, capture_output=True,
                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
    return (f'--add-exports={ASM_EXPORT}', f'-javaagent:{agent}={target}')


def export_trace(log, output):
    if not log.is_file():
        return 0
    with log.open(encoding='utf-8', errors='replace') as source, output.open('w', encoding='utf-8') as target:
        count = 0
        for line in source:
            if line.startswith(TRACE_PREFIX):
                target.write(line)
                count += 1
    if not count:
        output.unlink()
    return count
