#include "data_store.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <sqlite3.h>

namespace recsys {

const std::unordered_set<int> DataStore::kEmptySet;
const std::vector<int> DataStore::kEmptyVec;

std::vector<std::string> DataStore::split_tags(const std::string &raw) {
    std::vector<std::string> res;
    std::stringstream ss(raw);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (!item.empty()) {
            res.push_back(item);
        }
    }
    return res;
}

double DataStore::event_weight(const std::string &event_type) {
    if (event_type == "follow") return 6.0;
    if (event_type == "coin") return 5.0;
    if (event_type == "like") return 3.0;
    if (event_type == "watch_finish") return 2.0;
    return 1.0;
}

void DataStore::clear() {
    users_.clear();
    creators_.clear();
    user_follows_.clear();
    creator_followers_.clear();
    user_recent_exposed_.clear();
    creator_inter_stats_.clear();
    raw_cat_score_.clear();
    user_cat_affinity_.clear();
    category_index_.clear();
    hot_creators_.clear();
    cold_start_creators_.clear();
    total_follow_edges_ = 0;
}

void DataStore::add_user(const User &user) {
    users_[user.user_id] = user;
}

void DataStore::add_creator(const Creator &creator) {
    creators_[creator.creator_id] = creator;
}

void DataStore::add_follow(int user_id, int creator_id) {
    auto &follows = user_follows_[user_id];
    if (follows.insert(creator_id).second) {
        creator_followers_[creator_id].push_back(user_id);
        ++total_follow_edges_;
    }
}

void DataStore::add_interaction(int user_id, int creator_id, const std::string &event_type, double watch_ratio) {
    auto &st = creator_inter_stats_[creator_id];
    st.total += 1;
    st.watch_sum += watch_ratio;
    if (event_type == "watch_finish" || event_type == "like" || event_type == "coin" || event_type == "follow") {
        st.positive += 1;
    }

    auto it = creators_.find(creator_id);
    if (it != creators_.end()) {
        raw_cat_score_[user_id][it->second.category] += event_weight(event_type);
    }
}

void DataStore::add_recent_exposure(int user_id, int creator_id) {
    user_recent_exposed_[user_id].insert(creator_id);
}

void DataStore::rebuild_indexes() {
    category_index_.clear();
    hot_creators_.clear();
    cold_start_creators_.clear();
    user_cat_affinity_.clear();

    double max_log_followers = 1.0;
    for (const auto &kv : creators_) {
        double lf = std::log10(static_cast<double>(kv.second.follower_count) + 10.0);
        if (lf > max_log_followers) {
            max_log_followers = lf;
        }
    }

    for (auto &kv : creators_) {
        Creator &c = kv.second;
        auto sit = creator_inter_stats_.find(c.creator_id);
        if (sit != creator_inter_stats_.end() && sit->second.total > 0) {
            c.interaction_count = sit->second.total;
            c.positive_count = sit->second.positive;
            c.avg_watch_ratio = sit->second.watch_sum / static_cast<double>(sit->second.total);

            c.engagement_rate = (static_cast<double>(c.positive_count) + 3.0) /
                                (static_cast<double>(c.interaction_count) + 6.0);
        } else {
            c.interaction_count = 0;
            c.positive_count = 0;
            c.avg_watch_ratio = 0.5;
            c.engagement_rate = 0.5;
        }

        double norm_followers = std::log10(static_cast<double>(c.follower_count) + 10.0) / max_log_followers;
        double norm_posts = std::min(1.0, static_cast<double>(c.recent_posts) / 20.0);
        c.global_hot_score = 0.40 * c.quality_score +
                             0.30 * norm_followers +
                             0.20 * c.engagement_rate +
                             0.10 * norm_posts;

        category_index_[c.category].push_back(c.creator_id);
        hot_creators_.push_back(c.creator_id);
        if (c.is_new_creator) {
            cold_start_creators_.push_back(c.creator_id);
        }
    }

    for (auto &kv : creator_followers_) {
        std::sort(kv.second.begin(), kv.second.end());
    }
    auto by_hot_desc = [this](int a, int b) {
        const auto &ca = creators_.at(a);
        const auto &cb = creators_.at(b);
        if (ca.global_hot_score != cb.global_hot_score) {
            return ca.global_hot_score > cb.global_hot_score;
        }
        return a < b;
    };

    for (auto &kv : category_index_) {
        std::sort(kv.second.begin(), kv.second.end(), by_hot_desc);
    }
    std::sort(hot_creators_.begin(), hot_creators_.end(), by_hot_desc);
    std::sort(cold_start_creators_.begin(), cold_start_creators_.end(), [this](int a, int b) {
        const auto &ca = creators_.at(a);
        const auto &cb = creators_.at(b);
        double sa = 0.65 * ca.quality_score + 0.35 * ca.engagement_rate;
        double sb = 0.65 * cb.quality_score + 0.35 * cb.engagement_rate;
        if (sa != sb) return sa > sb;
        return a < b;
    });

    for (const auto &ukv : users_) {
        int uid = ukv.first;
        const User &u = ukv.second;
        std::unordered_map<std::string, double> scores;
        if (!u.primary_tag.empty()) scores[u.primary_tag] += 10.0;
        if (!u.secondary_tag.empty()) scores[u.secondary_tag] += 6.0;

        auto rit = raw_cat_score_.find(uid);
        if (rit != raw_cat_score_.end()) {
            for (const auto &ckv : rit->second) {
                scores[ckv.first] += ckv.second;
            }
        }

        double max_score = 1.0;
        for (const auto &skv : scores) {
            if (skv.second > max_score) max_score = skv.second;
        }
        for (auto &skv : scores) {
            user_cat_affinity_[uid][skv.first] = skv.second / max_score;
        }
    }
}

