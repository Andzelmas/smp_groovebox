#include "string_funcs.h"
#include "../types.h"
#include <dirent.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t str_hash_fnv1a64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (!s)
        return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool num_used(uint32_t num, const uint32_t *used, size_t used_count) {
    for (size_t i = 0; i < used_count; i++)
        if (used[i] == num)
            return true;
    return false;
}

uint32_t str_numbered_name(char *out, size_t cap, const char *name,
                           uint32_t num, const uint32_t *used,
                           size_t used_count, size_t *name_at) {
    if (num == 0 || num_used(num, used, used_count))
        for (num = 1; num_used(num, used, used_count); num++)
            ;
    size_t at = 0;
    if (out && cap > 0) {
        int len = num > 1 ? snprintf(out, cap, "%u ", (unsigned)num) : 0;
        at = len > 0 ? (size_t)len : 0;
        if (at >= cap)
            at = cap - 1;
        snprintf(out + at, cap - at, "%s", name ? name : "");
    }
    if (name_at)
        *name_at = at;
    return num;
}


size_t str_utf8_copy(char *out, size_t cap, const char *src, size_t len) {
    if (!out || cap == 0)
        return 0;
    if (!src)
        len = 0;
    if (len >= cap) {
        len = cap - 1;
        // src[len] is the first byte left out - a continuation byte there
        // belongs to a character that started inside the copy
        while (len > 0 && ((unsigned char)src[len] & 0xC0) == 0x80)
            len--;
    }
    if (len > 0)
        memcpy(out, src, len);
    out[len] = '\0';
    return len;
}

size_t str_utf8_len(const unsigned char *p, const unsigned char *end) {
    size_t avail = (size_t)(end - p);
    unsigned char c = p[0];
    size_t len;
    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF)
        len = 2;
    else if (c >= 0xE0 && c <= 0xEF)
        len = 3;
    else if (c >= 0xF0 && c <= 0xF4)
        len = 4;
    else
        return 0;
    if (avail < len)
        return 0;
    for (size_t i = 1; i < len; i++)
        if ((p[i] & 0xC0) != 0x80)
            return 0;
    // overlong, a surrogate, above U+10FFFF
    if ((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] >= 0xA0) ||
        (c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] >= 0x90))
        return 0;
    return len;
}

bool str_utf8_valid(const char *s, size_t len) {
    const unsigned char *p = (const unsigned char *)s, *end = p + len;
    while (p < end) {
        size_t k = str_utf8_len(p, end);
        if (!k)
            return false;
        p += k;
    }
    return true;
}

bool str_name_valid(const char *s, size_t max) {
    if (!s)
        return false;
    size_t len = strlen(s);
    if (len == 0 || len > max)
        return false;
    const unsigned char *p = (const unsigned char *)s, *end = p + len;
    while (p < end) {
        size_t k = str_utf8_len(p, end);
        if (!k)
            return false;
        if (k == 1 && (p[0] < 0x20 || p[0] == 0x7F || p[0] == '/'))
            return false;
        // U+0080 - U+009F, the C1 controls
        if (k == 2 && p[0] == 0xC2 && p[1] < 0xA0)
            return false;
        p += k;
    }
    return true;
}

bool str_segment_next(const char *s, char sep, size_t *pos, const char **seg,
                      size_t *len) {
    if (!s || !pos)
        return false;
    size_t i = *pos;
    while (s[i] != '\0' && s[i] == sep)
        i++;
    size_t start = i;
    while (s[i] != '\0' && s[i] != sep)
        i++;
    *pos = s[i] != '\0' ? i + 1 : i;
    if (i == start)
        return false;
    *seg = s + start;
    *len = i - start;
    return true;
}

int str_segments_tidy(char *out, size_t cap, const char *s, char sep) {
    if (!out || cap == 0)
        return -1;
    size_t n = 0;
    size_t pos = 0;
    const char *seg;
    size_t len;
    while (str_segment_next(s, sep, &pos, &seg, &len)) {
        size_t need = (n > 0) + len;
        if (n + need >= cap)
            return -1;
        if (n > 0)
            out[n++] = sep;
        memcpy(out + n, seg, len);
        n += len;
    }
    out[n] = '\0';
    return 0;
}

void str_combine_str_int(char **string_in, int num) {
    char *ret_string = NULL;
    if (!(*string_in))
        return;
    unsigned int stringlen = strlen(*string_in) + 1;
    ret_string = (char *)malloc(sizeof(char) * (stringlen));
    if (!ret_string)
        return;

    strcpy(ret_string, *string_in);
    char num_string[20];
    snprintf(num_string, 20, "_%.2d", num);
    stringlen += strlen(num_string) + 1;

    ret_string = realloc(ret_string, sizeof(char) * (stringlen));
    if (!ret_string)
        return;

    strcat(ret_string, num_string);
    if (ret_string) {
        free(*string_in);
        *string_in = ret_string;
    }
}

