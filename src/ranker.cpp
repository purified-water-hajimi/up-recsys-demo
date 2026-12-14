#include "ranker.h"

#include <algorithm>
#include <unordered_map>

namespace recsys {

std::string RankEngine::gen_reason(int user_id,
                                   const Candidate &cand,
                                   const Creator &creator) const {
    bool hit_graph = std::find(cand.hit_sources.begin(), cand.hit_sources.end(), RecallSource::GRAPH) != cand.hit_sources.end();
    bool hit_cold = std::find(cand.hit_sources.begin(), cand.hit_sources.end(), RecallSource::COLD_START) != cand.hit_sources.end();

    if (hit_graph && cand.bridge_cid > 0 && cand.bridge_cnt > 0 && cand.graph_score >= 0.45) {
        const Creator *bridge = store_.get_creator(cand.bridge_cid);
        if (bridge) {
            if (cand.bridge_cnt >= 2) {
                return "关注「" + bridge->name + "」的 " + std::to_string(cand.bridge_cnt) + " 位同好也在关注";
            }
            return "关注了「" + bridge->name + "」的同好也在关注";
        }
    }

    if (creator.is_new_creator && hit_cold) {
        return "【" + creator.category + "】分区高潜力新锐UP主";
    }

    double affinity = store_.cat_aff(user_id, creator.category);
    if (affinity >= 0.55) {
        return "基于你常看的【" + creator.category + "】分区高互动UP主";
    }

    if (creator.engagement_rate >= 0.60) {
        return "近期高赞高完播热门UP主";
    }

    return "【" + creator.category + "】分区人气推荐UP主";
}

void RankEngine::score_cands(int uid,
                             const RecommendRequest &req,
                             const ABConfig &cfg,
                             std::vector<Candidate> &cands) const {
    for (auto &cand : cands) {
        const Creator *c = store_.get_creator(cand.creator_id);
        if (!c) continue;

        double quality = c->quality_score;
        double affinity = store_.cat_aff(uid, c->category);
        double graph = cand.graph_score;
        double engagement = c->engagement_rate;
        double freshness = std::min(1.0, static_cast<double>(c->recent_posts) / 15.0);

        double cold_bonus = 0.0;
        if (req.use_cold_boost && c->is_new_creator) {
            if (affinity >= 0.25) {
                cold_bonus = cfg.cold_start_boost;
            } else if (quality >= 0.88) {
                cold_bonus = cfg.cold_start_boost * 0.4;
            }
        }
        double multi_bonus = 0.03 * static_cast<double>(std::max<size_t>(1, cand.hit_sources.size()) - 1);

        cand.breakdown.quality = cfg.w_quality * quality;
        cand.breakdown.affinity = cfg.w_affinity * affinity;
        cand.breakdown.graph = cfg.w_graph * graph;
        cand.breakdown.engagement = cfg.w_engagement * engagement;
        cand.breakdown.freshness = cfg.w_freshness * freshness;
        cand.breakdown.cold_start_bonus = cold_bonus;
        cand.breakdown.multi_source_bonus = multi_bonus;

        cand.final_score = cand.breakdown.quality +
                           cand.breakdown.affinity +
                           cand.breakdown.graph +
                           cand.breakdown.engagement +
                           cand.breakdown.freshness +
                           cand.breakdown.cold_start_bonus +
                           cand.breakdown.multi_source_bonus;
    }

    std::sort(cands.begin(), cands.end(), [](const Candidate &a, const Candidate &b) {
        if (a.final_score != b.final_score) return a.final_score > b.final_score;
        return a.creator_id < b.creator_id;
    });
}

void RankEngine::div_rerank(const RecommendRequest &req,
                            int limit,
                            const ABConfig &cfg,
                            const std::vector<Candidate> &cands,
                            std::vector<bool> &used,
                            RankOutput &out) const {
    if (!req.use_div_rerank) {
        int take = std::min(limit, static_cast<int>(cands.size()));
        for (int i = 0; i < take; ++i) {
            used[static_cast<size_t>(i)] = true;
            out.selected.push_back(cands[static_cast<size_t>(i)]);
        }
        return;
    }

    std::unordered_map<std::string, int> cat_counts;
    std::string last_cat;

    for (int slot = 0; slot < limit; ++slot) {
        int chosen = -1;

        for (size_t i = 0; i < cands.size(); ++i) {
            if (used[i]) continue;
            const Creator *c = store_.get_creator(cands[i].creator_id);
            if (!c) continue;
            if (c->category == last_cat) continue;
            if (cat_counts[c->category] >= cfg.max_cat_cnt) continue;
            chosen = static_cast<int>(i);
            break;
        }

        if (chosen == -1) {
            for (size_t i = 0; i < cands.size(); ++i) {
                if (used[i]) continue;
                const Creator *c = store_.get_creator(cands[i].creator_id);
                if (!c) continue;
                if (cat_counts[c->category] >= cfg.max_cat_cnt) continue;
                chosen = static_cast<int>(i);
                break;
            }
        }

        if (chosen == -1) {
            for (size_t i = 0; i < cands.size(); ++i) {
                if (!used[i]) {
                    chosen = static_cast<int>(i);
                    break;
                }
            }
        }

        if (chosen == -1) break;

        int first_free = -1;
        for (size_t i = 0; i < cands.size(); ++i) {
            if (!used[i]) {
                first_free = static_cast<int>(i);
                break;
            }
        }
        if (chosen != first_free) {
            ++out.rerank_swaps;
        }

        used[static_cast<size_t>(chosen)] = true;
        const Creator *c = store_.get_creator(cands[static_cast<size_t>(chosen)].creator_id);
        if (c) {
            last_cat = c->category;
            cat_counts[c->category] += 1;
        }
        out.selected.push_back(cands[static_cast<size_t>(chosen)]);
    }
}

void RankEngine::fill_cold_slot(int uid,
                                const RecommendRequest &req,
                                const ABConfig &cfg,
                                const std::vector<Candidate> &cands,
                                std::vector<bool> &used,
                                RankOutput &out) const {
    if (!req.use_cold_boost || cfg.min_cold_cnt <= 0 || out.selected.empty()) {
        return;
    }

    int cur_cold = 0;
    std::unordered_map<std::string, int> sel_cats;
    for (const auto &cand : out.selected) {
        const Creator *c = store_.get_creator(cand.creator_id);
        if (c) {
            sel_cats[c->category] += 1;
            if (c->is_new_creator) ++cur_cold;
        }
    }

    auto fits_slot = [&](size_t pos, const Creator &nc) -> bool {
        if (!req.use_div_rerank) return true;
        const Creator *oc = store_.get_creator(out.selected[pos].creator_id);
        if (!oc || oc->is_new_creator) return false;

        if (pos > 0) {
            const Creator *lc = store_.get_creator(out.selected[pos - 1].creator_id);
            if (lc && lc->category == nc.category) return false;
        }
        if (pos + 1 < out.selected.size()) {
            const Creator *rc = store_.get_creator(out.selected[pos + 1].creator_id);
            if (rc && rc->category == nc.category) return false;
        }

        int next_cnt = sel_cats[nc.category] + (oc->category == nc.category ? 0 : 1);
        return next_cnt <= cfg.max_cat_cnt;
    };

    while (cur_cold < cfg.min_cold_cnt) {
        int pick_idx = -1;
        int pick_slot = -1;

        for (int pass = 0; pass < 2 && pick_idx == -1; ++pass) {
            for (size_t i = 0; i < cands.size() && pick_idx == -1; ++i) {
                if (used[i]) continue;
                const Creator *nc = store_.get_creator(cands[i].creator_id);
                if (!nc || !nc->is_new_creator) continue;
                if (pass == 0 && store_.cat_aff(uid, nc->category) < 0.25) continue;

                for (int pos = static_cast<int>(out.selected.size()) - 1; pos >= 0; --pos) {
                    if (fits_slot(static_cast<size_t>(pos), *nc)) {
                        pick_idx = static_cast<int>(i);
                        pick_slot = pos;
                        break;
                    }
                }
            }
        }

        if (pick_idx == -1) break;

        const Creator *oc = store_.get_creator(out.selected[static_cast<size_t>(pick_slot)].creator_id);
        const Creator *nc = store_.get_creator(cands[static_cast<size_t>(pick_idx)].creator_id);
        if (oc) sel_cats[oc->category] -= 1;
        if (nc) sel_cats[nc->category] += 1;

        used[static_cast<size_t>(pick_idx)] = true;
        out.selected[static_cast<size_t>(pick_slot)] = cands[static_cast<size_t>(pick_idx)];
        ++out.rerank_swaps;
        ++cur_cold;
    }
}

RankOutput RankEngine::run(const RecommendRequest &req,
                           int limit,
                           const ABConfig &cfg,
                           std::vector<Candidate> candidates) const {
    RankOutput out;
    if (limit <= 0 || candidates.empty()) {
        return out;
    }

    score_cands(req.user_id, req, cfg, candidates);

    std::vector<bool> used(candidates.size(), false);
    out.selected.reserve(static_cast<size_t>(limit));

    div_rerank(req, limit, cfg, candidates, used, out);
    fill_cold_slot(req.user_id, req, cfg, candidates, used, out);

    for (auto &cand : out.selected) {
        const Creator *c = store_.get_creator(cand.creator_id);
        if (c) {
            cand.reason_text = gen_reason(req.user_id, cand, *c);
        }
    }

    return out;
}

}
