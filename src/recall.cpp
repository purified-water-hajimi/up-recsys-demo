#include "recall.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace recsys {

namespace {
uint64_t fnv64(const std::string &s) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : s) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

RecallSource pick_primary(const Candidate &cand) {
    RecallSource best_src = cand.hit_sources.empty() ? RecallSource::HOT : cand.hit_sources.front();
    double best_val = -1.0;

    auto score_of = [&](RecallSource s) -> double {
        switch (s) {
            case RecallSource::GRAPH:      return cand.graph_score;
            case RecallSource::TAG:        return cand.tag_match_score;
            case RecallSource::COLD_START: return cand.cold_start_score;
            case RecallSource::HOT:        return cand.hot_score;
        }
        return 0.0;
    };

    for (RecallSource s : cand.hit_sources) {
        double v = score_of(s);
        if (v > best_val || (v == best_val && static_cast<int>(s) < static_cast<int>(best_src))) {
            best_val = v;
            best_src = s;
        }
    }
    return best_src;
}
}

ABGroup ABRouter::assign_group(int user_id, const std::string &experiment_salt) {
    std::string key = experiment_salt + ":" + std::to_string(user_id);
    uint64_t h = fnv64(key);
    return (h % 100ULL) < 50ULL ? ABGroup::CONTROL : ABGroup::TREATMENT;
}

ABConfig ABRouter::get_config(ABGroup group) {
    ABConfig cfg;
    cfg.group = group;
    if (group == ABGroup::CONTROL) {
        cfg.graph_quota = 20;
        cfg.tag_quota = 35;
        cfg.hot_quota = 40;
        cfg.cold_start_quota = 5;

        cfg.w_quality = 0.35;
        cfg.w_affinity = 0.25;
        cfg.w_graph = 0.10;
        cfg.w_engagement = 0.20;
        cfg.w_freshness = 0.10;
        cfg.cold_start_boost = 0.01;

        cfg.max_cat_cnt = 3;
        cfg.min_cold_cnt = 0;
    } else {
        cfg.graph_quota = 45;
        cfg.tag_quota = 45;
        cfg.hot_quota = 20;
        cfg.cold_start_quota = 15;

        cfg.w_quality = 0.22;
        cfg.w_affinity = 0.36;
        cfg.w_graph = 0.24;
        cfg.w_engagement = 0.12;
        cfg.w_freshness = 0.06;
        cfg.cold_start_boost = 0.045;

        cfg.max_cat_cnt = 3;
        cfg.min_cold_cnt = 1;
    }
    return cfg;
}

void RecallEngine::add_hit_source(Candidate &cand, RecallSource src) {
    if (std::find(cand.hit_sources.begin(), cand.hit_sources.end(), src) == cand.hit_sources.end()) {
        cand.hit_sources.push_back(src);
    }
}

bool RecallEngine::check_eligible(const RecommendRequest &req,
                                           int creator_id,
                                           std::unordered_set<int> &recorded_filtered,
                                           std::vector<FilterRecord> &filter_records) const {
    auto record_once = [&](const char *reason) {
        if (recorded_filtered.insert(creator_id).second) {
            filter_records.push_back({creator_id, reason});
        }
    };

    const Creator *creator = store_.get_creator(creator_id);
    if (!creator) {
        record_once("not_found");
        return false;
    }
    if (creator->status != 1) {
        record_once("creator_disabled");
        return false;
    }
    if (store_.is_following(req.user_id, creator_id)) {
        record_once("already_followed");
        return false;
    }
    if (req.filter_recent_exposed && store_.is_recently_exposed(req.user_id, creator_id)) {
        record_once("recent_exposed");
        return false;
    }
    if (req.extra_excl && req.extra_excl->count(creator_id) > 0) {
        record_once("recent_exposed");
        return false;
    }
    return true;
}

