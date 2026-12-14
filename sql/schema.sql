DROP TABLE IF EXISTS exposure_logs;
DROP TABLE IF EXISTS interaction_logs;
DROP TABLE IF EXISTS follow_edges;
DROP TABLE IF EXISTS creators;
DROP TABLE IF EXISTS users;

CREATE TABLE users (
    user_id         INTEGER PRIMARY KEY,
    primary_tag     TEXT NOT NULL,
    secondary_tag   TEXT NOT NULL,
    activity_level  INTEGER NOT NULL,
    created_at      TEXT NOT NULL
);

CREATE TABLE creators (
    creator_id      INTEGER PRIMARY KEY,
    name            TEXT NOT NULL,
    category        TEXT NOT NULL,
    tags            TEXT NOT NULL,
    follower_count  INTEGER NOT NULL,
    recent_posts    INTEGER NOT NULL,
    quality_score   REAL NOT NULL,
    is_new_creator  INTEGER NOT NULL,
    status          INTEGER NOT NULL DEFAULT 1,
    created_at      TEXT NOT NULL
);

CREATE TABLE follow_edges (
    user_id         INTEGER NOT NULL,
    creator_id      INTEGER NOT NULL,
    followed_at     TEXT NOT NULL,
    PRIMARY KEY (user_id, creator_id)
);

CREATE TABLE interaction_logs (
    log_id          INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id         INTEGER NOT NULL,
    creator_id      INTEGER NOT NULL,
    event_type      TEXT NOT NULL,
    watch_ratio     REAL NOT NULL DEFAULT 0.0,
    created_at      TEXT NOT NULL
);

CREATE TABLE exposure_logs (
    exp_log_id      INTEGER PRIMARY KEY AUTOINCREMENT,
    trace_id        TEXT NOT NULL,
    user_id         INTEGER NOT NULL,
    creator_id      INTEGER NOT NULL,
    ab_group        TEXT NOT NULL,
    recall_source   TEXT NOT NULL,
    hit_sources     TEXT NOT NULL DEFAULT '',
    rank_position   INTEGER NOT NULL,
    reason_text     TEXT NOT NULL,
    is_clicked      INTEGER NOT NULL DEFAULT 0,
    is_followed     INTEGER NOT NULL DEFAULT 0,
    created_at      TEXT NOT NULL
);

CREATE INDEX idx_follow_user ON follow_edges(user_id);
CREATE INDEX idx_follow_creator ON follow_edges(creator_id);
CREATE INDEX idx_inter_user ON interaction_logs(user_id, created_at);
CREATE INDEX idx_exp_group ON exposure_logs(ab_group, recall_source);
CREATE INDEX idx_exp_trace ON exposure_logs(trace_id);
