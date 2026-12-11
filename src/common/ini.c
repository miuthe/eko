#include "ini.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define SECTION_MAX 32

static char *trim(char *s)
{
    char *end;

    while (isspace((unsigned char)*s)) {
        s++;
    }
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = '\0';
    return s;
}

/* section holds SECTION_MAX bytes and is updated by "[name]" lines. */
static int parse_line(char *section, char *line, ini_fn fn, void *ctx)
{
    char  *s = trim(line);
    char  *eq;
    size_t n = strlen(s);

    if (n == 0 || *s == '#' || *s == ';') {
        return 0;
    }
    if (*s == '[') {
        if (n < 3 || s[n - 1] != ']' || n - 2 >= SECTION_MAX) {
            return -1;
        }
        memcpy(section, s + 1, n - 2);
        section[n - 2] = '\0';
        return 0;
    }
    eq = strchr(s, '=');
    if (eq == NULL) {
        return -1;
    }
    *eq = '\0';
    return fn(ctx, section, trim(s), trim(eq + 1));
}

int ini_parse(const char *file, ini_fn fn, void *ctx)
{
    char  line[256];
    char  section[SECTION_MAX] = "";
    int   lineno = 0;
    int   rc = 0;
    FILE *fp = fopen(file, "r");

    if (fp == NULL) {
        perror(file);
        return -1;
    }
    while (rc == 0 && fgets(line, sizeof(line), fp) != NULL) {
        lineno++;
        rc = parse_line(section, line, fn, ctx);
    }
    (void)fclose(fp);
    if (rc != 0) {
        (void)fprintf(stderr, "%s:%d: invalid setting\n", file, lineno);
        return -1;
    }
    return 0;
}
