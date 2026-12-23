#include "swapmaid.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

void config_defaults(struct config *config) {
    config->min_swap = (struct amount){false, 4 * GIB};
    config->max_ram = (struct amount){true, 50};
    config->reserve = (struct amount){true, 10};
    config->settle = 60;
    config->interval = 10;
}

static char *trim(char *text) {
    char *end;

    while (isspace((unsigned char)*text))
        text++;
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1]))
        end--;
    *end = '\0';
    return text;
}

/* "50%", "4G", "512M", "1.5G", "0". Units are powers of 1024; "GB" and "GiB" mean the same. */
bool parse_amount(const char *text, struct amount *out) {
    static const struct {
        const char *name;
        uint64_t factor;
    } units[] = {
        {"B", 1},     {"K", 1024}, {"KB", 1024},     {"KiB", 1024},     {"M", MIB},        {"MB", MIB},
        {"MiB", MIB}, {"G", GIB},  {"GB", GIB},      {"GiB", GIB},      {"T", 1024 * GIB}, {"TB", 1024 * GIB},
        {"TiB", 1024 * GIB},
    };
    uint64_t whole = 0, thousandths = 0, scale = 100;
    bool digits = false, fraction = false;

    while (isspace((unsigned char)*text))
        text++;
    for (; isdigit((unsigned char)*text); text++) {
        if (whole > (UINT64_MAX - 9) / 10)
            return false;
        whole = whole * 10 + (uint64_t)(*text - '0');
        digits = true;
    }
    if (*text == '.') {
        fraction = true;
        for (text++; isdigit((unsigned char)*text); text++) {
            thousandths += (uint64_t)(*text - '0') * scale;
            scale /= 10;
            digits = true;
        }
    }
    if (!digits)
        return false;
    while (isspace((unsigned char)*text))
        text++;

    if (strcmp(text, "%") == 0) {
        if (fraction || whole > 100)
            return false;
        *out = (struct amount){true, whole};
        return true;
    }
    if (*text == '\0') {
        /* A bare number is too easy to get wrong by a factor of a billion. */
        if (whole != 0 || thousandths != 0)
            return false;
        *out = (struct amount){false, 0};
        return true;
    }
    for (size_t i = 0; i < sizeof units / sizeof units[0]; i++) {
        if (strcasecmp(text, units[i].name) != 0)
            continue;
        if (whole > UINT64_MAX / units[i].factor - 1)
            return false;
        *out = (struct amount){false, whole * units[i].factor + thousandths * units[i].factor / 1000};
        return true;
    }
    return false;
}

/* "60", "60s", "2m", "1h". */
bool parse_duration(const char *text, unsigned *out) {
    uint64_t value = 0, factor = 1;
    bool digits = false;

    while (isspace((unsigned char)*text))
        text++;
    for (; isdigit((unsigned char)*text); text++) {
        value = value * 10 + (uint64_t)(*text - '0');
        if (value > 1000000)
            return false;
        digits = true;
    }
    if (!digits)
        return false;
    while (isspace((unsigned char)*text))
        text++;
    if (strcmp(text, "m") == 0 || strcmp(text, "min") == 0)
        factor = 60;
    else if (strcmp(text, "h") == 0)
        factor = 3600;
    else if (*text != '\0' && strcmp(text, "s") != 0)
        return false;
    value *= factor;
    if (value > 7 * 24 * 3600)
        return false;
    *out = (unsigned)value;
    return true;
}

static const char *set_key(struct config *config, const char *key, const char *value) {
    struct amount amount;
    unsigned seconds;

    if (strcmp(key, "min_swap") == 0) {
        if (!parse_amount(value, &amount))
            return "expected a size like 4G or a percentage of the swap like 50%";
        config->min_swap = amount;
    } else if (strcmp(key, "max_ram") == 0) {
        if (!parse_amount(value, &amount) || amount.value == 0)
            return "expected a percentage of the RAM like 50% or a size like 16G";
        config->max_ram = amount;
    } else if (strcmp(key, "reserve") == 0) {
        if (!parse_amount(value, &amount) || (amount.percent && amount.value > 90))
            return "expected a percentage of the RAM up to 90% or a size like 2G";
        config->reserve = amount;
    } else if (strcmp(key, "settle") == 0) {
        if (!parse_duration(value, &seconds))
            return "expected a time like 60s or 2m";
        config->settle = seconds;
    } else if (strcmp(key, "interval") == 0) {
        if (!parse_duration(value, &seconds) || seconds < 1 || seconds > 3600)
            return "expected a time from 1s to 1h";
        config->interval = seconds;
    } else {
        return "unknown setting";
    }
    return NULL;
}

/* Returns 0, or -1 after saying what is wrong. *config is only changed when the whole file is good. */
int config_load(const char *path, bool required, struct config *config) {
    struct config loaded;
    char line[512];
    int number = 0, errors = 0;
    FILE *file = fopen(path, "re");

    if (!file) {
        if (errno == ENOENT && !required)
            return 0;
        complain("%s: %s", path, strerror(errno));
        return -1;
    }
    config_defaults(&loaded);
    while (fgets(line, sizeof line, file)) {
        char *key, *value, *hash;
        const char *problem;

        number++;
        if ((hash = strchr(line, '#')))
            *hash = '\0';
        key = trim(line);
        if (*key == '\0')
            continue;
        value = strchr(key, '=');
        if (!value) {
            complain("%s:%d: expected \"setting = value\"", path, number);
            errors++;
            continue;
        }
        *value++ = '\0';
        key = trim(key);
        value = trim(value);
        if ((problem = set_key(&loaded, key, value))) {
            complain("%s:%d: %s: %s", path, number, key, problem);
            errors++;
        }
    }
    fclose(file);
    if (errors)
        return -1;
    *config = loaded;
    return 0;
}
