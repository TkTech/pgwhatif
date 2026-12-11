INSERT INTO accounts (region, account, label) VALUES (1, 'a', 'new')
ON CONFLICT (region, account) DO UPDATE
SET label = (SELECT label FROM accounts WHERE region = excluded.region LIMIT 1)
RETURNING (SELECT count(*) FROM accounts a WHERE a.region = accounts.region);
