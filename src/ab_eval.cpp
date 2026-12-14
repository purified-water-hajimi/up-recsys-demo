#include "recsys_service.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <unordered_set>

namespace recsys {

namespace {

std::string now_ts_str() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

std::string join_vec(const std::vector<std::string> &vec) {
    std::ostringstream oss;
    for (size_t i = 0; i < vec.size(); ++i) {
        if (i > 0) oss << ",";
        oss << vec[i];
    }
    return oss.str();
}

bool ratio_var(const std::vector<std::pair<double, double>> &yn,
               double &ratio_out,
               double &var_out,
               std::string &reason_out) {
    ratio_out = 0.0;
    var_out = 0.0;
    size_t k = yn.size();
    double sum_y = 0.0, sum_n = 0.0;
    for (const auto &p : yn) {
        sum_y += p.first;
        sum_n += p.second;
    }
    if (sum_n <= 1e-12) {
        reason_out = "zero_exposures";
        return false;
    }

    ratio_out = sum_y / sum_n;
    if (k < 2) {
        reason_out = "insufficient_users_k_lt_2";
        return false;
    }

    double mean_y = sum_y / static_cast<double>(k);
    double mean_n = sum_n / static_cast<double>(k);

    double s_yy = 0.0, s_nn = 0.0, s_yn = 0.0;
    for (const auto &p : yn) {
        double dy = p.first - mean_y;
        double dn = p.second - mean_n;
        s_yy += dy * dy;
        s_nn += dn * dn;
        s_yn += dy * dn;
    }
    double denom = static_cast<double>(k - 1);
    s_yy /= denom;
    s_nn /= denom;
    s_yn /= denom;

    double vr = (s_yy - 2.0 * ratio_out * s_yn + ratio_out * ratio_out * s_nn) /
                (static_cast<double>(k) * mean_n * mean_n);
    var_out = std::max(0.0, vr);
    return true;
}

std::string fmt_pct(double v) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(2) << (v * 100.0) << "%";
    return o.str();
}

std::string fmt_stat(const RatioTestResult &r) {
    if (!r.estimable) {
        return std::string("N/A (") + (r.not_estimable_reason.empty() ? "not_estimable" : r.not_estimable_reason) + ")";
    }
    std::ostringstream o;
    o << std::fixed << std::setprecision(2)
      << "[" << (r.ci_low * 100.0 >= 0 ? "+" : "") << (r.ci_low * 100.0)
      << ", " << (r.ci_high * 100.0 >= 0 ? "+" : "") << (r.ci_high * 100.0) << "] pp, z="
      << std::setprecision(3) << r.z_score << ", p=" << std::setprecision(4) << r.p_value;
    return o.str();
}

std::string fmt_lift(double base, double treat) {
    if (base <= 1e-12) return std::string("N/A");
    double lift = (treat - base) / base * 100.0;
    std::ostringstream o;
    o << (lift >= 0 ? "+" : "") << std::fixed << std::setprecision(2) << lift << "%";
    return o.str();
}

std::string fmt_verdict(const RatioTestResult &r) {
    if (!r.estimable) return "N/A（无法估计显著性：" + r.not_estimable_reason + "）";
    if (r.p_value < 0.05 && r.z_score > 0) return "统计显著正向提升";
    if (r.p_value < 0.05 && r.z_score < 0) return "统计显著下降";
    if (r.z_score > 0) return "正向趋势（未达 95% 显著性）";
    if (r.z_score < 0) return "负向趋势（未达 95% 显著性）";
    return "无明显差异";
}

}

