UPDATE activity_days SET v = 1 WHERE d = CURRENT_DATE
RETURNING (SELECT max(id) FROM public.priority WHERE id = activity_days.v);
