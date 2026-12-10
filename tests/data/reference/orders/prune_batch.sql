WITH obsolete AS (
    SELECT id FROM orders WHERE status = $1 ORDER BY id LIMIT $2
)
DELETE FROM orders AS o USING obsolete WHERE o.id = obsolete.id;
