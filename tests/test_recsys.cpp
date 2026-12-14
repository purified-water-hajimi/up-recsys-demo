#include "../src/data_store.h"
#include "../src/http_server.h"
#include "../src/recsys_service.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sqlite3.h>
#include <sstream>
#include <thread>
#include <unordered_set>

using namespace recsys;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string &name) {
    if (cond) {
        ++g_passed;
        std::cout << "  [PASS] " << name << "\n";
    } else {
        ++g_failed;
        std::cerr << "  [FAIL] " << name << "\n";
    }
}

void seed_store(DataStore &ds) {
    ds.clear();
    ds.add_user({1, "科技", "游戏", 4, "2026-01-01"});
    ds.add_user({2, "科技", "知识", 3, "2026-01-01"});
    ds.add_user({3, "游戏", "动画", 2, "2026-01-01"});

    ds.add_creator({10, "科技UP_010", "科技", {"AI"}, 50000, 12, 0.90, false, 1, "2025-01-01"});
    ds.add_creator({11, "科技UP_011", "科技", {"编程"}, 30000, 10, 0.88, false, 1, "2025-01-01"});
    ds.add_creator({12, "科技UP_012", "科技", {"数码"}, 999999, 20, 0.99, false, 0, "2025-01-01"});
    ds.add_creator({13, "科技UP_013", "科技", {"开源"}, 40000, 10, 0.92, false, 1, "2025-01-01"});
    ds.add_creator({14, "科技UP_014", "科技", {"AI"}, 25000, 8, 0.85, false, 1, "2025-01-01"});
    ds.add_creator({15, "科技UP_015", "科技", {"装机"}, 20000, 8, 0.84, false, 1, "2025-01-01"});
    ds.add_creator({16, "游戏UP_016", "游戏", {"单机"}, 45000, 14, 0.87, false, 1, "2025-01-01"});
    ds.add_creator({17, "知识UP_017", "知识", {"计算机"}, 15000, 9, 0.82, false, 1, "2025-01-01"});
    ds.add_creator({18, "科技新UP_018", "科技", {"AI"}, 800, 3, 0.89, true, 1, "2026-12-01"});

    ds.add_follow(1, 10);
    ds.add_follow(2, 10);
    ds.add_follow(2, 11);
    ds.add_follow(2, 16);

    ds.add_recent_exposure(1, 13);
    ds.add_interaction(1, 10, "coin", 0.95);
    ds.rebuild_indexes();
}

void test_ab_router() {
    std::cout << "[Suite 1] AB Router\n";
    ABGroup g1 = ABRouter::assign_group(42);
    ABGroup g2 = ABRouter::assign_group(42);
    check(g1 == g2, "Same user_id maps deterministically to same AB group");

    int treat_cnt = 0;
    for (int uid = 1; uid <= 1000; ++uid) {
        if (ABRouter::assign_group(uid) == ABGroup::TREATMENT) ++treat_cnt;
    }
    check(treat_cnt >= 440 && treat_cnt <= 560, "50/50 split balance within [44%, 56%] over 1000 users");
}

void test_hard_filter() {
    std::cout << "[Suite 2] Hard Filter & Graph Recall & Reasons\n";
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    RecommendRequest req;
    req.user_id = 1;
    req.limit = 6;
    req.filter_recent_exposed = true;
    req.include_debug_trace = true;
    req.force_ab_group = 1;

    auto resp = svc.recommend(req);
    std::unordered_set<int> returned;
    bool has_followed = false, has_disabled = false, has_recent_exp = false, has_dup = false;
    bool has_graph_11 = false, has_new_creator = false, all_reasons_nonempty = true;

    for (const auto &it : resp.items) {
        if (!returned.insert(it.creator_id).second) has_dup = true;
        if (it.creator_id == 10) has_followed = true;
        if (it.creator_id == 12) has_disabled = true;
        if (it.creator_id == 13) has_recent_exp = true;
        if (it.creator_id == 11 && std::find(it.hit_sources.begin(), it.hit_sources.end(), "graph") != it.hit_sources.end()) {
            has_graph_11 = true;
        }
        if (it.is_new_creator) has_new_creator = true;
        if (it.reason_text.empty()) all_reasons_nonempty = false;
    }

    check(!has_followed, "Already followed creator (10) is filtered out");
    check(!has_disabled, "Disabled creator status==0 (12) is filtered out");
    check(!has_recent_exp, "Recently exposed creator (13) is filtered out");
    check(!has_dup, "No duplicate creators in result");
    check(has_graph_11, "2-hop graph recall successfully hits creator 11 via bridge 10");
    check(has_new_creator, "Treatment group guarantees at least 1 cold-start creator slot");
    check(all_reasons_nonempty, "Every recommended item carries a non-empty reason");

    bool saw_disabled_log = false, saw_followed_log = false, saw_exposed_log = false;
    for (const auto &fr : resp.filter_records) {
        if (fr.creator_id == 12 && fr.reason == "creator_disabled") saw_disabled_log = true;
        if (fr.creator_id == 10 && fr.reason == "already_followed") saw_followed_log = true;
        if (fr.creator_id == 13 && fr.reason == "recent_exposed") saw_exposed_log = true;
    }
    check(saw_disabled_log && saw_followed_log && saw_exposed_log,
          "Debug trace explicitly records filter reasons for disabled/followed/recent_exposed");

    RecommendResponse fetched;
    check(svc.get_trace(resp.trace_id, fetched) && fetched.trace_id == resp.trace_id,
          "Trace cache stores and retrieves request by trace_id");
}

void test_order_inv() {
    std::cout << "[Suite 3] Recall Order Invariance & Unbiased Response Model\n";
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    RecommendRequest req_fwd;
    req_fwd.user_id = 1;
    req_fwd.limit = 6;
    req_fwd.force_ab_group = 1;
    req_fwd.reverse_recall_order = false;

    RecommendRequest req_rev = req_fwd;
    req_rev.reverse_recall_order = true;

    auto r1 = svc.recommend(req_fwd);
    auto r2 = svc.recommend(req_rev);

    bool same_len = (r1.items.size() == r2.items.size());
    bool same_res = same_len;
    if (same_len) {
        for (size_t i = 0; i < r1.items.size(); ++i) {
            if (r1.items[i].creator_id != r2.items[i].creator_id ||
                r1.items[i].recall_source != r2.items[i].recall_source ||
                r1.items[i].hit_sources != r2.items[i].hit_sources) {
                same_res = false;
                break;
            }
            auto p1 = svc.eval_resp_prob(1, r1.items[i].creator_id, r1.items[i].rank_position);
            auto p2 = svc.eval_resp_prob(1, r2.items[i].creator_id, r2.items[i].rank_position);
            if (std::fabs(p1.click_prob - p2.click_prob) > 1e-12 ||
                std::fabs(p1.follow_prob - p2.follow_prob) > 1e-12) {
                same_res = false;
                break;
            }
        }
    }
    check(same_res, "Reversing recall merge order keeps items, primary_source, hit_sources & response probs identical");
}

