SELECT invoices.memo
FROM invoices
JOIN accounts USING (region, account)
WHERE invoices.memo IS NULL;
