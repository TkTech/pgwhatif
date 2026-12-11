#ifndef PGWHATIF_TIMEZONE_INPUT_H
#define PGWHATIF_TIMEZONE_INPUT_H
#include "pgtime.h"

extern void pgwhatif_require_date_order(void);
typedef struct SnapshotDisplay {
    pg_tz *zone;
    int date_style;
    int interval_style;
} SnapshotDisplay;

extern SnapshotDisplay pgwhatif_begin_display(bool canonical);
extern void pgwhatif_end_display(SnapshotDisplay saved);
extern void pgwhatif_check_date_output(int style);
extern void pgwhatif_check_zone_token(const char *token, bool abbreviation_table);
extern int pgwhatif_read_timezone(const char *name, char *canonical, char *buffer, size_t capacity);
extern void pgwhatif_check_timezone(const pg_tz *tz);
#endif