bool DataStore::load_from_sqlite(const std::string &db_path,
                                 std::string &err_msg,
                                 const std::string &inject_fail_table,
                                 int fail_after_row,
                                 const std::function<void()> &after_creators_hook) {
    clear();
    db_path_ = db_path;

    sqlite3 *db = nullptr;
    int open_rc = sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (open_rc != SQLITE_OK) {
        err_msg = "Failed to open SQLite DB (rc=" + std::to_string(open_rc) + "): " +
                  std::string(db ? sqlite3_errmsg(db) : "unknown");
        if (db) sqlite3_close(db);
        clear();
        return false;
    }
    sqlite3_busy_timeout(db, 3000);

    bool in_txn = false;
    auto fail_load = [&](const std::string &table, int rc, sqlite3_stmt *stmt, const std::string &detail) -> bool {
        err_msg = "SQLite load failed on table '" + table + "' (rc=" + std::to_string(rc) + "): " + detail;
        if (stmt) sqlite3_finalize(stmt);
        if (in_txn) sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        clear();
        return false;
    };

    char *zErr = nullptr;
    int begin_rc = sqlite3_exec(db, "BEGIN DEFERRED;", nullptr, nullptr, &zErr);
    if (begin_rc != SQLITE_OK) {
        std::string msg = zErr ? zErr : sqlite3_errmsg(db);
        sqlite3_free(zErr);
        return fail_load("transaction", begin_rc, nullptr, msg);
    }
    in_txn = true;

    auto read_text = [](sqlite3_stmt *stmt, int col) -> std::string {
        const unsigned char *txt = sqlite3_column_text(stmt, col);
        return txt ? reinterpret_cast<const char *>(txt) : "";
    };

    auto run_table_query = [&](const std::string &table, const char *sql, auto row_handler) -> bool {
        sqlite3_stmt *stmt = nullptr;
        int prep_rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
        if (prep_rc != SQLITE_OK) {
            return fail_load(table, prep_rc, nullptr, sqlite3_errmsg(db));
        }

        int rows_read = 0;
        if (inject_fail_table == table && fail_after_row == 0) {
            return fail_load(table, SQLITE_IOERR, stmt, "injected read fault before row 0");
        }

        int step_rc = SQLITE_OK;
        while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            row_handler(stmt);
            ++rows_read;
            if (inject_fail_table == table && fail_after_row > 0 && rows_read >= fail_after_row) {
                return fail_load(table, SQLITE_IOERR, stmt,
                                 "injected read fault after " + std::to_string(rows_read) + " rows");
            }
        }

        if (step_rc != SQLITE_DONE) {
            return fail_load(table, step_rc, stmt, sqlite3_errmsg(db));
        }

        int fin_rc = sqlite3_finalize(stmt);
        if (fin_rc != SQLITE_OK) {
            return fail_load(table, fin_rc, nullptr, sqlite3_errmsg(db));
        }
        return true;
    };

    if (!run_table_query("users",
            "SELECT user_id, primary_tag, secondary_tag, activity_level, created_at FROM users",
            [&](sqlite3_stmt *stmt) {
                User u;
                u.user_id = sqlite3_column_int(stmt, 0);
                u.primary_tag = read_text(stmt, 1);
                u.secondary_tag = read_text(stmt, 2);
                u.activity_level = sqlite3_column_int(stmt, 3);
                u.created_at = read_text(stmt, 4);
                add_user(u);
            })) {
        return false;
    }

    if (!run_table_query("creators",
            "SELECT creator_id, name, category, tags, follower_count, recent_posts, quality_score, is_new_creator, status, created_at FROM creators",
            [&](sqlite3_stmt *stmt) {
                Creator c;
                c.creator_id = sqlite3_column_int(stmt, 0);
                c.name = read_text(stmt, 1);
                c.category = read_text(stmt, 2);
                c.tags = split_tags(read_text(stmt, 3));
                c.follower_count = sqlite3_column_int(stmt, 4);
                c.recent_posts = sqlite3_column_int(stmt, 5);
                c.quality_score = sqlite3_column_double(stmt, 6);
                c.is_new_creator = sqlite3_column_int(stmt, 7) != 0;
                c.status = sqlite3_column_int(stmt, 8);
                c.created_at = read_text(stmt, 9);
                add_creator(c);
            })) {
        return false;
    }

    if (after_creators_hook) {
        after_creators_hook();
    }

    if (!run_table_query("follow_edges",
            "SELECT user_id, creator_id FROM follow_edges ORDER BY creator_id ASC, user_id ASC",
            [&](sqlite3_stmt *stmt) {
                add_follow(sqlite3_column_int(stmt, 0), sqlite3_column_int(stmt, 1));
            })) {
        return false;
    }

    if (!run_table_query("interaction_logs",
            "SELECT user_id, creator_id, event_type, watch_ratio FROM interaction_logs",
            [&](sqlite3_stmt *stmt) {
                add_interaction(sqlite3_column_int(stmt, 0),
                                sqlite3_column_int(stmt, 1),
                                read_text(stmt, 2),
                                sqlite3_column_double(stmt, 3));
            })) {
        return false;
    }

    if (!run_table_query("exposure_logs",
            "SELECT user_id, creator_id FROM exposure_logs",
            [&](sqlite3_stmt *stmt) {
                add_recent_exposure(sqlite3_column_int(stmt, 0), sqlite3_column_int(stmt, 1));
            })) {
        return false;
    }

    int end_rc = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &zErr);
    if (end_rc != SQLITE_OK) {
        std::string msg = zErr ? zErr : sqlite3_errmsg(db);
        sqlite3_free(zErr);
        return fail_load("transaction_commit", end_rc, nullptr, msg);
    }
    in_txn = false;

    sqlite3_close(db);
    rebuild_indexes();
    return true;
}

