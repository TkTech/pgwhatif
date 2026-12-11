SELECT t.id,
       sum(t.v) FILTER (WHERE t.v >= (
           SELECT min(s.v) FROM merge_source s WHERE s.id = t.id
       )) OVER (PARTITION BY t.id ORDER BY t.v) AS running_total
FROM merge_target t;
