SELECT * FROM jsonb_to_recordset('[{"id": 1}]'::jsonb) AS r(id integer, label text);
