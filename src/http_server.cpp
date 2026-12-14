#include "http_server.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <unordered_map>

namespace recsys {

namespace {
constexpr size_t kMaxHdr = 8192;

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string url_decode(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

bool parse_strict_int(const std::string &s, int &out) {
    if (s.empty()) return false;
    char *endptr = nullptr;
    long val = std::strtol(s.c_str(), &endptr, 10);
    if (endptr == s.c_str() || *endptr != '\0') return false;
    if (val < -2147483647L || val > 2147483647L) return false;
    out = static_cast<int>(val);
    return true;
}

std::unordered_map<std::string, std::string> parse_query(const std::string &query) {
    std::unordered_map<std::string, std::string> params;
    std::stringstream ss(query);
    std::string pair;
    while (std::getline(ss, pair, '&')) {
        auto pos = pair.find('=');
        if (pos != std::string::npos) {
            params[url_decode(pair.substr(0, pos))] = url_decode(pair.substr(pos + 1));
        }
    }
    return params;
}

void send_http_response(uintptr_t client_sock, int status_code, const std::string &status_text, const std::string &body) {
#ifdef _WIN32
    SOCKET sock = static_cast<SOCKET>(client_sock);
    std::ostringstream resp;
    resp << "HTTP/1.1 " << status_code << " " << status_text << "\r\n"
         << "Content-Type: application/json; charset=utf-8\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Connection: close\r\n\r\n"
         << body;
    std::string out = resp.str();
    size_t total_sent = 0;
    while (total_sent < out.size()) {
        int sent = send(sock, out.c_str() + total_sent, static_cast<int>(out.size() - total_sent), 0);
        if (sent <= 0) break;
        total_sent += static_cast<size_t>(sent);
    }
#endif
}
}

HttpServer::~HttpServer() {
    stop();
}

HttpServerStats HttpServer::stats() const {
    HttpServerStats s;
    s.worker_count = worker_count_;
    s.max_queue_size = max_queue_size_;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        s.current_queue_depth = conn_queue_.size();
    }
    s.handled_requests = handled_requests_.load(std::memory_order_relaxed);
    s.rejected_requests = rejected_requests_.load(std::memory_order_relaxed);
    s.q_timeout_cnt = q_timeout_cnt_.load(std::memory_order_relaxed);
    s.malformed_requests = malformed_requests_.load(std::memory_order_relaxed);
    s.listen_close_calls = listen_close_calls_.load(std::memory_order_relaxed);
    return s;
}

void HttpServer::close_listen() {
    uintptr_t s = listen_sock_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (s != kInvalidSocket) {
        listen_close_calls_.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(s));
#endif
    }
}

std::string HttpServer::route_request(const std::string &method, const std::string &target, int &status_code) {
    status_code = 200;
    if (method != "GET") {
        status_code = 405;
        return "{\"error\":\"method_not_allowed\"}";
    }

    std::string path = target;
    std::string query;
    auto qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }

    if (path == "/health") {
        HttpServerStats st = stats();
        std::ostringstream oss;
        oss << "{\"status\":\"ok\",\"users\":" << service_.store().user_count()
            << ",\"creators\":" << service_.store().creator_count()
            << ",\"follow_edges\":" << service_.store().follow_edge_count()
            << ",\"workers\":" << st.worker_count
            << ",\"queue_depth\":" << st.current_queue_depth
            << ",\"max_queue_size\":" << st.max_queue_size
            << ",\"handled_requests\":" << st.handled_requests
            << ",\"rejected_requests\":" << st.rejected_requests
            << ",\"queue_timeout_requests\":" << st.q_timeout_cnt
            << ",\"malformed_requests\":" << st.malformed_requests << "}";
        return oss.str();
    }

    auto params = parse_query(query);

    if (path == "/recommend") {
        if (params.find("user_id") == params.end()) {
            status_code = 400;
            return "{\"error\":\"missing_user_id\"}";
        }
        RecommendRequest req;
        if (!parse_strict_int(params["user_id"], req.user_id)) {
            status_code = 400;
            return "{\"error\":\"invalid_user_id\"}";
        }
        if (params.count("limit")) {
            if (!parse_strict_int(params["limit"], req.limit) || req.limit <= 0 || req.limit > 50) {
                status_code = 400;
                return "{\"error\":\"invalid_limit\"}";
            }
        }
        if (params.count("scene")) req.scene = params["scene"];
        if (params.count("debug")) req.include_debug_trace = (params["debug"] == "1" || params["debug"] == "true");
        if (params.count("filter_exposed")) req.filter_recent_exposed = (params["filter_exposed"] != "0");

        bool show_debug = req.include_debug_trace;
        req.cache_light_trace = !show_debug;
        RecommendResponse resp = service_.recommend(req);
        return RecSysService::to_json(resp, show_debug);
    }

    if (path == "/trace") {
        if (params.find("trace_id") == params.end() || params["trace_id"].empty()) {
            status_code = 400;
            return "{\"error\":\"missing_trace_id\"}";
        }
        RecommendResponse cached;
        if (!service_.get_trace(params["trace_id"], cached)) {
            status_code = 404;
            return "{\"error\":\"trace_not_found\"}";
        }
        return RecSysService::to_json(cached, true);
    }

    status_code = 404;
    return "{\"error\":\"not_found\",\"endpoints\":[\"/health\",\"/recommend?user_id=1&limit=6&debug=1\",\"/trace?trace_id=...\"]}";
}

