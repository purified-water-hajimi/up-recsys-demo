#include "data_store.h"
#include "http_server.h"
#include "recsys_service.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>

using namespace recsys;

namespace {

std::string run_engine_benchmark(RecSysService &service, int num_threads, int total_requests, int limit) {
    std::vector<int> uids = service.store().all_uids();
    if (uids.empty()) return "No users loaded.";

    int reqs_per_thread = std::max(1, total_requests / num_threads);
    std::vector<std::vector<int64_t>> thread_latencies(static_cast<size_t>(num_threads));
    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(num_threads));

    auto t_start = std::chrono::steady_clock::now();
    for (int t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            auto &lats = thread_latencies[static_cast<size_t>(t)];
            lats.reserve(static_cast<size_t>(reqs_per_thread));
            for (int i = 0; i < reqs_per_thread; ++i) {
                RecommendRequest req;
                req.user_id = uids[(static_cast<size_t>(t) * 131 + static_cast<size_t>(i)) % uids.size()];
                req.limit = limit;
                req.filter_recent_exposed = true;
                req.include_debug_trace = false;

                auto r0 = std::chrono::steady_clock::now();
                auto resp = service.recommend(req);
                auto r1 = std::chrono::steady_clock::now();
                (void)resp.items.size();
                lats.push_back(std::chrono::duration_cast<std::chrono::microseconds>(r1 - r0).count());
            }
        });
    }
    for (auto &w : workers) w.join();
    auto t_end = std::chrono::steady_clock::now();

    std::vector<int64_t> all_lats;
    all_lats.reserve(static_cast<size_t>(num_threads * reqs_per_thread));
    double sum_us = 0.0;
    for (const auto &v : thread_latencies) {
        for (int64_t x : v) {
            all_lats.push_back(x);
            sum_us += static_cast<double>(x);
        }
    }
    std::sort(all_lats.begin(), all_lats.end());

    double wall_sec = std::chrono::duration<double>(t_end - t_start).count();
    double qps = static_cast<double>(all_lats.size()) / std::max(wall_sec, 1e-6);
    double avg_ms = (sum_us / static_cast<double>(all_lats.size())) / 1000.0;
    double p50_ms = static_cast<double>(all_lats[all_lats.size() * 50 / 100]) / 1000.0;
    double p95_ms = static_cast<double>(all_lats[all_lats.size() * 95 / 100]) / 1000.0;
    double p99_ms = static_cast<double>(all_lats[all_lats.size() * 99 / 100]) / 1000.0;

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "- 压测配置：" << num_threads << " 并发线程，共 " << all_lats.size() << " 次直接引擎调用（Top-" << limit << "）\n";
    oss << "- 吞吐量 (QPS)：**" << qps << " req/s**（总耗时 " << wall_sec << " s）\n";
    oss << "- 延迟分布：Avg = " << avg_ms << " ms | P50 = " << p50_ms
        << " ms | P95 = " << p95_ms << " ms | **P99 = " << p99_ms << " ms**";
    return oss.str();
}

