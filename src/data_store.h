#pragma once

#include "models.h"

#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace recsys {

struct SQLAuditResult {
    bool executed = false;
    int total_rows = 0;
    int strict_followed_leaks = -1;
    int same_sec_cnt = -1;
    int disabled_leaks = -1;
    int dup_pairs = -1;
    std::string error_message;
};

class DataStore {
public:
    DataStore() = default;

    bool load_from_sqlite(const std::string &db_path,
                          std::string &err_msg,
                          const std::string &inject_fail_table = "",
                          int fail_after_row = -1,
                          const std::function<void()> &after_creators_hook = nullptr);

    void clear();
    void add_user(const User &user);
    void add_creator(const Creator &creator);
    void add_follow(int user_id, int creator_id);
    void add_interaction(int user_id, int creator_id, const std::string &event_type, double watch_ratio);
    void add_recent_exposure(int user_id, int creator_id);
    void rebuild_indexes();

    bool save_exp_batch(const std::string &db_path,
                                      const std::vector<ExposureLogEntry> &entries,
                                      std::string &err_msg,
                                      int fail_at_row = -1) const;

    SQLAuditResult audit_exp_sql(const std::string &db_path) const;

    const User *get_user(int user_id) const;
    const Creator *get_creator(int creator_id) const;
    bool is_following(int user_id, int creator_id) const;
    bool is_recently_exposed(int user_id, int creator_id) const;

    const std::unordered_set<int> &get_user_follows(int user_id) const;
    const std::vector<int> &get_creator_followers(int creator_id) const;
    const std::vector<int> &cat_creators(const std::string &category) const;
    const std::vector<int> &get_hot_creators() const { return hot_creators_; }
    const std::vector<int> &cold_creators() const { return cold_start_creators_; }

    double cat_aff(int user_id, const std::string &category) const;
    std::vector<std::pair<std::string, double>> top_cats(int user_id,
                                                                        size_t max_cats = 4,
                                                                        double min_affinity = 0.25) const;
    int hop_peers(int user_id, int creator_id) const;
    std::vector<int> all_uids() const;
    std::string get_db_path() const { return db_path_; }

    size_t user_count() const { return users_.size(); }
    size_t creator_count() const { return creators_.size(); }
    size_t follow_edge_count() const { return total_follow_edges_; }

private:
    static std::vector<std::string> split_tags(const std::string &raw);
    static double event_weight(const std::string &event_type);

    std::string db_path_;
    std::unordered_map<int, User> users_;
    std::unordered_map<int, Creator> creators_;
    std::unordered_map<int, std::unordered_set<int>> user_follows_;
    std::unordered_map<int, std::vector<int>> creator_followers_;
    std::unordered_map<int, std::unordered_set<int>> user_recent_exposed_;

    struct CreatorInterStats {
        int total = 0;
        int positive = 0;
        double watch_sum = 0.0;
    };
    std::unordered_map<int, CreatorInterStats> creator_inter_stats_;
    std::unordered_map<int, std::unordered_map<std::string, double>> raw_cat_score_;
    std::unordered_map<int, std::unordered_map<std::string, double>> user_cat_affinity_;

    std::unordered_map<std::string, std::vector<int>> category_index_;
    std::vector<int> hot_creators_;
    std::vector<int> cold_start_creators_;

    size_t total_follow_edges_ = 0;
    mutable std::mutex db_write_mutex_;

    static const std::unordered_set<int> kEmptySet;
    static const std::vector<int> kEmptyVec;
};

}
