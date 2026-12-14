SELECT
    ab_group,
    COUNT(DISTINCT user_id) AS unique_users,
    COUNT(*) AS exposures,
    ROUND(100.0 * AVG(is_clicked), 2) AS ctr_pct,
    ROUND(100.0 * AVG(is_followed), 2) AS follow_rate_pct,
    ROUND(100.0 * SUM(is_followed) / NULLIF(SUM(is_clicked), 0), 2) AS click_to_follow_pct
FROM exposure_logs
GROUP BY ab_group;

SELECT
    ab_group,
    hit_sources,
    COUNT(*) AS exposures,
    ROUND(100.0 * AVG(is_clicked), 2) AS ctr_pct,
    ROUND(100.0 * AVG(is_followed), 2) AS follow_rate_pct
FROM exposure_logs
GROUP BY ab_group, hit_sources
ORDER BY ab_group, exposures DESC;

SELECT
    SUM(CASE WHEN e.created_at > f.followed_at THEN 1 ELSE 0 END) AS strict_already_followed_leaks,
    SUM(CASE WHEN e.created_at = f.followed_at THEN 1 ELSE 0 END) AS same_second_ambiguous_follows,
    SUM(CASE WHEN e.created_at < f.followed_at THEN 1 ELSE 0 END) AS followed_after_exposure_valid
FROM exposure_logs e
JOIN follow_edges f
  ON e.user_id = f.user_id AND e.creator_id = f.creator_id;

SELECT
    COUNT(*) AS leaked_exposures,
    COUNT(DISTINCT e.creator_id) AS leaked_creators
FROM exposure_logs e
JOIN creators c ON e.creator_id = c.creator_id
WHERE c.status = 0;

SELECT
    COUNT(*) AS total_rows,
    COUNT(DISTINCT user_id || '_' || creator_id) AS unique_user_creator_pairs,
    COUNT(*) - COUNT(DISTINCT user_id || '_' || creator_id) AS duplicate_exposures
FROM exposure_logs;

WITH creator_stats AS (
    SELECT
        c.category,
        c.creator_id,
        c.name,
        COUNT(*) AS exposures,
        ROUND(100.0 * AVG(e.is_clicked), 2) AS ctr_pct
    FROM exposure_logs e
    JOIN creators c ON e.creator_id = c.creator_id
    GROUP BY c.category, c.creator_id, c.name
    HAVING COUNT(*) >= 10
),
ranked AS (
    SELECT
        *,
        ROW_NUMBER() OVER (PARTITION BY category ORDER BY ctr_pct DESC, exposures DESC) AS rn
    FROM creator_stats
)
SELECT category, rn, creator_id, name, exposures, ctr_pct
FROM ranked
WHERE rn <= 2
ORDER BY category, rn;