void test_delta_srm() {
    std::cout << "[Suite 4] User-Clustered Delta Method & SRM Chi-Square\n";

    std::vector<std::pair<double, double>> ctrl, treat;
    for (int i = 0; i < 40; ++i) {
        ctrl.emplace_back((i % 2 == 0) ? 10.0 : 0.0, 10.0);
        treat.emplace_back((i % 2 == 0) ? 10.0 : 0.0, 10.0);
    }
    auto res = RecSysService::delta_test(ctrl, treat);
    double naive_se = std::sqrt(0.5 * 0.5 * (1.0 / 400.0 + 1.0 / 400.0));
    check(res.se > naive_se * 2.0, "Delta Method clustered SE correctly exceeds naive exposure-level SE under user correlation");
    check(std::fabs(res.diff) < 1e-9 && res.p_value > 0.99, "Identical groups yield diff=0 and p>0.99");

    double chi2_ok = 0.0, p_ok = 0.0;
    RecSysService::srm_test(242, 258, chi2_ok, p_ok);
    check(p_ok > 0.40, "SRM test passes balanced 242 vs 258 split (p > 0.40)");

    double chi2_bad = 0.0, p_bad = 0.0;
    RecSysService::srm_test(180, 320, chi2_bad, p_bad);
    check(p_bad < 0.001, "SRM test catches severe 180 vs 320 traffic imbalance (p < 0.001)");
}