void str_combine_str_str(char **string_A, const char *string_B) {
    char *ret_string = NULL;
    if (!(*string_A) || !string_B)
        return;
    unsigned int stringlen = strlen(*string_A) + 1;
    ret_string = (char *)malloc(sizeof(char) * (stringlen));
    if (!ret_string)
        return;

    strcpy(ret_string, *string_A);

    stringlen += strlen(string_B) + 2;
    ret_string = realloc(ret_string, sizeof(char) * (stringlen));
    if (!ret_string)
        return;
    strcat(ret_string, "_");

    strcat(ret_string, string_B);

    if (ret_string) {
        free(*string_A);
        *string_A = ret_string;
    }
}

char *str_find_value_from_name(const char *attrib_names[],
                               const char *attrib_values[],
                               const char *find_name, int attrib_size) {
    char *ret_value = NULL;
    if (attrib_names == NULL || attrib_values == NULL)
        return ret_value;
    for (int i = 0; i < attrib_size; i++) {
        const char *cur_string = attrib_names[i];
        if (!cur_string)
            continue;
        const char *cur_value = attrib_values[i];
        if (!cur_value)
            continue;
        if (strcmp(cur_string, find_name) == 0) {
            ret_value = (char *)malloc((strlen(cur_value) + 1) * sizeof(char));
            if (!ret_value)
                return NULL;
            ret_value = strcpy(ret_value, cur_value);
            return ret_value;
        }
    }

    return ret_value;
}

unsigned int str_find_value_to_hex(const char *attrib_names[],
                                   const char *attrib_values[],
                                   const char *find_name, int attrib_size) {
    unsigned int ret_val = 0;
    char *from_string = NULL;
    from_string = str_find_value_from_name(attrib_names, attrib_values,
                                           find_name, attrib_size);
    if (!from_string)
        goto clean;
    ret_val = strtol(from_string, NULL, 16);
    free(from_string);

clean:
    return ret_val;
}

int str_find_value_to_int(const char *attrib_names[],
                          const char *attrib_values[], const char *find_name,
                          int attrib_size) {
    int ret_val = -1;
    char *from_string = NULL;
    from_string = str_find_value_from_name(attrib_names, attrib_values,
                                           find_name, attrib_size);
    if (!from_string)
        goto clean;
    ret_val = strtol(from_string, NULL, 10);
    free(from_string);

clean:
    return ret_val;
}

float str_find_value_to_float(const char *attrib_names[],
                              const char *attrib_values[],
                              const char *find_name, int attrib_size) {
    float ret_val = -1;
    char *from_string = NULL;
    from_string = str_find_value_from_name(attrib_names, attrib_values,
                                           find_name, attrib_size);
    if (!from_string)
        goto clean;
    ret_val = strtof(from_string, NULL);
    free(from_string);

clean:
    return ret_val;
}

char *str_return_file_from_path(const char *full_path) {
    if (!full_path)
        return NULL;
    char *ret_string = NULL;

    char temp_string[strlen(full_path) + 1];
    strcpy(temp_string, full_path);

    char *last = NULL;
    char *tok = NULL;
    tok = strtok(temp_string, "/");
    if (!tok)
        return NULL;

    while (tok) {
        last = tok;
        tok = strtok(NULL, "/");
    }
    if (last) {
        ret_string = (char *)malloc(sizeof(char) * (strlen(last) + 1));
        if (!ret_string)
            return NULL;
        strcpy(ret_string, last);
    }

    return ret_string;
}

int str_split_string_delim(const char *in_string, const char *delim,
                           char *before_delim, char *after_delim,
                           unsigned int return_char_sizes) {

    if (!in_string)
        return -1;
    if(return_char_sizes == 0)
        return -1;
    const char *delim_string = strstr(in_string, delim);
    if (!delim_string)
        return -1;

    unsigned int before_end = strlen(in_string) - strlen(delim_string);
    if (before_end >= return_char_sizes)
        before_end = return_char_sizes - 1;
    before_delim[before_end] = '\0';
    snprintf(before_delim, return_char_sizes, "%s", in_string);

    int after_size = strlen(in_string) - before_end - strlen(delim);
    if (after_size <= 0)
        after_delim[0] = '\0';
    else
        snprintf(after_delim, return_char_sizes, "%s",
                 delim_string + strlen(delim));

    return 1;
}

int str_append_to_string(char **append_string, const char *in_string, ...) {
    if (!in_string)
        return -1;
    if (!append_string)
        return -1;
    char buffer[4096];
    va_list args;
    va_start(args, in_string);
    int ret = vsnprintf(buffer, sizeof(buffer), in_string, args);
    va_end(args);
    if (ret < 0)
        return -1;
    char *temp_string = NULL;
    if (!(*append_string)) {
        temp_string = (char *)malloc(sizeof(char) * (ret + 1));
        if (!temp_string)
            return -1;
        *append_string = temp_string;
        strcpy(*append_string, buffer);
    } else if (*append_string) {
        temp_string = realloc(
            *append_string, sizeof(char) * (strlen(*append_string) + ret + 1));
        if (!temp_string)
            return -1;
        *append_string = temp_string;
        strcat(*append_string, buffer);
    }

    return 0;
}
