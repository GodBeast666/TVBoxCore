"""Run the analyzer's media audit with an isolated, muted PotPlayer instance."""
import re
import subprocess
import threading
import time
import uuid
from urllib.parse import urlsplit

import pywintypes
import win32con
import win32event
import win32gui
import win32process
import win32service

import audit_analyzer_playback as audit
from source_playback import locate_potplayer


def muted_playback(relay, url, headers, check_cancel, *, verify_seek=False, registered=False):
    started = time.monotonic()
    if registered:
        parts = urlsplit(url)
        if parts.netloc != f"127.0.0.1:{relay.port}" or parts.path not in relay.routes:
            raise ValueError("Expected a gated local media route")
    gate = threading.Event()
    original = relay.serve

    marks = {}
    lock = threading.Lock()
    delivery = {"responses": 0, "media_bytes": 0, "http_errors": {}, "ranges": []}

    def mark(name):
        with lock:
            marks.setdefault(name, round((time.monotonic() - started) * 1000))

    def gated(handler, head):
        mark('first_request')
        if not gate.wait(25):
            handler.send_error(503)
            return
        if head:
            return original(handler, head)
        route = relay.routes.get(handler.path)
        if not route:
            return original(handler, head)
        kind = 'other'
        suffix = urlsplit(route[0]).path.lower()
        if suffix.endswith(('.m3u8', '.m3u')):
            mark('playlist_request')
        elif suffix.endswith('.ts') or route[3]:
            mark('segment_request')
        send_response = handler.send_response
        send_header = handler.send_header
        end_headers = handler.end_headers
        write = handler.wfile.write

        status = None

        def response(code, message=None):
            nonlocal status
            status = code
            with lock:
                delivery['responses'] += 1
                if code >= 400:
                    errors = delivery['http_errors']
                    errors[code] = errors.get(code, 0) + 1
            return send_response(code, message)

        def header(key, value):
            nonlocal kind
            if key.lower() == 'content-range':
                match = re.fullmatch(r'bytes ([0-9]{1,19})-([0-9]{1,19})/([0-9]{1,19})', value)
                if match:
                    with lock:
                        if len(delivery['ranges']) < 64:
                            delivery['ranges'].append([int(part) for part in match.groups()])
            if key.lower() == 'content-type':
                mime = value.lower()
                if 'dash+xml' in mime:
                    kind = 'dash_manifest'
                elif 'mpegurl' in mime:
                    kind = 'playlist'
                elif 'mp2t' in mime:
                    kind = 'segment'
            return send_header(key, value)

        def body(data):
            result = write(data)
            if data and status in (200, 206):
                with lock:
                    delivery['media_bytes'] += len(data)
                mark('first_media_write')
            if data and kind in ('playlist', 'segment', 'dash_manifest'):
                mark(kind + '_first_write')
            return result

        def headers_done():
            end_headers()
            handler.wfile.write = body

        handler.send_response = response
        handler.send_header = header
        handler.end_headers = headers_done
        try:
            original(handler, head)
        finally:
            handler.wfile.write = write
            handler.send_response = send_response
            handler.send_header = send_header
            handler.end_headers = end_headers

    relay.serve = gated
    name = 'TvboxAudit' + uuid.uuid4().hex
    desktop = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    proc = None
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        startup.dwFlags = win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        exe = str(locate_potplayer())
        command = subprocess.list2cmdline([exe, '/new', url if registered else relay.register(url, headers)])
        proc, thread, pid, _ = win32process.CreateProcess(exe, command, None, None, False, 0, None, None, startup)
        mark('process_created')
        thread.Close()
        deadline = time.monotonic() + 20
        window_polls = 0
        longest_enum_ms = 0
        while time.monotonic() < deadline:
            check_cancel()
            if win32event.WaitForSingleObject(proc, 0) != win32con.WAIT_TIMEOUT:
                return 'player_exited_before_window', {'launch_timeline_ms': marks}
            poll_start = time.monotonic()
            window_polls += 1
            try:
                hwnd = next((w for w in desktop.EnumDesktopWindows()
                             if win32process.GetWindowThreadProcessId(w)[1] == pid
                             and win32gui.GetClassName(w) in ('PotPlayer64', 'PotPlayer')), None)
            except pywintypes.error:
                hwnd = None
            longest_enum_ms = max(longest_enum_ms, round((time.monotonic() - poll_start) * 1000))
            if hwnd:
                mark('window_ready')
                break
            time.sleep(.1)
        else:
            return 'mute_window_timeout', {'launch_timeline_ms': marks, 'window_polls': window_polls}

        def command(op, value=0, *, attempts=3):
            for attempt in range(attempts):
                check_cancel()
                try:
                    return win32gui.SendMessageTimeout(hwnd, win32con.WM_USER, op, value,
                                                       win32con.SMTO_ABORTIFHUNG, 1500)[1]
                except pywintypes.error as error:
                    if error.winerror != 1460 or attempt + 1 == attempts:
                        raise
                    time.sleep(.15)

        metrics = {'launch_timeline_ms': marks, 'positions_ms': [], 'delivery': delivery,
                   'player_control_timeouts': 0, 'player_control_errors': {}, 'window_polls': window_polls,
                   'longest_window_scan_ms': longest_enum_ms}

        def observe(op, value=0, *, attempts=3):
            try:
                return command(op, value, attempts=attempts)
            except pywintypes.error as error:
                code = error.winerror
                if code == 1460:
                    metrics['player_control_timeouts'] += 1
                elif code in (0, 1400):
                    # No response and destroyed window are control-plane failures.
                    errors = metrics['player_control_errors']
                    errors[code] = errors.get(code, 0) + 1
                else:
                    raise
                return None

        def exited():
            if win32event.WaitForSingleObject(proc, 0) == win32con.WAIT_TIMEOUT:
                return False
            metrics['player_exit_code'] = win32process.GetExitCodeProcess(proc)
            return True

        if observe(0x5001, 0) is None:
            return ('player_exited_before_media' if exited() else 'mute_control_unavailable'), metrics
        volume = observe(0x5000)
        if volume is None:
            return ('player_exited_before_media' if exited() else 'mute_control_unavailable'), metrics
        if volume != 0:
            return 'mute_unconfirmed', metrics
        metrics['volume_before_media'] = 0
        mark('muted_gate_open')
        gate.set()
        deadline = time.monotonic() + 75
        while time.monotonic() < deadline:
            check_cancel()
            if exited():
                return 'player_exited_during_startup', metrics
            volume = observe(0x5000)
            if volume is None:
                time.sleep(.25)
                continue
            if volume != 0:
                return 'mute_lost', metrics
            position = observe(0x5004)
            if position is not None and position > 0:
                positions = metrics['positions_ms']
                if not positions:
                    metrics['first_clock_after_launch_ms'] = round((time.monotonic() - started) * 1000)
                if len(positions) < 3 and (not positions or position > positions[-1]):
                    positions.append(position)
                if len(positions) == 3:
                    metrics['volume_during_playback'] = 0
                    if not verify_seek:
                        return 'muted_playback_verified', metrics
                    duration = observe(0x5002)
                    if duration is None:
                        continue
                    target = duration // 2
                    if target <= position + 10000:
                        return 'seek_not_applicable', metrics
                    metrics.update(duration_ms=duration, seek_target_ms=target, seek_positions_ms=[])
                    # The seek may already be running when the window stops answering.
                    # Send it once and verify its effect from the playback clock.
                    metrics['seek_command_unconfirmed'] = observe(0x5005, target, attempts=1) is None
                    seek_deadline = time.monotonic() + 35
                    while time.monotonic() < seek_deadline:
                        check_cancel()
                        if exited():
                            return 'player_exited_during_seek', metrics
                        volume = observe(0x5000)
                        if volume is None:
                            time.sleep(.25)
                            continue
                        if volume != 0:
                            return 'mute_lost', metrics
                        current = observe(0x5004)
                        if current is None:
                            time.sleep(.25)
                            continue
                        samples = metrics['seek_positions_ms']
                        if not samples and abs(current - target) < 5000:
                            samples.append(current)
                        elif samples and current >= samples[0] + 1500 and current < target + 15000:
                            samples.append(current)
                            return 'muted_play_seek_verified', metrics
                        time.sleep(.5)
                    return 'seek_not_verified', metrics
            time.sleep(1 if metrics['positions_ms'] else .1)
        return 'playback_clock_timeout', metrics
    finally:
        if proc:
            if win32event.WaitForSingleObject(proc, 0) == win32con.WAIT_TIMEOUT:
                win32process.TerminateProcess(proc, 0)
            win32event.WaitForSingleObject(proc, 3000)
            proc.Close()
        relay.serve = original
        desktop.CloseDesktop()


if __name__ == '__main__':
    audit.probe_media = muted_playback
    audit.main()
