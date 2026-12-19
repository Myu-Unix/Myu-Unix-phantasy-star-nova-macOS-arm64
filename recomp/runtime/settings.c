/* The settings file, out/settings.env (settings.h). */
#include "settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

void rt_log(const char *fmt, ...);

#define MAXK 64
static char from_env[MAXK][48];                  /* names the environment set before the file was read */
static int n_env;
static char from_file[MAXK][48];                 /* names this file set (a later duplicate line replaces the value) */
static int n_file;
static int listed(char (*l)[48], int n, const char *name) { for (int i = 0; i < n; i++) if (!strcmp(l[i], name)) return 1; return 0; }

/* one line: "NAME=value" or "export NAME=value"; returns 0 if it is not a NOVA_ assignment. Name and value point into line. */
static int parse(char *line, char **name, char **value) {
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    if (!strncmp(p, "export ", 7)) { p += 7; while (isspace((unsigned char)*p)) p++; }
    if (strncmp(p, "NOVA_", 5)) return 0;
    char *eq = strchr(p, '=');
    if (!eq) return 0;
    *eq = 0;
    char *v = eq + 1;
    while (isspace((unsigned char)*v)) v++;
    char *end = v + strlen(v);
    while (end > v && isspace((unsigned char)end[-1])) *--end = 0;
    if (end > v + 1 && (*v == '"' || *v == '\'') && end[-1] == *v) { end[-1] = 0; v++; }   /* "quoted" */
    for (char *n = eq; n > p && isspace((unsigned char)n[-1]); ) *--n = 0;
    *name = p; *value = v;
    return 1;
}

void settings_load(void) {
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) return;
    char line[1024]; int used = 0, skipped = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *name, *value;
        if (!parse(line, &name, &value)) continue;
        if (getenv(name) && !listed(from_file, n_file, name)) {     /* the environment at launch wins */
            if (n_env < MAXK && !listed(from_env, n_env, name)) snprintf(from_env[n_env++], sizeof from_env[0], "%s", name);
            skipped++;
            continue;
        }
        setenv(name, value, 1);
        if (!listed(from_file, n_file, name)) { if (n_file < MAXK) snprintf(from_file[n_file++], sizeof from_file[0], "%s", name); used++; }
    }
    fclose(f);
    rt_log("settings: %d from %s%s", used, SETTINGS_FILE, skipped ? " (some set in the environment, which wins)" : "");
}

int settings_from_env(const char *name) { return listed(from_env, n_env, name); }

int settings_save(const char *const *names, const char *const *values, int n) {
    /* read the old file, replace the managed lines in place, append the missing ones */
    char *out = 0; size_t len = 0, cap = 0;
    int done[MAXK] = { 0 };
    if (n > MAXK) n = MAXK;
#define APPEND(s) do { size_t k_ = strlen(s); if (len + k_ + 1 > cap) { cap = (len + k_ + 1) * 2; out = realloc(out, cap); } \
                       memcpy(out + len, s, k_); len += k_; out[len] = 0; } while (0)
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (f) {
        char line[1024], copy[1024];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            snprintf(copy, sizeof copy, "%s", line);
            char *name, *value; int k = -1;
            if (parse(copy, &name, &value))
                for (int i = 0; i < n; i++) if (!strcmp(name, names[i])) { k = i; break; }
            if (k >= 0) {
                if (done[k]) continue;           /* a duplicate: drop it */
                done[k] = 1;
                APPEND(names[k]); APPEND("="); APPEND(values[k]); APPEND("\n");
            } else { APPEND(line); APPEND("\n"); }
        }
        fclose(f);
    } else APPEND("# Phantasy Star Nova (recompiled): settings written by the F3 menu. One NOVA_* variable per line;\n"
                  "# a variable set in the environment at launch wins over this file. See start.sh for the list.\n");
    for (int i = 0; i < n; i++)
        if (!done[i]) { APPEND(names[i]); APPEND("="); APPEND(values[i]); APPEND("\n"); }
#undef APPEND
    char tmp[256]; snprintf(tmp, sizeof tmp, "%s.tmp", SETTINGS_FILE);
    f = fopen(tmp, "w");
    if (!f) { free(out); rt_log("settings: cannot write %s", tmp); return -1; }
    int ok = fwrite(out ? out : "", 1, len, f) == len;
    ok &= fclose(f) == 0;
    free(out);
    if (!ok || rename(tmp, SETTINGS_FILE)) { rt_log("settings: cannot write %s", SETTINGS_FILE); return -1; }
    rt_log("settings: saved %d values to %s", n, SETTINGS_FILE);
    return 0;
}
