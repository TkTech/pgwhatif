CREATE EXTENSION pageinspect;

CREATE TABLE orders (
    id integer NOT NULL,
    status integer NOT NULL
);

INSERT INTO orders
SELECT i, CASE WHEN i % 100 = 0 THEN 1 ELSE 0 END
FROM generate_series(1, 10000) AS i;

CREATE INDEX orders_id ON orders (id);

VACUUM ANALYZE orders;

CREATE TABLE accounts (
    region integer NOT NULL,
    account varchar(8) NOT NULL,
    label text,
    PRIMARY KEY (region, account)
);

CREATE TABLE invoices (
    region integer NOT NULL,
    account varchar(8) NOT NULL,
    memo text,
    CONSTRAINT account_fk FOREIGN KEY (region, account) REFERENCES accounts
);

INSERT INTO accounts SELECT i, i::text, i::text FROM generate_series(1, 256) AS i;

INSERT INTO invoices
SELECT region, account, CASE WHEN invoice % 4 <> 0 THEN 'paid' END
FROM accounts CROSS JOIN generate_series(1, 8) AS invoice;

VACUUM ANALYZE accounts;

VACUUM ANALYZE invoices;

CREATE TABLE correlated (a integer, b integer);

INSERT INTO correlated SELECT i % 100, i % 100 FROM generate_series(1, 10000) AS i;

CREATE STATISTICS correlated_stats (dependencies, ndistinct) ON a, b FROM correlated;

VACUUM ANALYZE correlated;

CREATE TABLE indexed_measurements (k integer);
INSERT INTO indexed_measurements SELECT generate_series(1, 10000);
CREATE INDEX by_bucket ON indexed_measurements ((k % 10));
VACUUM ANALYZE indexed_measurements;
