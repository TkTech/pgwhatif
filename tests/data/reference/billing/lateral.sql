SELECT a.account, latest.memo
FROM accounts AS a
LEFT JOIN LATERAL (
    SELECT i.memo FROM invoices AS i
    WHERE (i.region, i.account) = (a.region, a.account)
    ORDER BY i.memo LIMIT 1
) AS latest ON true;
