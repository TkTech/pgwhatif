CREATE TABLE durations (k interval) PARTITION BY RANGE (k);
CREATE TABLE shorter PARTITION OF durations FOR VALUES FROM (MINVALUE) TO (INTERVAL '-1 day');
CREATE TABLE longer PARTITION OF durations FOR VALUES FROM (INTERVAL '-1 day') TO (MAXVALUE);

CREATE TABLE activity_days (d date, v int) PARTITION BY RANGE (d);
CREATE TABLE past_days PARTITION OF activity_days FOR VALUES FROM (MINVALUE) TO ('2000-01-01');
CREATE TABLE recent_days PARTITION OF activity_days FOR VALUES FROM ('2001-01-01') TO (MAXVALUE);

CREATE TABLE public.priority (id int);
CREATE TABLE alternate.priority (other int);

CREATE TABLE interval_labels (label text) PARTITION BY RANGE (label);
CREATE TABLE numeric_labels PARTITION OF interval_labels FOR VALUES FROM (MINVALUE) TO ('2');
CREATE TABLE other_labels PARTITION OF interval_labels FOR VALUES FROM ('2') TO (MAXVALUE);

CREATE TABLE merge_target (id int, v int);
CREATE TABLE merge_source (id int, v int);

CREATE TABLE twins (id int);
CREATE TABLE _twins (label text);
