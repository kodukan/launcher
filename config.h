#ifndef CONFIG_H
#define CONFIG_H

// -----------------------------------------------------------------------------
//
// config.h - 1.0.0
// Copyright (C) 2026
//
// A small, lightweight, single-header C library for parsing INI-style
// configuration files.
//
// -----------------------------------------------------------------------------
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
// -----------------------------------------------------------------------------
//
// Requires buffer.h beside this file. Define CONFIG_IMPLEMENTATION in exactly
// one C translation unit. Please refer to README.md for more details.
//
// File format:
//   - Lines are `key = value` pairs, optionally grouped under `[section]`.
//   - Keys before the first section header belong to the default section "".
//   - Blank lines and lines starting with ';' or '#' are ignored.
//   - Surrounding whitespace is trimmed from keys and values; a value wrapped
//     in matching double quotes is unquoted (no escape sequences).
//   - Section and key matching is case-insensitive; values are not.
//   - Duplicate keys in the same section: the last one wins.
//   - CR, LF and CRLF line endings are all accepted.
//   - Any other malformed line makes parsing fail; the target config is then
//     left untouched.
//
// -----------------------------------------------------------------------------

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "buffer.h"

// One parsed key-value pair. The members are byte offsets into config.arena,
// not pointers; use config_resolve() semantics through the public getters.
typedef struct config_entry_t {
    uint32_t section_offset;
    uint32_t key_offset;
    uint32_t value_offset;
} config_entry_t;

typedef struct config_t {
    buffer_t arena;           // NUL-terminated strings, addressed by offset
    config_entry_t* entries;  // entries in insertion order
    size_t entry_count;
    size_t entry_capacity;
    uint32_t* buckets;        // open addressing hash: entry index + 1, 0 = empty
    size_t bucket_count;
} config_t;

bool config_create(config_t* config);
bool config_destroy(config_t* config);

bool config_load_file(config_t* config, const char* file_name);
bool config_parse(config_t* config, const char* text, size_t text_size);

size_t config_entry_count(const config_t* config);
const char* config_entry_section(const config_t* config, size_t index);
const char* config_entry_key(const config_t* config, size_t index);
const char* config_entry_value(const config_t* config, size_t index);

const char* config_get_string(const config_t* config, const char* section, const char* key);
const char* config_get_string_or(const config_t* config, const char* section, const char* key, const char* default_value);
bool config_get_int32(const config_t* config, const char* section, const char* key, int32_t* out_value);
bool config_get_float64(const config_t* config, const char* section, const char* key, double* out_value);
bool config_get_bool(const config_t* config, const char* section, const char* key, bool* out_value);

#ifdef CONFIG_IMPLEMENTATION

#include <stdlib.h>
#include <string.h>

#define CONFIG_INITIAL_ENTRY_CAPACITY 16
#define CONFIG_INITIAL_BUCKET_COUNT 64

static bool config_is_space(char c)
{
    return (c == ' ') || (c == '\t') || (c == '\v') || (c == '\f') || (c == '\r') || (c == '\n');
}

static char config_to_lower(char c)
{
    if ((c >= 'A') && (c <= 'Z')) return (char)(c + ('a' - 'A'));
    return c;
}

static bool config_text_equal_ignore_case(const char* left, const char* right)
{
    while ((*left != '\0') && (*right != '\0'))
    {
        if (config_to_lower(*left) != config_to_lower(*right)) return false;
        ++left;
        ++right;
    }
    return (*left == '\0') && (*right == '\0');
}

// FNV-1a over the lowercased section and key. The separator byte keeps
// ("ab", "c") and ("a", "bc") from hashing identically.
static uint32_t config_hash(const char* section, const char* key)
{
    uint32_t hash = 2166136261u;

    for (const char* ptr = section; *ptr != '\0'; ++ptr)
    {
        hash ^= (uint8_t)config_to_lower(*ptr);
        hash *= 16777619u;
    }
    hash ^= 0xFFu;
    for (const char* ptr = key; *ptr != '\0'; ++ptr)
    {
        hash ^= (uint8_t)config_to_lower(*ptr);
        hash *= 16777619u;
    }

    return hash;
}

