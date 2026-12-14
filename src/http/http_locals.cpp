// Shared HTTP-client state that belongs to no single transport backend.
//
// Historically `setLocalProxy/localProxyHost/localProxyPort/localProxyProbePorts`
// and their backing state lived in `http_client_winhttp.cpp`, so a build with
// `-DTVBOX_HTTP_BACKEND=curl` failed at link time (engine/runtime call these
// unconditionally).  They are backend-independent configuration, so they live here
// and both backends link against this translation unit.
#include "http/http_client.h"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace tvbox {

namespace {

std::mutex& localProxyMutex() {
    static std::mutex mutex;
    return mutex;
}

std::string& localProxyHostRef() {
    static std::string host;
    return host;
}

int& localProxyPortRef() {
    static int port = 0;
    return port;
}

std::vector<int>& localProxyProbePortsRef() {
    static std::vector<int> ports;
    return ports;
}

}  // namespace

void HttpClient::setLocalProxyProbePorts(std::vector<int> ports) {
    std::lock_guard<std::mutex> lock(localProxyMutex());
    localProxyProbePortsRef() = std::move(ports);
}

std::vector<int> HttpClient::localProxyProbePorts() {
    std::lock_guard<std::mutex> lock(localProxyMutex());
    return localProxyProbePortsRef();
}

void HttpClient::setLocalProxy(const std::string& host, int port) {
    std::lock_guard<std::mutex> lock(localProxyMutex());
    localProxyHostRef() = host;
    localProxyPortRef() = port < 0 ? 0 : port;
}

const std::string& HttpClient::localProxyHost() {
    return localProxyHostRef();
}

int HttpClient::localProxyPort() {
    return localProxyPortRef();
}

} // namespace tvbox