void test_http_pool() {
    std::cout << "[Suite 5] HTTP Bounded Thread Pool & Graceful Shutdown\n";
#ifdef _WIN32
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    const int port = 18092;
    HttpServer server(svc, port, 4, 64);
    std::string err;
    std::thread srv_thread([&]() {
        server.start(err);
    });
    for (int i = 0; i < 100 && !server.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(server.is_running(), "HttpServer starts cleanly on loopback port");

    std::atomic<int> ok_cnt{0};
    std::vector<std::thread> clients;
    for (int t = 0; t < 4; ++t) {
        clients.emplace_back([&]() {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(static_cast<u_short>(port));
            for (int i = 0; i < 15; ++i) {
                SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (s == INVALID_SOCKET) continue;
                if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
                    const char *req = "GET /recommend?user_id=1&limit=4 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
                    send(s, req, static_cast<int>(strlen(req)), 0);
                    char buf[2048];
                    int n = recv(s, buf, sizeof(buf) - 1, 0);
                    if (n > 0) {
                        buf[n] = '\0';
                        if (std::string(buf).find("HTTP/1.1 200") == 0) {
                            ok_cnt.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                closesocket(s);
            }
        });
    }
    for (auto &c : clients) c.join();

    server.stop();
    if (srv_thread.joinable()) srv_thread.join();

    HttpServerStats st = server.stats();
    check(ok_cnt.load() == 60, "All 60 concurrent HTTP requests returned HTTP 200");
    check(st.listen_close_calls == 1, "Listen socket closed exactly once during graceful shutdown");
    check(st.current_queue_depth == 0, "Connection queue fully drained before shutdown completed");
#endif
}

void test_div_cold() {
    std::cout << "[Suite 6] Diversity Rerank & Cold-Start User\n";
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    RecommendRequest cold_user_req;
    cold_user_req.user_id = 999999;
    cold_user_req.limit = 5;
    auto cold_resp = svc.recommend(cold_user_req);
    check(cold_resp.items.size() == 5, "Unknown cold-start user gracefully receives fallback Top-5");
}

void test_db_leaks(const std::string &db_path) {
    std::cout << "[Suite 7] Full SQLite DB End-to-End 0-Leak Verification\n";
    DataStore ds;
    std::string err;
    bool loaded = ds.load_from_sqlite(db_path, err);
    check(loaded, "Load data/recsys.db successfully (" + err + ")");
    if (!loaded) return;

    RecSysService svc(ds);
    int leak_followed = 0, leak_disabled = 0, leak_dup = 0, empty_resp = 0;

    for (int uid : ds.all_uids()) {
        RecommendRequest req;
        req.user_id = uid;
        req.limit = 6;
        req.filter_recent_exposed = false;
        auto resp = svc.recommend(req);
        if (resp.items.empty()) ++empty_resp;

        std::unordered_set<int> seen;
        for (const auto &it : resp.items) {
            if (!seen.insert(it.creator_id).second) ++leak_dup;
            if (ds.is_following(uid, it.creator_id)) ++leak_followed;
            const Creator *c = ds.get_creator(it.creator_id);
            if (!c || c->status != 1) ++leak_disabled;
        }
    }

    check(leak_followed == 0, "Zero already-followed leaks across all 500 users");
    check(leak_disabled == 0, "Zero disabled-creator leaks across all 500 users");
    check(leak_dup == 0, "Zero duplicate recommendations across all 500 users");
    check(empty_resp == 0, "All 500 users receive non-empty recommendations");
}

void test_http_edge() {
    std::cout << "[Suite 8] HTTP Split TCP Packets, Premature EOF, 431 Header Limit & Strict Int\n";
#ifdef _WIN32
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    const int port = 18093;
    HttpServer server(svc, port, 4, 64);
    std::string err;
    std::thread srv_thread([&]() { server.start(err); });
    for (int i = 0; i < 100 && !server.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto send_chunks = [&](const std::vector<std::string> &chunks, bool close_fast = false) -> std::string {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<u_short>(port));
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return "";
        DWORD to = 2000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&to), sizeof(to));
        if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            return "";
        }
        for (size_t i = 0; i < chunks.size(); ++i) {
            send(s, chunks[i].c_str(), static_cast<int>(chunks[i].size()), 0);
            if (i + 1 < chunks.size()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
        if (close_fast) {
            shutdown(s, SD_SEND);
        }
        std::string resp;
        char buf[4096];
        int n = 0;
        while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
            resp.append(buf, static_cast<size_t>(n));
        }
        closesocket(s);
        return resp;
    };

    uint64_t calls_before = svc.recommend_call_count();
    std::string resp_split = send_chunks({
        "GET /recom",
        "mend?user_id=1&lim",
        "it=4 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    });
    uint64_t calls_after_split = svc.recommend_call_count();
    check(resp_split.find("HTTP/1.1 200") == 0 && resp_split.find("\"user_id\":1") != std::string::npos &&
              resp_split.find("\"item_count\":4") != std::string::npos,
          "Split 3-chunk TCP HTTP request parses cleanly and returns expected user_id & limit");
    check(calls_after_split == calls_before + 1, "Split valid request invokes recommend() exactly once");

    std::string resp_eof = send_chunks({"GET /recommend?user_id=1 HTTP/1.1\r\n"}, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    check(svc.recommend_call_count() == calls_after_split, "Premature EOF invokes recommend() 0 times");
    (void)resp_eof;

    std::string huge = "GET /recommend?user_id=1 HTTP/1.1\r\nX-Pad: " + std::string(9000, 'A') + "\r\n\r\n";
    std::string resp_431 = send_chunks({huge});
    check(resp_431.find("HTTP/1.1 431") == 0, "Oversized header returns HTTP 431 Request Header Fields Too Large");
    check(svc.recommend_call_count() == calls_after_split, "Oversized header invokes recommend() 0 times");

    std::string resp_400 = send_chunks({"GET /recommend?user_id=1abc HTTP/1.1\r\nHost: localhost\r\n\r\n"});
    check(resp_400.find("HTTP/1.1 400") == 0, "Trailing-junk user_id=1abc rejected with HTTP 400");
    check(svc.recommend_call_count() == calls_after_split, "Invalid parameter invokes recommend() 0 times");

    server.stop();
    if (srv_thread.joinable()) srv_thread.join();
#endif
}

void test_cold_slot() {
    std::cout << "[Suite 9] Constraint-Aware Cold-Start Slot Injection\n";

    {
        DataStore ds;
        ds.add_user({1, "A", "B", 3, "2026-01-01"});
        ds.add_creator({1, "A1", "A", {"t"}, 10000, 10, 0.96, true, 1, "2026-12-01"});
        ds.add_creator({2, "A2", "A", {"t"}, 10000, 10, 0.95, true, 1, "2026-12-01"});
        ds.add_creator({3, "B1", "B", {"t"}, 10000, 10, 0.94, false, 1, "2025-01-01"});
        ds.add_creator({4, "B2", "B", {"t"}, 10000, 10, 0.93, false, 1, "2025-01-01"});

        ds.add_creator({5, "NewA", "A", {"t"}, 500, 2, 0.85, true, 1, "2026-12-01"});

        ds.add_creator({6, "NewC", "C", {"t"}, 500, 2, 0.65, true, 1, "2026-12-01"});
        ds.rebuild_indexes();

        RankEngine ranker(ds);
        ABConfig cfg;
        cfg.max_cat_cnt = 2;
        cfg.min_cold_cnt = 3;
        cfg.cold_start_boost = 0.0;

        std::vector<Candidate> cands;
        for (int cid = 1; cid <= 6; ++cid) {
            Candidate c;
            c.creator_id = cid;
            c.hit_sources = {cid >= 5 ? RecallSource::COLD_START : RecallSource::HOT};
            c.primary_source = c.hit_sources[0];
            cands.push_back(c);
        }

        RecommendRequest req;
        req.user_id = 1;
        req.use_cold_boost = true;
        req.use_div_rerank = true;
        auto out = ranker.run(req, 4, cfg, cands);

        bool has_new_c = false;
        bool has_adj_conflict = false;
        bool cap_ok = true;
        std::unordered_map<std::string, int> counts;
        for (size_t i = 0; i < out.selected.size(); ++i) {
            const Creator *cr = ds.get_creator(out.selected[i].creator_id);
            if (cr->creator_id == 6) has_new_c = true;
            counts[cr->category] += 1;
            if (counts[cr->category] > 2) cap_ok = false;
            if (i > 0 && cr->category == ds.get_creator(out.selected[i - 1].creator_id)->category) {
                has_adj_conflict = true;
            }
        }
        check(has_new_c, "Skips conflicting NewA and injects compliant NewC into cold-start slot");
        check(!has_adj_conflict && cap_ok, "Post-injection result maintains 0 adjacency conflicts and category cap <= 2");
    }

    {
        DataStore ds;
        ds.add_user({1, "A", "B", 3, "2026-01-01"});
        ds.add_creator({1, "A1", "A", {"t"}, 10000, 10, 0.96, false, 1, "2025-01-01"});
        ds.add_creator({2, "A2", "A", {"t"}, 10000, 10, 0.95, false, 1, "2025-01-01"});
        ds.add_creator({3, "B1", "B", {"t"}, 10000, 10, 0.94, false, 1, "2025-01-01"});
        ds.add_creator({4, "B2", "B", {"t"}, 10000, 10, 0.93, false, 1, "2025-01-01"});

        ds.add_creator({5, "NewA1", "A", {"t"}, 500, 2, 0.99, true, 1, "2026-12-01"});
        ds.add_creator({6, "NewA2", "A", {"t"}, 500, 2, 0.70, true, 1, "2026-12-01"});
        ds.rebuild_indexes();

        RankEngine ranker(ds);
        ABConfig cfg;
        cfg.max_cat_cnt = 1;
        cfg.min_cold_cnt = 2;
        cfg.cold_start_boost = 0.0;

        std::vector<Candidate> cands;
        for (int cid : {5, 3, 6}) {
            Candidate c;
            c.creator_id = cid;
            c.hit_sources = {RecallSource::HOT};
            c.primary_source = RecallSource::HOT;
            cands.push_back(c);
        }
        RecommendRequest req;
        req.user_id = 1;
        req.use_cold_boost = true;
        req.use_div_rerank = true;
        auto out = ranker.run(req, 2, cfg, cands);

        bool no_adj = (out.selected.size() == 2 &&
                       ds.get_creator(out.selected[0].creator_id)->category !=
                           ds.get_creator(out.selected[1].creator_id)->category);
        check(no_adj, "Infeasible cold-start injection refuses to break adjacency & category cap invariants");
    }
}

void test_atomic_pub() {
    std::cout << "[Suite 10] Atomic SQLite Batch Publish: Fault Rollback & Zero-Empty Concurrency\n";
    const std::string tmp_db = "data/test_atomic_tmp.db";
    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());

    sqlite3 *db = nullptr;
    bool opened = (sqlite3_open(tmp_db.c_str(), &db) == SQLITE_OK);
    check(opened, "Created temporary SQLite DB for atomic publish test");
    if (!opened) return;

    const char *ddl =
        "CREATE TABLE exposure_logs("
        "exp_log_id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "trace_id TEXT NOT NULL, user_id INTEGER NOT NULL, creator_id INTEGER NOT NULL,"
        "ab_group TEXT NOT NULL, recall_source TEXT NOT NULL, hit_sources TEXT NOT NULL DEFAULT '',"
        "rank_position INTEGER NOT NULL, reason_text TEXT NOT NULL,"
        "is_clicked INTEGER NOT NULL DEFAULT 0, is_followed INTEGER NOT NULL DEFAULT 0,"
        "created_at TEXT NOT NULL);";
    sqlite3_exec(db, ddl, nullptr, nullptr, nullptr);
    sqlite3_close(db);

    auto make_batch = [](int n, const std::string &tag) {
        std::vector<ExposureLogEntry> rows;
        for (int i = 1; i <= n; ++i) {
            rows.push_back({tag + "_" + std::to_string(i), i, i, tag, "graph", "graph", 1, "r", 0, 0, "2026-12-13"});
        }
        return rows;
    };

    DataStore ds;
    std::string err;
    bool init_ok = ds.save_exp_batch(tmp_db, make_batch(10, "batch_old"), err);
    check(init_ok, "Seeded initial 10-row batch atomically");

    bool fault_res = ds.save_exp_batch(tmp_db, make_batch(20, "batch_fail"), err, 5);
    check(!fault_res, "Injected fault at row 5 fails as expected");

    int count_after_fail = -1, old_rows = -1;
    sqlite3_open_v2(tmp_db.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*), SUM(CASE WHEN ab_group='batch_old' THEN 1 ELSE 0 END) FROM exposure_logs;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
            count_after_fail = sqlite3_column_int(st, 0);
            old_rows = sqlite3_column_int(st, 1);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    check(count_after_fail == 10 && old_rows == 10,
          "After mid-insert rollback, all 10 old rows remain intact (0 data loss)");

    std::atomic<bool> stop_reader{false};
    std::atomic<int> reader_polls{0}, empty_reads{0}, mixed_reads{0};
    std::thread reader([&]() {
        sqlite3 *rdb = nullptr;
        if (sqlite3_open_v2(tmp_db.c_str(), &rdb, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) return;
        sqlite3_busy_timeout(rdb, 2000);
        sqlite3_stmt *rst = nullptr;
        sqlite3_prepare_v2(rdb, "SELECT COUNT(*), COUNT(DISTINCT ab_group) FROM exposure_logs;", -1, &rst, nullptr);
        while (!stop_reader.load(std::memory_order_acquire)) {
            sqlite3_reset(rst);
            if (sqlite3_step(rst) == SQLITE_ROW) {
                int cnt = sqlite3_column_int(rst, 0);
                int groups = sqlite3_column_int(rst, 1);
                reader_polls.fetch_add(1, std::memory_order_relaxed);
                if (cnt == 0) empty_reads.fetch_add(1, std::memory_order_relaxed);
                if (groups != 1) mixed_reads.fetch_add(1, std::memory_order_relaxed);
            }
        }
        sqlite3_finalize(rst);
        sqlite3_close(rdb);
    });

    for (int iter = 0; iter < 20; ++iter) {
        auto batch = (iter % 2 == 0) ? make_batch(25, "batch_A") : make_batch(15, "batch_B");
        ds.save_exp_batch(tmp_db, batch, err);
    }
    stop_reader.store(true, std::memory_order_release);
    reader.join();

    check(reader_polls.load() > 0 && empty_reads.load() == 0 && mixed_reads.load() == 0,
          "Concurrent reader observed 0 empty-table reads and 0 mixed-batch reads across 20 atomic swaps");

    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());
}

void test_bridge_cnt(const std::string &db_path) {
    std::cout << "[Suite 11] Graph Bridge Peer Dedup & Reason Count Accuracy\n";

    {
        DataStore ds;
        ds.add_user({1, "科技", "游戏", 3, "2026-01-01"});
        ds.add_user({2, "科技", "游戏", 3, "2026-01-01"});
        ds.add_creator({10, "桥10", "科技", {"AI"}, 1000, 5, 0.8, false, 1, "2025-01-01"});
        ds.add_creator({11, "桥11", "科技", {"AI"}, 1000, 5, 0.8, false, 1, "2025-01-01"});
        ds.add_creator({30, "目标30", "科技", {"AI"}, 1000, 5, 0.9, false, 1, "2025-01-01"});
        ds.add_follow(1, 10);
        ds.add_follow(1, 11);
        ds.add_follow(2, 10);
        ds.add_follow(2, 11);
        ds.add_follow(2, 30);
        ds.rebuild_indexes();

        RecallEngine engine(ds);
        RecommendRequest req;
        req.user_id = 1;
        req.filter_recent_exposed = false;
        ABConfig cfg = ABRouter::get_config(ABGroup::TREATMENT);
        auto out = engine.run(req, cfg);
        bool found = false, counts_exact = false;
        for (const auto &c : out.candidates) {
            if (c.creator_id == 30) {
                found = true;
                counts_exact = (c.graph_common_users == 1 && c.bridge_cnt == 1);
            }
        }
        check(found && counts_exact, "Single peer via two bridges counts as 1 unique peer and 1 bridge peer (no double counting)");
    }

    {
        DataStore ds;
        for (int u = 1; u <= 4; ++u) ds.add_user({u, "科技", "游戏", 3, "2026-01-01"});
        ds.add_creator({10, "桥10", "科技", {"AI"}, 1000, 5, 0.8, false, 1, "2025-01-01"});
        ds.add_creator({11, "桥11", "科技", {"AI"}, 1000, 5, 0.8, false, 1, "2025-01-01"});
        ds.add_creator({30, "目标30", "科技", {"AI"}, 1000, 5, 0.9, false, 1, "2025-01-01"});
        ds.add_follow(1, 10);
        ds.add_follow(1, 11);
        ds.add_follow(2, 10);
        ds.add_follow(2, 30);
        ds.add_follow(3, 11);
        ds.add_follow(3, 30);
        ds.add_follow(4, 11);
        ds.add_follow(4, 30);
        ds.rebuild_indexes();

        RecallEngine engine(ds);
        RecommendRequest req;
        req.user_id = 1;
        req.filter_recent_exposed = false;
        ABConfig cfg = ABRouter::get_config(ABGroup::TREATMENT);
        auto out = engine.run(req, cfg);
        bool counts_ok = false;
        for (const auto &c : out.candidates) {
            if (c.creator_id == 30) {
                counts_ok = (c.bridge_cid == 11 &&
                             c.bridge_cnt == 2 &&
                             c.graph_common_users == 3);
            }
        }
        check(counts_ok, "Multi-bridge candidate distinguishes best bridge count (2) from graph-wide unique peers (3)");

        RecSysService svc(ds);
        req.limit = 1;
        req.force_ab_group = 1;
        auto resp = svc.recommend(req);
        bool reason_exact = (!resp.items.empty() &&
                             resp.items[0].reason_text.find("桥11") != std::string::npos &&
                             resp.items[0].reason_text.find(" 2 位同好") != std::string::npos);
        check(reason_exact, "Reason text cites exact single-bridge peer count (2) rather than cross-bridge sum (3)");
    }

    {
        DataStore ds;
        std::string err;
        if (ds.load_from_sqlite(db_path, err)) {
            std::unordered_map<std::string, int> name_to_cid;
            for (int cid = 1; cid <= 300; ++cid) {
                const Creator *c = ds.get_creator(cid);
                if (c) name_to_cid[c->name] = cid;
            }
            RecSysService svc(ds);
            int checked_reasons = 0, mismatches = 0;
            for (int uid : ds.all_uids()) {
                RecommendRequest req;
                req.user_id = uid;
                req.limit = 6;
                req.filter_recent_exposed = false;
                auto resp = svc.recommend(req);
                for (const auto &it : resp.items) {
                    const std::string &r = it.reason_text;
                    size_t p1 = r.find("「");
                    size_t p2 = r.find("」的 ");
                    size_t p3 = r.find(" 位同好也在关注");
                    if (p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos && p2 > p1 && p3 > p2) {
                        std::string bname = r.substr(p1 + std::string("「").size(), p2 - p1 - std::string("「").size());
                        int stated_n = std::stoi(r.substr(p2 + std::string("」的 ").size(), p3 - p2 - std::string("」的 ").size()));
                        auto bit = name_to_cid.find(bname);
                        if (bit != name_to_cid.end()) {
                            ++checked_reasons;
                            int bridge_cid = bit->second;

                            int gt_shared = 0;
                            for (int peer : ds.get_creator_followers(bridge_cid)) {
                                if (peer == uid) continue;
                                if (ds.is_following(peer, it.creator_id)) ++gt_shared;
                            }
                            if (stated_n <= 0 || stated_n > gt_shared) {
                                ++mismatches;
                            }
                        }
                    }
                }
            }
            check(checked_reasons > 0 && mismatches == 0,
                  "Full DB audit: all " + std::to_string(checked_reasons) + " numbered bridge reasons match true follow_edges (0 mismatches)");
        }
    }
}

void test_fail_fast(const std::string &db_path) {
    std::cout << "[Suite 12] SQLite Fail-Fast Partial Read Fault Injection\n";
    DataStore ds;
    std::string err;

    bool ok0 = ds.load_from_sqlite(db_path, err, "follow_edges", 0);
    check(!ok0 && err.find("follow_edges") != std::string::npos && err.find("rc=") != std::string::npos &&
              ds.follow_edge_count() == 0,
          "Read fault before row 0 on follow_edges fails fast with table+rc and clears state");

    bool ok5 = ds.load_from_sqlite(db_path, err, "follow_edges", 5);
    check(!ok5 && err.find("follow_edges") != std::string::npos && ds.follow_edge_count() == 0 &&
              ds.user_count() == 0,
          "Mid-table read fault after 5 rows on follow_edges fails fast and leaves 0 partial data");

    bool ok_norm = ds.load_from_sqlite(db_path, err);
    sqlite3 *db = nullptr;
    int sql_edge_count = -1;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM follow_edges;", -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) sql_edge_count = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
        }
        sqlite3_close(db);
    }
    check(ok_norm && static_cast<int>(ds.follow_edge_count()) == sql_edge_count,
          "Normal load follow_edge_count matches independent SQL COUNT(*) exactly");
}

void test_ablation(const std::string &db_path) {
    std::cout << "[Suite 13] Single-Factor Controlled Ablation Switches\n";
    DataStore ds;
    std::string err;
    if (!ds.load_from_sqlite(db_path, err)) {
        check(false, "Load DB for ablation switch verification");
        return;
    }
    RecSysService svc(ds);
    auto rows = svc.run_ablation_study(6);
    check(rows.size() == 4, "Ablation study produces 4 strictly controlled variants");
    if (rows.size() == 4) {
        check(rows[0].graph_recall_hits == 0 && rows[0].cold_rec_hits == 0,
              "V0 Base strictly disables both Graph (0 hits) and ColdStart recall (0 hits)");
        check(rows[1].graph_recall_hits > 0 && rows[1].cold_rec_hits == 0,
              "V1 (+Graph) enables ONLY Graph recall while keeping ColdStart recall at 0 hits");
        check(rows[2].graph_recall_hits > 0 && rows[2].cold_rec_hits > 0,
              "V2 (+ColdStart) enables ColdStart recall + boost on top of V1");
        check(rows[3].adjacent_conflicts == 0,
              "V3 (+Diversity) achieves 0 adjacent category conflicts across all 500 users");
    }
}

void test_high_deg() {
    std::cout << "[Suite 14] High-Degree Bridge (>60 Followers) Insertion-Order Invariance\n";
    auto build_with_order = [](bool reverse_insert) {
        DataStore ds;
        ds.add_user({1, "科技", "游戏", 3, "2026-01-01"});
        ds.add_creator({10, "大V桥", "科技", {"AI"}, 100000, 10, 0.9, false, 1, "2025-01-01"});
        for (int cid = 100; cid < 130; ++cid) {
            ds.add_creator({cid, "候选" + std::to_string(cid), "科技", {"AI"}, 5000, 5, 0.8, false, 1, "2025-01-01"});
        }
        ds.add_follow(1, 10);

        for (int i = 0; i < 80; ++i) {
            int peer = reverse_insert ? (90 - i) : (11 + i);
            ds.add_user({peer, "科技", "游戏", 2, "2026-01-01"});
            ds.add_follow(peer, 10);
            ds.add_follow(peer, 100 + (peer % 30));
        }
        ds.rebuild_indexes();

        RecSysService svc(ds);
        RecommendRequest req;
        req.user_id = 1;
        req.limit = 6;
        req.force_ab_group = 1;
        req.filter_recent_exposed = false;
        return svc.recommend(req);
    };

    auto r_asc = build_with_order(false);
    auto r_desc = build_with_order(true);
    bool identical = (r_asc.items.size() == r_desc.items.size() && !r_asc.items.empty());
    for (size_t i = 0; identical && i < r_asc.items.size(); ++i) {
        if (r_asc.items[i].creator_id != r_desc.items[i].creator_id ||
            std::fabs(r_asc.items[i].score - r_desc.items[i].score) > 1e-9) {
            identical = false;
        }
    }
    check(identical, "High-degree bridge (80 followers > 60 cap) yields identical Top-6 regardless of follow_edges load order");
}

void test_trace_shard() {
    std::cout << "[Suite 15] Sharded Trace Cache: Lightweight (debug=0) vs Full (debug=1)\n";
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    RecommendRequest req_light;
    req_light.user_id = 1;
    req_light.limit = 4;
    req_light.include_debug_trace = false;
    req_light.cache_light_trace = true;
    auto r_light = svc.recommend(req_light);

    RecommendResponse cached_light;
    bool got_light = svc.get_trace(r_light.trace_id, cached_light);
    check(got_light && cached_light.filter_records.empty() && cached_light.filtered_count > 0,
          "Normal debug=0 trace caches lightweight summary (filtered_count recorded, 0 filter_records copied)");

    RecommendRequest req_full;
    req_full.user_id = 1;
    req_full.limit = 4;
    req_full.include_debug_trace = true;
    auto r_full = svc.recommend(req_full);

    RecommendResponse cached_full;
    bool got_full = svc.get_trace(r_full.trace_id, cached_full);
    check(got_full && !cached_full.filter_records.empty(),
          "Explicit debug=1 trace caches full filter_records for /trace diagnostics");
}

void test_sql_audit() {
    std::cout << "[Suite 16] Real SQL Audit Counterexamples & Same-Second Boundary\n";
    const std::string tmp_db = "data/test_audit_tmp.db";
    const std::string tmp_rep = "data/test_audit_report.md";
    std::remove(tmp_db.c_str());
    std::remove(tmp_rep.c_str());

    sqlite3 *db = nullptr;
    if (sqlite3_open(tmp_db.c_str(), &db) != SQLITE_OK) {
        check(false, "Open temp DB for SQL audit test");
        return;
    }
    const char *setup_sql =
        "CREATE TABLE creators(creator_id INTEGER PRIMARY KEY, status INTEGER NOT NULL);"
        "CREATE TABLE follow_edges(user_id INTEGER NOT NULL, creator_id INTEGER NOT NULL, followed_at TEXT NOT NULL);"
        "CREATE TABLE exposure_logs(exp_log_id INTEGER PRIMARY KEY AUTOINCREMENT, trace_id TEXT, user_id INTEGER, creator_id INTEGER,"
        " ab_group TEXT, recall_source TEXT, hit_sources TEXT, rank_position INTEGER, reason_text TEXT, is_clicked INTEGER, is_followed INTEGER, created_at TEXT);"
        "INSERT INTO creators VALUES (1,1),(2,1),(3,1),(4,0);"
        "INSERT INTO follow_edges VALUES (10,1,'2026-12-01 10:00:00'),(10,2,'2026-12-10 10:00:00'),(10,3,'2026-12-12 10:00:00');"

        "INSERT INTO exposure_logs(trace_id,user_id,creator_id,ab_group,recall_source,hit_sources,rank_position,reason_text,is_clicked,is_followed,created_at) VALUES "
        "('t1',10,1,'control','tag','tag',1,'r',0,0,'2026-12-10 10:00:00'),"
        "('t2',10,2,'control','tag','tag',2,'r',0,0,'2026-12-10 10:00:00'),"
        "('t3',10,3,'control','tag','tag',3,'r',0,0,'2026-12-10 10:00:00'),"
        "('t4',10,4,'control','tag','tag',4,'r',0,0,'2026-12-10 10:00:00'),"
        "('t5',10,4,'control','tag','tag',5,'r',0,0,'2026-12-10 10:00:01');";
    sqlite3_exec(db, setup_sql, nullptr, nullptr, nullptr);
    sqlite3_close(db);

    DataStore ds;
    SQLAuditResult audit = ds.audit_exp_sql(tmp_db);
    check(audit.executed && audit.strict_followed_leaks == 1 && audit.same_sec_cnt == 1 &&
              audit.disabled_leaks == 2 && audit.dup_pairs == 1,
          "SQL audit accurately detects 1 strict leak, 1 same-second boundary, 2 disabled leaks, and 1 duplicate pair");

    ABSimulationSummary fake_sum;
    fake_sum.sql_audit = audit;
    RecSysService::write_ab_report(tmp_rep, fake_sum, "", "");
    std::ifstream ifs(tmp_rep);
    std::stringstream ss;
    ss << ifs.rdbuf();
    ifs.close();
    std::string report_txt = ss.str();
    check(report_txt.find("WARN/FAIL") != std::string::npos &&
              report_txt.find("严格已关注泄漏=`1`") != std::string::npos &&
              report_txt.find("同秒边界关注（无法判定先后）=`1`") != std::string::npos &&
              report_txt.find("异常 UP 泄漏=`2`") != std::string::npos,
          "Report generator renders real WARN/FAIL counts from SQL audit (never hardcoded zero)");

    std::remove(tmp_db.c_str());
    std::remove(tmp_rep.c_str());
}

void test_empty_batch() {
    std::cout << "[Suite 17] Empty Batch Protection & Zero-Row Audit Guard\n";
    const std::string tmp_db = "data/test_empty_batch.db";
    const std::string tmp_rep = "data/test_empty_report.md";
    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());
    std::remove(tmp_rep.c_str());

    sqlite3 *db = nullptr;
    sqlite3_open(tmp_db.c_str(), &db);
    sqlite3_exec(db,
        "CREATE TABLE exposure_logs(exp_log_id INTEGER PRIMARY KEY AUTOINCREMENT, trace_id TEXT, user_id INTEGER, creator_id INTEGER,"
        " ab_group TEXT, recall_source TEXT, hit_sources TEXT, rank_position INTEGER, reason_text TEXT, is_clicked INTEGER, is_followed INTEGER, created_at TEXT);",
        nullptr, nullptr, nullptr);
    sqlite3_close(db);

    DataStore ds;
    std::string err;
    std::vector<ExposureLogEntry> seed = {{"t1", 1, 1, "control", "tag", "tag", 1, "r", 0, 0, "2026-12-14"}};
    bool seeded = ds.save_exp_batch(tmp_db, seed, err);
    bool empty_ok = ds.save_exp_batch(tmp_db, {}, err);

    int rows_left = 0;
    sqlite3_open_v2(tmp_db.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM exposure_logs;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) rows_left = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    check(seeded && !empty_ok && rows_left == 1,
          "Empty atomic batch is rejected and preserves previous exposure_logs row intact");

    ABSimulationSummary sum;
    sum.sql_audit.executed = true;
    sum.sql_audit.total_rows = 0;
    sum.sql_audit.strict_followed_leaks = 0;
    sum.sql_audit.same_sec_cnt = 0;
    sum.sql_audit.disabled_leaks = 0;
    sum.sql_audit.dup_pairs = 0;
    RecSysService::write_ab_report(tmp_rep, sum, "", "");
    std::ifstream ifs(tmp_rep);
    std::stringstream ss;
    ss << ifs.rdbuf();
    ifs.close();
    check(ss.str().find("状态=WARN/FAIL") != std::string::npos,
          "Zero-row SQL audit is flagged as WARN/FAIL instead of PASS");

    RecSysService svc(ds);
    std::string sim_err;
    svc.run_ab_simulation(6, 0, true, tmp_db, sim_err);
    check(!sim_err.empty(), "run_ab_simulation rejects rounds_per_user=0 with error");

    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());
    std::remove(tmp_rep.c_str());
}

