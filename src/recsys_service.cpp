#include "recsys_service.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>

namespace recsys {

RecSysService::RecSysService(const DataStore &store)
    : store_(store), recall_engine_(store), rank_engine_(store) {}

std::string RecSysService::next_trace_id() {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    uint64_t seq = trace_seq_.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream oss;
    oss << "tr_" << ms << "_" << seq;
    return oss.str();
}

void RecSysService::cache_trace(const RecommendResponse &resp) {
    size_t idx = std::hash<std::string>{}(resp.trace_id) % kTraceShards;
    auto &shard = trace_shards_[idx];
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (shard.order.size() >= kMaxTrace) {
        const std::string &oldest = shard.order.front();
        shard.cache.erase(oldest);
        shard.order.pop_front();
    }
    shard.order.push_back(resp.trace_id);
    shard.cache[resp.trace_id] = resp;
}

bool RecSysService::get_trace(const std::string &trace_id, RecommendResponse &out_resp) const {
    size_t idx = std::hash<std::string>{}(trace_id) % kTraceShards;
    const auto &shard = trace_shards_[idx];
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.cache.find(trace_id);
    if (it == shard.cache.end()) return false;
    out_resp = it->second;
    return true;
}

RecommendResponse RecSysService::recommend(const RecommendRequest &req) {
    recommend_calls_.fetch_add(1, std::memory_order_relaxed);
    auto t0 = std::chrono::steady_clock::now();

    RecommendResponse resp;
    resp.trace_id = next_trace_id();
    resp.user_id = req.user_id;
    resp.scene = req.scene;

    if (req.force_ab_group == 0) {
        resp.ab_group = ABGroup::CONTROL;
    } else if (req.force_ab_group == 1) {
        resp.ab_group = ABGroup::TREATMENT;
    } else {
        resp.ab_group = ABRouter::assign_group(req.user_id);
    }

    ABConfig cfg = ABRouter::get_config(resp.ab_group);

    RecallOutput recall_out = recall_engine_.run(req, cfg);
    resp.recall_counts = std::move(recall_out.recall_counts);
    resp.merged_cnt = recall_out.merged_count;
    resp.filtered_count = static_cast<int>(recall_out.filter_records.size());
    if (req.include_debug_trace) {
        resp.filter_records = std::move(recall_out.filter_records);
    }

    int eff_limit = std::max(1, std::min(req.limit, 50));
    RankOutput rank_out = rank_engine_.run(req, eff_limit, cfg, std::move(recall_out.candidates));
    resp.rerank_swaps = rank_out.rerank_swaps;

    resp.items.reserve(rank_out.selected.size());
    int pos = 1;
    for (const auto &cand : rank_out.selected) {
        const Creator *c = store_.get_creator(cand.creator_id);
        if (!c) continue;
        RecommendItem item;
        item.rank_position = pos++;
        item.creator_id = c->creator_id;
        item.creator_name = c->name;
        item.category = c->category;
        item.is_new_creator = c->is_new_creator;
        item.recall_source = src_str(cand.primary_source);
        for (RecallSource s : cand.hit_sources) {
            item.hit_sources.push_back(src_str(s));
        }
        std::sort(item.hit_sources.begin(), item.hit_sources.end());
        item.score = cand.final_score;
        item.breakdown = cand.breakdown;
        item.reason_text = cand.reason_text;
        resp.items.push_back(std::move(item));
    }

    if (req.include_debug_trace || req.cache_light_trace) {
        resp.latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        cache_trace(resp);
    }
    resp.latency_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    return resp;
}

std::string RecSysService::escape_json(const std::string &s) {
    std::ostringstream oss;
    for (unsigned char c : s) {
        switch (c) {
            case '\"': oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b"; break;
            case '\f': oss << "\\f"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default:
                if (c < 0x20) {
                    oss << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c) << std::dec;
                } else {
                    oss << static_cast<char>(c);
                }
        }
    }
    return oss.str();
}

std::string RecSysService::to_json(const RecommendResponse &resp, bool include_debug) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(4);
    oss << "{";
    oss << "\"trace_id\":\"" << escape_json(resp.trace_id) << "\",";
    oss << "\"user_id\":" << resp.user_id << ",";
    oss << "\"scene\":\"" << escape_json(resp.scene) << "\",";
    oss << "\"ab_group\":\"" << ab_str(resp.ab_group) << "\",";
    oss << "\"latency_us\":" << resp.latency_us << ",";
    oss << "\"item_count\":" << resp.items.size() << ",";
    oss << "\"items\":[";
    for (size_t i = 0; i < resp.items.size(); ++i) {
        const auto &it = resp.items[i];
        if (i > 0) oss << ",";
        oss << "{";
        oss << "\"rank\":" << it.rank_position << ",";
        oss << "\"creator_id\":" << it.creator_id << ",";
        oss << "\"name\":\"" << escape_json(it.creator_name) << "\",";
        oss << "\"category\":\"" << escape_json(it.category) << "\",";
        oss << "\"is_new_creator\":" << (it.is_new_creator ? "true" : "false") << ",";
        oss << "\"recall_source\":\"" << escape_json(it.recall_source) << "\",";
        oss << "\"hit_sources\":[";
        for (size_t j = 0; j < it.hit_sources.size(); ++j) {
            if (j > 0) oss << ",";
            oss << "\"" << escape_json(it.hit_sources[j]) << "\"";
        }
        oss << "],";
        oss << "\"score\":" << it.score << ",";
        oss << "\"reason\":\"" << escape_json(it.reason_text) << "\"";
        if (include_debug) {
            oss << ",\"score_breakdown\":{";
            oss << "\"quality\":" << it.breakdown.quality << ",";
            oss << "\"affinity\":" << it.breakdown.affinity << ",";
            oss << "\"graph\":" << it.breakdown.graph << ",";
            oss << "\"engagement\":" << it.breakdown.engagement << ",";
            oss << "\"freshness\":" << it.breakdown.freshness << ",";
            oss << "\"cold_start_bonus\":" << it.breakdown.cold_start_bonus << ",";
            oss << "\"multi_source_bonus\":" << it.breakdown.multi_source_bonus;
            oss << "}";
        }
        oss << "}";
    }
    oss << "]";

    if (include_debug) {
        oss << ",\"debug\":{";
        oss << "\"merged_candidates\":" << resp.merged_cnt << ",";
        oss << "\"filtered_count\":" << resp.filtered_count << ",";
        oss << "\"rerank_swaps\":" << resp.rerank_swaps << ",";
        oss << "\"recall_counts\":{";
        bool first = true;
        for (const auto &kv : resp.recall_counts) {
            if (!first) oss << ",";
            first = false;
            oss << "\"" << escape_json(kv.first) << "\":" << kv.second;
        }
        oss << "},\"filter_sample\":[";
        size_t max_show = std::min<size_t>(resp.filter_records.size(), 15);
        for (size_t i = 0; i < max_show; ++i) {
            if (i > 0) oss << ",";
            oss << "{\"creator_id\":" << resp.filter_records[i].creator_id
                << ",\"reason\":\"" << escape_json(resp.filter_records[i].reason) << "\"}";
        }
        oss << "]}";
    }
    oss << "}";
    return oss.str();
}

}
