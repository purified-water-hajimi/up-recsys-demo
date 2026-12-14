#pragma once

#include "data_store.h"
#include "models.h"

#include <vector>

namespace recsys {

struct RankOutput {
    std::vector<Candidate> selected;
    int rerank_swaps = 0;
};

class RankEngine {
public:
    explicit RankEngine(const DataStore &store) : store_(store) {}

    RankOutput run(const RecommendRequest &req,
                   int limit,
                   const ABConfig &cfg,
                   std::vector<Candidate> candidates) const;

private:
    void score_cands(int uid,
                     const RecommendRequest &req,
                     const ABConfig &cfg,
                     std::vector<Candidate> &cands) const;
    void div_rerank(const RecommendRequest &req,
                    int limit,
                    const ABConfig &cfg,
                    const std::vector<Candidate> &cands,
                    std::vector<bool> &used,
                    RankOutput &out) const;
    void fill_cold_slot(int uid,
                        const RecommendRequest &req,
                        const ABConfig &cfg,
                        const std::vector<Candidate> &cands,
                        std::vector<bool> &used,
                        RankOutput &out) const;
    std::string gen_reason(int user_id, const Candidate &cand, const Creator &creator) const;

    const DataStore &store_;
};

}
