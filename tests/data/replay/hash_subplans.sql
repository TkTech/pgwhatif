SELECT a.id, b.id
FROM public.priority a JOIN public.priority b
  ON a.id + (SELECT max(other) FROM alternate.priority WHERE other = a.id)
   = b.id + (SELECT min(other) FROM alternate.priority WHERE other = b.id)
 AND a.id <> (SELECT min(other) FROM alternate.priority WHERE other = a.id + b.id);