static const char* config_skip_space_forward(const char* ptr, const char* end)
{
    while ((ptr < end) && config_is_space(*ptr)) ++ptr;
    return ptr;
}

static const char* config_skip_space_backward(const char* ptr, const char* start)
{
    while ((ptr > start) && config_is_space(ptr[-1])) --ptr;
    return ptr;
}

static const char* config_resolve(const config_t* config, uint32_t offset)
{
    if (offset >= config->arena.size) return NULL;
    return (const char*)config->arena.data + offset;
}

// Copies text into the arena as a NUL-terminated string and reports its offset.
static bool config_intern(config_t* config, const char* text, size_t text_size, uint32_t* out_offset)
{
    if ((config == NULL) || (out_offset == NULL)) return false;
    if ((text == NULL) && (text_size != 0)) return false;
    if ((config->arena.size + text_size + 1) > UINT32_MAX) return false;

    uint32_t offset = (uint32_t)config->arena.size;

    if (buffer_reserve(&config->arena, config->arena.size + text_size + 1) == false) return false;

    char* dst = (char*)config->arena.data + offset;
    if (text_size > 0) memcpy(dst, text, text_size);
    dst[text_size] = '\0';
    config->arena.size += text_size + 1;

    *out_offset = offset;
    return true;
}

static bool config_grow_entries(config_t* config)
{
    size_t new_capacity = config->entry_capacity * 2;
    if (new_capacity == 0) new_capacity = CONFIG_INITIAL_ENTRY_CAPACITY;
    if (new_capacity > (SIZE_MAX / sizeof(config_entry_t))) return false;

    config_entry_t* entries = realloc(config->entries, new_capacity * sizeof(config_entry_t));
    if (entries == NULL) return false;

    config->entries = entries;
    config->entry_capacity = new_capacity;
    return true;
}

static bool config_rebuild_buckets(config_t* config, size_t new_bucket_count)
{
    if (new_bucket_count > (SIZE_MAX / sizeof(uint32_t))) return false;

    uint32_t* buckets = calloc(new_bucket_count, sizeof(uint32_t));
    if (buckets == NULL) return false;

    for (size_t index = 0; index < config->entry_count; ++index)
    {
        const config_entry_t* entry = &config->entries[index];
        uint32_t hash = config_hash(config_resolve(config, entry->section_offset),
                                    config_resolve(config, entry->key_offset));

        size_t mask = new_bucket_count - 1;
        size_t slot = hash & mask;
        while (buckets[slot] != 0) slot = (slot + 1) & mask;
        buckets[slot] = (uint32_t)(index + 1);
    }

    free(config->buckets);
    config->buckets = buckets;
    config->bucket_count = new_bucket_count;
    return true;
}

static bool config_insert_bucket(config_t* config, uint32_t hash, uint32_t entry_index)
{
    if (config->bucket_count == 0) return config_rebuild_buckets(config, CONFIG_INITIAL_BUCKET_COUNT);

    // Grow at a load factor of 0.75.
    if (((config->entry_count + 1) * 4) >= (config->bucket_count * 3))
        return config_rebuild_buckets(config, config->bucket_count * 2);

    size_t mask = config->bucket_count - 1;
    size_t slot = hash & mask;
    while (config->buckets[slot] != 0) slot = (slot + 1) & mask;
    config->buckets[slot] = entry_index + 1;
    return true;
}

static const config_entry_t* config_find(const config_t* config, const char* section, const char* key)
{
    if ((config == NULL) || (config->bucket_count == 0)) return NULL;

    uint32_t hash = config_hash(section, key);
    size_t mask = config->bucket_count - 1;
    size_t slot = hash & mask;

    while (config->buckets[slot] != 0)
    {
        const config_entry_t* entry = &config->entries[config->buckets[slot] - 1];
        const char* entry_section = config_resolve(config, entry->section_offset);
        const char* entry_key = config_resolve(config, entry->key_offset);

        bool section_matches = config_text_equal_ignore_case(entry_section, section);
        bool key_matches = section_matches && config_text_equal_ignore_case(entry_key, key);
        if (key_matches != false) return entry;

        slot = (slot + 1) & mask;
    }

    return NULL;
}

