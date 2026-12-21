#include "postgres.h"
#include "pgtime.h"
#include "catalog/namespace.h"
#include "catalog/pg_namespace_d.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "optimizer/cost.h"
#include "utils/varlena.h"

typedef enum SettingType { SETTING_BOOL, SETTING_INTEGER, SETTING_REAL } SettingType;
typedef struct Setting {
    const char *name;
    void *variable;
    SettingType type;
    int unit_flags;
    double boot, min, max;
} Setting;
#include "planner_settings.inc"

static void apply(const Setting *s, const char *text)
{
    double v = s->boot;
    if (text) {
        bool b;
        int i;
        bool ok;
        switch (s->type) {
        case SETTING_BOOL:
            ok = parse_bool(text, &b);
            if (ok)
                v = b;
            break;
        case SETTING_INTEGER:
            ok = parse_int(text, &i, s->unit_flags, NULL);
            if (ok)
                v = i;
            break;
        default:
            ok = parse_real(text, &v, s->unit_flags, NULL);
            break;
        }
        if (!ok || !(v >= s->min && v <= s->max))
            elog(ERROR, "invalid value for %s: %s", s->name, text);
    }
    switch (s->type) {
    case SETTING_BOOL:
        *(bool *)s->variable = v != 0;
        break;
    case SETTING_INTEGER:
        *(int *)s->variable = (int)v;
        break;
    case SETTING_REAL:
        *(double *)s->variable = v;
        break;
    }
}

List *pgwhatif_parse_search_path(const char *path)
{
    List *names = NIL;
    ListCell *lc;
    if (!SplitIdentifierString(pstrdup(path), ',', &names))
        elog(ERROR, "invalid search_path");
    foreach (lc, names)
        if (!strcmp(lfirst(lc), "$user"))
            elog(ERROR, "search_path contains $user; supply the executing session's resolved "
                        "search_path");
    return names;
}

/* A supplied effective path already excludes schemas inaccessible to the session. */
List *pgwhatif_search_path(JsonbContainer *snapshot)
{
    if (!pgwhatif_field(snapshot, "search_path")) {
        JsonbValue *settings = pgwhatif_field(snapshot, "settings");
        return pgwhatif_parse_search_path(
            settings ? pgwhatif_string_field(pgwhatif_object(settings), "search_path", "public")
                     : "public");
    }
    List *names = NIL;
    ListCell *lc;
    foreach (lc, pgwhatif_items(snapshot, "search_path"))
        names = lappend(names, pgwhatif_string_value(lfirst(lc)));
    return names;
}

void pgwhatif_settings(JsonbContainer *snapshot)
{
    JsonbValue *values = pgwhatif_field(snapshot, "settings");
    List *names;
    List *path = NIL;
    ListCell *lc;
    size_t i;
    for (i = 0; i < lengthof(settings); i++)
        apply(&settings[i], NULL);
    constraint_exclusion = CONSTRAINT_EXCLUSION_PARTITION;
    if (values) {
        JsonbIterator *iter = JsonbIteratorInit(pgwhatif_object(values));
        JsonbValue value;
        JsonbIteratorToken token;
        while ((token = JsonbIteratorNext(&iter, &value, true)) != WJB_DONE) {
            char *name, *v;
            if (token != WJB_KEY)
                continue;
            name = pgwhatif_string_value(&value);
            JsonbIteratorNext(&iter, &value, true);
            v = pgwhatif_string_value(&value);
            if (!strcmp(name, "constraint_exclusion")) {
                bool enabled;
                if (!pg_strcasecmp(v, "partition"))
                    constraint_exclusion = CONSTRAINT_EXCLUSION_PARTITION;
                else if (parse_bool(v, &enabled))
                    constraint_exclusion =
                        enabled ? CONSTRAINT_EXCLUSION_ON : CONSTRAINT_EXCLUSION_OFF;
                else
                    elog(ERROR, "invalid value for constraint_exclusion: %s", v);
                continue;
            }
            if (!strcmp(name, "TimeZone") || !strcmp(name, "DateStyle") ||
                !strcmp(name, "IntervalStyle") || !strcmp(name, "timezone_abbreviations"))
                continue; /* Applied before interpreting time-dependent catalog expressions. */
            if (!strcmp(name, "search_path"))
                continue;
            for (i = 0; i < lengthof(settings); i++)
                if (!strcmp(name, settings[i].name))
                    break;
            if (i == lengthof(settings)) {
                if (strncmp(name, "enable_", 7))
                    elog(ERROR, "unsupported planner setting: %s", name);
                pgwhatif_warning(psprintf("%s is unavailable in PostgreSQL %s.", name, PG_VERSION));
            } else
                apply(&settings[i], v);
        }
    }
    names = pgwhatif_search_path(snapshot);
    foreach (lc, names) {
        const char *name = lfirst(lc);
        Oid oid = get_namespace_oid(name, true);
        if (OidIsValid(oid))
            path = list_append_unique_oid(path, oid);
    }
    if (!list_member_oid(path, PG_CATALOG_NAMESPACE))
        path = lcons_oid(PG_CATALOG_NAMESPACE, path);
    pgwhatif_set_namespace_path(path);
}