void RecallEngine::recall_graph(const RecommendRequest &req,
                                         int quota,
                                         std::unordered_map<int, Candidate> &pool,
                                         std::unordered_set<int> &recorded_filtered,
                                         std::vector<FilterRecord> &filter_records,
                                         int &out_count) const {
    out_count = 0;
    if (quota <= 0) return;

    int user_id = req.user_id;
    const auto &my_follows = store_.get_user_follows(user_id);
    if (my_follows.empty()) return;

    struct GraphAccum {
        double weight = 0.0;
        int best_bridge_creator = 0;
        int best_bridge_cnt = 0;
        double best_bridge_w = -1.0;
    };
    std::unordered_map<int, GraphAccum> score_map;
    score_map.reserve(256);

    constexpr size_t kMaxFan = 60;
    std::unordered_map<int, std::pair<int, double>> seed_target_acc;
    seed_target_acc.reserve(128);
    std::vector<int> scanned_peers_all;
    scanned_peers_all.reserve(my_follows.size() * 16);

    auto peer_sample_key = [](int seed_cid, int peer_uid) -> uint64_t {
        uint64_t x = (static_cast<uint64_t>(static_cast<uint32_t>(seed_cid)) << 32) ^
                     static_cast<uint64_t>(static_cast<uint32_t>(peer_uid));
        x += 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
    };

    std::vector<std::pair<uint64_t, int>> sampled_peers;
    sampled_peers.reserve(128);

    for (int seed_cid : my_follows) {
        const auto &followers = store_.get_creator_followers(seed_cid);
        if (followers.empty()) continue;

        seed_target_acc.clear();
        double idf_weight = 1.0 / std::log2(static_cast<double>(followers.size()) + 2.0);

        std::vector<int> chosen_peers;
        if (followers.size() <= kMaxFan + 1) {
            chosen_peers.reserve(followers.size());
            for (int peer_uid : followers) {
                if (peer_uid != user_id) chosen_peers.push_back(peer_uid);
            }
            if (chosen_peers.size() > kMaxFan) {
                chosen_peers.resize(kMaxFan);
            }
        } else {
            sampled_peers.clear();
            sampled_peers.reserve(followers.size());
            for (int peer_uid : followers) {
                if (peer_uid == user_id) continue;
                sampled_peers.emplace_back(peer_sample_key(seed_cid, peer_uid), peer_uid);
            }
            if (sampled_peers.size() > kMaxFan) {
                std::nth_element(sampled_peers.begin(),
                                 sampled_peers.begin() + kMaxFan,
                                 sampled_peers.end());
                sampled_peers.resize(kMaxFan);
            }
            chosen_peers.reserve(sampled_peers.size());
            for (const auto &sp : sampled_peers) {
                chosen_peers.push_back(sp.second);
            }
        }

        for (int peer_uid : chosen_peers) {
            scanned_peers_all.push_back(peer_uid);

            const auto &peer_follows = store_.get_user_follows(peer_uid);
            double user_norm = 1.0 / std::sqrt(static_cast<double>(peer_follows.size()) + 1.0);
            double contrib = idf_weight * user_norm;

            for (int target_cid : peer_follows) {
                if (my_follows.count(target_cid) > 0) continue;
                auto &entry = seed_target_acc[target_cid];
                entry.first += 1;
                entry.second += contrib;
            }
        }

        for (const auto &tkv : seed_target_acc) {
            auto &acc = score_map[tkv.first];
            int bcnt = tkv.second.first;
            double bw = tkv.second.second;
            acc.weight += bw;
            if (bcnt > acc.best_bridge_cnt ||
                (bcnt == acc.best_bridge_cnt && bw > acc.best_bridge_w) ||
                (bcnt == acc.best_bridge_cnt && bw == acc.best_bridge_w &&
                 (acc.best_bridge_creator == 0 || seed_cid < acc.best_bridge_creator))) {
                acc.best_bridge_creator = seed_cid;
                acc.best_bridge_cnt = bcnt;
                acc.best_bridge_w = bw;
            }
        }
    }

    std::vector<std::pair<int, GraphAccum>> ranked;
    ranked.reserve(score_map.size());
    for (const auto &kv : score_map) {
        if (check_eligible(req, kv.first, recorded_filtered, filter_records)) {
            ranked.emplace_back(kv.first, kv.second);
        }
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
        if (a.second.weight != b.second.weight) return a.second.weight > b.second.weight;
        return a.first < b.first;
    });

    if (static_cast<int>(ranked.size()) > quota) {
        ranked.resize(quota);
    }

    std::sort(scanned_peers_all.begin(), scanned_peers_all.end());
    scanned_peers_all.erase(std::unique(scanned_peers_all.begin(), scanned_peers_all.end()), scanned_peers_all.end());

    double max_w = ranked.empty() ? 1.0 : std::max(ranked.front().second.weight, 1e-6);
    for (const auto &item : ranked) {
        int cid = item.first;
        const GraphAccum &acc = item.second;
        int unique_cnt = 0;
        for (int peer_uid : scanned_peers_all) {
            if (store_.is_following(peer_uid, cid)) {
                ++unique_cnt;
            }
        }

        auto &cand = pool[cid];
        cand.creator_id = cid;
        add_hit_source(cand, RecallSource::GRAPH);
        cand.graph_common_users = unique_cnt;
        cand.bridge_cnt = acc.best_bridge_cnt;
        cand.bridge_cid = acc.best_bridge_creator;
        cand.graph_score = acc.weight / max_w;
        ++out_count;
    }
}

