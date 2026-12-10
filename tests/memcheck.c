/* Replay the same JSON requests as the Python and WASM tests through the public ABI. */
#include "pgwhatif.h"
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    char *line = NULL;
    size_t capacity = 0;
    int status = EXIT_SUCCESS;
    while (getline(&line, &capacity, stdin) >= 0) {
        char *response = pgwhatif_request(line);
        if (!response || fputs(response, stdout) == EOF || putchar(0) == EOF)
            status = EXIT_FAILURE;
        pgwhatif_free(response);
        if (status != EXIT_SUCCESS)
            break;
    }
    free(line);
    return ferror(stdin) || fflush(stdout) == EOF ? EXIT_FAILURE : status;
}