std::string run_http_benchmark(RecSysService &service, int port, int client_threads, int total_requests, int limit) {
#ifdef _WIN32
    HttpServer server(service, port, 8, 256);
    std::string srv_err;
    std::thread srv_thread([&]() {
        server.start(srv_err);
    });

    for (int i = 0; i < 100 && !server.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!server.is_running()) {
        if (srv_thread.joinable()) srv_thread.join();
        return "HTTP server failed to start: " + srv_err;
    }

    std::vector<int> uids = service.store().all_uids();
    int reqs_per_thread = std::max(1, total_requests / client_threads);
    std::vector<std::vector<int64_t>> thread_lats(static_cast<size_t>(client_threads));
    std::atomic<int> ok_200{0}, err_503{0}, err_other{0};

    auto t_start = std::chrono::steady_clock::now();
    std::vector<std::thread> clients;
    for (int t = 0; t < client_threads; ++t) {
        clients.emplace_back([&, t]() {
            auto &lats = thread_lats[static_cast<size_t>(t)];
            lats.reserve(static_cast<size_t>(reqs_per_thread));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<u_short>(port));

            for (int i = 0; i < reqs_per_thread; ++i) {
                int uid = uids[(static_cast<size_t>(t) * 97 + static_cast<size_t>(i)) % uids.size()];
                std::string http_req = "GET /recommend?user_id=" + std::to_string(uid) +
                                       "&limit=" + std::to_string(limit) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

                auto r0 = std::chrono::steady_clock::now();
                SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (s == INVALID_SOCKET) {
                    err_other.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                DWORD to_ms = 2000;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&to_ms), sizeof(to_ms));
                if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
                    closesocket(s);
                    err_other.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                send(s, http_req.c_str(), static_cast<int>(http_req.size()), 0);
                char buf[4096];
                std::string resp;
                int n = 0;
                while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
                    resp.append(buf, static_cast<size_t>(n));
                }
                closesocket(s);
                auto r1 = std::chrono::steady_clock::now();

                if (resp.find("HTTP/1.1 200") == 0) {
                    ok_200.fetch_add(1, std::memory_order_relaxed);
                    lats.push_back(std::chrono::duration_cast<std::chrono::microseconds>(r1 - r0).count());
                } else if (resp.find("HTTP/1.1 503") == 0) {
                    err_503.fetch_add(1, std::memory_order_relaxed);
                } else {
                    err_other.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &c : clients) c.join();
    auto t_end = std::chrono::steady_clock::now();

    HttpServerStats st = server.stats();
    server.stop();
    if (srv_thread.joinable()) srv_thread.join();

    std::vector<int64_t> all_lats;
    double sum_us = 0.0;
    for (const auto &v : thread_lats) {
        for (int64_t x : v) {
            all_lats.push_back(x);
            sum_us += static_cast<double>(x);
        }
    }
    std::sort(all_lats.begin(), all_lats.end());

    double wall_sec = std::chrono::duration<double>(t_end - t_start).count();
    double qps = static_cast<double>(ok_200.load()) / std::max(wall_sec, 1e-6);
    double avg_ms = all_lats.empty() ? 0.0 : (sum_us / static_cast<double>(all_lats.size())) / 1000.0;
    double p50_ms = all_lats.empty() ? 0.0 : static_cast<double>(all_lats[all_lats.size() * 50 / 100]) / 1000.0;
    double p95_ms = all_lats.empty() ? 0.0 : static_cast<double>(all_lats[all_lats.size() * 95 / 100]) / 1000.0;
    double p99_ms = all_lats.empty() ? 0.0 : static_cast<double>(all_lats[all_lats.size() * 99 / 100]) / 1000.0;

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "- 压测配置：固定 8 工作线程 + 256 有界队列，" << client_threads << " 并发 HTTP 客户端，共 "
        << (client_threads * reqs_per_thread) << " 次真实 TCP/HTTP 请求（`GET /recommend`）\n";
    oss << "- 成功 / 503 拒载 / 失败：" << ok_200.load() << " / " << err_503.load() << " / " << err_other.load()
        << "（优雅停机监听套接字关闭次数 = " << server.stats().listen_close_calls << "）\n";
    oss << "- 端到端 HTTP 吞吐量 (QPS)：**" << qps << " req/s**（总耗时 " << wall_sec << " s）\n";
    oss << "- 端到端 HTTP 延迟：Avg = " << avg_ms << " ms | P50 = " << p50_ms
        << " ms | P95 = " << p95_ms << " ms | **P99 = " << p99_ms << " ms**";
    return oss.str();
#else
    return "HTTP benchmark not supported on this platform.";
#endif
}

}