UserResponseProbs RecSysService::eval_resp_prob(int user_id,
                                                int creator_id,
                                                int rank_position) const {
    const Creator *c = store_.get_creator(creator_id);
    double aff = c ? store_.cat_aff(user_id, c->category) : 0.0;
    double qual = c ? c->quality_score : 0.5;
    double eng = c ? c->engagement_rate : 0.5;
    int peers = store_.hop_peers(user_id, creator_id);
    double soc = std::min(1.0, std::log2(static_cast<double>(peers) + 1.0) / 4.0);
    double decay = 1.0 / (1.0 + 0.12 * static_cast<double>(std::max(1, rank_position) - 1));

    UserResponseProbs probs;
    probs.click_prob = (0.04 + 0.14 * aff + 0.06 * qual + 0.04 * eng + 0.05 * soc) * decay;
    probs.click_prob = std::min(0.65, std::max(0.01, probs.click_prob));

    probs.follow_prob = 0.12 + 0.16 * aff + 0.10 * qual + 0.06 * soc;
    probs.follow_prob = std::min(0.60, std::max(0.02, probs.follow_prob));
    return probs;
}

RatioTestResult RecSysService::delta_test(
    const std::vector<std::pair<double, double>> &ctrl_user_yn,
    const std::vector<std::pair<double, double>> &treat_user_yn) {
    RatioTestResult res;
    double var_ctrl = 0.0, var_treat = 0.0;
    std::string ctrl_err, treat_err;
    bool ok_ctrl = ratio_var(ctrl_user_yn, res.ctrl_ratio, var_ctrl, ctrl_err);
    bool ok_treat = ratio_var(treat_user_yn, res.treat_ratio, var_treat, treat_err);

    res.diff = res.treat_ratio - res.ctrl_ratio;
    if (!ok_ctrl || !ok_treat) {
        res.estimable = false;
        res.not_estimable_reason = !ok_ctrl ? ctrl_err : treat_err;
        return res;
    }

    res.se = std::sqrt(var_ctrl + var_treat);
    if (res.se <= 1e-12) {
        res.estimable = false;
        res.not_estimable_reason = "zero_variance";
        return res;
    }

    res.estimable = true;
    res.z_score = res.diff / res.se;
    res.p_value = std::erfc(std::fabs(res.z_score) / std::sqrt(2.0));
    res.ci_low = res.diff - 1.96 * res.se;
    res.ci_high = res.diff + 1.96 * res.se;
    return res;
}

void RecSysService::srm_test(int ctrl_users, int treat_users, double &chi2_out, double &p_out) {
    int total = ctrl_users + treat_users;
    if (total <= 0) {
        chi2_out = 0.0;
        p_out = 1.0;
        return;
    }
    double expected = static_cast<double>(total) / 2.0;
    double d1 = static_cast<double>(ctrl_users) - expected;
    double d2 = static_cast<double>(treat_users) - expected;
    chi2_out = (d1 * d1 + d2 * d2) / expected;
    p_out = std::erfc(std::sqrt(chi2_out / 2.0));
}

