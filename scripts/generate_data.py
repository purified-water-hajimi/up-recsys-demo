import os
import random
import sqlite3
from datetime import datetime, timedelta

BASE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCHEMA_PATH = os.path.join(BASE_DIR, "sql", "schema.sql")
DB_PATH = os.path.join(BASE_DIR, "data", "recsys.db")

CATEGORIES = [
    "游戏", "科技", "知识", "动画", "美食",
    "音乐", "影视", "生活", "鬼畜", "运动",
]

SUB_TAGS = {
    "游戏": ["单机", "二次元", "攻略", "独立游戏", "电竞"],
    "科技": ["AI", "数码", "编程", "开源", "装机"],
    "知识": ["计算机", "科普", "历史", "财经", "职场"],
    "动画": ["MAD", "番剧杂谈", "手书", "国创", "配音"],
    "美食": ["探店", "家常菜", "测评", "烘焙", "夜市"],
    "音乐": ["翻唱", "演奏", "VOCALOID", "编曲", "乐评"],
    "影视": ["解说", "影评", "剪辑", "纪录片", "特效"],
    "生活": ["Vlog", "日常", "校园", "宠物", "手工"],
    "鬼畜": ["调教", "人力", "混剪", "名场面", "音MAD"],
    "运动": ["健身", "篮球", "跑步", "羽毛球", "骑行"],
}


def random_ts(days_back: int = 30) -> str:
    now = datetime(2026, 12, 13, 22, 0, 0)
    delta = timedelta(seconds=random.randint(0, days_back * 86400))
    return (now - delta).strftime("%Y-%m-%d %H:%M:%S")


def main() -> None:
    random.seed(42)
    os.makedirs(os.path.dirname(DB_PATH), exist_ok=True)
    if os.path.exists(DB_PATH):
        os.remove(DB_PATH)

    conn = sqlite3.connect(DB_PATH)
    cur = conn.cursor()

    with open(SCHEMA_PATH, "r", encoding="utf-8") as f:
        cur.executescript(f.read())


    users = []
    for uid in range(1, 501):
        p_tag, s_tag = random.sample(CATEGORIES, 2)
        act = random.choices([1, 2, 3, 4, 5], weights=[15, 25, 30, 20, 10])[0]
        users.append((uid, p_tag, s_tag, act, random_ts(180)))
    cur.executemany(
        "INSERT INTO users(user_id, primary_tag, secondary_tag, activity_level, created_at) VALUES (?, ?, ?, ?, ?)",
        users,
    )


    creators = []
    creator_cat = {}
    for cid in range(1, 301):
        cat = CATEGORIES[(cid - 1) % len(CATEGORIES)]
        creator_cat[cid] = cat
        tags = ",".join(random.sample(SUB_TAGS[cat], 2))
        is_new = 1 if random.random() < 0.20 else 0
        if is_new:
            followers = random.randint(50, 3000)
            posts = random.randint(1, 5)
            quality = round(random.uniform(0.55, 0.95), 3)
        else:

            followers = int(500 * (random.paretovariate(1.3)))
            followers = min(followers, 2_000_000)
            posts = random.randint(3, 25)
            quality = round(random.uniform(0.40, 0.98), 3)
        status = 0 if random.random() < 0.03 else 1
        name = f"{cat}UP_{cid:03d}"
        creators.append((cid, name, cat, tags, followers, posts, quality, is_new, status, random_ts(365)))
    cur.executemany(
        """INSERT INTO creators(
            creator_id, name, category, tags, follower_count,
            recent_posts, quality_score, is_new_creator, status, created_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
        creators,
    )


    cat_to_cids = {c: [] for c in CATEGORIES}
    for cid, cat in creator_cat.items():
        cat_to_cids[cat].append(cid)


    follows = set()
    user_follows = {uid: set() for uid in range(1, 501)}
    for uid, p_tag, s_tag, act, _ in users:
        n_follow = random.randint(4, 6 + act * 3)
        candidates = cat_to_cids[p_tag] * 3 + cat_to_cids[s_tag] * 2 + list(range(1, 301))
        for _ in range(n_follow):
            cid = random.choice(candidates)
            if cid not in user_follows[uid]:
                user_follows[uid].add(cid)
                follows.add((uid, cid, random_ts(120)))
    cur.executemany(
        "INSERT INTO follow_edges(user_id, creator_id, followed_at) VALUES (?, ?, ?)",
        list(follows),
    )


    interactions = []
    event_types = ["click", "watch_finish", "like", "coin", "follow"]
    event_weights = [45, 25, 18, 7, 5]
    for uid, p_tag, s_tag, act, _ in users:
        n_events = random.randint(15, 20 + act * 8)
        pool = list(user_follows[uid]) * 2 + cat_to_cids[p_tag] + cat_to_cids[s_tag]
        for _ in range(n_events):
            cid = random.choice(pool)
            ev = random.choices(event_types, weights=event_weights)[0]
            ratio = round(random.uniform(0.75, 1.0), 2) if ev in ("watch_finish", "like", "coin") else round(random.uniform(0.1, 0.7), 2)
            interactions.append((uid, cid, ev, ratio, random_ts(30)))
    cur.executemany(
        "INSERT INTO interaction_logs(user_id, creator_id, event_type, watch_ratio, created_at) VALUES (?, ?, ?, ?, ?)",
        interactions,
    )


    exposures = []
    sources = ["graph", "tag", "hot", "cold_start"]
    reasons = {
        "graph": "你关注的UP主也在关注Ta",
        "tag": "你常看该分区的高互动UP主",
        "hot": "近期人气飙升UP主",
        "cold_start": "潜力新锐UP主推荐",
    }
    for req_idx in range(1, 601):
        uid = random.randint(1, 500)
        ab_group = "control" if uid % 2 == 0 else "treatment"
        trace_id = f"tr_{req_idx:06d}"
        ts = random_ts(7)
        for pos in range(1, 7):
            src = random.choices(sources, weights=[30, 35, 25, 10] if ab_group == "treatment" else [25, 35, 35, 5])[0]
            cid = random.randint(1, 300)

            if cid in user_follows[uid] and random.random() > 0.01:
                cid = random.randint(1, 300)
            base_ctr = 0.14 if ab_group == "treatment" else 0.11
            if src == "graph":
                base_ctr += 0.04
            clicked = 1 if random.random() < base_ctr else 0
            followed = 1 if (clicked and random.random() < (0.26 if ab_group == "treatment" else 0.20)) else 0
            exposures.append((trace_id, uid, cid, ab_group, src, src, pos, reasons[src], clicked, followed, ts))
    cur.executemany(
        """INSERT INTO exposure_logs(
            trace_id, user_id, creator_id, ab_group, recall_source, hit_sources,
            rank_position, reason_text, is_clicked, is_followed, created_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
        exposures,
    )

    conn.commit()
    print(f"[OK] 数据库已生成: {DB_PATH}")
    for tbl in ["users", "creators", "follow_edges", "interaction_logs", "exposure_logs"]:
        cnt = cur.execute(f"SELECT COUNT(*) FROM {tbl}").fetchone()[0]
        print(f"  - {tbl:18s}: {cnt} rows")
    conn.close()


if __name__ == "__main__":
    main()