void HttpServer::reply_503(uintptr_t client_sock, const std::string &error_code) {
#ifdef _WIN32
    send_http_response(client_sock, 503, "Service Unavailable", "{\"error\":\"" + error_code + "\"}");
    closesocket(static_cast<SOCKET>(client_sock));
#endif
}

void HttpServer::handle_client(const QueuedConn &item) {
#ifdef _WIN32
    uintptr_t client_sock = item.sock;
    SOCKET sock = static_cast<SOCKET>(client_sock);

    auto deadline = item.enqueue_time + std::chrono::milliseconds(request_deadline_ms_);
    auto now = std::chrono::steady_clock::now();
    auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - item.enqueue_time).count();
    if (now >= deadline || waited_ms >= max_wait_ms_) {

        q_timeout_cnt_.fetch_add(1, std::memory_order_relaxed);
        reply_503(client_sock, "queue_timeout");
        return;
    }

    int rem_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    DWORD timeout_ms = static_cast<DWORD>(std::max(20, std::min(rem_ms, 500)));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));

    std::string raw;
    raw.reserve(1024);
    char buf[1024];
    size_t header_end = std::string::npos;
    bool oversized = false;

    while (header_end == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<size_t>(n));
            header_end = raw.find("\r\n\r\n");
            if ((header_end != std::string::npos && header_end + 4 > kMaxHdr) ||
                (header_end == std::string::npos && raw.size() > kMaxHdr)) {
                oversized = true;
                break;
            }
        } else if (n == 0) {

            break;
        } else {
            int werr = WSAGetLastError();
            if (werr == WSAETIMEDOUT && std::chrono::steady_clock::now() < deadline) {
                continue;
            }
            break;
        }
    }

    if (oversized) {
        malformed_requests_.fetch_add(1, std::memory_order_relaxed);
        send_http_response(client_sock, 431, "Request Header Fields Too Large", "{\"error\":\"header_too_large\"}");
        closesocket(sock);
        return;
    }

    if (header_end == std::string::npos) {

        malformed_requests_.fetch_add(1, std::memory_order_relaxed);
        closesocket(sock);
        return;
    }

    size_t line_end = raw.find("\r\n");
    std::string req_line = (line_end != std::string::npos) ? raw.substr(0, line_end) : raw.substr(0, header_end);
    std::istringstream iss(req_line);
    std::string method, target, version, extra;
    if (!(iss >> method >> target >> version) || (iss >> extra) || version.rfind("HTTP/1.", 0) != 0) {
        malformed_requests_.fetch_add(1, std::memory_order_relaxed);
        send_http_response(client_sock, 400, "Bad Request", "{\"error\":\"malformed_request_line\"}");
        closesocket(sock);
        return;
    }

    int status_code = 200;
    std::string body = route_request(method, target, status_code);
    std::string status_text = "OK";
    if (status_code == 400) status_text = "Bad Request";
    else if (status_code == 404) status_text = "Not Found";
    else if (status_code == 405) status_text = "Method Not Allowed";

    send_http_response(client_sock, status_code, status_text, body);
    handled_requests_.fetch_add(1, std::memory_order_relaxed);
    closesocket(sock);
#endif
}

void HttpServer::worker_loop() {
    while (true) {
        QueuedConn item;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this]() {
                return workers_stopping_ || !conn_queue_.empty();
            });
            if (conn_queue_.empty() && workers_stopping_) {
                break;
            }
            item = conn_queue_.front();
            conn_queue_.pop();
        }
        if (item.sock != kInvalidSocket) {
            handle_client(item);
        }
    }
}

bool HttpServer::start(std::string &err_msg) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        err_msg = "WSAStartup failed";
        return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        err_msg = "socket() failed";
        WSACleanup();
        return false;
    }

    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u_short>(port_));

    if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        err_msg = "bind() failed on port " + std::to_string(port_);
        closesocket(s);
        WSACleanup();
        return false;
    }

    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        err_msg = "listen() failed";
        closesocket(s);
        WSACleanup();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        workers_stopping_ = false;
    }
    workers_.clear();
    workers_.reserve(worker_count_);
    for (size_t i = 0; i < worker_count_; ++i) {
        workers_.emplace_back(&HttpServer::worker_loop, this);
    }

    listen_sock_.store(static_cast<uintptr_t>(s), std::memory_order_release);
    running_.store(true, std::memory_order_release);
    std::cout << "[HTTP] Listening on http://127.0.0.1:" << port_
              << " (workers=" << worker_count_ << ", max_queue=" << max_queue_size_ << ")" << std::endl;

    while (running_.load(std::memory_order_acquire)) {
        SOCKET client = accept(s, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (!running_.load(std::memory_order_acquire)) break;
            continue;
        }
        bool accepted = false;
        auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!workers_stopping_ && conn_queue_.size() < max_queue_size_) {
                conn_queue_.push({static_cast<uintptr_t>(client), now});
                accepted = true;
            }
        }
        if (accepted) {
            queue_cv_.notify_one();
        } else {
            rejected_requests_.fetch_add(1, std::memory_order_relaxed);
            reply_503(static_cast<uintptr_t>(client), "server_busy_queue_full");
        }
    }

    close_listen();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        workers_stopping_ = true;
    }
    queue_cv_.notify_all();
    for (auto &w : workers_) {
        if (w.joinable()) w.join();
    }
    workers_.clear();

    WSACleanup();
    return true;
#else
    err_msg = "Only WinSock2 implemented in this build";
    return false;
#endif
}

void HttpServer::stop() {
    running_.store(false, std::memory_order_release);
    close_listen();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        workers_stopping_ = true;
    }
    queue_cv_.notify_all();
}

}
