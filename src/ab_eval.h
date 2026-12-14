#pragma once

#include "data_store.h"
#include "models.h"

#include <string>
#include <utility>
#include <vector>

namespace recsys {

struct RatioTestResult {
    bool estimable = false;
    std::string not_estimable_reason;
    double ctrl_ratio = 0.0;
    double treat_ratio = 0.0;
    double diff = 0.0;
    double se = 0.0;
    double z_score = 0.0;
    double p_value = 1.0;
    double ci_low = 0.0;
    double ci_high = 0.0;
};

struct ABGroupMetrics {
    int unique_users = 0;
    int requests = 0;
    int exposures = 0;
    int clicks = 0;
    int follows = 0;
    int cold_start_exposures = 0;
    int cold_hit_reqs = 0;
    int adjacent_conflicts = 0;
    int cat_cap_err = 0;
    int unique_creators = 0;
    double avg_cat_div = 0.0;
    double avg_latency_us = 0.0;

    double ctr() const { return exposures > 0 ? static_cast<double>(clicks) / exposures : 0.0; }
    double follow_rate() const { return exposures > 0 ? static_cast<double>(follows) / exposures : 0.0; }
    double click_to_follow() const { return clicks > 0 ? static_cast<double>(follows) / clicks : 0.0; }
    double cold_start_share() const { return exposures > 0 ? static_cast<double>(cold_start_exposures) / exposures : 0.0; }
};

struct AblationRow {
    std::string variant_name;
    double ctr = 0.0;
    double follow_rate = 0.0;
    double cold_start_share = 0.0;
    double avg_cat_div = 0.0;
    int unique_creators = 0;
    int graph_recall_hits = 0;
    int cold_rec_hits = 0;
    double topk_chg_rate = 0.0;
    int adjacent_conflicts = 0;
};

struct ABSimulationSummary {
    ABGroupMetrics control;
    ABGroupMetrics treatment;

    RatioTestResult ctr_delta;
    RatioTestResult follow_delta;

    double init_ctrl_ctr = 0.0;
    double init_treat_ctr = 0.0;
    RatioTestResult init_ctr_delta;

    double srm_chi2 = 0.0;
    double srm_p_value = 1.0;
    int dup_pairs = 0;
    int total_written_rows = 0;
    SQLAuditResult sql_audit;
    std::vector<AblationRow> ablation_rows;
};

struct UserResponseProbs {
    double click_prob = 0.0;
    double follow_prob = 0.0;
};

}
