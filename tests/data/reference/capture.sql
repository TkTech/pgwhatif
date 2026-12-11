SELECT json_build_object(
    'name', c.relname,
    'rows', c.reltuples,
    'pages', pg_relation_size(c.oid) / current_setting('block_size')::integer,
    'catalog_tuples', c.reltuples,
    'catalog_pages', c.relpages,
    'all_visible_pages', c.relallvisible,
    'columns', (
        SELECT json_agg(
            json_build_object(
                'name', a.attname,
                'type', format_type(a.atttypid, a.atttypmod),
                'nullable', NOT a.attnotnull,
                'n_distinct', s.n_distinct,
                'null_frac', s.null_frac,
                'avg_width', s.avg_width,
                'correlation', s.correlation
            ) ORDER BY a.attnum
        )
        FROM pg_attribute AS a
        LEFT JOIN pg_stats AS s ON s.schemaname = n.nspname AND s.tablename = c.relname
            AND s.attname = a.attname AND NOT s.inherited
        WHERE a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped
    ),
    'indexes', coalesce((
        SELECT json_agg(json_build_object(
            'name', idx.relname,
            'definition', pg_get_indexdef(idx.oid),
            'expression_stats', (
                SELECT json_agg(json_build_object(
                    'position', a.attnum, 'n_distinct', s.n_distinct, 'avg_width', s.avg_width,
                    'null_frac', s.null_frac, 'correlation', s.correlation
                ) ORDER BY a.attnum)
                FROM pg_attribute a JOIN pg_stats s ON s.schemaname = n.nspname
                    AND s.tablename = idx.relname AND s.attname = a.attname AND NOT s.inherited
                WHERE a.attrelid = idx.oid AND a.attnum > 0 AND i.indkey[a.attnum - 1] = 0
            ),
            'primary', i.indisprimary,
            'immediate', i.indimmediate,
            'rows', nullif(idx.reltuples, -1),
            'pages', pg_relation_size(idx.oid) / current_setting('block_size')::integer,
            'tree_height', CASE WHEN am.amname = 'btree'
                THEN (bt_metap(idx.oid::regclass::text)).fastlevel END
        ) ORDER BY idx.relname)
        FROM pg_index AS i
        JOIN pg_class AS idx ON idx.oid = i.indexrelid
        JOIN pg_am AS am ON am.oid = idx.relam
        WHERE i.indrelid = c.oid
    ), '[]'),
    'foreign_keys', coalesce((
        SELECT json_agg(json_build_object(
            'name', fk.conname,
            'columns', keys.columns,
            'ref_schema', refns.nspname,
            'ref_relation', ref.relname,
            'ref_columns', keys.ref_columns
        ) ORDER BY fk.conname)
        FROM pg_constraint AS fk
        JOIN pg_class AS ref ON ref.oid = fk.confrelid
        JOIN pg_namespace AS refns ON refns.oid = ref.relnamespace
        CROSS JOIN LATERAL (
            SELECT array_agg(a.attname ORDER BY k.pos) AS columns,
                   array_agg(b.attname ORDER BY k.pos) AS ref_columns
            FROM unnest(fk.conkey, fk.confkey) WITH ORDINALITY AS k(src, dst, pos)
            JOIN pg_attribute AS a ON a.attrelid = fk.conrelid AND a.attnum = k.src
            JOIN pg_attribute AS b ON b.attrelid = fk.confrelid AND b.attnum = k.dst
        ) AS keys
        WHERE fk.conrelid = c.oid AND fk.contype = 'f'
    ), '[]')
) AS snapshot
FROM pg_class AS c
JOIN pg_namespace AS n ON n.oid = c.relnamespace
WHERE n.nspname = 'public' AND c.relkind = 'r'
ORDER BY c.relname;