// Adds or replaces an entry. section_offset must already point into the arena.
static bool config_set(config_t* config, uint32_t section_offset, const char* key, size_t key_size, const char* value, size_t value_size)
{
    uint32_t key_offset = 0;
    uint32_t value_offset = 0;
    if (config_intern(config, key, key_size, &key_offset) == false) return false;
    if (config_intern(config, value, value_size, &value_offset) == false) return false;

    // Resolve after interning: the arena may have moved by realloc.
    const char* section = config_resolve(config, section_offset);
    const char* key_text = config_resolve(config, key_offset);

    const config_entry_t* existing = config_find(config, section, key_text);
    if (existing != NULL)
    {
        config->entries[existing - config->entries].value_offset = value_offset;
        return true;
    }

    if (config->entry_count == config->entry_capacity)
    {
        if (config_grow_entries(config) == false) return false;
    }

    uint32_t entry_index = (uint32_t)config->entry_count;
    config_entry_t* entry = &config->entries[entry_index];
    entry->section_offset = section_offset;
    entry->key_offset = key_offset;
    entry->value_offset = value_offset;
    ++config->entry_count;

    return config_insert_bucket(config, config_hash(section, key_text), entry_index);
}

static bool config_parse_internal(config_t* config, const char* text, size_t text_size)
{
    if ((text == NULL) && (text_size != 0)) return false;
    if (text_size == 0) return true;

    // Keys before the first section header belong to the empty default section.
    uint32_t current_section_offset = 0;
    if (config_intern(config, "", 0, &current_section_offset) == false) return false;

    const char* pos = text;
    const char* end = text + text_size;

    while (pos < end)
    {
        const char* line_end = pos;
        while ((line_end < end) && (*line_end != '\r') && (*line_end != '\n')) ++line_end;

        const char* line_start = config_skip_space_forward(pos, line_end);
        const char* line_content = config_skip_space_backward(line_end, line_start);
        size_t line_size = (size_t)(line_content - line_start);

        // Advance past the line terminator (CR, LF or CRLF).
        pos = line_end;
        if ((pos < end) && (*pos == '\r')) ++pos;
        if ((pos < end) && (*pos == '\n')) ++pos;

        if ((line_size == 0) || (*line_start == ';') || (*line_start == '#')) continue;

        if (*line_start == '[')
        {
            if ((line_size < 2) || (line_content[-1] != ']')) return false;

            const char* section_start = config_skip_space_forward(line_start + 1, line_content - 1);
            const char* section_end = config_skip_space_backward(line_content - 1, section_start);
            if (section_start == section_end) return false;

            uint32_t section_offset = 0;
            if (config_intern(config, section_start, (size_t)(section_end - section_start), &section_offset) == false)
                return false;
            current_section_offset = section_offset;
            continue;
        }

        const char* equals = NULL;
        for (const char* ptr = line_start; ptr < line_content; ++ptr)
        {
            if (*ptr == '=')
            {
                equals = ptr;
                break;
            }
        }
        if (equals == NULL) return false;

        const char* key_start = config_skip_space_forward(line_start, equals);
        const char* key_end = config_skip_space_backward(equals, key_start);
        if (key_start == key_end) return false;

        const char* value_start = config_skip_space_forward(equals + 1, line_content);
        const char* value_end = config_skip_space_backward(line_content, value_start);
        size_t value_size = (size_t)(value_end - value_start);
        if ((value_size >= 2) && (*value_start == '"') && (value_end[-1] == '"'))
        {
            ++value_start;
            value_size -= 2;
        }

        if (config_set(config, current_section_offset, key_start, (size_t)(key_end - key_start), value_start, value_size) == false)
            return false;
    }

    return true;
}

bool config_create(config_t* config)
{
    if (config == NULL) return false;
    *config = (config_t){ 0 };
    return true;
}

