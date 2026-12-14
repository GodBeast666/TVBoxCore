#pragma once

#ifdef _WIN32
#include <atomic>
#include <chrono>
#include <windows.h>

namespace tvbox {
// Owned by the emulated Java worker until all its WinHTTP callbacks have drained.
inline thread_local HANDLE worker_transport_stop_event = nullptr;
// Consumed on the worker thread when it starts its next blocking operation.
inline thread_local bool worker_loopback_connect_failed = false;
using WorkerTransportClock = std::chrono::steady_clock;
using WorkerTransportTick = WorkerTransportClock::duration::rep;
inline thread_local std::atomic<WorkerTransportTick>* worker_transport_progress = nullptr;
}
#endif