void test_http_back() {
    std::cout << "[Suite 18] HTTP Queue-Wait SLA Timeout & 503 Queue-Full Backpressure\n";
#ifdef _WIN32
    DataStore ds;
    seed_store(ds);
    RecSysService svc(ds);

    const int port = 18094;
    HttpServer server(svc, port, 1, 1, 260, 80);
    std::string err;
    std::thread srv_thread([&]() { server.start(err); });
    for (int i = 0; i < 100 && !server.is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    auto open_tcp = [&]() -> SOCKET {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<u_short>(port));
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        DWORD to = 2000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&to), sizeof(to));
        if (connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        return s;
    };

    uint64_t calls_before = svc.recommend_call_count();

    SOCKET s_slow = open_tcp();
    std::this_thread::sleep_for(std::chrono::milliseconds(25));

    SOCKET s_queued = open_tcp();
    const char *req_ok = "GET /recommend?user_id=1&limit=4 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    send(s_queued, req_ok, static_cast<int>(strlen(req_ok)), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));

    SOCKET s_overflow = open_tcp();
    char buf3[1024];
    int n3 = recv(s_overflow, buf3, sizeof(buf3) - 1, 0);
    std::string resp3 = (n3 > 0) ? std::string(buf3, static_cast<size_t>(n3)) : "";
    closesocket(s_overflow);

    char buf2[1024];
    int n2 = recv(s_queued, buf2, sizeof(buf2) - 1, 0);
    std::string resp2 = (n2 > 0) ? std::string(buf2, static_cast<size_t>(n2)) : "";
    closesocket(s_queued);
    closesocket(s_slow);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server.stop();
    if (srv_thread.joinable()) srv_thread.join();

    HttpServerStats st = server.stats();
    check(resp3.find("HTTP/1.1 503") == 0 && resp3.find("server_busy_queue_full") != std::string::npos && st.rejected_requests >= 1,
          "Overflow connection rejected immediately with HTTP 503 server_busy_queue_full");
    check(resp2.find("HTTP/1.1 503") == 0 && resp2.find("queue_timeout") != std::string::npos && st.q_timeout_cnt >= 1,
          "Queued connection exceeding SLA budget rejected with HTTP 503 queue_timeout");
    check(svc.recommend_call_count() == calls_before,
          "Neither rejected nor queue-timed-out connections invoked recommend() (0 wasted compute)");
