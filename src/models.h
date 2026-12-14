#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace recsys {

enum class ABGroup {
    CONTROL = 0,
    TREATMENT = 1
};

inline std::string ab_str(ABGroup g) {
    return g == ABGroup::TREATMENT ? "treatment" : "control";
}

enum class RecallSource {
    GRAPH = 0,
    TAG = 1,
    HOT = 2,
    COLD_START = 3
};

inline std::string src_str(RecallSource s) {
    switch (s) {
        case RecallSource::GRAPH:      return "graph";
        case RecallSource::TAG:        return "tag";
        case RecallSource::HOT:        return "hot";
        case RecallSource::COLD_START: return "cold_start";
    }
    return "unknown";
}

struct User {
    int user_id = 0;
    std::string primary_tag;
    std::string secondary_tag;
    int activity_level = 1;
    std::string created_at;
};

struct Creator {
    int creator_id = 0;
    std::string name;
    std::string category;
    std::vector<std::string> tags;
    int follower_count = 0;
    int recent_posts = 0;
    double quality_score = 0.0;
    bool is_new_creator = false;
    int status = 1;
    std::string created_at;

    int interaction_count = 0;
    int positive_count = 0;
    double avg_watch_ratio = 0.0;
    double engagement_rate = 0.0;
    double global_hot_score = 0.0;
};

struct ABConfig {
    ABGroup group = ABGroup::CONTROL;

    int graph_quota = 40;
    int tag_quota = 40;
    int hot_quota = 30;
    int cold_start_quota = 15;

    double w_quality = 0.30;
    double w_affinity = 0.25;
    double w_graph = 0.20;
    double w_engagement = 0.15;
    double w_freshness = 0.10;
    double cold_start_boost = 0.05;

    int max_cat_cnt = 2;
    int min_cold_cnt = 1;
};

struct ScoreBreakdown {
    double quality = 0.0;
    double affinity = 0.0;
    double graph = 0.0;
    double engagement = 0.0;
    double freshness = 0.0;
    double cold_start_bonus = 0.0;
    double multi_source_bonus = 0.0;
};

struct Candidate {
    int creator_id = 0;
    RecallSource primary_source = RecallSource::HOT;
    std::vector<RecallSource> hit_sources;

    int graph_common_users = 0;
    int bridge_cnt = 0;
    int bridge_cid = 0;
    double graph_score = 0.0;
    double tag_match_score = 0.0;
    double hot_score = 0.0;
    double cold_start_score = 0.0;

    double final_score = 0.0;
    ScoreBreakdown breakdown;
    std::string reason_text;
};

struct FilterRecord {
    int creator_id = 0;
    std::string reason;
};

struct RecommendRequest {
    int user_id = 0;
    int limit = 10;
    std::string scene = "follow_page";
    bool filter_recent_exposed = true;
    bool include_debug_trace = false;
    bool cache_light_trace = false;

    int force_ab_group = -1;

    const std::unordered_set<int> *extra_excl = nullptr;

    bool enable_graph_recall = true;
    bool use_cold_rec = true;
    bool use_cold_boost = true;
    bool use_div_rerank = true;

    bool reverse_recall_order = false;
};

struct RecommendItem {
    int rank_position = 0;
    int creator_id = 0;
    std::string creator_name;
    std::string category;
    bool is_new_creator = false;
    std::string recall_source;
    std::vector<std::string> hit_sources;
    double score = 0.0;
    ScoreBreakdown breakdown;
    std::string reason_text;
};

struct RecommendResponse {
    std::string trace_id;
    int user_id = 0;
    std::string scene;
    ABGroup ab_group = ABGroup::CONTROL;
    int64_t latency_us = 0;

    std::vector<RecommendItem> items;
    std::map<std::string, int> recall_counts;
    int merged_cnt = 0;
    int filtered_count = 0;
    std::vector<FilterRecord> filter_records;
    int rerank_swaps = 0;
};

struct ExposureLogEntry {
    std::string trace_id;
    int user_id = 0;
    int creator_id = 0;
    std::string ab_group;
    std::string recall_source;
    std::string hit_sources;
    int rank_position = 0;
    std::string reason_text;
    int is_clicked = 0;
    int is_followed = 0;
    std::string created_at;
};

}
