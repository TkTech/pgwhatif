SELECT region, account, label, count(*)
FROM accounts
GROUP BY region, account, label;
