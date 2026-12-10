SELECT invoices.memo
FROM invoices
JOIN accounts USING (region, account);
