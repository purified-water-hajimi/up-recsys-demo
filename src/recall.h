#pragma once

#include "data_store.h"
#include "models.h"

#include <map>
#include <string>
#include <vector>

namespace recsys {

class ABRouter {
public:
    static ABGroup assign_group(int user_id, const std::string &experiment_salt = "up_recsys_exp_v1");
    static ABConfig get_config(ABGroup group);
};

struct RecallOutput {
    std::vector<Candidate> candidates;
    std::map<std::string, int> recall_counts;
    int merged_count = 0;
    std::vector<FilterRecord> filter_records;
};

class RecallEngine {
public:
    explicit RecallEngine(const DataStore &store) : store_(store) {}

    RecallOutput run(const RecommendRequest &req, const ABConfig &cfg) const;

private:
    bool check_eligible(const RecommendRequest &req,
                        int creator_id,
                        std::unordered_set<int> &recorded_filtered,
                        std::vector<FilterRecord> &filter_records) const;

    void recall_graph(const RecommendRequest &req, int quota, std::unordered_map<int, Candidate> &pool,
                      std::unordered_set<int> &recorded_filtered, std::vector<FilterRecord> &filter_records, int &out_count) const;
    void recall_tag(const RecommendRequest &req, int quota, std::unordered_map<int, Candidate> &pool,
                    std::unordered_set<int> &recorded_filtered, std::vector<FilterRecord> &filter_records, int &out_count) const;
    void recall_hot(const RecommendRequest &req, int quota, std::unordered_map<int, Candidate> &pool,
                    std::unordered_set<int> &recorded_filtered, std::vector<FilterRecord> &filter_records, int &out_count) const;
    void recall_cold_start(const RecommendRequest &req, int quota, std::unordered_map<int, Candidate> &pool,
                           std::unordered_set<int> &recorded_filtered, std::vector<FilterRecord> &filter_records, int &out_count) const;

    static void add_hit_source(Candidate &cand, RecallSource src);

    const DataStore &store_;
};

}
