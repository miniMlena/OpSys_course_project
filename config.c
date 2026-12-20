#include "scheduler.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *start;
    const char *current;
} Parser;

static int error(const Parser *p, const char *message)
{
    size_t line = 1;
    size_t column = 1;

    for (const char *s = p->start; s < p->current; ++s) {
        if (*s == '\n') {
            ++line;
            column = 1;
        } else {
            ++column;
        }
    }

    fprintf(stderr, "JSON %zu:%zu: %s\n", line, column, message);
    return -1;
}

static void skip_space(Parser *p)
{
    while (*p->current == ' ' || *p->current == '\t' ||
           *p->current == '\r' || *p->current == '\n') {
        ++p->current;
    }
}

static int take(Parser *p, char symbol)
{
    skip_space(p);
    if (*p->current != symbol) {
        return 0;
    }
    ++p->current;
    return 1;
}

static int read_hex4(Parser *p, unsigned int *value)
{
    *value = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned char c = (unsigned char)*p->current;
        unsigned int digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return error(p, "invalid Unicode escape");
        }
        *value = *value * 16 + digit;
        ++p->current;
    }
    return 0;
}

static int read_string(Parser *p, char *out, size_t size)
{
    if (!take(p, '"')) {
        return error(p, "expected a string");
    }

    size_t n = 0;
    while (*p->current != '"') {
        unsigned char c = (unsigned char)*p->current;
        if (c < 32) {
            return error(p, "unterminated string or control character");
        }
        ++p->current;

        unsigned char bytes[4] = {c, 0, 0, 0};
        size_t length = 1;
        if (c == '\\') {
            char escape = *p->current;
            if (escape == '\0') {
                return error(p, "unfinished escape");
            }
            ++p->current;
            switch (escape) {
                case '"': bytes[0] = '"'; break;
                case '\\': bytes[0] = '\\'; break;
                case '/': bytes[0] = '/'; break;
                case 'b': bytes[0] = '\b'; break;
                case 'f': bytes[0] = '\f'; break;
                case 'n': bytes[0] = '\n'; break;
                case 'r': bytes[0] = '\r'; break;
                case 't': bytes[0] = '\t'; break;
                case 'u': {
                    unsigned int cp;
                    if (read_hex4(p, &cp) < 0) {
                        return -1;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (*p->current != '\\' || p->current[1] != 'u') {
                            return error(p, "missing low surrogate");
                        }
                        p->current += 2;
                        unsigned int low;
                        if (read_hex4(p, &low) < 0) {
                            return -1;
                        }
                        if (low < 0xDC00 || low > 0xDFFF) {
                            return error(p, "invalid low surrogate");
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) +
                             (low - 0xDC00);
                    }
                    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF)) {
                        return error(p, "unsupported Unicode code point");
                    }
                    if (cp <= 0x7F) {
                        bytes[0] = (unsigned char)cp;
                    } else if (cp <= 0x7FF) {
                        length = 2;
                        bytes[0] = (unsigned char)(0xC0 | (cp >> 6));
                        bytes[1] = (unsigned char)(0x80 | (cp & 0x3F));
                    } else if (cp <= 0xFFFF) {
                        length = 3;
                        bytes[0] = (unsigned char)(0xE0 | (cp >> 12));
                        bytes[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                        bytes[2] = (unsigned char)(0x80 | (cp & 0x3F));
                    } else {
                        length = 4;
                        bytes[0] = (unsigned char)(0xF0 | (cp >> 18));
                        bytes[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
                        bytes[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                        bytes[3] = (unsigned char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default:
                    return error(p, "invalid string escape");
            }
        }

        if (n + length >= size) {
            return error(p, "string is too long");
        }
        memcpy(out + n, bytes, length);
        n += length;
    }

    ++p->current;
    out[n] = '\0';
    return 0;
}

static int read_name(Parser *p, char *name)
{
    if (read_string(p, name, NAME_SIZE) < 0) {
        return -1;
    }
    if (name[0] == '\0') {
        return error(p, "empty identifier");
    }
    for (const unsigned char *s = (const unsigned char *)name; *s; ++s) {
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || *s == '_' || *s == '-' ||
              *s == '.')) {
            return error(p, "identifier must contain only A-Z a-z 0-9 _ - .");
        }
    }
    return 0;
}

static int read_positive(Parser *p, int *out)
{
    skip_space(p);
    if (*p->current < '1' || *p->current > '9') {
        return error(p, "expected a positive integer");
    }

    int value = 0;
    while (*p->current >= '0' && *p->current <= '9') {
        value = value * 10 + (*p->current - '0');
        ++p->current;
        if (value > MAX_JOBS) {
            return error(p, "integer exceeds MAX_JOBS (256)");
        }
    }
    *out = value;
    return 0;
}

static int read_dependencies(Parser *p, Job *job)
{
    if (!take(p, '[')) {
        return error(p, "expected dependencies array");
    }
    if (take(p, ']')) {
        return 0;
    }
    do {
        if (job->dependency_count == MAX_JOBS) {
            return error(p, "too many dependencies");
        }
        if (read_name(p, job->dependencies[job->dependency_count]) < 0) {
            return -1;
        }
        ++job->dependency_count;
    } while (take(p, ','));

    if (!take(p, ']')) {
        return error(p, "expected ']' after dependencies");
    }
    return 0;
}

static int read_job(Parser *p, Job *job)
{
    if (!take(p, '{')) {
        return error(p, "expected job object");
    }

    unsigned int seen = 0;
    do {
        char key[NAME_SIZE];
        if (read_string(p, key, sizeof(key)) < 0) {
            return -1;
        }
        if (!take(p, ':')) {
            return error(p, "expected ':'");
        }

        unsigned int bit;
        if (strcmp(key, "id") == 0) {
            bit = 1;
            if (read_name(p, job->id) < 0) {
                return -1;
            }
        } else if (strcmp(key, "command") == 0) {
            bit = 2;
            if (read_string(p, job->command, sizeof(job->command)) < 0) {
                return -1;
            }
            if (job->command[0] == '\0') {
                return error(p, "empty command");
            }
        } else if (strcmp(key, "depends_on") == 0) {
            bit = 4;
            if (seen & bit) {
                return error(p, "duplicate depends_on field");
            }
            if (read_dependencies(p, job) < 0) {
                return -1;
            }
        } else if (strcmp(key, "semaphore") == 0) {
            bit = 8;
            if (read_name(p, job->semaphore) < 0) {
                return -1;
            }
        } else {
            return error(p, "unknown job field");
        }

        if (seen & bit) {
            return error(p, "duplicate job field");
        }
        seen |= bit;
    } while (take(p, ','));

    if (!take(p, '}')) {
        return error(p, "expected '}' after job");
    }
    if ((seen & 3) != 3) {
        return error(p, "job requires id and command");
    }

    job->semaphore_index = -1;
    job->state = PENDING;
    return 0;
}

static int read_jobs(Parser *p, Config *config)
{
    if (!take(p, '[')) {
        return error(p, "expected jobs array");
    }
    if (take(p, ']')) {
        return error(p, "jobs array is empty");
    }
    do {
        if (config->job_count == MAX_JOBS) {
            return error(p, "too many jobs");
        }
        if (read_job(p, &config->jobs[config->job_count]) < 0) {
            return -1;
        }
        ++config->job_count;
    } while (take(p, ','));

    if (!take(p, ']')) {
        return error(p, "expected ']' after jobs");
    }
    return 0;
}

static int read_semaphores(Parser *p, Config *config)
{
    if (!take(p, '{')) {
        return error(p, "expected semaphores object");
    }
    if (take(p, '}')) {
        return 0;
    }
    do {
        if (config->semaphore_count == MAX_SEMAPHORES) {
            return error(p, "too many semaphores");
        }
        Resource *res = &config->semaphores[config->semaphore_count];
        if (read_name(p, res->name) < 0) {
            return -1;
        }
        if (!take(p, ':')) {
            return error(p, "expected ':' after semaphore name");
        }
        int capacity;
        if (read_positive(p, &capacity) < 0) {
            return -1;
        }
        res->capacity = (unsigned int)capacity;

        for (int i = 0; i < config->semaphore_count; ++i) {
            if (strcmp(res->name, config->semaphores[i].name) == 0) {
                return error(p, "duplicate semaphore name");
            }
        }
        ++config->semaphore_count;
    } while (take(p, ','));

    if (!take(p, '}')) {
        return error(p, "expected '}' after semaphores");
    }
    return 0;
}

static int parse_config(const char *text, Config *config)
{
    Parser p = {text, text};
    if (!take(&p, '{')) {
        return error(&p, "expected root object");
    }

    unsigned int seen = 0;
    do {
        char key[NAME_SIZE];
        if (read_string(&p, key, sizeof(key)) < 0) {
            return -1;
        }
        if (!take(&p, ':')) {
            return error(&p, "expected ':'");
        }

        unsigned int bit;
        if (strcmp(key, "max_parallel") == 0) {
            bit = 1;
            if (seen & bit) {
                return error(&p, "duplicate max_parallel");
            }
            if (read_positive(&p, &config->max_parallel) < 0) {
                return -1;
            }
        } else if (strcmp(key, "jobs") == 0) {
            bit = 2;
            if (seen & bit) {
                return error(&p, "duplicate jobs");
            }
            if (read_jobs(&p, config) < 0) {
                return -1;
            }
        } else if (strcmp(key, "semaphores") == 0) {
            bit = 4;
            if (seen & bit) {
                return error(&p, "duplicate semaphores");
            }
            if (read_semaphores(&p, config) < 0) {
                return -1;
            }
        } else {
            return error(&p, "unknown root field");
        }
        seen |= bit;
    } while (take(&p, ','));

    if (!take(&p, '}')) {
        return error(&p, "expected '}' after root object");
    }
    skip_space(&p);
    if (*p.current != '\0') {
        return error(&p, "extra text after root object");
    }
    if ((seen & 3) != 3) {
        return error(&p, "max_parallel and jobs are required");
    }
    return 0;
}

int load_config(const char *path, Config *config)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        perror("fopen");
        return -1;
    }

    int result = -1;
    char *text = malloc(MAX_CONFIG_SIZE + 1U);
    if (text == NULL) {
        perror("malloc");
        goto cleanup;
    }

    size_t length = fread(text, 1, MAX_CONFIG_SIZE + 1U, file);
    if (ferror(file)) {
        perror("fread");
        goto cleanup;
    }
    if (length > MAX_CONFIG_SIZE) {
        fprintf(stderr, "Configuration exceeds 16 MiB\n");
        goto cleanup;
    }
    if (memchr(text, '\0', length) != NULL) {
        fprintf(stderr, "Configuration contains a NUL byte\n");
        goto cleanup;
    }
    text[length] = '\0';
    result = parse_config(text, config);

cleanup:
    free(text);
    if (fclose(file) == EOF) {
        perror("fclose");
        result = -1;
    }
    return result;
}
