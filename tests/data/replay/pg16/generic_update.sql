UPDATE activity_days SET v = 1 WHERE d = $1
RETURNING (SELECT max(id) FROM public.priority WHERE id = activity_days.v);