void RecallEngine::recall_tag(const RecommendRequest &req,
                                       int quota,
                                       std::unordered_map<int, Candidate> &pool,
                                       std::unordered_set<int> &recorded_filtered,
                                       std::vector<FilterRecord> &filter_records,
                                       int &out_count) const {
    out_count = 0;
    if (quota <= 0) return;

    int user_id = req.user_id;
    auto preferred_cats = store_.top_cats(user_id, 4, 0.25);
    const User *user = store_.get_user(user_id);
    if (preferred_cats.empty() && user) {
        if (!user->primary_tag.empty()) {
            preferred_cats.emplace_back(user->primary_tag, 0.65);
        }
        if (!user->secondary_tag.empty() && user->secondary_tag != user->primary_tag) {
            preferred_cats.emplace_back(user->secondary_tag, 0.40);
        }
    }
    if (preferred_cats.empty()) return;

    double weight_sum = 0.0;
    for (const auto &cp : preferred_cats) weight_sum += std::max(0.05, cp.second);

    for (size_t idx = 0; idx < preferred_cats.size() && out_count < quota; ++idx) {
        const auto &cat_pair = preferred_cats[idx];
        int remaining_quota = quota - out_count;
        int cat_quota = (idx + 1 == preferred_cats.size())
                            ? remaining_quota
                            : std::max(1, static_cast<int>(std::round(static_cast<double>(quota) *
                                                                      std::max(0.05, cat_pair.second) / weight_sum)));
        cat_quota = std::min(cat_quota, remaining_quota);

        const auto &cids = store_.cat_creators(cat_pair.first);
        int taken = 0;
        for (int cid : cids) {
            if (taken >= cat_quota || out_count >= quota) break;

            if (!check_eligible(req, cid, recorded_filtered, filter_records)) continue;
            auto &cand = pool[cid];
            cand.creator_id = cid;
            add_hit_source(cand, RecallSource::TAG);
            cand.tag_match_score = std::max(cand.tag_match_score, cat_pair.second);
            ++taken;
            ++out_count;
        }
    }
}

void RecallEngine::recall_hot(const RecommendRequest &req,
                                       int quota,
                                       std::unordered_map<int, Candidate> &pool,
                                       std::unordered_set<int> &recorded_filtered,
                                       std::vector<FilterRecord> &filter_records,
                                       int &out_count) const {
    out_count = 0;
    if (quota <= 0) return;

    const auto &hots = store_.get_hot_creators();
    for (int cid : hots) {
        if (out_count >= quota) break;
        if (!check_eligible(req, cid, recorded_filtered, filter_records)) continue;
        const Creator *c = store_.get_creator(cid);
        if (!c) continue;
        auto &cand = pool[cid];
        cand.creator_id = cid;
        add_hit_source(cand, RecallSource::HOT);
        cand.hot_score = std::max(cand.hot_score, c->global_hot_score);
        ++out_count;
    }
}

