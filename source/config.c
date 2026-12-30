#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "util.h"

void config_defaults(Config *c) {
    memset(c, 0, sizeof *c);
    c->to_sd = true;
    c->verify = true;
    c->tls_verify = false;
}

// Splits "key = value" in place, trimming blanks. Returns false for
// comments, blank lines and anything without '='.
static bool split_line(char *line, char **key, char **value) {
    char *eq = strchr(line, '=');
    while (*line && isspace((unsigned char)*line)) line++;
    if (!eq || *line == '#' || *line == ';') return false;
    *eq = 0;
    char *k_end = eq;
    while (k_end > line && isspace((unsigned char)k_end[-1])) *--k_end = 0;
    char *v = eq + 1;
    while (*v && isspace((unsigned char)*v)) v++;
    char *v_end = v + strlen(v);
    while (v_end > v && isspace((unsigned char)v_end[-1])) *--v_end = 0;
    *key = line;
    *value = v;
    return *line != 0;
}

static bool truthy(const char *v) {
    return !strcasecmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcasecmp(v, "on");
}

void config_load(Config *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024], *key, *value;
    while (fgets(line, sizeof line, f)) {
        if (!split_line(line, &key, &value)) continue;
        if (!strcasecmp(key, "url")) str_copy(c->url, sizeof c->url, value);
        else if (!strcasecmp(key, "token")) str_copy(c->token, sizeof c->token, value);
        else if (!strcasecmp(key, "storage")) c->to_sd = strcasecmp(value, "nand") != 0;
        else if (!strcasecmp(key, "verify")) c->verify = truthy(value);
        else if (!strcasecmp(key, "tls_verify")) c->tls_verify = truthy(value);
    }
    fclose(f);
}

bool config_save(const Config *c, const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f,
            "# NX Shelf settings\n"
            "# url: your library. Either an index (for NSP Indexer: http://<server>:<port>/index.php?tinfoil)\n"
            "#      or a plain web folder listing (http://<server>/games/).\n"
            "url=%s\n"
            "# token: the access token, if the library asks for one (NSP Indexer: nsp_...).\n"
            "#        Whoever can read this file can use the token, so keep the file to yourself.\n"
            "token=%s\n"
            "# storage: sd or nand\n"
            "storage=%s\n"
            "# verify: check every file against its checksum before it is registered\n"
            "verify=%d\n"
            "# tls_verify: validate HTTPS certificates (leave 0 for self-signed home servers)\n"
            "tls_verify=%d\n",
            c->url, c->token, c->to_sd ? "sd" : "nand", c->verify ? 1 : 0, c->tls_verify ? 1 : 0);
    return fclose(f) == 0;
}

bool keys_load_header_key(const char *path, uint8_t out[32]) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[1024], *key, *value;
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) {
        if (!split_line(line, &key, &value)) continue;
        found = !strcasecmp(key, "header_key") && strlen(value) == 64 && hex_decode(value, out, 32);
    }
    fclose(f);
    return found;
}