#endif
}

void test_impl_tag() {
    std::cout << "[Suite 19] Implicit Interaction Category Recall via TAG Road\n";
    DataStore ds;

    ds.add_user({1, "科技", "游戏", 4, "2026-01-01"});

    ds.add_user({2, "科技", "游戏", 1, "2026-01-01"});

    ds.add_creator({101, "科技UP", "科技", {"AI"}, 5000, 10, 0.8, false, 1, "2025-01-01"});
    ds.add_creator({102, "游戏UP", "游戏", {"单机"}, 5000, 10, 0.8, false, 1, "2025-01-01"});
    ds.add_creator({103, "美食老UP", "美食", {"探店"}, 5000, 10, 0.8, false, 1, "2025-01-01"});
    ds.add_creator({104, "美食新候补UP", "美食", {"烘焙"}, 5000, 10, 0.85, false, 1, "2025-01-01"});

    for (int i = 0; i < 6; ++i) {
        ds.add_interaction(1, 103, "coin", 0.95);
    }
    ds.rebuild_indexes();

    RecallEngine engine(ds);
    ABConfig cfg;
    cfg.graph_quota = 0;
    cfg.hot_quota = 0;
    cfg.cold_start_quota = 0;
    cfg.tag_quota = 10;

    RecommendRequest req1;
    req1.user_id = 1;
    req1.filter_recent_exposed = false;
    auto out1 = engine.run(req1, cfg);
    bool food_tag_hit = false;
    for (const auto &c : out1.candidates) {
        if (c.creator_id == 104 && std::find(c.hit_sources.begin(), c.hit_sources.end(), RecallSource::TAG) != c.hit_sources.end()) {
            food_tag_hit = true;
        }
    }
    check(food_tag_hit, "User with explicit tags 科技/游戏 but heavy 美食 interactions recalls 美食 UP via TAG road");

    RecommendRequest req2;
    req2.user_id = 2;
    req2.filter_recent_exposed = false;
    auto out2 = engine.run(req2, cfg);
    bool tech_hit = false, food_hit = false;
    for (const auto &c : out2.candidates) {
        if (c.creator_id == 101) tech_hit = true;
        if (c.creator_id == 104) food_hit = true;
    }
    check(tech_hit && !food_hit, "Zero-interaction user cleanly recalls explicit 科技/游戏 tags without unrelated 美食");
}