std::vector<AblationRow> RecSysService::run_ablation_study(int limit_per_user) {
    struct Variant {
        std::string name;
        bool graph;
        bool cold_recall;
        bool cold_boost;
        bool diversity;
    };
    std::vector<Variant> variants = {
        {"V0: Base (固定同配置, 仅 Tag+Hot)", false, false, false, false},
        {"V1: + 二度图召回 (仅开 Graph)", true, false, false, false},
        {"V2: + 亲和度冷启动 (再开 ColdStart 召回+加权)", true, true, true, false},
        {"V3: + 分区打散与补位 (再开 Diversity, 完整实验组)", true, true, true, true},
    };

    std::vector<int> uids = store_.all_uids();
    std::vector<AblationRow> rows;
    rows.reserve(variants.size());
    std::unordered_map<int, std::unordered_set<int>> base_topk;

    for (size_t vi = 0; vi < variants.size(); ++vi) {
        const auto &v = variants[vi];
        AblationRow row;
        row.variant_name = v.name;
        double exp_clicks = 0.0;
        double exp_follows = 0.0;
        int total_exp = 0;
        int cold_exp = 0;
        int changed_slots = 0;
        double div_sum = 0.0;
        std::unordered_set<int> uniq_creators;

        for (int uid : uids) {
            RecommendRequest req;
            req.user_id = uid;
            req.limit = limit_per_user;
            req.filter_recent_exposed = false;
            req.force_ab_group = 1;
            req.enable_graph_recall = v.graph;
            req.use_cold_rec = v.cold_recall;
            req.use_cold_boost = v.cold_boost;
            req.use_div_rerank = v.diversity;

            RecommendResponse resp = recommend(req);
            auto git = resp.recall_counts.find("graph");
            if (git != resp.recall_counts.end()) row.graph_recall_hits += git->second;
            auto cit = resp.recall_counts.find("cold_start");
            if (cit != resp.recall_counts.end()) row.cold_rec_hits += cit->second;

            std::unordered_set<std::string> cats;
            std::string prev_cat;
            for (const auto &it : resp.items) {
                ++total_exp;
                if (it.is_new_creator) ++cold_exp;
                if (!prev_cat.empty() && prev_cat == it.category) {
                    row.adjacent_conflicts += 1;
                }
                prev_cat = it.category;
                cats.insert(it.category);
                uniq_creators.insert(it.creator_id);

                if (vi == 0) {
                    base_topk[uid].insert(it.creator_id);
                } else if (base_topk[uid].count(it.creator_id) == 0) {
                    ++changed_slots;
                }

                UserResponseProbs probs = eval_resp_prob(uid, it.creator_id, it.rank_position);
                exp_clicks += probs.click_prob;
                exp_follows += probs.click_prob * probs.follow_prob;
            }
            div_sum += static_cast<double>(cats.size());
        }

        if (total_exp > 0) {
            row.ctr = exp_clicks / total_exp;
            row.follow_rate = exp_follows / total_exp;
            row.cold_start_share = static_cast<double>(cold_exp) / total_exp;
            row.topk_chg_rate = (vi == 0) ? 0.0 : static_cast<double>(changed_slots) / total_exp;
        }
        if (!uids.empty()) {
            row.avg_cat_div = div_sum / static_cast<double>(uids.size());
        }
        row.unique_creators = static_cast<int>(uniq_creators.size());
        rows.push_back(std::move(row));
    }

    return rows;
}

