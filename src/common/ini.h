/* Minimal INI reader. Portable C11. */
#ifndef EKO_INI_H
#define EKO_INI_H

/* Called for each "key = value" line; a non-zero return rejects the line. */
typedef int (*ini_fn)(void *ctx, const char *section, const char *key,
                      const char *value);

/* Returns 0, or -1 after printing the reason to stderr. */
int ini_parse(const char *file, ini_fn fn, void *ctx);

#endif