void test_no_starve() {
    std::cout << "[Suite 20] Inline Eligibility Filter Prevents Quota Starvation\n";
    auto run_prefix_case = [](const std::string &mode) -> bool {
        DataStore ds;
        ds.add_user({1, "科技", "科技", 3, "2026-01-01"});
        std::unordered_set<int> session_excl;

        for (int cid = 1; cid <= 45; ++cid) {
            int st = (mode == "disabled") ? 0 : 1;
            ds.add_creator({cid, "前缀UP_" + std::to_string(cid), "科技", {"AI"}, 500000 - cid * 100, 15, 0.98, false, st, "2025-01-01"});
            if (mode == "followed") ds.add_follow(1, cid);
            if (mode == "recent_exposed") ds.add_recent_exposure(1, cid);
            if (mode == "session_excluded") session_excl.insert(cid);
        }

        for (int cid = 46; cid <= 51; ++cid) {
            ds.add_creator({cid, "尾部合格UP_" + std::to_string(cid), "科技", {"AI"}, 1000, 5, 0.70, false, 1, "2025-01-01"});
        }
        ds.rebuild_indexes();

        RecSysService svc(ds);
        RecommendRequest req;
        req.user_id = 1;
        req.limit = 3;
        req.force_ab_group = 1;
        req.filter_recent_exposed = (mode == "recent_exposed");
        if (mode == "session_excluded") req.extra_excl = &session_excl;
        req.include_debug_trace = true;

        auto resp = svc.recommend(req);
        if (resp.items.size() != 3) return false;
        for (const auto &it : resp.items) {
            if (it.creator_id < 46 || it.creator_id > 51) return false;
        }
        return resp.filtered_count >= 45;
    };

    check(run_prefix_case("disabled"), "45 disabled prefix creators do not starve Top-3 from valid tail");
    check(run_prefix_case("followed"), "45 already-followed prefix creators do not starve Top-3 from valid tail");
    check(run_prefix_case("recent_exposed"), "45 recent-exposed prefix creators do not starve Top-3 from valid tail");
    check(run_prefix_case("session_excluded"), "45 session-excluded prefix creators do not starve Top-3 from valid tail");
}

