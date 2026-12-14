"""Exercise native worker routing with two consecutive, differently named sites."""

import argparse
import json
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from source_probe_runtime import NativeEngine


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("dll", type=Path)
    args = parser.parse_args()
    fixture = Path(__file__).with_name("fixtures") / "CollectionModifiersSpider.smali"
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        dex, jar = root / "classes.dex", root / "fixture.jar"
        subprocess.run(
            [
                args.runtime / "jre/bin/java.exe",
                "-cp",
                args.runtime / "d2j/*",
                "com.googlecode.d2j.smali.SmaliCmd",
                "-o",
                dex,
                fixture,
            ],
            check=True,
        )
        with ZipFile(jar, "w") as archive:
            archive.write(dex, "classes.dex")
        engine = NativeEngine(args.dll.resolve(strict=True))
        observed = []
        home = engine.functions["homeContent"]

        def record(handle, site, filter_flag):
            observed.append(site.decode("utf-8"))
            return home(handle, site, filter_flag)

        engine.functions["homeContent"] = record
        try:
            for key in ("probe", "电影测试"):
                config = {
                    "sites": [
                        {"key": key, "type": 3, "jar": str(jar), "api": "csp_CollectionModifiersSpider"}
                    ]
                }
                ok, message = engine.call(
                    "__warm__", [config, str(root / "native.log"), 3000, str(root / "cache")]
                )
                assert ok, message
                ok, result = engine.call("homeContent", [1])
                assert ok and json.loads(result) == {"modifiers": True}, (key, result)
                assert observed[-1] == key, (observed[-1], key)
                print(f"{key}: warm, C API site key and home passed")
        finally:
            engine.option(engine.handle, b"log_file", b"")
            engine.close()


if __name__ == "__main__":
    main()
