#pragma once

#include "ab_eval.h"
#include "data_store.h"
#include "models.h"
#include "ranker.h"
#include "recall.h"

#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace recsys {

class RecSysService {
public:
    explicit RecSysService(const DataStore &store);

    RecommendResponse recommend(const RecommendRequest &req);
    bool get_trace(const std::string &trace_id, RecommendResponse &out_resp) const;

    UserResponseProbs eval_resp_prob(int user_id, int creator_id, int rank_position) const;

    static RatioTestResult delta_test(
        const std::vector<std::pair<double, double>> &ctrl_user_yn,
        const std::vector<std::pair<double, double>> &treat_user_yn);
    static void srm_test(int ctrl_users, int treat_users, double &chi2_out, double &p_out);

    static std::string escape_json(const std::string &s);
    static std::string to_json(const RecommendResponse &resp, bool include_debug);

    ABSimulationSummary run_ab_simulation(int limit_per_user,
                                          int rounds_per_user,
                                          bool persist_to_sqlite,
                                          const std::string &db_path,
                                          std::string &err_msg);

    std::vector<AblationRow> run_ablation_study(int limit_per_user);

    static bool write_ab_report(const std::string &report_path,
                                const ABSimulationSummary &summary,
                                const std::string &engine_bench_md,
                                const std::string &http_bench_md = "");

    const DataStore &store() const { return store_; }
    uint64_t recommend_call_count() const { return recommend_calls_.load(std::memory_order_relaxed); }

private:
    std::string next_trace_id();
    void cache_trace(const RecommendResponse &resp);

    const DataStore &store_;
    RecallEngine recall_engine_;
    RankEngine rank_engine_;

    std::atomic<uint64_t> trace_seq_{1};
    std::atomic<uint64_t> recommend_calls_{0};
    static constexpr size_t kTraceShards = 16;
    static constexpr size_t kMaxTrace = 128;
    struct TraceShard {
        mutable std::mutex mutex;
        std::deque<std::string> order;
        std::unordered_map<std::string, RecommendResponse> cache;
    };
    TraceShard trace_shards_[kTraceShards];
};

}