bool DataStore::save_exp_batch(const std::string &db_path,
                                             const std::vector<ExposureLogEntry> &entries,
                                             std::string &err_msg,
                                             int fail_at_row) const {
    if (entries.empty()) {
        err_msg = "Refusing atomic replace with 0 exposure rows (previous batch preserved)";
        return false;
    }
    std::lock_guard<std::mutex> lock(db_write_mutex_);

    sqlite3 *db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        err_msg = "Failed to open SQLite DB for atomic replace: " + std::string(db ? sqlite3_errmsg(db) : "unknown");
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 5000);

    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);

    char *zErr = nullptr;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, &zErr) != SQLITE_OK) {
        err_msg = "BEGIN IMMEDIATE failed: " + std::string(zErr ? zErr : "unknown");
        sqlite3_free(zErr);
        sqlite3_close(db);
        return false;
    }

    if (sqlite3_exec(db, "DELETE FROM exposure_logs;", nullptr, nullptr, &zErr) != SQLITE_OK) {
        err_msg = "Atomic DELETE failed: " + std::string(zErr ? zErr : "unknown");
        sqlite3_free(zErr);
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        return false;
    }

    const char *sql =
        "INSERT INTO exposure_logs(trace_id, user_id, creator_id, ab_group, recall_source, hit_sources, "
        "rank_position, reason_text, is_clicked, is_followed, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        err_msg = "Prepare atomic INSERT failed: " + std::string(sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        return false;
    }

    for (size_t idx = 0; idx < entries.size(); ++idx) {
        if (fail_at_row >= 0 && static_cast<int>(idx) == fail_at_row) {
            err_msg = "Injected fault at row " + std::to_string(idx);
            sqlite3_finalize(stmt);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            sqlite3_close(db);
            return false;
        }
        const auto &e = entries[idx];
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_text(stmt, 1, e.trace_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, e.user_id);
        sqlite3_bind_int(stmt, 3, e.creator_id);
        sqlite3_bind_text(stmt, 4, e.ab_group.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, e.recall_source.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, e.hit_sources.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 7, e.rank_position);
        sqlite3_bind_text(stmt, 8, e.reason_text.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 9, e.is_clicked);
        sqlite3_bind_int(stmt, 10, e.is_followed);
        sqlite3_bind_text(stmt, 11, e.created_at.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            err_msg = "Atomic INSERT step failed: " + std::string(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            sqlite3_close(db);
            return false;
        }
    }

    sqlite3_finalize(stmt);
    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &zErr) != SQLITE_OK) {
        err_msg = "Atomic COMMIT failed: " + std::string(zErr ? zErr : "unknown");
        sqlite3_free(zErr);
        sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        return false;
    }

    sqlite3_close(db);
    return true;
}

