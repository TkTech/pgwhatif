#ifndef PGWHATIF_RUNTIME_H
#define PGWHATIF_RUNTIME_H

void pgwhatif_fail_service(const char *name);
void pgwhatif_checkpoint(void);
void pgwhatif_globals(int restore);
char *pgwhatif_compute(const char *input);

#endif