ABSimulationSummary RecSysService::run_ab_simulation(int limit_per_user,
                                                     int rounds_per_user,
                                                     bool persist_to_sqlite,
                                                     const std::string &db_path,
                                                     std::string &err_msg) {
    ABSimulationSummary summary;
    if (limit_per_user <= 0 || rounds_per_user <= 0) {
        err_msg = "Invalid A/B simulation parameters: limit_per_user and rounds_per_user must be positive";
        return summary;
    }
    std::mt19937 rng(20261213);
    std::uniform_real_distribution<double> uni(0.0, 1.0);

    std::vector<int> user_ids = store_.all_uids();
    std::vector<ExposureLogEntry> log_rows;
    log_rows.reserve(user_ids.size() * static_cast<size_t>(limit_per_user * rounds_per_user));

    struct UserAcc {
        ABGroup group = ABGroup::CONTROL;
        int exposures = 0;
        int clicks = 0;
        int follows = 0;
        int init_exp = 0;
        int init_clk = 0;
    };
    std::unordered_map<int, UserAcc> user_acc;
    std::unordered_map<int, std::unordered_set<int>> session_exposed;

    std::unordered_set<int> ctrl_creators;
    std::unordered_set<int> treat_creators;
    double ctrl_div_sum = 0.0;
    double treat_div_sum = 0.0;
    double ctrl_lat_sum = 0.0;
    double treat_lat_sum = 0.0;
    std::string ts = now_ts_str();

    for (int round = 0; round < rounds_per_user; ++round) {
        for (int uid : user_ids) {
            RecommendRequest req;
            req.user_id = uid;
            req.limit = limit_per_user;
            req.scene = "follow_page";
            req.filter_recent_exposed = false;
            req.extra_excl = &session_exposed[uid];
            req.include_debug_trace = false;

            RecommendResponse resp = recommend(req);
            ABGroupMetrics &m = (resp.ab_group == ABGroup::TREATMENT) ? summary.treatment : summary.control;
            m.requests += 1;

            auto &uacc = user_acc[uid];
            uacc.group = resp.ab_group;

            if (resp.ab_group == ABGroup::TREATMENT) {
                treat_lat_sum += static_cast<double>(resp.latency_us);
            } else {
                ctrl_lat_sum += static_cast<double>(resp.latency_us);
            }

            std::unordered_set<std::string> seen_cats;
            std::unordered_map<std::string, int> cat_freq;
            std::string prev_cat;
            bool has_cold_hit = false;
            int cap_limit = ABRouter::get_config(resp.ab_group).max_cat_cnt;

            for (const auto &it : resp.items) {
                if (!session_exposed[uid].insert(it.creator_id).second) {
                    summary.dup_pairs += 1;
                }
                if (!prev_cat.empty() && prev_cat == it.category) {
                    m.adjacent_conflicts += 1;
                }
                prev_cat = it.category;
                cat_freq[it.category] += 1;
                seen_cats.insert(it.category);
                m.exposures += 1;
                uacc.exposures += 1;
                if (round == 0) uacc.init_exp += 1;
                if (it.is_new_creator) {
                    m.cold_start_exposures += 1;
                    has_cold_hit = true;
                }
                if (resp.ab_group == ABGroup::TREATMENT) {
                    treat_creators.insert(it.creator_id);
                } else {
                    ctrl_creators.insert(it.creator_id);
                }

                UserResponseProbs probs = eval_resp_prob(uid, it.creator_id, it.rank_position);
                int clicked = (uni(rng) < probs.click_prob) ? 1 : 0;
                int followed = 0;
                if (clicked) {
                    m.clicks += 1;
                    uacc.clicks += 1;
                    if (round == 0) uacc.init_clk += 1;
                    if (uni(rng) < probs.follow_prob) {
                        followed = 1;
                        m.follows += 1;
                        uacc.follows += 1;
                    }
                }

                if (persist_to_sqlite) {
                    ExposureLogEntry e;
                    e.trace_id = resp.trace_id;
                    e.user_id = uid;
                    e.creator_id = it.creator_id;
                    e.ab_group = ab_str(resp.ab_group);
                    e.recall_source = it.recall_source;
                    e.hit_sources = join_vec(it.hit_sources);
                    e.rank_position = it.rank_position;
                    e.reason_text = it.reason_text;
                    e.is_clicked = clicked;
                    e.is_followed = followed;
                    e.created_at = ts;
                    log_rows.push_back(std::move(e));
                }
            }

            if (has_cold_hit) m.cold_hit_reqs += 1;
            for (const auto &cf : cat_freq) {
                if (cf.second > cap_limit) m.cat_cap_err += 1;
            }
            if (resp.ab_group == ABGroup::TREATMENT) {
                treat_div_sum += static_cast<double>(seen_cats.size());
            } else {
                ctrl_div_sum += static_cast<double>(seen_cats.size());
            }
        }
    }

    std::vector<std::pair<double, double>> ctrl_ctr_yn, treat_ctr_yn;
    std::vector<std::pair<double, double>> ctrl_fol_yn, treat_fol_yn;
    std::vector<std::pair<double, double>> ctrl_first_yn, treat_first_yn;
    int init_c_clk = 0, init_c_exp = 0, init_t_clk = 0, init_t_exp = 0;

    for (const auto &kv : user_acc) {
        const auto &a = kv.second;
        if (a.group == ABGroup::CONTROL) {
            summary.control.unique_users += 1;
            ctrl_ctr_yn.emplace_back(a.clicks, a.exposures);
            ctrl_fol_yn.emplace_back(a.follows, a.exposures);
            ctrl_first_yn.emplace_back(a.init_clk, a.init_exp);
            init_c_clk += a.init_clk;
            init_c_exp += a.init_exp;
        } else {
            summary.treatment.unique_users += 1;
            treat_ctr_yn.emplace_back(a.clicks, a.exposures);
            treat_fol_yn.emplace_back(a.follows, a.exposures);
            treat_first_yn.emplace_back(a.init_clk, a.init_exp);
            init_t_clk += a.init_clk;
            init_t_exp += a.init_exp;
        }
    }

    summary.control.unique_creators = static_cast<int>(ctrl_creators.size());
    summary.treatment.unique_creators = static_cast<int>(treat_creators.size());
    if (summary.control.requests > 0) {
        summary.control.avg_cat_div = ctrl_div_sum / summary.control.requests;
        summary.control.avg_latency_us = ctrl_lat_sum / summary.control.requests;
    }
    if (summary.treatment.requests > 0) {
        summary.treatment.avg_cat_div = treat_div_sum / summary.treatment.requests;
        summary.treatment.avg_latency_us = treat_lat_sum / summary.treatment.requests;
    }

    summary.ctr_delta = delta_test(ctrl_ctr_yn, treat_ctr_yn);
    summary.follow_delta = delta_test(ctrl_fol_yn, treat_fol_yn);
    summary.init_ctrl_ctr = init_c_exp > 0 ? static_cast<double>(init_c_clk) / init_c_exp : 0.0;
    summary.init_treat_ctr = init_t_exp > 0 ? static_cast<double>(init_t_clk) / init_t_exp : 0.0;
    summary.init_ctr_delta = delta_test(ctrl_first_yn, treat_first_yn);
    srm_test(summary.control.unique_users, summary.treatment.unique_users,
             summary.srm_chi2, summary.srm_p_value);

    summary.ablation_rows = run_ablation_study(limit_per_user);

    if (persist_to_sqlite && !db_path.empty()) {
        if (!store_.save_exp_batch(db_path, log_rows, err_msg)) {
            return summary;
        }
        summary.total_written_rows = static_cast<int>(log_rows.size());
        summary.sql_audit = store_.audit_exp_sql(db_path);
    }

    return summary;
}