bool config_destroy(config_t* config)
{
    if (config == NULL) return false;

    free(config->entries);
    config->entries = NULL;
    free(config->buckets);
    config->buckets = NULL;

    buffer_destroy(&config->arena);

    config->entry_count = 0;
    config->entry_capacity = 0;
    config->bucket_count = 0;
    return true;
}

bool config_parse(config_t* config, const char* text, size_t text_size)
{
    if (config == NULL) return false;

    // Parse into a scratch config so a failed parse leaves the target untouched.
    config_t parsed = { 0 };
    if (config_create(&parsed) == false) return false;

    if (config_parse_internal(&parsed, text, text_size) == false)
    {
        config_destroy(&parsed);
        return false;
    }

    // Transfer ownership of the parsed contents, replacing any previous ones.
    config_destroy(config);
    *config = parsed;
    parsed = (config_t){ 0 };
    return true;
}

bool config_load_file(config_t* config, const char* file_name)
{
    if ((config == NULL) || (file_name == NULL)) return false;

    buffer_t file_buffer = { 0 };
    if (buffer_read_from_file(&file_buffer, file_name) == false) return false;

    bool result = config_parse(config, (const char*)file_buffer.data, file_buffer.size);

    buffer_destroy(&file_buffer);
    return result;
}

size_t config_entry_count(const config_t* config)
{
    if (config == NULL) return 0;
    return config->entry_count;
}

const char* config_entry_section(const config_t* config, size_t index)
{
    if ((config == NULL) || (index >= config->entry_count)) return NULL;
    return config_resolve(config, config->entries[index].section_offset);
}

const char* config_entry_key(const config_t* config, size_t index)
{
    if ((config == NULL) || (index >= config->entry_count)) return NULL;
    return config_resolve(config, config->entries[index].key_offset);
}

const char* config_entry_value(const config_t* config, size_t index)
{
    if ((config == NULL) || (index >= config->entry_count)) return NULL;
    return config_resolve(config, config->entries[index].value_offset);
}

const char* config_get_string(const config_t* config, const char* section, const char* key)
{
    if ((config == NULL) || (section == NULL) || (key == NULL)) return NULL;

    const config_entry_t* entry = config_find(config, section, key);
    if (entry == NULL) return NULL;
    return config_resolve(config, entry->value_offset);
}

const char* config_get_string_or(const config_t* config, const char* section, const char* key, const char* default_value)
{
    const char* value = config_get_string(config, section, key);
    if (value == NULL) return default_value;
    return value;
}

bool config_get_int32(const config_t* config, const char* section, const char* key, int32_t* out_value)
{
    if (out_value == NULL) return false;

    const char* text = config_get_string(config, section, key);
    if ((text == NULL) || (*text == '\0') || (*text == '+') || (*text == '-')) return false;

    char* end = NULL;
    long parsed = strtol(text, &end, 10);
    if (*end != '\0') return false;
    if ((parsed < (long)INT32_MIN) || (parsed > (long)INT32_MAX)) return false;

    *out_value = (int32_t)parsed;
    return true;
}

bool config_get_float64(const config_t* config, const char* section, const char* key, double* out_value)
{
    if (out_value == NULL) return false;

    const char* text = config_get_string(config, section, key);
    if (text == NULL) return false;

    char* end = NULL;
    double parsed = strtod(text, &end);
    if ((text == end) || (*end != '\0')) return false;

    *out_value = parsed;
    return true;
}

bool config_get_bool(const config_t* config, const char* section, const char* key, bool* out_value)
{
    if (out_value == NULL) return false;

    const char* text = config_get_string(config, section, key);
    if (text == NULL) return false;

    if (config_text_equal_ignore_case(text, "true") || config_text_equal_ignore_case(text, "yes") ||
        config_text_equal_ignore_case(text, "on") || config_text_equal_ignore_case(text, "1"))
    {
        *out_value = true;
        return true;
    }

    if (config_text_equal_ignore_case(text, "false") || config_text_equal_ignore_case(text, "no") ||
        config_text_equal_ignore_case(text, "off") || config_text_equal_ignore_case(text, "0"))
    {
        *out_value = false;
        return true;
    }

    return false;
}

#endif // CONFIG_IMPLEMENTATION

#endif // CONFIG_H
