MERGE INTO merge_target t
USING merge_source s ON t.id = s.id
WHEN MATCHED THEN UPDATE
    SET v = (SELECT max(x.v) FROM merge_source x WHERE x.id = t.id);
