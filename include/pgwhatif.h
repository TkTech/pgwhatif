#ifndef PGWHATIF_H
#define PGWHATIF_H

#ifdef __cplusplus
extern "C" {
#endif
unsigned pgwhatif_abi_version(void);
/* Each call owns its snapshot. Release the returned UTF-8 JSON with pgwhatif_free. */
char *pgwhatif_request(const char *request);
void pgwhatif_free(char *result);
#ifdef __cplusplus
}
#endif
#endif
