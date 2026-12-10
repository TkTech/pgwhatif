INSERT INTO accounts (region, account, label)
VALUES ($1, $2, $3)
ON CONFLICT (region, account) DO UPDATE
SET label = EXCLUDED.label
WHERE accounts.label IS DISTINCT FROM EXCLUDED.label
RETURNING region, account;