SQLAuditResult DataStore::audit_exp_sql(const std::string &db_path) const {
    SQLAuditResult res;
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK) {
        res.error_message = "Failed to open DB for SQL audit (rc=" + std::to_string(rc) + ")";
        if (db) sqlite3_close(db);
        return res;
    }
    sqlite3_busy_timeout(db, 3000);

    auto query_ints = [&](const char *sql, std::vector<int> &out) -> bool {
        sqlite3_stmt *st = nullptr;
        int prc = sqlite3_prepare_v2(db, sql, -1, &st, nullptr);
        if (prc != SQLITE_OK) {
            res.error_message = "Audit prepare failed: " + std::string(sqlite3_errmsg(db));
            return false;
        }
        int src = sqlite3_step(st);
        if (src != SQLITE_ROW) {
            res.error_message = "Audit step failed (rc=" + std::to_string(src) + "): " + std::string(sqlite3_errmsg(db));
            sqlite3_finalize(st);
            return false;
        }
        int cols = sqlite3_column_count(st);
        out.resize(static_cast<size_t>(cols));
        for (int i = 0; i < cols; ++i) {
            out[static_cast<size_t>(i)] = sqlite3_column_int(st, i);
        }
        int frc = sqlite3_finalize(st);
        if (frc != SQLITE_OK) {
            res.error_message = "Audit finalize failed (rc=" + std::to_string(frc) + ")";
            return false;
        }
        return true;
    };

    std::vector<int> v;
    if (!query_ints(
            "SELECT "
            "COALESCE(SUM(CASE WHEN e.created_at > f.followed_at THEN 1 ELSE 0 END), 0), "
            "COALESCE(SUM(CASE WHEN e.created_at = f.followed_at THEN 1 ELSE 0 END), 0) "
            "FROM exposure_logs e JOIN follow_edges f "
            "ON e.user_id = f.user_id AND e.creator_id = f.creator_id;",
            v)) {
        sqlite3_close(db);
        return res;
    }
    res.strict_followed_leaks = v[0];
    res.same_sec_cnt = v[1];

    if (!query_ints(
            "SELECT COUNT(*) FROM exposure_logs e JOIN creators c "
            "ON e.creator_id = c.creator_id WHERE c.status = 0;",
            v)) {
        sqlite3_close(db);
        return res;
    }
    res.disabled_leaks = v[0];

    if (!query_ints(
            "SELECT COUNT(*), COUNT(*) - COUNT(DISTINCT user_id || '_' || creator_id) FROM exposure_logs;",
            v)) {
        sqlite3_close(db);
        return res;
    }
    res.total_rows = v[0];
    res.dup_pairs = v[1];
    res.executed = true;

    sqlite3_close(db);
    return res;
}

