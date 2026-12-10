WITH recent AS MATERIALIZED (
    SELECT id, status
    FROM orders
    ORDER BY id DESC
    LIMIT $1
)
SELECT status, count(*)
FROM recent
GROUP BY status
ORDER BY count(*) DESC;