void test_wal_snap() {
    std::cout << "[Suite 21] SQLite Cross-Table Read Snapshot Isolation Under Concurrent Write\n";
    const std::string tmp_db = "data/test_snapshot_tmp.db";
    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());

    sqlite3 *db = nullptr;
    if (sqlite3_open(tmp_db.c_str(), &db) != SQLITE_OK) {
        check(false, "Open WAL temp DB for snapshot isolation test");
        return;
    }
    const char *init_sql =
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE users(user_id INTEGER PRIMARY KEY, primary_tag TEXT, secondary_tag TEXT, activity_level INTEGER, created_at TEXT);"
        "CREATE TABLE creators(creator_id INTEGER PRIMARY KEY, name TEXT, category TEXT, tags TEXT, follower_count INTEGER, recent_posts INTEGER, quality_score REAL, is_new_creator INTEGER, status INTEGER, created_at TEXT);"
        "CREATE TABLE follow_edges(user_id INTEGER, creator_id INTEGER, followed_at TEXT, PRIMARY KEY(user_id, creator_id));"
        "CREATE TABLE interaction_logs(log_id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER, creator_id INTEGER, event_type TEXT, watch_ratio REAL, created_at TEXT);"
        "CREATE TABLE exposure_logs(exp_log_id INTEGER PRIMARY KEY AUTOINCREMENT, trace_id TEXT, user_id INTEGER, creator_id INTEGER, ab_group TEXT, recall_source TEXT, hit_sources TEXT, rank_position INTEGER, reason_text TEXT, is_clicked INTEGER, is_followed INTEGER, created_at TEXT);"
        "INSERT INTO users VALUES (9, '科技', '游戏', 3, '2026-01-01');"
        "INSERT INTO creators VALUES (1, '目标UP', '科技', 'AI', 10000, 10, 0.95, 0, 1, '2025-01-01');"
        "INSERT INTO creators VALUES (2, '替补UP', '科技', 'AI', 5000, 8, 0.80, 0, 1, '2025-01-01');"
        "INSERT INTO follow_edges VALUES (9, 1, '2026-01-01 00:00:00');";
    sqlite3_exec(db, init_sql, nullptr, nullptr, nullptr);
    sqlite3_close(db);

    bool writer_committed = false;
    DataStore ds;
    std::string err;

    bool ok = ds.load_from_sqlite(tmp_db, err, "", -1, [&]() {
        sqlite3 *wdb = nullptr;
        if (sqlite3_open(tmp_db.c_str(), &wdb) == SQLITE_OK) {
            sqlite3_busy_timeout(wdb, 3000);
            int rc = sqlite3_exec(wdb,
                "BEGIN IMMEDIATE; UPDATE creators SET status=0 WHERE creator_id=1; "
                "DELETE FROM follow_edges WHERE user_id=9 AND creator_id=1; COMMIT;",
                nullptr, nullptr, nullptr);
            writer_committed = (rc == SQLITE_OK);
            sqlite3_close(wdb);
        }
    });

    const Creator *c1 = ds.get_creator(1);
    bool snap_ok = (ok && writer_committed && c1 && c1->status == 1 && ds.is_following(9, 1));
    check(snap_ok,
          "Cross-table read transaction holds consistent pre-commit snapshot (no phantom status=1 + unfollowed mix)");

    RecSysService svc(ds);
    RecommendRequest req;
    req.user_id = 9;
    req.limit = 5;
    auto resp = svc.recommend(req);
    bool leaked_c1 = false;
    for (const auto &it : resp.items) {
        if (it.creator_id == 1) leaked_c1 = true;
    }
    check(!leaked_c1, "Creator 1 is strictly filtered out and never leaked via cross-table race");

    std::remove(tmp_db.c_str());
    std::remove((tmp_db + "-wal").c_str());
    std::remove((tmp_db + "-shm").c_str());
}

