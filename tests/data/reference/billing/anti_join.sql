SELECT a.account
FROM accounts AS a
WHERE NOT EXISTS (
    SELECT 1 FROM invoices AS i WHERE (i.region, i.account) = (a.region, a.account)
);
