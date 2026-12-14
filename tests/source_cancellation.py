"""Per-task cancellation for analyzer workers and blocking child processes."""

import contextlib
import contextvars
import queue
import subprocess
import threading
import time


class AnalysisCancelled(Exception):
    pass


_check = contextvars.ContextVar('analyzer_check_cancel', default=None)
POLL_INTERVAL = 0.1


def current_check():
    return _check.get()


@contextlib.contextmanager
def cancellation_scope(check):
    token = _check.set(check)
    try:
        yield
    finally:
        _check.reset(token)


def kill_process(process):
    if process.poll() is None:
        try:
            process.kill()
        except ProcessLookupError:
            pass


def queue_result(replies, timeout, check):
    if check is None:
        return replies.get(timeout=timeout)
    deadline = time.monotonic() + timeout
    while True:
        check()
        remaining = max(0, deadline - time.monotonic())
        try:
            result = replies.get(timeout=min(remaining, POLL_INTERVAL))
        except queue.Empty:
            if time.monotonic() >= deadline:
                check()
                raise
        else:
            check()
            return result


@contextlib.contextmanager
def kill_on_cancel(process, check):
    """Interrupt blocking I/O by terminating only the child owned by this invocation."""
    if check is None:
        yield
        return
    done = threading.Event()

    def watch():
        while not done.wait(POLL_INTERVAL):
            try:
                check()
            except AnalysisCancelled:
                kill_process(process)
                return

    thread = threading.Thread(target=watch, daemon=True)
    thread.start()
    try:
        check()
        yield
    finally:
        done.set()
        thread.join()
        try:
            check()
        except AnalysisCancelled:
            kill_process(process)
            raise


def run_command(command, *, timeout=None, input=None, capture_output=False, check=False, **kwargs):
    """Like subprocess.run, with cancellation when invoked inside a task scope."""
    cancel = current_check()
    if cancel is None:
        return subprocess.run(command, timeout=timeout, input=input, capture_output=capture_output, check=check, **kwargs)
    cancel()
    if input is not None:
        kwargs['stdin'] = subprocess.PIPE
    if capture_output:
        kwargs.update(stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    with subprocess.Popen(command, **kwargs) as process:
        try:
            with kill_on_cancel(process, cancel):
                stdout, stderr = process.communicate(input, timeout=timeout)
        except BaseException:
            kill_process(process)
            process.wait()
            raise
        result = subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
    if check:
        result.check_returncode()
    return result