void test_delta_edge() {
    std::cout << "[Suite 22] Delta Method Edge Cases: Single User, Zero Exposure, Zero Variance\n";

    auto r_k1 = RecSysService::delta_test({{1.0, 2.0}}, {{1.0, 2.0}, {2.0, 2.0}});
    check(!r_k1.estimable && r_k1.not_estimable_reason == "insufficient_users_k_lt_2" &&
              std::fabs(r_k1.ctrl_ratio - 0.5) < 1e-9 && std::fabs(r_k1.treat_ratio - 0.75) < 1e-9,
          "K=1 preserves exact descriptive ratio (0.5 vs 0.75) while marking inference not estimable");

    auto r_zero_exp = RecSysService::delta_test({{0.0, 0.0}, {0.0, 0.0}}, {{1.0, 2.0}, {1.0, 2.0}});
    check(!r_zero_exp.estimable && r_zero_exp.not_estimable_reason == "zero_exposures",
          "Zero-exposure group marks inference not estimable with reason zero_exposures");

    auto r_zero_var = RecSysService::delta_test({{0.0, 1.0}, {0.0, 1.0}}, {{1.0, 1.0}, {1.0, 1.0}});
    check(!r_zero_var.estimable && r_zero_var.not_estimable_reason == "zero_variance" &&
              std::fabs(r_zero_var.diff - 1.0) < 1e-9,
          "Zero-variance 0% vs 100% reports diff=+1.0 and estimable=false (reason=zero_variance)");

    const std::string tmp_rep = "data/test_zerovar_report.md";
    std::remove(tmp_rep.c_str());
    ABSimulationSummary sum;
    sum.control.exposures = 2;
    sum.control.clicks = 0;
    sum.treatment.exposures = 2;
    sum.treatment.clicks = 2;
    sum.ctr_delta = r_zero_var;
    sum.follow_delta = r_zero_var;
    RecSysService::write_ab_report(tmp_rep, sum, "", "");
    std::ifstream ifs(tmp_rep);
    std::stringstream ss;
    ss << ifs.rdbuf();
    ifs.close();
    std::string txt = ss.str();
    check(txt.find("N/A (zero_variance)") != std::string::npos && txt.find("无明显差异") == std::string::npos,
          "Report renders N/A (zero_variance) instead of contradictory p=1.0000 / 无明显差异");
    std::remove(tmp_rep.c_str());
}

}

int main(int argc, char **argv) {
    std::string db_path = (argc > 1) ? argv[1] : "data/recsys.db";
    test_ab_router();
    test_hard_filter();
    test_order_inv();
    test_delta_srm();
    test_http_pool();
    test_div_cold();
    test_db_leaks(db_path);
    test_http_edge();
    test_cold_slot();
    test_atomic_pub();
    test_bridge_cnt(db_path);
    test_fail_fast(db_path);
    test_ablation(db_path);
    test_high_deg();
    test_trace_shard();
    test_sql_audit();
    test_empty_batch();
    test_http_back();
    test_impl_tag();
    test_no_starve();
    test_wal_snap();
    test_delta_edge();

    std::cout << "\n=== TEST SUMMARY: " << g_passed << " passed, " << g_failed << " failed ===\n";
    return g_failed == 0 ? 0 : 1;
}
