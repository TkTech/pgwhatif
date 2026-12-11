WITH RECURSIVE frontier(n) AS (
    VALUES (1)
    UNION
    SELECT n + 1 FROM frontier WHERE n < 3
)
SELECT sum(1 / (n - n)) FROM frontier;
