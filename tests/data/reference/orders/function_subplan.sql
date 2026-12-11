SELECT id, n
FROM orders AS o
CROSS JOIN LATERAL generate_series(
    1, (SELECT max(status) FROM orders WHERE id = o.id)
) AS series(n);