void RecallEngine::recall_cold_start(const RecommendRequest &req,
                                              int quota,
                                              std::unordered_map<int, Candidate> &pool,
                                              std::unordered_set<int> &recorded_filtered,
                                              std::vector<FilterRecord> &filter_records,
                                              int &out_count) const {
    out_count = 0;
    if (quota <= 0) return;

    int user_id = req.user_id;
    const auto &cold_list = store_.cold_creators();
    std::vector<std::pair<int, double>> scored;
    scored.reserve(cold_list.size());
    for (int cid : cold_list) {
        if (!check_eligible(req, cid, recorded_filtered, filter_records)) continue;
        const Creator *c = store_.get_creator(cid);
        if (!c) continue;
        double aff = store_.cat_aff(user_id, c->category);
        double s = 0.45 * c->quality_score + 0.45 * aff + 0.10 * c->engagement_rate;
        scored.emplace_back(cid, s);
    }
    std::sort(scored.begin(), scored.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });

    for (const auto &item : scored) {
        if (out_count >= quota) break;
        auto &cand = pool[item.first];
        cand.creator_id = item.first;
        add_hit_source(cand, RecallSource::COLD_START);
        cand.cold_start_score = item.second;
        ++out_count;
    }
}

RecallOutput RecallEngine::run(const RecommendRequest &req, const ABConfig &cfg) const {
    RecallOutput out;
    std::unordered_map<int, Candidate> pool;
    pool.reserve(static_cast<size_t>(cfg.graph_quota + cfg.tag_quota + cfg.hot_quota + cfg.cold_start_quota));
    std::unordered_set<int> recorded_filtered;

    int c_graph = 0, c_tag = 0, c_hot = 0, c_cold = 0;
    int eff_graph_quota = req.enable_graph_recall ? cfg.graph_quota : 0;
    int eff_cold_quota = req.use_cold_rec ? cfg.cold_start_quota : 0;

    if (!req.reverse_recall_order) {
        recall_graph(req, eff_graph_quota, pool, recorded_filtered, out.filter_records, c_graph);
        recall_tag(req, cfg.tag_quota, pool, recorded_filtered, out.filter_records, c_tag);
        recall_hot(req, cfg.hot_quota, pool, recorded_filtered, out.filter_records, c_hot);
        recall_cold_start(req, eff_cold_quota, pool, recorded_filtered, out.filter_records, c_cold);
    } else {
        recall_cold_start(req, eff_cold_quota, pool, recorded_filtered, out.filter_records, c_cold);
        recall_hot(req, cfg.hot_quota, pool, recorded_filtered, out.filter_records, c_hot);
        recall_tag(req, cfg.tag_quota, pool, recorded_filtered, out.filter_records, c_tag);
        recall_graph(req, eff_graph_quota, pool, recorded_filtered, out.filter_records, c_graph);
    }

    out.recall_counts["graph"] = c_graph;
    out.recall_counts["tag"] = c_tag;
    out.recall_counts["hot"] = c_hot;
    out.recall_counts["cold_start"] = c_cold;
    out.merged_count = static_cast<int>(pool.size());

    out.candidates.reserve(pool.size());
    for (auto &kv : pool) {
        int cid = kv.first;
        Candidate &cand = kv.second;
        std::sort(cand.hit_sources.begin(), cand.hit_sources.end());
        cand.primary_source = pick_primary(cand);

        if (!check_eligible(req, cid, recorded_filtered, out.filter_records)) {
            continue;
        }
        out.candidates.push_back(std::move(cand));
    }

    return out;
}

}
