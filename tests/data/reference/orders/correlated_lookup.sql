SELECT (
    SELECT b.id FROM orders AS b WHERE b.id = a.id LIMIT 1
)
FROM orders AS a;
