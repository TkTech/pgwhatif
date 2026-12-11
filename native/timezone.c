/* The stock tzcode reader consumes TZif bytes without opening a zoneinfo file. */
#include "postgres.h"
#include "timezone_input.h"

typedef struct Zone {
    const char *name;
    const unsigned char *bytes;
    size_t length;
} Zone;
#include "timezone_data.inc"

int pgwhatif_read_timezone(const char *name, char *canonical, char *buffer, size_t capacity)
{
    for (size_t i = 0; i < lengthof(zones); i++) {
        const Zone *zone = &zones[i];
        if (pg_strcasecmp(name, zone->name) != 0)
            continue;
        if (zone->length > capacity)
            return -1;
        memcpy(buffer, zone->bytes, zone->length);
        if (canonical)
            strlcpy(canonical, zone->name, TZ_STRLEN_MAX + 1);
        return zone->length;
    }
    return -1;
}
