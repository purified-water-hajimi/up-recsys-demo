#pragma once

#include "recsys_service.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace recsys {

struct HttpServerStats {
    size_t worker_count = 0;
    size_t max_queue_size = 0;
    size_t current_queue_depth = 0;
    uint64_t handled_requests = 0;
    uint64_t rejected_requests = 0;
    uint64_t q_timeout_cnt = 0;
    uint64_t malformed_requests = 0;
    uint64_t listen_close_calls = 0;
};

class HttpServer {
public:
    HttpServer(RecSysService &service,
               int port,
               size_t worker_count = 8,
               size_t max_queue_size = 256,
               int request_deadline_ms = 2000,
               int max_wait_ms = 1000)
        : service_(service),
          port_(port),
          worker_count_(worker_count > 0 ? worker_count : 4),
          max_queue_size_(max_queue_size > 0 ? max_queue_size : 64),
          request_deadline_ms_(request_deadline_ms > 0 ? request_deadline_ms : 2000),
          max_wait_ms_(max_wait_ms > 0 ? max_wait_ms : 1000) {}

    ~HttpServer();

    bool start(std::string &err_msg);
    void stop();
    bool is_running() const { return running_.load(std::memory_order_acquire); }
    HttpServerStats stats() const;

private:
    static constexpr uintptr_t kInvalidSocket = static_cast<uintptr_t>(-1);

    struct QueuedConn {
        uintptr_t sock = kInvalidSocket;
        std::chrono::steady_clock::time_point enqueue_time;
    };

    void worker_loop();
    void handle_client(const QueuedConn &item);
    void reply_503(uintptr_t client_sock, const std::string &error_code);
    void close_listen();
    std::string route_request(const std::string &method, const std::string &target, int &status_code);

    RecSysService &service_;
    int port_ = 8080;
    size_t worker_count_ = 8;
    size_t max_queue_size_ = 256;
    int request_deadline_ms_ = 2000;
    int max_wait_ms_ = 1000;

    std::atomic<bool> running_{false};
    std::atomic<uintptr_t> listen_sock_{kInvalidSocket};
    std::atomic<uint64_t> handled_requests_{0};
    std::atomic<uint64_t> rejected_requests_{0};
    std::atomic<uint64_t> q_timeout_cnt_{0};
    std::atomic<uint64_t> malformed_requests_{0};
    std::atomic<uint64_t> listen_close_calls_{0};

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::queue<QueuedConn> conn_queue_;
    bool workers_stopping_ = false;
    std::vector<std::thread> workers_;
};

}