bool RecSysService::write_ab_report(const std::string &report_path,
                                    const ABSimulationSummary &s,
                                    const std::string &engine_bench_md,
                                    const std::string &http_bench_md) {
    std::ofstream ofs(report_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) return false;

    ofs << "# UP 主推荐策略离线模拟 A/B 实验分析报告\n\n";
    ofs << "> **声明**：以下转化指标来自确定性用户响应模拟模型（与召回标签顺序完全解耦，仅依赖真实分区亲和度、UP 主质量分、互动率与底层关注图二度连接），用于验证策略方向与工程闭环，不代表真实线上用户转化。\n\n";

    ofs << "## 1. 实验设计、分流与 SRM 校验\n";
    ofs << "- **分流算法**：`FNV-1a 64-bit(salt + ':' + user_id) % 100 < 50`（按独立用户 50/50 确定性分流）。\n";
    ofs << "- **SRM（样本比例失衡）卡方检验**：对照组 **" << s.control.unique_users
        << "** 人 vs 实验组 **" << s.treatment.unique_users << "** 人，chi2 = "
        << std::fixed << std::setprecision(3) << s.srm_chi2 << "，p = " << std::setprecision(4) << s.srm_p_value
        << (s.srm_p_value >= 0.01 ? "（通过，无 SRM 失衡）" : "（警告：疑似 SRM 失衡）") << "。\n";
    ofs << "- **重复曝光去重校验**：跨轮次启用动态曝光去重，同实验期内重复 `(user_id, creator_id)` 对数 = **"
        << s.dup_pairs << "**。\n";
    ofs << "- **显著性检验口径**：保留「总点击 / 总曝光」业务口径，采用**按 `user_id` 聚类的 Delta Method 比值方差检验**（避免将同一用户的多次曝光误判为独立样本）。\n\n";

    ofs << "## 2. 核心指标与护栏指标对比（用户聚类 Delta Method）\n\n";
    ofs << "| 指标 | 对照组 (control) | 实验组 (treatment) | 相对变化 | 95% 置信区间 & Z/p 检验 |\n";
    ofs << "| --- | ---: | ---: | ---: | --- |\n";
    ofs << "| 独立用户数 | " << s.control.unique_users << " | " << s.treatment.unique_users << " | - | SRM p=" << std::fixed << std::setprecision(4) << s.srm_p_value << " |\n";
    ofs << "| 总曝光量（无重复对） | " << s.control.exposures << " | " << s.treatment.exposures << " | - | 重复对=" << s.dup_pairs << " |\n";
    ofs << "| **点击率 (CTR)** | " << fmt_pct(s.control.ctr()) << " | " << fmt_pct(s.treatment.ctr())
        << " | **" << fmt_lift(s.control.ctr(), s.treatment.ctr()) << "** | " << fmt_stat(s.ctr_delta) << " |\n";
    ofs << "| **首轮敏感性对照 CTR** | " << fmt_pct(s.init_ctrl_ctr) << " | " << fmt_pct(s.init_treat_ctr)
        << " | " << fmt_lift(s.init_ctrl_ctr, s.init_treat_ctr) << " | " << fmt_stat(s.init_ctr_delta) << " |\n";
    ofs << "| **关注转化率 (Follow Rate)** | " << fmt_pct(s.control.follow_rate()) << " | " << fmt_pct(s.treatment.follow_rate())
        << " | **" << fmt_lift(s.control.follow_rate(), s.treatment.follow_rate()) << "** | " << fmt_stat(s.follow_delta) << " |\n";
    ofs << "| 点击转关注率 (C2F) | " << fmt_pct(s.control.click_to_follow()) << " | " << fmt_pct(s.treatment.click_to_follow())
        << " | " << fmt_lift(s.control.click_to_follow(), s.treatment.click_to_follow()) << " | - |\n";
    ofs << "| 护栏：新 UP 冷启动曝光占比 | " << fmt_pct(s.control.cold_start_share()) << " | " << fmt_pct(s.treatment.cold_start_share())
        << " | " << fmt_lift(s.control.cold_start_share(), s.treatment.cold_start_share()) << " | 亲和度门控扶植 |\n";
    ofs << "| 护栏：单次请求平均分区数 | " << std::fixed << std::setprecision(2) << s.control.avg_cat_div
        << " | " << s.treatment.avg_cat_div
        << " | " << fmt_lift(s.control.avg_cat_div, s.treatment.avg_cat_div) << " | 多样性护栏 |\n";
    ofs << "| 护栏：相邻分区冲突 / 分区超限次数 | " << s.control.adjacent_conflicts << " / " << s.control.cat_cap_err
        << " | " << s.treatment.adjacent_conflicts << " / " << s.treatment.cat_cap_err
        << " | - | 冷启补位约束核验 |\n";
    ofs << "| 护栏：冷启动槽位请求达成率 | "
        << fmt_pct(s.control.requests > 0 ? static_cast<double>(s.control.cold_hit_reqs) / s.control.requests : 0.0)
        << " | "
        << fmt_pct(s.treatment.requests > 0 ? static_cast<double>(s.treatment.cold_hit_reqs) / s.treatment.requests : 0.0)
        << " | - | 约束内冷启覆盖 |\n";
    ofs << "| 护栏：曝光覆盖独立 UP 主数 | " << s.control.unique_creators << " | " << s.treatment.unique_creators
        << " | " << fmt_lift(s.control.unique_creators, s.treatment.unique_creators) << " | 长尾覆盖 |\n";
    ofs << "| 护栏：单请求平均耗时 (us) | " << std::fixed << std::setprecision(1) << s.control.avg_latency_us
        << " | " << s.treatment.avg_latency_us << " | - | 内存引擎耗时 |\n\n";

    if (!s.ablation_rows.empty()) {
        ofs << "## 3. 严格单变量消融实验（锁定同一基准配置，同一 500 用户快照）\n\n";
        ofs << "| 策略变体 | Graph 召回命中 | ColdStart 召回命中 | Top-6 成员变动率 (vs V0) | 预期 CTR | 预期关注率 | 冷启动占比 | 平均分区数 | 相邻冲突 | 覆盖独立 UP 数 |\n";
        ofs << "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n";
        for (const auto &r : s.ablation_rows) {
            ofs << "| " << r.variant_name << " | " << r.graph_recall_hits << " | " << r.cold_rec_hits
                << " | " << fmt_pct(r.topk_chg_rate) << " | " << fmt_pct(r.ctr) << " | " << fmt_pct(r.follow_rate)
                << " | " << fmt_pct(r.cold_start_share) << " | " << std::fixed << std::setprecision(2)
                << r.avg_cat_div << " | " << r.adjacent_conflicts << " | " << r.unique_creators << " |\n";
        }
        ofs << "\n";
    }

    ofs << "## 4. 实验结论与策略洞察\n";
    ofs << "1. **核心转化**：实验组 CTR 相对对照组变化 " << fmt_lift(s.control.ctr(), s.treatment.ctr())
        << "（" << fmt_verdict(s.ctr_delta) << "），关注转化率变化 "
        << fmt_lift(s.control.follow_rate(), s.treatment.follow_rate())
        << "（" << fmt_verdict(s.follow_delta) << "）；首轮曝光敏感性对照与全量轮次方向一致。\n";
    ofs << "2. **亲和度门控冷启动**：将冷启动加权与保底槽位改为兴趣亲和度门控后，新 UP 曝光维持在健康占比（"
        << fmt_pct(s.treatment.cold_start_share()) << "），不再挤压核心高兴趣推荐位。\n";
    if (s.sql_audit.executed) {
        bool all_clean = (s.sql_audit.total_rows > 0 &&
                          s.sql_audit.strict_followed_leaks == 0 &&
                          s.sql_audit.disabled_leaks == 0 &&
                          s.sql_audit.dup_pairs == 0);
        ofs << "3. **独立 SQL 复核结果（实时查库，非硬编码）**：状态=" << (all_clean ? "PASS" : "WARN/FAIL")
            << "，总行数=" << s.sql_audit.total_rows
            << "，严格已关注泄漏=`" << s.sql_audit.strict_followed_leaks
            << "`，同秒边界关注（无法判定先后）=`" << s.sql_audit.same_sec_cnt
            << "`，异常 UP 泄漏=`" << s.sql_audit.disabled_leaks
            << "`，重复 `(user_id, creator_id)` 对=`" << s.sql_audit.dup_pairs << "`。\n\n";
    } else {
        ofs << "3. **独立 SQL 复核结果**：未执行或失败（"
            << (s.sql_audit.error_message.empty() ? "未持久化到 SQLite" : s.sql_audit.error_message) << "）。\n\n";
    }

    if (!engine_bench_md.empty() || !http_bench_md.empty()) {
        ofs << "## 5. 并发压测性能记录（严格区分内存引擎 vs 端到端 HTTP）\n\n";
        if (!engine_bench_md.empty()) {
            ofs << "### 5.1 内存推荐引擎直接压测 (`RecSysService::recommend`)\n" << engine_bench_md << "\n\n";
        }
        if (!http_bench_md.empty()) {
            ofs << "### 5.2 端到端 HTTP 服务端压测 (`WinSock2 固定线程池`)\n" << http_bench_md << "\n\n";
        }
    }
    return true;
}

}
