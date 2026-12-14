"""Trace catalog calls of a pinned snapshot through the analyzer's two normal adapters."""

import argparse
from contextlib import nullcontext
import hashlib
import json
import os
import re
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter
from types import SimpleNamespace
from unittest.mock import patch

import analyze_source as analyzer
from analyze_source_gui import AnalyzerWindow
from audit_analyzer_playback import CatalogCollected, report_template
from source_analyzer_settings import absolutize_settings, read_settings
from source_inventory import Channel
from source_reference import Companion, rpc_parameters


def fingerprint(value):
    return hashlib.sha256(
        json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()
    ).hexdigest()


def file_hash(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def arguments(session, method, values):
    jvm = isinstance(session, Companion)
    if method == "__warm__":
        site = session.site if jvm else values[0]["sites"][0]
        ext = values[0] if jvm else site.get("ext", "")
        return dict(
            api=site["api"],
            jar=file_hash(site["jar"]),
            ext=fingerprint(ext),
            host_key=fingerprint(site["siteKey"] if jvm else site["key"]),
        )
    if jvm:
        args = rpc_parameters(method, values[1:])
        if "filter" in args:
            args["filter"] = args["filter"] == "true"
    elif method == "categoryContent":
        args = dict(tid=values[0], pg=values[1], filter=bool(values[2]), extend=json.loads(values[3]))
    else:
        args = dict(filter=bool(values[0])) if method == "homeContent" else {}
    return {key: fingerprint(value) if key in ("tid", "extend") else value for key, value in args.items()}


def response(doc):
    if not isinstance(doc, dict):
        return {"document_type": type(doc).__name__}
    ids = [str(row["vod_id"]) for row in analyzer.object_list(doc, "list") if row.get("vod_id")]
    classes = [(str(x.get("type_id")), str(x.get("type_name"))) for x in analyzer.object_list(doc, "class")]
    return dict(
        document_type="dict",
        fields={
            k: type(doc[k]).__name__ for k in ("class", "filters", "list", "page", "total") if k in doc
        },
        classes=len(classes),
        classes_hash=fingerprint(sorted(classes)),
        movie_ids=[fingerprint(tid) for tid, label in classes if label == "电影"],
        ids=len(set(ids)),
        ids_hash=fingerprint(sorted(set(ids))),
    )


def trace(channel, args):
    events = []
    hook_returns = {}
    site_key_events = {}
    lookup_events = {}
    receiver_events = {}
    # Collect after Companion.close joins the reader. Stdout timestamps would
    # measure pipe delivery, not execution inside the JVM.
    def observe_stdout(session, line):
        match = re.fullmatch(r"\[DexSpiderLoader\] Invoked ([\w.$]+)\.init\(Application\) for spider jar", line.strip())
        if match:
            hook_returns.setdefault(session.process.pid, []).append(match[1])
        if receiver := re.fullmatch(r"TVBOX_HOST_RECEIVER ([\w.$]+)", line.strip()):
            receiver_events.setdefault(session.process.pid, []).append(receiver[1])
        if presence := re.fullmatch(r"TVBOX_HOST_SITEKEY_EMPTY (true|false)", line.strip()):
            site_key_events.setdefault(session.process.pid, []).append(presence[1] == "false")
        lookup = re.fullmatch(r"\[DexSpiderLoader\] (Guard 后缀映射|类发现兜底命中): ([\w.$]+) -> ([\w.$]+)", line.strip())
        if lookup:
            lookup_events.setdefault(session.process.pid, []).append(dict(kind=lookup[1], requested=lookup[2], selected=lookup[3]))

    class_init = getattr(args, 'trace_class_init', False)
    companion_init = Companion.__init__

    def launch_with_class_log(session, *params, jvm_options=(), **kwargs):
        flag = '-Xlog:class+init=info:file=class-init.log:uptimemillis,tid:filecount=0'
        companion_init(session, *params, jvm_options=(*jvm_options, flag), host_overlay=args.receiver_overlay, **kwargs)

    original = analyzer.Probe.call
    started = perf_counter()

    def observed(probe, method, values, **kwargs):
        session = probe.session
        jvm = isinstance(session, Companion)
        inputs = arguments(session, method, values)
        entry = dict(
            method=method,
            side="JVM" if jvm else "DLL",
            pid=session.process.pid,
            inputs=inputs,
            start_ms=round((perf_counter() - started) * 1000),
        )
        if method == "__warm__":
            if jvm:
                entry["companion_sha256"] = session.digest
            else:
                cache = Path(values[3])
                entry.update(
                    cache_empty=not cache.exists() or not any(cache.iterdir()),
                    result_cache_off=len(values) > 5 and values[5] == "0",
                    cache_id=fingerprint(str(cache)),
                )
        log = probe.log
        start_offset = log.stat().st_size if log and log.is_file() else 0
        transport_call = session.call

        def record_reply(*args, **kw):
            ok, raw = transport_call(*args, **kw)
            entry["rpc_ok"] = ok
            if ok and raw:
                try:
                    entry["raw_output"] = response(json.loads(raw))
                except (ValueError, TypeError):
                    entry["raw_output"] = {"document_type": "non-json"}
            return ok, raw

        with patch.object(session, "call", record_reply):
            stage, doc = original(probe, method, values, **kwargs)
        if jvm and class_init and method == "__warm__":
            # This is the VM log from process start up to the completed warm RPC.
            # Class initialization events do not establish that an init method returned.
            class_log = session.log.parent / 'class-init.log'
            api = session.site['api'].removeprefix('csp_').replace('.', '/')
            package = 'com/github/catvod/spider/'
            target = api if '/' in api else package + api
            watched = {target, package + 'Init', package + 'InitOrigin'}
            for lookup in lookup_events.get(session.process.pid, []):
                name = lookup["selected"].replace(".", "/")
                watched.add(name if "/" in name else package + name)
            selected = []
            count = 0
            with class_log.open(encoding='utf8', errors='replace') as stream:
                for line in stream:
                    match = re.match(r"\[(\d+)ms\]\[(\d+)\] (\d+) Initializing '([^']+)'", line)
                    if match:
                        count += 1
                        if match[4] in watched:
                            selected.append(dict(owner=match[4], seq=int(match[3]), tid=int(match[2]),
                                                 uptime_ms=int(match[1])))
            if not count:
                raise RuntimeError('No JVM class initialization records')
            entry.update(jvm_class_init=selected, jvm_class_events_scanned=count)
        if not jvm and log and log.is_file():
            marks = []
            first_gap = set()
            receivers = []
            with log.open("rb") as stream:
                stream.seek(start_offset)
                for raw_line in stream:
                    line = raw_line.decode("utf8", "replace")
                    hit = re.search(r"catalog receiver id=(\d+) type=L([\w/$]+); owner=L([\w/$]+); method=(\w+)(\([^ ]+) depth=(\d+)(?: site_key_present=([01]))?", line)
                    if hit:
                        receivers.append(dict(id=int(hit[1]), type=hit[2], owner=hit[3], method=hit[4],
                                              descriptor=hit[5], depth=int(hit[6])))
                        if hit[7] is not None:
                            receivers[-1]["site_key_present"] = hit[7] == "1"
                    if method != "__warm__":
                        continue
                    gap = re.search(r"(?:未实现的内置方法：|native method is not implemented: |未找到方法：)"
                                    r"(L[\w/$]+;->[\w$<>]+\([^\s)]*\)[\w/$;\[]+)", line)
                    if gap and len(first_gap) < 64 and gap[1] not in first_gap:
                        first_gap.add(gap[1])
                        marks.append(dict(runtime_gap=gap[1]))
                    if instance := re.search(r"已创建 Spider 实例：L([\w/$]+);", line):
                        entry["native_receiver"] = instance[1].replace("/", ".")
                    if mark := re.search(r"Spider warm stage=(\w+) ok=([01]) elapsed_ms=([\d.]+)", line):
                        marks.append(dict(stage=mark[1], ok=bool(int(mark[2])), ms=float(mark[3])))
                    elif "response_meta=" in line:
                        meta = line.split("response_meta=", 1)[1].split(" elapsed_ms=", 1)[0]
                        flags = re.findall(r"\b(?:success|status)=(?:true|false)\b|\b(?:code|errno)=-?\d+\b", meta)
                        if flags:
                            marks.append(dict(response_flags=flags))
            if method == "__warm__":
                entry["native_log_order"] = marks
            if receivers:
                entry["receiver_calls"] = receivers
        events.append(
            dict(
                entry,
                state=stage["状态"],
                **({"init_checks": stage["初始化校验观测"]} if "初始化校验观测" in stage else {}),
                **({"reason": stage["原因"]} if stage.get("原因", "").startswith("目录为空，") else {}),
                ms=stage.get("耗时 ms"),
                output=response(doc),
                evidence=[
                    s for s in stage.get("证据", []) if s.startswith(("OkHttp HTTP ", "Spider warm stage="))
                ],
            )
        )
        return stage, doc

    def progress(kind, info):
        if kind == "phase" and info == analyzer.METHODS["detailContent"]:
            raise CatalogCollected

    report = report_template()
    launch_patch = patch.object(Companion, '__init__', launch_with_class_log) if class_init else nullcontext()
    with launch_patch, TemporaryDirectory(prefix="tvbox-paired-catalog-") as temp, patch.object(
        analyzer.Probe, "call", observed
    ), patch.object(Companion, "observe_stdout", observe_stdout):
        try:
            analyzer.analyze(channel, args, Path(temp), report, progress, lambda: None)
        except CatalogCollected:
            pass
    for event in events:
        if event["side"] == "JVM" and event["method"] == "__warm__":
            if args.receiver_overlay:
                event["process_site_key_present"] = site_key_events.get(event["pid"], [])
                event["host_overlay_sha256"] = file_hash(args.receiver_overlay)
                event["process_receiver_classes"] = receiver_events.get(event["pid"], [])
            event["process_class_lookups"] = lookup_events.get(event["pid"], [])
            event["process_host_hook_returns"] = hook_returns.get(event["pid"], [])
    return events


def main():
    # Redirected Windows consoles may use a code page without channel emoji.
    sys.stdout.reconfigure(errors="backslashreplace")
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("snapshot", "jar", "dll", "output"):
        parser.add_argument(key, type=Path)
    parser.add_argument("--rounds", type=int, choices=range(1, 4), default=1)
    for key in ("snapshot", "jar", "dll"):
        parser.add_argument("--" + key + "-sha256", required=True)
    parser.add_argument('--trace-class-init', action='store_true', help='Record host and entry class initialization in the bundled JVM')
    parser.add_argument('--receiver-overlay', type=Path, help='Test host class overlay produced with SpiderReceiverProbe; requires class tracing')
    opt = parser.parse_args()
    if opt.receiver_overlay and not opt.trace_class_init:
        parser.error('--receiver-overlay requires --trace-class-init')
    hashes = {key: file_hash(getattr(opt, key)) for key in ("snapshot", "jar", "dll")}
    if any(val != getattr(opt, key + "_sha256").lower() for key, val in hashes.items()):
        raise ValueError("Input fingerprint mismatch")
    os.environ["TVBOX_HTTP_ORIGINAL_RESPONSE"] = "1"
    settings = absolutize_settings(read_settings())
    yes, no = SimpleNamespace(get=lambda: True), SimpleNamespace(get=lambda: False)
    args = AnalyzerWindow.arguments(
        SimpleNamespace(tvb_core=yes, jvm=yes, cloud_reuse=no, cache_enabled=no), settings["advanced"]
    )
    args.jar = str(opt.jar.resolve())
    args.dll = opt.dll.resolve()
    args.reference = "xiugou"
    args.jvm_trace = False
    args.trace_class_init = opt.trace_class_init
    args.receiver_overlay = opt.receiver_overlay.resolve(strict=True) if opt.receiver_overlay else None
    args.preview_native_home = False
    args.allow_cloud_transfers = False
    args.category = []
    args.categories = 1
    args.class_name = args.detail_id = args.source_ext = args.keyword = ""
    args.extend = {}
    args.page = "1"
    args.timeout = 25
    with opt.output.open("x", encoding="utf8") as out:
        for n in range(1, opt.rounds + 1):
            for row in json.loads(opt.snapshot.read_text(encoding="utf8")):
                channel = Channel(
                    **{**row, "branch": tuple(row["branch"]), "branch_id": tuple(row["branch_id"])}
                )
                events = trace(channel, args)
                record = dict(
                    round=n, branch=channel.branch, identity=fingerprint(row), hashes=hashes, events=events
                )
                out.write(json.dumps(record, ensure_ascii=False) + "\n")
                out.flush()
                print(
                    n,
                    channel.branch,
                    [(e["side"], e["method"], e["state"], e["output"].get("ids")) for e in events],
                    flush=True,
                )
                expected = {
                    (side, m)
                    for side in ("DLL", "JVM")
                    for m in ("__warm__", "homeContent", "homeVideoContent", "categoryContent")
                }
                if {(e["side"], e["method"]) for e in events} != expected:
                    raise RuntimeError("Incomplete catalog trace; see retained output")


if __name__ == "__main__":
    main()