int main(int argc, char **argv) {
    std::string mode = "demo";
    std::string db_path = "data/recsys.db";
    std::string report_path = "docs/ab_experiment_report.md";
    int user_id = 1;
    int limit = 6;
    int port = 8080;
    int threads = 8;
    int requests = 16000;
    int http_requests = 800;
    int rounds = 4;

    auto parse_pos_int = [](const std::string &flag, const std::string &val, int &out) -> bool {
        if (val.empty()) {
            std::cerr << "[ERROR] Missing value for " << flag << std::endl;
            return false;
        }
        char *endptr = nullptr;
        long v = std::strtol(val.c_str(), &endptr, 10);
        if (endptr == val.c_str() || *endptr != '\0' || v <= 0 || v > 10000000L) {
            std::cerr << "[ERROR] Invalid positive integer for " << flag << ": '" << val << "'" << std::endl;
            return false;
        }
        out = static_cast<int>(v);
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            return (i + 1 < argc) ? std::string(argv[++i]) : "";
        };
        if (arg == "--mode") mode = next();
        else if (arg == "--db") db_path = next();
        else if (arg == "--report") report_path = next();
        else if (arg == "--user") { if (!parse_pos_int(arg, next(), user_id)) return 2; }
        else if (arg == "--limit") { if (!parse_pos_int(arg, next(), limit)) return 2; }
        else if (arg == "--port") { if (!parse_pos_int(arg, next(), port)) return 2; }
        else if (arg == "--threads") { if (!parse_pos_int(arg, next(), threads)) return 2; }
        else if (arg == "--requests") { if (!parse_pos_int(arg, next(), requests)) return 2; }
        else if (arg == "--http-requests") { if (!parse_pos_int(arg, next(), http_requests)) return 2; }
        else if (arg == "--rounds") { if (!parse_pos_int(arg, next(), rounds)) return 2; }
    }

    DataStore store;
    std::string err;
    if (!store.load_from_sqlite(db_path, err)) {
        std::cerr << "[ERROR] " << err << std::endl;
        return 1;
    }

    RecSysService service(store);

    if (mode == "demo") {
        RecommendRequest req;
        req.user_id = user_id;
        req.limit = limit;
        req.include_debug_trace = true;
        auto resp = service.recommend(req);
        std::cout << RecSysService::to_json(resp, true) << std::endl;
        return 0;
    }

    if (mode == "bench") {
        std::cout << run_engine_benchmark(service, threads, requests, limit) << std::endl;
        return 0;
    }

    if (mode == "bench-http") {
        std::cout << run_http_benchmark(service, port, std::min(threads, 8), http_requests, limit) << std::endl;
        return 0;
    }

    if (mode == "simulate-ab") {
        std::string engine_bench_md = run_engine_benchmark(service, threads, requests, limit);
        std::cout << "[ENGINE BENCH]\n" << engine_bench_md << "\n\n";

        std::string http_bench_md = run_http_benchmark(service, 18088, 6, http_requests, limit);
        std::cout << "[HTTP BENCH]\n" << http_bench_md << "\n\n";

        ABSimulationSummary summary = service.run_ab_simulation(limit, rounds, true, db_path, err);
        if (!err.empty()) {
            std::cerr << "[ERROR] " << err << std::endl;
            return 1;
        }
        std::cout << "[AB] Persisted " << summary.total_written_rows << " exposure rows to " << db_path
                  << " (dup_pairs=" << summary.dup_pairs << ")\n";
        std::cout << "[AB] SRM: ctrl_users=" << summary.control.unique_users
                  << ", treat_users=" << summary.treatment.unique_users
                  << ", chi2=" << summary.srm_chi2 << ", p=" << summary.srm_p_value << "\n";
        std::cout << "[AB] Control   CTR=" << (summary.control.ctr() * 100.0)
                  << "%, Follow=" << (summary.control.follow_rate() * 100.0) << "%\n";
        std::cout << "[AB] Treatment CTR=" << (summary.treatment.ctr() * 100.0)
                  << "%, Follow=" << (summary.treatment.follow_rate() * 100.0)
                  << "% (Delta CTR p=" << summary.ctr_delta.p_value
                  << ", Delta Follow p=" << summary.follow_delta.p_value << ")\n";

        if (!RecSysService::write_ab_report(report_path, summary, engine_bench_md, http_bench_md)) {
            std::cerr << "[ERROR] Failed to write report to " << report_path << std::endl;
            return 1;
        }
        std::cout << "[OK] Report written to " << report_path << std::endl;
        return 0;
    }

    if (mode == "serve") {
        HttpServer server(service, port, 8, 256);
        if (!server.start(err)) {
            std::cerr << "[ERROR] " << err << std::endl;
            return 1;
        }
        return 0;
    }

    std::cerr << "Unknown mode: " << mode << std::endl;
    return 1;
}
