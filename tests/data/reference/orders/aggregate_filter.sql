SELECT count(*) FILTER (WHERE EXISTS (
    SELECT FROM orders AS other WHERE other.status = o.id
)) FROM orders AS o;
