"""Exercise a native listener across calls, destroy it, and reuse its exact port."""
import argparse
from pathlib import Path
import socket
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from source_probe_runtime import NativeEngine


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    cli.add_argument('--child', action='store_true')
    args = cli.parse_args()
    if not args.child:
        subprocess.run([sys.executable, __file__, str(args.runtime), str(args.dll), '--child'], timeout=30, check=True)
        return
    with TemporaryDirectory() as temp:
        work = Path(temp)
        dex = work / 'classes.dex'
        subprocess.run([args.runtime / 'jre/bin/java.exe', '-cp', str(args.runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex,
                        Path(__file__).with_name('fixtures') / 'ListenerDaemonProbe.smali'], check=True)
        jar = work / 'listener.jar'
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
        port = 0
        for cycle in range(8):
            engine = NativeEngine(args.dll.resolve())
            try:
                cfg = {'spider': str(jar), 'sites': [{'key': 'test', 'type': 3, 'api': 'csp_ListenerDaemonProbe', 'ext': str(port)}]}
                ok, detail = engine.call('__warm__', [cfg, str(work / 'native.log'), 5000, str(work / 'cache'), 'debug', '0'])
                assert ok, detail
                for _ in range(3):
                    ok, detail = engine.call('homeContent', [0])
                    assert ok, detail
                    observed = int(detail)
                    assert observed > 0 and port in (0, observed), (port, observed)
                    port = observed
                    with socket.create_connection(('127.0.0.1', port), timeout=2) as client:
                        client.shutdown(socket.SHUT_WR)
                        assert client.recv(1) == b'A'
            finally:
                engine.option(engine.handle, b'log_file', b'')
                engine.close()
            with socket.socket() as check:
                check.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
                check.bind(('127.0.0.1', port))
        print(f'PASS 8 engine lifetimes, 24 replies, 8 exclusive rebinds on port {port}')


if __name__ == '__main__':
    main()
