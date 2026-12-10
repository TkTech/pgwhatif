INSERT INTO orders (id, status)
SELECT * FROM unnest($1::int[], $2::int[]);