const User *DataStore::get_user(int user_id) const {
    auto it = users_.find(user_id);
    return it == users_.end() ? nullptr : &it->second;
}

const Creator *DataStore::get_creator(int creator_id) const {
    auto it = creators_.find(creator_id);
    return it == creators_.end() ? nullptr : &it->second;
}

bool DataStore::is_following(int user_id, int creator_id) const {
    auto it = user_follows_.find(user_id);
    if (it == user_follows_.end()) return false;
    return it->second.count(creator_id) > 0;
}

bool DataStore::is_recently_exposed(int user_id, int creator_id) const {
    auto it = user_recent_exposed_.find(user_id);
    if (it == user_recent_exposed_.end()) return false;
    return it->second.count(creator_id) > 0;
}

const std::unordered_set<int> &DataStore::get_user_follows(int user_id) const {
    auto it = user_follows_.find(user_id);
    return it == user_follows_.end() ? kEmptySet : it->second;
}

const std::vector<int> &DataStore::get_creator_followers(int creator_id) const {
    auto it = creator_followers_.find(creator_id);
    return it == creator_followers_.end() ? kEmptyVec : it->second;
}

const std::vector<int> &DataStore::cat_creators(const std::string &category) const {
    auto it = category_index_.find(category);
    return it == category_index_.end() ? kEmptyVec : it->second;
}

double DataStore::cat_aff(int user_id, const std::string &category) const {
    auto uit = user_cat_affinity_.find(user_id);
    if (uit == user_cat_affinity_.end()) return 0.0;
    auto cit = uit->second.find(category);
    return cit == uit->second.end() ? 0.0 : cit->second;
}

std::vector<std::pair<std::string, double>> DataStore::top_cats(int user_id,
                                                                               size_t max_cats,
                                                                               double min_affinity) const {
    std::vector<std::pair<std::string, double>> res;
    auto uit = user_cat_affinity_.find(user_id);
    if (uit == user_cat_affinity_.end()) return res;

    res.reserve(uit->second.size());
    for (const auto &kv : uit->second) {
        if (!kv.first.empty() && kv.second >= min_affinity) {
            res.emplace_back(kv.first, kv.second);
        }
    }
    std::sort(res.begin(), res.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    if (res.size() > max_cats) {
        res.resize(max_cats);
    }
    return res;
}

int DataStore::hop_peers(int user_id, int creator_id) const {
    const auto &my_follows = get_user_follows(user_id);
    if (my_follows.empty()) return 0;
    const auto &target_followers = get_creator_followers(creator_id);
    if (target_followers.empty()) return 0;

    int peers = 0;
    for (int peer_uid : target_followers) {
        if (peer_uid == user_id) continue;
        const auto &pf = get_user_follows(peer_uid);
        for (int my_cid : my_follows) {
            if (pf.count(my_cid) > 0) {
                ++peers;
                break;
            }
        }
    }
    return peers;
}

std::vector<int> DataStore::all_uids() const {
    std::vector<int> ids;
    ids.reserve(users_.size());
    for (const auto &kv : users_) {
        ids.push_back(kv.first);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

}
