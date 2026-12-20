/* ========================================================================
 * The language server started by `magnesium --lsp`: JSON-RPC over stdio.
 * It compiles open documents for diagnostics and answers completion,
 * hover, signature help, go to definition, document symbols, rename and
 * formatting requests.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif
#include "magnesium.h"
#include "lsp.h"

#if defined(__GNUC__) || defined(__clang__)
#define MG_LSP_UNUSED __attribute__((unused))
#else
#define MG_LSP_UNUSED
#endif

#define MAX_OPEN_DOCS 256
#define MAX_CAPTURE 65536

typedef struct {
    char uri[1024];
    char *text;
    int version;
} OpenDoc;

static OpenDoc open_docs[MAX_OPEN_DOCS];
static int open_doc_count = 0;

static OpenDoc *find_doc(const char *uri) {
    for (int i = 0; i < open_doc_count; i++) {
        if (strcmp(open_docs[i].uri, uri) == 0) return &open_docs[i];
    }
    return NULL;
}

static OpenDoc *add_or_find_doc(const char *uri) {
    OpenDoc *d = find_doc(uri);
    if (d) return d;
    if (open_doc_count >= MAX_OPEN_DOCS) return NULL;
    d = &open_docs[open_doc_count++];
    strncpy(d->uri, uri, sizeof(d->uri) - 1);
    d->uri[sizeof(d->uri) - 1] = '\0';
    d->text = NULL;
    d->version = 0;
    return d;
}

static MgLspSink lsp_sink;
static void *lsp_sink_userdata;

static void write_response(const char *json) {
    if (lsp_sink) {
        lsp_sink(json, lsp_sink_userdata);
        return;
    }
    fprintf(stdout, "Content-Length: %zu\r\n\r\n%s", strlen(json), json);
    fflush(stdout);
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    bool failed;
} JsonBuffer;

static bool json_buffer_init(JsonBuffer *buffer, size_t initial_capacity) {
    if (!buffer) return false;
    if (initial_capacity < 256) initial_capacity = 256;
    buffer->data = malloc(initial_capacity);
    buffer->length = 0;
    buffer->capacity = buffer->data ? initial_capacity : 0;
    buffer->failed = buffer->data == NULL;
    if (buffer->data) buffer->data[0] = '\0';
    return !buffer->failed;
}

static void json_buffer_free(JsonBuffer *buffer) {
    if (!buffer) return;
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
    buffer->failed = false;
}

static bool json_buffer_reserve(JsonBuffer *buffer, size_t additional) {
    if (!buffer || buffer->failed) return false;
    if (additional > SIZE_MAX - buffer->length - 1) {
        buffer->failed = true;
        return false;
    }
    size_t required = buffer->length + additional + 1;
    if (required <= buffer->capacity) return true;

    size_t capacity = buffer->capacity;
    while (capacity < required) {
        if (capacity > SIZE_MAX / 2) {
            capacity = required;
            break;
        }
        capacity *= 2;
    }
    char *grown = realloc(buffer->data, capacity);
    if (!grown) {
        buffer->failed = true;
        return false;
    }
    buffer->data = grown;
    buffer->capacity = capacity;
    return true;
}

static bool json_buffer_append_bytes(JsonBuffer *buffer, const char *text, size_t length) {
    if (!text || !json_buffer_reserve(buffer, length)) return false;
    memcpy(buffer->data + buffer->length, text, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return true;
}

static bool json_buffer_append(JsonBuffer *buffer, const char *text) {
    return text && json_buffer_append_bytes(buffer, text, strlen(text));
}

static bool json_buffer_appendf(JsonBuffer *buffer, const char *format, ...) {
    if (!buffer || buffer->failed || !format) return false;

    while (true) {
        size_t remaining = buffer->capacity - buffer->length;
        va_list args;
        va_start(args, format);
        int written = vsnprintf(buffer->data + buffer->length, remaining, format, args);
        va_end(args);

        if (written >= 0 && (size_t)written < remaining) {
            buffer->length += (size_t)written;
            return true;
        }

        size_t needed = written >= 0 ? (size_t)written : remaining;
        if (needed < 64) needed = 64;
        if (!json_buffer_reserve(buffer, needed)) return false;
    }
}

static bool json_buffer_append_string(JsonBuffer *buffer, const char *text) {
    if (!json_buffer_append_bytes(buffer, "\"", 1)) return false;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        const char *escape = NULL;
        switch (*p) {
            case '"': escape = "\\\""; break;
            case '\\': escape = "\\\\"; break;
            case '\b': escape = "\\b"; break;
            case '\f': escape = "\\f"; break;
            case '\n': escape = "\\n"; break;
            case '\r': escape = "\\r"; break;
            case '\t': escape = "\\t"; break;
            default: break;
        }
        if (escape) {
            if (!json_buffer_append(buffer, escape)) return false;
        } else if (*p < 0x20) {
            if (!json_buffer_appendf(buffer, "\\u%04x", (unsigned int)*p)) return false;
        } else if (!json_buffer_append_bytes(buffer, (const char *)p, 1)) {
            return false;
        }
    }
    return json_buffer_append_bytes(buffer, "\"", 1);
}

static void write_buffer_response(JsonBuffer *buffer, const char *id) {
    if (buffer && !buffer->failed && buffer->data) {
        write_response(buffer->data);
        return;
    }
    char error_response[256];
    snprintf(error_response, sizeof(error_response),
             "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32603,"
             "\"message\":\"Out of memory while building response\"}}", id);
    write_response(error_response);
}

static bool append_json(char *buffer, size_t buffer_size, int *offset,
                        const char *format, ...) {
    if (!buffer || !offset || *offset < 0 || (size_t)*offset >= buffer_size) return false;

    size_t remaining = buffer_size - (size_t)*offset;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(buffer + *offset, remaining, format, args);
    va_end(args);

    if (written < 0) return false;
    if ((size_t)written >= remaining) {
        *offset = (int)buffer_size - 1;
        buffer[*offset] = '\0';
        return false;
    }
    *offset += written;
    return true;
}

static size_t utf8_sequence_length(const unsigned char *text, size_t remaining,
                                   uint32_t *codepoint) {
    unsigned char first = text[0];
    if (first < 0x80) {
        *codepoint = first;
        return 1;
    }

    size_t length = 0;
    uint32_t value = 0;
    if ((first & 0xe0) == 0xc0) {
        length = 2;
        value = first & 0x1f;
    } else if ((first & 0xf0) == 0xe0) {
        length = 3;
        value = first & 0x0f;
    } else if ((first & 0xf8) == 0xf0) {
        length = 4;
        value = first & 0x07;
    } else {
        *codepoint = 0xfffd;
        return 1;
    }

    if (length > remaining) {
        *codepoint = 0xfffd;
        return 1;
    }
    for (size_t i = 1; i < length; i++) {
        if ((text[i] & 0xc0) != 0x80) {
            *codepoint = 0xfffd;
            return 1;
        }
        value = (value << 6) | (text[i] & 0x3f);
    }
    if ((length == 2 && value < 0x80) ||
        (length == 3 && value < 0x800) ||
        (length == 4 && value < 0x10000) ||
        value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff)) {
        *codepoint = 0xfffd;
        return 1;
    }
    *codepoint = value;
    return length;
}

static int utf16_units_for_bytes(const char *text, size_t byte_count) {
    size_t offset = 0;
    int units = 0;
    while (offset < byte_count && text[offset]) {
        uint32_t codepoint = 0;
        size_t length = utf8_sequence_length(
            (const unsigned char *)text + offset, byte_count - offset, &codepoint);
        units += codepoint > 0xffff ? 2 : 1;
        offset += length;
    }
    return units;
}

static int byte_offset_from_utf16(const char *text, int utf16_offset) {
    if (utf16_offset <= 0) return 0;

    size_t byte_length = strlen(text);
    size_t offset = 0;
    int units = 0;
    while (offset < byte_length && units < utf16_offset) {
        uint32_t codepoint = 0;
        size_t length = utf8_sequence_length(
            (const unsigned char *)text + offset, byte_length - offset, &codepoint);
        int next_units = units + (codepoint > 0xffff ? 2 : 1);
        if (next_units > utf16_offset) break;
        units = next_units;
        offset += length;
    }
    return (int)offset;
}

static char *read_message(void) {
    char line[256];
    size_t content_length = 0;
    bool found_length = false;

    while (fgets(line, sizeof(line), stdin)) {
        if (strncmp(line, "Content-Length:", 15) == 0) {
            char *end = NULL;
            unsigned long long parsed = strtoull(line + 15, &end, 10);
            if (end != line + 15 && parsed > 0 && parsed <= SIZE_MAX - 1) {
                content_length = (size_t)parsed;
                found_length = true;
            }
        }
        if (line[0] == '\r' || line[0] == '\n') break;
    }

    if (!found_length) return NULL;

    char *body = malloc(content_length + 1);
    if (!body) return NULL;

    size_t total = 0;
    while (total < content_length) {
        size_t n = fread(body + total, 1, content_length - total, stdin);
        if (n == 0) { free(body); return NULL; }
        total += n;
    }
    body[total] = '\0';
    return body;
}

static int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_json_hex4(const unsigned char *text,
                            const unsigned char *end, uint32_t *value) {
    if (!text || !end || text > end || (size_t)(end - text) < 4) {
        return false;
    }
    uint32_t result = 0;
    for (int i = 0; i < 4; i++) {
        int digit = hex_digit_value((char)text[i]);
        if (digit < 0) return false;
        result = (result << 4) | (uint32_t)digit;
    }
    *value = result;
    return true;
}

static bool append_utf8_codepoint(JsonBuffer *buffer, uint32_t codepoint) {
    char bytes[4];
    size_t length;
    if (codepoint <= 0x7f) {
        bytes[0] = (char)codepoint;
        length = 1;
    } else if (codepoint <= 0x7ff) {
        bytes[0] = (char)(0xc0 | (codepoint >> 6));
        bytes[1] = (char)(0x80 | (codepoint & 0x3f));
        length = 2;
    } else if (codepoint <= 0xffff) {
        bytes[0] = (char)(0xe0 | (codepoint >> 12));
        bytes[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[2] = (char)(0x80 | (codepoint & 0x3f));
        length = 3;
    } else {
        bytes[0] = (char)(0xf0 | (codepoint >> 18));
        bytes[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
        bytes[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        bytes[3] = (char)(0x80 | (codepoint & 0x3f));
        length = 4;
    }
    return json_buffer_append_bytes(buffer, bytes, length);
}

static char *decode_json_string(const char *text) {
    JsonBuffer decoded;
    if (!json_buffer_init(&decoded, 256)) return NULL;

    const unsigned char *p = (const unsigned char *)text;
    const unsigned char *end = p + strlen(text);
    while (p < end && *p != '"') {
        if (*p < 0x20) {
            json_buffer_free(&decoded);
            return NULL;
        }
        if (*p != '\\') {
            if (!json_buffer_append_bytes(&decoded, (const char *)p, 1)) break;
            p++;
            continue;
        }

        p++;
        if (p >= end) {
            decoded.failed = true;
            break;
        }
        unsigned char escape = *p++;
        char decoded_char = '\0';
        switch (escape) {
            case '"': decoded_char = '"'; break;
            case '\\': decoded_char = '\\'; break;
            case '/': decoded_char = '/'; break;
            case 'b': decoded_char = '\b'; break;
            case 'f': decoded_char = '\f'; break;
            case 'n': decoded_char = '\n'; break;
            case 'r': decoded_char = '\r'; break;
            case 't': decoded_char = '\t'; break;
            case 'u': {
                uint32_t codepoint;
                if (!parse_json_hex4(p, end, &codepoint)) {
                    decoded.failed = true;
                    break;
                }
                p += 4;
                if (codepoint >= 0xd800 && codepoint <= 0xdbff) {
                    uint32_t low;
                    if ((size_t)(end - p) < 6 ||
                        p[0] != '\\' || p[1] != 'u' ||
                        !parse_json_hex4(p + 2, end, &low) ||
                        low < 0xdc00 || low > 0xdfff) {
                        decoded.failed = true;
                        break;
                    }
                    p += 6;
                    codepoint = 0x10000 +
                        ((codepoint - 0xd800) << 10) + (low - 0xdc00);
                } else if (codepoint >= 0xdc00 && codepoint <= 0xdfff) {
                    decoded.failed = true;
                    break;
                }
                if (codepoint == 0 || !append_utf8_codepoint(&decoded, codepoint))
                    decoded.failed = true;
                break;
            }
            default:
                decoded.failed = true;
                break;
        }
        if (decoded.failed) break;
        if (escape != 'u' &&
            !json_buffer_append_bytes(&decoded, &decoded_char, 1)) {
            break;
        }
    }

    if (p >= end || *p != '"' || decoded.failed) {
        json_buffer_free(&decoded);
        return NULL;
    }
    return decoded.data;
}

static char *extract_string(const char *json, const char *key) {
    char search[256];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *pos = strstr(json, search);
    if (!pos) return NULL;
    pos += strlen(search);
    while (*pos && (*pos == ' ' || *pos == ':' || *pos == '\t')) pos++;
    if (*pos != '"') return NULL;
    return decode_json_string(pos + 1);
}

static int extract_int(const char *json, const char *key) {
    char search[256];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *pos = strstr(json, search);
    if (!pos) return -1;
    pos += strlen(search);
    while (*pos && (*pos == ' ' || *pos == ':' || *pos == '\t')) pos++;
    return atoi(pos);
}

static char *extract_text(const char *json) {
    const char *pos = json;
    while ((pos = strstr(pos, "\"text\""))) {
        const char *peek = pos + 6;
        while (*peek && (*peek == ' ' || *peek == '\t')) peek++;
        if (*peek == ':') break;
        pos += 6;
    }
    
    if (!pos) return NULL;
    pos += 6;
    while (*pos && (*pos != '"')) pos++;
    if (*pos != '"') return NULL;
    return decode_json_string(pos + 1);
}

static void json_escape(const char *src, char *dst, size_t dst_size) {
    while (*src && dst_size > 2) {
        if (*src == '"')       { *dst++ = '\\'; *dst++ = '"';  src++; dst_size -= 2; }
        else if (*src == '\\') { *dst++ = '\\'; *dst++ = '\\'; src++; dst_size -= 2; }
        else if (*src == '\n') { *dst++ = '\\'; *dst++ = 'n';  src++; dst_size -= 2; }
        else if (*src == '\r') { *dst++ = '\\'; *dst++ = 'r';  src++; dst_size -= 2; }
        else if (*src == '\t') { *dst++ = '\\'; *dst++ = 't';  src++; dst_size -= 2; }
        else if ((unsigned char)*src < 0x20) { src++; }
        else { *dst++ = *src++; dst_size--; }
    }
    *dst = '\0';
}

static void append_lsp_diagnostic(char *json, size_t json_size, int *offset, bool *first,
                                  int line, int start_char, int end_char, int severity,
                                  const char *message) {
    if (*offset >= (int)json_size - 1) return;
    if (line < 0) line = 0;
    if (start_char < 0) start_char = 0;
    if (end_char <= start_char) end_char = start_char + 1;

    char escaped[1024];
    json_escape(message, escaped, sizeof(escaped));

    int original_offset = *offset;
    if (!*first && !append_json(json, json_size, offset, ",")) return;

    if (!append_json(json, json_size, offset,
        "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
        "\"end\":{\"line\":%d,\"character\":%d}},"
        "\"severity\":%d,\"message\":\"%s\",\"source\":\"magnesium\"}",
        line, start_char, line, end_char, severity, escaped)) {
        *offset = original_offset;
        json[*offset] = '\0';
        return;
    }
    *first = false;
}

static bool is_ident_start_char(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static const char *skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static bool starts_with_ident_call(const char *expr, const char *name) {
    size_t len = strlen(name);
    expr = skip_ws(expr);
    if (strncmp(expr, name, len) != 0) return false;
    if (is_ident_char(expr[len])) return false;
    expr = skip_ws(expr + len);
    return *expr == '(';
}

static bool is_builtin_name(const char *name) {
    static const char *builtins[] = {
        "array", "assert", "bit", "coroutine", "dict", "error", "fs", "input", "len",
        "math", "os", "path", "print", "process", "spawn", "string", "task",
        "tonumber", "tostring", "type", "vm", "io", "__ffi_bind"
    };
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        if (strcmp(name, builtins[i]) == 0) return true;
    }
    return false;
}

typedef enum {
    LSP_TYPE_UNKNOWN,
    LSP_TYPE_STRING,
    LSP_TYPE_NUMBER,
    LSP_TYPE_NUMBER_OR_NULL,
    LSP_TYPE_ARRAY,
    LSP_TYPE_DICT,
    LSP_TYPE_CALLABLE
} LspKnownType;

typedef struct {
    char name[64];
    LspKnownType type;
} LspKnown;

static const char *lsp_type_name(LspKnownType type) {
    switch (type) {
        case LSP_TYPE_STRING: return "string";
        case LSP_TYPE_NUMBER: return "number";
        case LSP_TYPE_NUMBER_OR_NULL: return "number or null";
        case LSP_TYPE_ARRAY: return "array";
        case LSP_TYPE_DICT: return "dict";
        case LSP_TYPE_CALLABLE: return "callable";
        default: return "unknown";
    }
}

static LspKnownType infer_simple_type(const char *expr) {
    expr = skip_ws(expr);
    if (starts_with_ident_call(expr, "input")) return LSP_TYPE_STRING;
    if (starts_with_ident_call(expr, "tonumber")) return LSP_TYPE_NUMBER_OR_NULL;
    if (starts_with_ident_call(expr, "__ffi_bind")) return LSP_TYPE_CALLABLE;
    if (*expr == '"' || (expr[0] == '_' && expr[1] == '"')) return LSP_TYPE_STRING;
    if (*expr == '[') return LSP_TYPE_ARRAY;
    if (expr[0] == '&' && expr[1] == '<') return LSP_TYPE_DICT;
    if (strncmp(expr, "fn", 2) == 0 && !is_ident_char(expr[2])) return LSP_TYPE_CALLABLE;
    if (isdigit((unsigned char)*expr) ||
        ((*expr == '-' || *expr == '+') && isdigit((unsigned char)expr[1]))) {
        return LSP_TYPE_NUMBER;
    }
    return LSP_TYPE_UNKNOWN;
}

static bool parse_declaration(const char *line, char *name, size_t name_size,
                              int *name_start, const char **expr_out) {
    const char *p = skip_ws(line);
    bool is_decl = false;
    if (strncmp(p, "let", 3) == 0 && isspace((unsigned char)p[3])) {
        p += 3;
        is_decl = true;
    } else if (strncmp(p, "const", 5) == 0 && isspace((unsigned char)p[5])) {
        p += 5;
        is_decl = true;
    }
    if (!is_decl) return false;

    p = skip_ws(p);
    if (!is_ident_start_char(*p)) return false;
    const char *name_begin = p;
    p++;
    while (is_ident_char(*p)) p++;

    size_t len = (size_t)(p - name_begin);
    if (len == 0 || len >= name_size) return false;
    memcpy(name, name_begin, len);
    name[len] = '\0';
    *name_start = (int)(name_begin - line);

    p = skip_ws(p);
    if (*p != '=') return false;
    *expr_out = p + 1;
    return true;
}

static void remember_symbol(LspKnown *known, int *known_count, const char *name,
                            LspKnownType type) {
    if (type == LSP_TYPE_UNKNOWN) return;
    for (int i = 0; i < *known_count; i++) {
        if (strcmp(known[i].name, name) == 0) {
            known[i].type = type;
            return;
        }
    }
    if (*known_count >= 256) return;
    strncpy(known[*known_count].name, name, sizeof(known[*known_count].name) - 1);
    known[*known_count].name[sizeof(known[*known_count].name) - 1] = '\0';
    known[*known_count].type = type;
    (*known_count)++;
}

static const char *find_identifier_use(const char *line, const char *name) {
    size_t len = strlen(name);
    const char *p = line;
    while ((p = strstr(p, name)) != NULL) {
        bool left_ok = (p == line) || !is_ident_char(p[-1]);
        bool right_ok = !is_ident_char(p[len]);
        if (left_ok && right_ok) return p;
        p += len;
    }
    return NULL;
}

static bool find_identifier_call(const char *line, const char *name,
                                 int *start_char, int *end_char) {
    size_t len = strlen(name);
    const char *p = line;
    while ((p = find_identifier_use(p, name)) != NULL) {
        const char *after = skip_ws(p + len);
        if (*after == '(') {
            *start_char = (int)(p - line);
            *end_char = *start_char + (int)len;
            return true;
        }
        p += len;
    }
    return false;
}

static bool find_numeric_comparison(const char *line, const char *name,
                                    int *start_char, int *end_char) {
    size_t len = strlen(name);
    const char *p = line;
    while ((p = find_identifier_use(p, name)) != NULL) {
        const char *after = skip_ws(p + len);
        if (*after == '<' || *after == '>') {
            *start_char = (int)(p - line);
            *end_char = *start_char + (int)len;
            return true;
        }

        const char *before = p;
        while (before > line && isspace((unsigned char)before[-1])) before--;
        if (before > line && (before[-1] == '<' || before[-1] == '>')) {
            *start_char = (int)(p - line);
            *end_char = *start_char + (int)len;
            return true;
        }
        p += len;
    }
    return false;
}

static void MG_LSP_UNUSED append_semantic_diagnostics(OpenDoc *doc, char *json,
                                                       size_t json_size,
                                                       int *offset, bool *first) {
    LspKnown known[256];
    int known_count = 0;
    const char *line_start = doc->text;
    int line_no = 0;

    while (*line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t line_len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char line[2048];
        if (line_len >= sizeof(line)) line_len = sizeof(line) - 1;
        memcpy(line, line_start, line_len);
        line[line_len] = '\0';
        if (line_len > 0 && line[line_len - 1] == '\r') line[line_len - 1] = '\0';

        char *comment = strstr(line, "//");
        if (comment) *comment = '\0';

        char decl_name[64] = {0};
        int decl_start = -1;
        const char *decl_expr = NULL;
        bool is_decl = parse_declaration(line, decl_name, sizeof(decl_name),
                                         &decl_start, &decl_expr);

        for (int i = 0; i < known_count; i++) {
            int start = 0;
            int end = 0;
            if (!(is_decl && strcmp(known[i].name, decl_name) == 0) &&
                known[i].type != LSP_TYPE_CALLABLE &&
                known[i].type != LSP_TYPE_UNKNOWN &&
                find_identifier_call(line, known[i].name, &start, &end)) {
                char message[256];
                const char *type = lsp_type_name(known[i].type);
                snprintf(message, sizeof(message), "Cannot call '%s': it holds %s %s.",
                         known[i].name, strchr("aeiou", type[0]) ? "an" : "a", type);
                append_lsp_diagnostic(json, json_size, offset, first, line_no,
                                      start, end, 1, message);
            }

            if ((known[i].type == LSP_TYPE_STRING ||
                 known[i].type == LSP_TYPE_ARRAY ||
                 known[i].type == LSP_TYPE_DICT) &&
                find_numeric_comparison(line, known[i].name, &start, &end)) {
                char message[256];
                const char *type = lsp_type_name(known[i].type);
                snprintf(message, sizeof(message),
                         "'%s' holds %s %s, but this comparison needs numbers.", known[i].name,
                         strchr("aeiou", type[0]) ? "an" : "a", type);
                append_lsp_diagnostic(json, json_size, offset, first, line_no,
                                      start, end, 1, message);
            }
        }

        if (is_decl) {
            if (is_builtin_name(decl_name)) {
                char message[256];
                snprintf(message, sizeof(message),
                         "'%s' hides the built-in function %s().", decl_name, decl_name);
                append_lsp_diagnostic(json, json_size, offset, first, line_no,
                                      decl_start, decl_start + (int)strlen(decl_name),
                                      2, message);
            }
            remember_symbol(known, &known_count, decl_name, infer_simple_type(decl_expr));
        }

        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }
}

typedef struct {
    const char *label;
    int kind;
    const char *detail;
    const char *doc;
} LspItem;

static const LspItem keyword_items[] = {
    {"let", 14, "keyword", "Creates a mutable binding. The value can be reassigned later. `let @name` creates a global.\n\n```mg\nlet x = 10\nx = 20 // ok\n```"},
    {"const", 14, "keyword", "Creates a binding that cannot be reassigned. Assigning to it is a compile error.\n\n```mg\nconst x = 10\nx = 20 // compile error\n```"},
    {"fn", 14, "keyword", "Defines a function. Parameters and the return type can be annotated.\n\n```mg\nfn greet(name: string)\n  print(\"Hello, \" + name)\nend\n```"},
    {"return", 14, "keyword", "Returns one or more values from the current function, separated by commas. A call used as an argument, or in `return f()`, passes on only its first value.\n\n```mg\nfn swap(a, b)\n  return b, a\nend\n```"},
    {"if", 14, "keyword", "Starts a conditional block. Must be closed with `end`.\n\n```mg\nif x > 0 then\n  print(\"positive\")\nelseif x < 0 then\n  print(\"negative\")\nelse\n  print(\"zero\")\nend\n```"},
    {"elseif", 14, "keyword", "Adds a conditional branch after an `if` or `elseif` block."},
    {"else", 14, "keyword", "Adds a fallback branch after an `if` or `elseif` block."},
    {"then", 14, "keyword", "Separates the condition from the body in `if`/`elseif` blocks."},
    {"end", 14, "keyword", "Closes the current block (`if`, `fn`, `for`, `while`, `loop`, `struct`, `try`)."},
    {"loop", 14, "keyword", "Starts an unconditional loop. Use `break` to exit.\n\n```mg\nloop\n  if done then break end\nend\n```"},
    {"while", 14, "keyword", "Repeats its body while the condition is true, checking it before each pass. The body starts after the condition, without `then`.\n\n```mg\nlet n = 0\nwhile n < 3\n  print(n)\n  n += 1\nend\n```"},
    {"step", 14, "keyword", "Sets how far a range loop moves each pass. It can be negative or a fraction; 0 is a runtime error. `step` is a keyword only right after a range in a `for` line.\n\n```mg\nfor i in 0..10 step 2\n  print(i)\nend\nfor x in 1..=0 step -0.25\n  print(x)\nend\n```"},
    {"for", 14, "keyword", "Loops over a range, an array or a dict. Over an array, two variables get the index and the item; over a dict, the key and the value.\n\n```mg\nfor i in 0..10\n  print(i)\nend\n\nfor i, item in items\n  print(i, item)\nend\n```"},
    {"in", 14, "keyword", "Separates the loop variables from the range or collection in a `for` loop. A range such as `0..10` can only appear here."},
    {"break", 14, "keyword", "Exits the nearest enclosing loop immediately."},
    {"continue", 14, "keyword", "Skips the rest of the current loop iteration and continues to the next."},
    {"struct", 14, "keyword", "Defines a fixed-shape record type with named fields. Writing a field it does not declare is a runtime error.\n\n```mg\nstruct Point\n  x: number\n  y: number\nend\n```"},
    {"enum", 14, "keyword", "Defines named states, numbered from 0. The enum is a read-only dict: `Color.Green` is 1, and a variant it does not have is a compile error.\n\n```mg\nenum Color { Red, Green, Blue }\n```"},
    {"import", 14, "keyword", "Imports a module and gives its exports. A relative path is found next to the importing file, then in the host's module paths, then in the working directory.\n\n```mg\nimport \"utils\" as u\n```"},
    {"export", 14, "keyword", "Marks a declaration as visible to other modules via `import`."},
    {"defer", 14, "keyword", "Schedules a call to run when the current block ends, including through `return`, `break` or `continue`. Deferred calls run in reverse order, and not when a runtime error stops the script.\n\n```mg\ndefer print(\"cleanup\")\n```"},
    {"try", 14, "keyword", "Captures errors that `?` passes on inside the block. With `catch`, handles them there; without it, `try ... end` gives `value, err`.\n\n```mg\ntry\n  let port = dict.require(config, \"port\")?\ncatch err\n  print(err.report)\nend\n```"},
    {"catch", 14, "keyword", "Handles an error passed on by `?` in the preceding `try` block, bound to the given name."},
    {"type", 14, "keyword", "Defines a static-only type alias. Has no runtime effect.\n\n```mg\ntype Vec2 = &< x: number, y: number >\n```"},
    {"extern", 14, "keyword", "Declares a host-provided symbol for static diagnostics. The host must register the symbol at runtime.\n\n```mg\nextern fn read_score(player: string): number\nextern const MAX_SCORE: number\n```"},
    {"!strict", 14, "directive", "Checks types at compile time for this file. A type error stops compilation."},
    {"!nocheck", 14, "directive", "Suppresses all static diagnostics for this file, even when the host or editor asks for checking."},
    {"and", 14, "keyword", "Logical and. Returns the first falsey operand, or the last operand.\n\n```mg\nif x > 0 and x < 100 then ... end\n```"},
    {"or", 14, "keyword", "Logical or. Returns the first truthy operand, or the last operand.\n\n```mg\nlet val = x or default\n```"},
    {"not", 14, "keyword", "Logical negation. Inverts the truthiness of a value; only `false` and `null` are falsey.\n\n```mg\nif not found then ... end\n```"},
    {"true", 12, "bool", "Boolean true value."},
    {"false", 12, "bool", "Boolean false value."},
    {"null", 21, "null", "Represents the absence of a value. Is falsey in conditions."}
};

static const LspItem builtin_items[] = {
    {"print", 3, "fn print(...)", "Prints all arguments separated by tabs, followed by a newline. Collections print their contents. Returns null."},
    {"len", 3, "fn len(value)", "Returns the length of a string (in bytes), array, or dict. Returns null for other values."},
    {"push", 3, "fn push(array, value)", "Appends a value to the end of an array. Returns null."},
    {"type", 3, "fn type(value)", "Returns the runtime type name: \"number\", \"string\", \"bool\", \"null\", \"array\", \"dict\", \"function\", \"native\", \"ffi\", \"native_handle\", \"struct\", \"instance\", \"error\", \"vm_task\" or \"coroutine\"."},
    {"tostring", 3, "fn tostring(value)", "Converts any value to the text `print` shows: collections show their contents, and an error its report."},
    {"tonumber", 3, "fn tonumber(value)", "Converts a string or number to a number. Returns null for text that is not a number and for other values."},
    {"assert", 3, "fn assert(condition, message?)", "Stops the script with a runtime error if `condition` is false or null. The message defaults to \"assertion failed\"."},
    {"error", 3, "fn error(message?)", "Stops the script with a runtime error showing `message`. `try` cannot catch it; return `null, Err(...)` for failures the caller should handle."},
    {"input", 3, "fn input(prompt?)", "Reads one line from stdin, printing the optional `prompt` first. Returns the line without the trailing newline, or null at the end of input."},
    {"Err", 3, "fn Err(kind, message, hint?)", "Creates an error value with a kind, a message and an optional hint. Return it as `null, Err(...)` for a recoverable failure; `?` passes it on."},
    {"Error", 3, "fn Error(kind, message, hint?)", "Another name for `Err`."},
    {"math", 9, "module", "Mathematical functions: abs, floor, ceil, sqrt, sin, cos, tan, asin, acos, atan, atan2, pow, min, max, random, randomseed, round, clamp; constants pi and huge."},
    {"bit", 9, "module", "Bitwise operations on the unsigned 32-bit pattern of whole numbers: band, bor, bxor, bnot, lshift, rshift, arshift."},
    {"string", 9, "module", "String manipulation functions: len, lower, upper, sub, find, trim, byte, char, split, contains, starts_with, ends_with, repeat, reverse, replace, at."},
    {"array", 9, "module", "Array functions: new, len, push, pop, insert, remove, get, at, clear, contains, index_of, first, last, extend, slice."},
    {"dict", 9, "module", "Dictionary functions: new, has, get, set, delete, keys, values, require, len, clear, clone, merge."},
    {"io", 9, "module", "Input/output helpers: write, read_line, read_file, write_file, append_file."},
    {"fs", 9, "module", "Filesystem helpers: read, write, append, exists, remove, rename, cwd."},
    {"path", 9, "module", "Path manipulation: join, basename, dirname, ext."},
    {"os", 9, "module", "OS interop: clock (CPU time), time (wall clock), getenv."},
    {"process", 9, "module", "Process info: clock, time, getenv, cwd, platform."},
    {"task", 9, "module", "Same-VM task queue. `task.run(fn)` runs a function after the top-level script finishes."},
    {"vm", 9, "module", "Isolated VM tasks: spawn, status, join, try_join, cancel. Each spawned task runs in its own VM on its own thread."},
    {"coroutine", 9, "module", "Coroutine support: create, resume, yield, status. Coroutines enable cooperative multitasking within the same VM."}
};

static const LspItem type_items[] = {
    {"number", 25, "type", "A numeric value. Whole numbers and fractions share one `number` type (64-bit floating point)."},
    {"string", 25, "type", "A text value. Strings are immutable byte sequences, usually UTF-8; `len` counts bytes."},
    {"bool", 25, "type", "A boolean value: `true` or `false`."},
    {"null", 25, "type", "Represents the absence of a value. Is falsey in conditions."},
    {"any", 25, "type", "Escape hatch: strict mode allows any use of a value of this type. Use sparingly."},
    {"unknown", 25, "type", "An opaque value that strict mode will not use as a number, string, function, array or dict until it is converted or checked."},
    {"[number]", 25, "array type", "An array whose elements are expected to be numbers."},
    {"&<string, unknown>", 25, "dict type", "A dict with string keys and unknown values."},
    {"fn(number): null", 25, "function type", "A function taking a number and returning null."}
};

static const LspItem math_items[] = {
    {"abs", 3, "math.abs(x)", "Returns the absolute value of `x`."},
    {"floor", 3, "math.floor(x)", "Returns the greatest whole number less than or equal to `x`."},
    {"ceil", 3, "math.ceil(x)", "Returns the smallest whole number greater than or equal to `x`."},
    {"sqrt", 3, "math.sqrt(x)", "Returns the square root of `x`; nan for a negative `x`."},
    {"sin", 3, "math.sin(x)", "Returns the sine of `x` (in radians)."},
    {"cos", 3, "math.cos(x)", "Returns the cosine of `x` (in radians)."},
    {"tan", 3, "math.tan(x)", "Returns the tangent of `x` (in radians)."},
    {"asin", 3, "math.asin(x)", "Returns the arcsine of `x` in radians. `x` must be in [-1, 1]; outside it the result is nan."},
    {"acos", 3, "math.acos(x)", "Returns the arccosine of `x` in radians. `x` must be in [-1, 1]; outside it the result is nan."},
    {"atan", 3, "math.atan(x)", "Returns the arctangent of `x` in radians."},
    {"atan2", 3, "math.atan2(y, x)", "Returns the angle of the point (x, y) in radians, using both signs to pick the quadrant."},
    {"pow", 3, "math.pow(base, exponent)", "Returns `base` raised to `exponent`."},
    {"min", 3, "math.min(...)", "Returns the smallest of one or more numbers."},
    {"max", 3, "math.max(...)", "Returns the largest of one or more numbers."},
    {"random", 3, "math.random(low?, high?)", "With no arguments, returns a fraction in [0, 1). With `n`, a whole number in [1, n]. With `low, high`, a whole number in [low, high]; an empty range is a runtime error. Uses xoshiro256** with per-VM state; an unseeded VM starts as if seeded with 0."},
    {"randomseed", 3, "math.randomseed(seed)", "Seeds this VM's random number generator. The same seed gives the same sequence on every platform."},
    {"round", 3, "math.round(x)", "Returns `x` rounded to the nearest whole number; halves round away from zero."},
    {"clamp", 3, "math.clamp(x, min, max)", "Returns `x` clamped to the range [min, max]. `max < min` is a runtime error."},
    {"pi", 21, "math.pi", "The constant 3.141592653589793."},
    {"huge", 21, "math.huge", "Positive infinity, larger than every other number. `print(math.huge)` shows `inf`."}
};

static const LspItem bit_items[] = {
    {"band", 3, "bit.band(a, b, ...)", "Bitwise and of one or more whole numbers, on their lowest 32 bits.\n\n```mg\nprint(bit.band(0xFF, 0x0F))  // 15\n```"},
    {"bor", 3, "bit.bor(a, b, ...)", "Bitwise or of one or more whole numbers, on their lowest 32 bits.\n\n```mg\nlet flags = bit.bor(READ, WRITE)\n```"},
    {"bxor", 3, "bit.bxor(a, b, ...)", "Bitwise exclusive or of one or more whole numbers, on their lowest 32 bits."},
    {"bnot", 3, "bit.bnot(x)", "Every bit of the 32-bit pattern of `x` flipped: `bit.bnot(0)` is 4294967295."},
    {"lshift", 3, "bit.lshift(x, n)", "`x` shifted left by `n` bits. Bits past bit 31 are lost; a negative `n` shifts right."},
    {"rshift", 3, "bit.rshift(x, n)", "`x` shifted right by `n` bits, with zeros coming in at the top; a negative `n` shifts left."},
    {"arshift", 3, "bit.arshift(x, n)", "`x` shifted right by `n` bits, copying its top bit in, as for a signed 32-bit number."}
};

static const LspItem string_items[] = {
    {"len", 3, "string.len(s)", "Returns the length of `s` in bytes."},
    {"lower", 3, "string.lower(s)", "Returns `s` converted to lowercase."},
    {"upper", 3, "string.upper(s)", "Returns `s` converted to uppercase."},
    {"sub", 3, "string.sub(s, start, end?)", "Returns the substring from one-based `start` to `end`, inclusive (default: the end of `s`). Negative positions count from the end."},
    {"find", 3, "string.find(s, needle, start?)", "Returns the one-based position of the first `needle` in `s`, searching from `start` (default 1; negative counts from the end), or null if there is none."},
    {"trim", 3, "string.trim(s)", "Returns `s` with leading and trailing whitespace removed."},
    {"byte", 3, "string.byte(s, index?)", "Returns the byte value at one-based `index` (default 1), or null past the end."},
    {"char", 3, "string.char(...)", "Builds a string from the given byte values."},
    {"split", 3, "string.split(s, separator)", "Splits `s` by `separator` and returns an array of parts. An empty separator splits into single bytes."},
    {"contains", 3, "string.contains(s, needle)", "Returns `true` if `s` contains `needle`, `false` otherwise."},
    {"starts_with", 3, "string.starts_with(s, prefix)", "Returns `true` if `s` starts with `prefix`."},
    {"ends_with", 3, "string.ends_with(s, suffix)", "Returns `true` if `s` ends with `suffix`."},
    {"repeat", 3, "string.repeat(s, count)", "Returns `s` repeated `count` times; `\"\"` when `count` is 0 or less."},
    {"reverse", 3, "string.reverse(s)", "Returns `s` with its bytes in reverse order."},
    {"replace", 3, "string.replace(s, old, new)", "Returns `s` with all occurrences of `old` replaced by `new`."},
    {"at", 3, "string.at(s, index)", "Returns the character at zero-based `index` as a one-byte string. Fallible: out of range it fails with an IndexError (`null, err`), so it works with `?`."}
};

static const LspItem array_items[] = {
    {"new", 3, "array.new()", "Creates a new empty array."},
    {"len", 3, "array.len(array)", "Returns the number of elements in the array."},
    {"push", 3, "array.push(array, value)", "Appends `value` to the end of the array. Returns null."},
    {"pop", 3, "array.pop(array)", "Removes and returns the last element of the array, or null if it is empty."},
    {"insert", 3, "array.insert(array, index, value) / array.insert(array, value)", "Inserts `value` at one-based `index` (kept within the array), shifting elements right. `array.insert(array, value)` appends."},
    {"remove", 3, "array.remove(array, index?)", "Removes and returns the element at one-based `index`, or the last element without one. Out of range it returns null."},
    {"get", 3, "array.get(array, index)", "Returns the element at zero-based `index`; negative counts from the end. Fallible: out of range it fails with an IndexError (`null, err`)."},
    {"at", 3, "array.at(array, index)", "Same as `array.get`: the element at zero-based `index`, negative from the end, failing with an IndexError out of range."},
    {"clear", 3, "array.clear(array)", "Removes all elements from the array. Returns null."},
    {"contains", 3, "array.contains(array, value)", "Returns `true` if the array contains `value`."},
    {"index_of", 3, "array.index_of(array, value)", "Returns the zero-based index of the first `value`, or null if not found."},
    {"first", 3, "array.first(array)", "Returns the first element, or null if the array is empty."},
    {"last", 3, "array.last(array)", "Returns the last element, or null if the array is empty."},
    {"extend", 3, "array.extend(array, other)", "Appends all elements from `other` to the array and returns the array."},
    {"slice", 3, "array.slice(array, start, end?)", "Returns a new array with the elements from zero-based `start` to `end` (exclusive). A negative `start` counts from the end."}
};

static const LspItem dict_items[] = {
    {"new", 3, "dict.new()", "Creates a new empty dict."},
    {"has", 3, "dict.has(dict, key)", "Returns `true` if the dict contains `key`."},
    {"get", 3, "dict.get(dict, key, default?)", "Returns the value for `key`, or `default` if not found (null if omitted)."},
    {"set", 3, "dict.set(dict, key, value)", "Sets `key` to `value`, overwriting an existing entry, and returns `value`."},
    {"delete", 3, "dict.delete(dict, key)", "Removes the entry for `key`. Returns `true` if the key existed."},
    {"keys", 3, "dict.keys(dict)", "Returns an array of all keys, in the order they were added."},
    {"values", 3, "dict.values(dict)", "Returns an array of all values, in the order they were added."},
    {"require", 3, "dict.require(dict, key)", "Returns the value for `key`, or fails with a KeyError (`null, err`) if it is missing. Use with `?` or `try`."},
    {"len", 3, "dict.len(dict)", "Returns the number of entries in the dict."},
    {"clear", 3, "dict.clear(dict)", "Removes all entries from the dict. Returns null."},
    {"clone", 3, "dict.clone(dict)", "Returns a shallow copy of the dict."},
    {"merge", 3, "dict.merge(target, source)", "Copies all entries of `source` into `target`, overwriting keys it already has, and returns `target`."}
};

static const LspItem fs_items[] = {
    {"read", 3, "fs.read(path)", "Reads the entire contents of the file at `path` as a string. Fails with an IOError (`null, err`)."},
    {"write", 3, "fs.write(path, text)", "Writes `text` to the file at `path`, replacing any existing content. Returns true, or fails with an IOError."},
    {"append", 3, "fs.append(path, text)", "Appends `text` to the end of the file at `path`. Returns true, or fails with an IOError."},
    {"exists", 3, "fs.exists(path)", "Returns `true` if a file or directory exists at `path`."},
    {"remove", 3, "fs.remove(path)", "Deletes the file at `path`. Returns true, or fails with an IOError."},
    {"rename", 3, "fs.rename(old, new)", "Renames or moves a file from `old` path to `new` path. Returns true, or fails with an IOError."},
    {"cwd", 3, "fs.cwd()", "Returns the current working directory as a string."}
};

static const LspItem path_items[] = {
    {"join", 3, "path.join(...)", "Joins path segments with `/` on every platform."},
    {"basename", 3, "path.basename(path)", "Returns the last component of a path (the file name)."},
    {"dirname", 3, "path.dirname(path)", "Returns the directory portion of a path, or `.` for a bare file name."},
    {"ext", 3, "path.ext(path)", "Returns the file extension including the dot, or an empty string if there is none."}
};

static const LspItem coroutine_items[] = {
    {"create", 3, "coroutine.create(fn)", "Creates a coroutine from a function. It starts in status \"new\" and runs on the first `resume`."},
    {"resume", 3, "coroutine.resume(co)", "Runs the coroutine until its next `yield` or its return and gives the values passed to them. Takes no other arguments. Resuming a finished coroutine fails with a StateError, and a runtime error inside it comes back as `null, err`."},
    {"yield", 3, "coroutine.yield(...)", "Suspends the current coroutine, passing values back to the caller of `resume`."},
    {"status", 3, "coroutine.status(co)", "Returns the coroutine status: \"new\", \"running\", \"suspended\" or \"dead\"."}
};

static const LspItem task_items[] = {
    {"run", 3, "task.run(fn)", "Queues `fn` to run on the same VM after the top-level script finishes, in queue order. Returns null."}
};

static const LspItem vm_items[] = {
    {"spawn", 3, "vm.spawn(path, timeout_ms?)", "Runs the script at `path` (found like an import) in an isolated VM on its own thread and returns a task handle. With `timeout_ms`, the child stops with a DeadlineError if it runs longer."},
    {"status", 3, "vm.status(task)", "Returns the status of an isolated VM task: \"running\", \"ok\" or \"error\"."},
    {"join", 3, "vm.join(task, timeout_ms?)", "Waits for the task and returns true, or null and an error. With `timeout_ms`, it stops waiting after that many milliseconds with a TimeoutError."},
    {"try_join", 3, "vm.try_join(task)", "Non-blocking check: true when the task succeeded, false while it is running, and null and an error when it failed."},
    {"cancel", 3, "vm.cancel(task)", "Requests cooperative cancellation; a later join reports a CancelledError. Returns true."}
};

static const LspItem os_items[] = {
    {"clock", 3, "os.clock()", "Returns the CPU time used by the process, in seconds."},
    {"time", 3, "os.time()", "Returns the current wall-clock time as a Unix timestamp in seconds."},
    {"getenv", 3, "os.getenv(name)", "Returns the value of the environment variable `name`, or null if not set."}
};

static const LspItem process_items[] = {
    {"clock", 3, "process.clock()", "Returns the CPU time used by the process, in seconds."},
    {"time", 3, "process.time()", "Returns the current wall-clock time as a Unix timestamp in seconds."},
    {"getenv", 3, "process.getenv(name)", "Returns the value of the environment variable `name`, or null if not set."},
    {"cwd", 3, "process.cwd()", "Returns the current working directory as a string."},
    {"platform", 3, "process.platform()", "Returns the platform name: \"linux\", \"macos\", \"windows\" or \"unknown\"."}
};

static const LspItem io_items[] = {
    {"write", 3, "io.write(...)", "Writes all arguments to stdout, with nothing between them and no newline."},
    {"read_line", 3, "io.read_line(prompt?)", "Reads one line from stdin, printing the optional `prompt` first. Returns null at the end of input."},
    {"read_file", 3, "io.read_file(path)", "Reads the entire contents of the file at `path` as a string. Same as `fs.read`."},
    {"write_file", 3, "io.write_file(path, text)", "Writes `text` to the file at `path`, replacing any existing content. Same as `fs.write`."},
    {"append_file", 3, "io.append_file(path, text)", "Appends `text` to the end of the file at `path`. Same as `fs.append`."}
};

static bool module_items(const char *module, const LspItem **items, int *count) {
    if (strcmp(module, "math") == 0) {
        *items = math_items; *count = (int)(sizeof(math_items) / sizeof(math_items[0])); return true;
    }
    if (strcmp(module, "bit") == 0) {
        *items = bit_items; *count = (int)(sizeof(bit_items) / sizeof(bit_items[0])); return true;
    }
    if (strcmp(module, "string") == 0) {
        *items = string_items; *count = (int)(sizeof(string_items) / sizeof(string_items[0])); return true;
    }
    if (strcmp(module, "array") == 0) {
        *items = array_items; *count = (int)(sizeof(array_items) / sizeof(array_items[0])); return true;
    }
    if (strcmp(module, "dict") == 0) {
        *items = dict_items; *count = (int)(sizeof(dict_items) / sizeof(dict_items[0])); return true;
    }
    if (strcmp(module, "fs") == 0) {
        *items = fs_items; *count = (int)(sizeof(fs_items) / sizeof(fs_items[0])); return true;
    }
    if (strcmp(module, "path") == 0) {
        *items = path_items; *count = (int)(sizeof(path_items) / sizeof(path_items[0])); return true;
    }
    if (strcmp(module, "coroutine") == 0) {
        *items = coroutine_items; *count = (int)(sizeof(coroutine_items) / sizeof(coroutine_items[0])); return true;
    }
    if (strcmp(module, "task") == 0) {
        *items = task_items; *count = (int)(sizeof(task_items) / sizeof(task_items[0])); return true;
    }
    if (strcmp(module, "vm") == 0) {
        *items = vm_items; *count = (int)(sizeof(vm_items) / sizeof(vm_items[0])); return true;
    }
    if (strcmp(module, "os") == 0) {
        *items = os_items; *count = (int)(sizeof(os_items) / sizeof(os_items[0])); return true;
    }
    if (strcmp(module, "process") == 0) {
        *items = process_items; *count = (int)(sizeof(process_items) / sizeof(process_items[0])); return true;
    }
    if (strcmp(module, "io") == 0) {
        *items = io_items; *count = (int)(sizeof(io_items) / sizeof(io_items[0])); return true;
    }
    return false;
}

static OpenDoc *request_doc(const char *json) {
    char *uri = extract_string(json, "uri");
    if (!uri) return NULL;
    OpenDoc *doc = find_doc(uri);
    free(uri);
    return doc;
}

static bool copy_doc_line(OpenDoc *doc, int wanted_line, char *out, size_t out_size) {
    if (!doc || !doc->text || wanted_line < 0 || out_size == 0) return false;
    const char *line_start = doc->text;
    int line = 0;
    while (*line_start && line < wanted_line) {
        const char *nl = strchr(line_start, '\n');
        if (!nl) return false;
        line_start = nl + 1;
        line++;
    }
    if (line != wanted_line) return false;
    const char *line_end = strchr(line_start, '\n');
    size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
    if (len >= out_size) len = out_size - 1;
    memcpy(out, line_start, len);
    out[len] = '\0';
    if (len > 0 && out[len - 1] == '\r') out[len - 1] = '\0';
    return true;
}

static int count_doc_lines(OpenDoc *doc) {
    if (!doc || !doc->text || doc->text[0] == '\0') return 1;
    int lines = 1;
    for (const char *p = doc->text; *p; p++) {
        if (*p == '\n') lines++;
    }
    return lines;
}

static bool word_at_position(OpenDoc *doc, int line, int character,
                             char *word, size_t word_size, int *start_char, int *end_char) {
    char text_line[2048];
    if (!copy_doc_line(doc, line, text_line, sizeof(text_line))) return false;
    int len = (int)strlen(text_line);
    if (character < 0) character = 0;

    int pos = byte_offset_from_utf16(text_line, character);
    if (pos == len && pos > 0) pos--;
    if (pos < len && !is_ident_char(text_line[pos]) && pos > 0 && is_ident_char(text_line[pos - 1])) pos--;
    if (pos >= len || !is_ident_char(text_line[pos])) return false;

    int start = pos;
    int end = pos + 1;
    while (start > 0 && is_ident_char(text_line[start - 1])) start--;
    while (end < len && is_ident_char(text_line[end])) end++;

    size_t word_len = (size_t)(end - start);
    if (word_len == 0 || word_len >= word_size) return false;
    memcpy(word, text_line + start, word_len);
    word[word_len] = '\0';
    if (start_char) *start_char = utf16_units_for_bytes(text_line, (size_t)start);
    if (end_char) *end_char = utf16_units_for_bytes(text_line, (size_t)end);
    return true;
}

static bool module_context_at(OpenDoc *doc, int line, int character,
                              char *module, size_t module_size) {
    char text_line[2048];
    if (!copy_doc_line(doc, line, text_line, sizeof(text_line))) return false;
    int len = (int)strlen(text_line);
    if (character < 0) character = 0;
    character = byte_offset_from_utf16(text_line, character);
    if (character > len) character = len;

    int i = character - 1;
    while (i >= 0 && (is_ident_char(text_line[i]) || isspace((unsigned char)text_line[i]))) i--;
    if (i < 0 || text_line[i] != '.') return false;
    int end = i;
    i--;
    while (i >= 0 && isspace((unsigned char)text_line[i])) i--;
    int module_end = i + 1;
    while (i >= 0 && is_ident_char(text_line[i])) i--;
    int module_start = i + 1;
    if (module_start >= module_end) return false;

    size_t len_module = (size_t)(module_end - module_start);
    if (len_module >= module_size) return false;
    (void)end;
    memcpy(module, text_line + module_start, len_module);
    module[len_module] = '\0';
    return true;
}

static char *trim_line(char *line) {
    char *start = line;
    while (*start && isspace((unsigned char)*start)) start++;
    char *end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return start;
}

static bool parse_symbol_line(const char *line, char *name, size_t name_size,
                              int *start_char, int *kind) {
    const char *p = line;
    while (*p && isspace((unsigned char)*p)) p++;
    if (strncmp(p, "export", 6) == 0 && isspace((unsigned char)p[6])) {
        p = skip_ws(p + 6);
    }

    int symbol_kind = 13;
    if (strncmp(p, "type", 4) == 0 && isspace((unsigned char)p[4])) {
        p = skip_ws(p + 4);
        symbol_kind = 5;
    } else if (strncmp(p, "extern", 6) == 0 && isspace((unsigned char)p[6])) {
        p = skip_ws(p + 6);
        if (strncmp(p, "fn", 2) == 0 && isspace((unsigned char)p[2])) {
            p = skip_ws(p + 2);
            symbol_kind = 12;
        } else if (strncmp(p, "const", 5) == 0 && isspace((unsigned char)p[5])) {
            p = skip_ws(p + 5);
            symbol_kind = 14;
        } else {
            return false;
        }
    } else if (strncmp(p, "import", 6) == 0 && isspace((unsigned char)p[6])) {
        const char *alias = strstr(p, " as ");
        if (alias) {
            p = skip_ws(alias + 4);
            symbol_kind = 2;
        } else {
            p = strchr(p, '"');
            if (!p) return false;
            const char *end = strchr(p + 1, '"');
            if (!end) return false;
            const char *base = p + 1;
            for (const char *s = p + 1; s < end; s++) {
                if (*s == '/') base = s + 1;
            }
            const char *dot = NULL;
            for (const char *s = base; s < end; s++) {
                if (*s == '.') dot = s;
            }
            const char *name_end = dot ? dot : end;
            size_t len = (size_t)(name_end - base);
            if (len == 0 || len >= name_size) return false;
            memcpy(name, base, len);
            name[len] = '\0';
            if (start_char) *start_char = (int)(base - line);
            if (kind) *kind = 2;
            return true;
        }
    } else if (strncmp(p, "fn", 2) == 0 && isspace((unsigned char)p[2])) {
        p = skip_ws(p + 2);
        symbol_kind = 12;
    } else if (strncmp(p, "struct", 6) == 0 && isspace((unsigned char)p[6])) {
        p = skip_ws(p + 6);
        symbol_kind = 23;
    } else if (strncmp(p, "enum", 4) == 0 && isspace((unsigned char)p[4])) {
        p = skip_ws(p + 4);
        symbol_kind = 10;
    } else if (strncmp(p, "let", 3) == 0 && isspace((unsigned char)p[3])) {
        p = skip_ws(p + 3);
        symbol_kind = 13;
    } else if (strncmp(p, "const", 5) == 0 && isspace((unsigned char)p[5])) {
        p = skip_ws(p + 5);
        symbol_kind = 14;
    } else {
        return false;
    }

    if (!is_ident_start_char(*p) && *p != '@') return false;
    if (*p == '@') p++;
    if (!is_ident_start_char(*p)) return false;

    const char *start = p;
    p++;
    while (is_ident_char(*p) || *p == '.') p++;
    size_t len = (size_t)(p - start);
    if (len == 0 || len >= name_size) return false;
    memcpy(name, start, len);
    name[len] = '\0';
    if (start_char) *start_char = (int)(start - line);
    if (kind) *kind = symbol_kind;
    return true;
}

static const LspItem *find_known_item(const char *name) {
    for (size_t i = 0; i < sizeof(keyword_items) / sizeof(keyword_items[0]); i++) {
        if (strcmp(keyword_items[i].label, name) == 0) return &keyword_items[i];
    }
    for (size_t i = 0; i < sizeof(builtin_items) / sizeof(builtin_items[0]); i++) {
        if (strcmp(builtin_items[i].label, name) == 0) return &builtin_items[i];
    }
    for (size_t i = 0; i < sizeof(type_items) / sizeof(type_items[0]); i++) {
        if (strcmp(type_items[i].label, name) == 0) return &type_items[i];
    }
    const char *dot = strchr(name, '.');
    if (dot) {
        char module[64];
        size_t module_len = (size_t)(dot - name);
        if (module_len < sizeof(module)) {
            memcpy(module, name, module_len);
            module[module_len] = '\0';
            const LspItem *items = NULL;
            int count = 0;
            if (module_items(module, &items, &count)) {
                const char *member = dot + 1;
                for (int i = 0; i < count; i++) {
                    if (strcmp(items[i].label, member) == 0) return &items[i];
                }
            }
        }
    }
    return NULL;
}

static void append_completion_item(JsonBuffer *json, bool *first, const LspItem *item) {
    if (!*first && !json_buffer_append(json, ",")) return;
    if (!json_buffer_append(json, "{\"label\":") ||
        !json_buffer_append_string(json, item->label) ||
        !json_buffer_appendf(json, ",\"kind\":%d,\"detail\":", item->kind) ||
        !json_buffer_append_string(json, item->detail ? item->detail : "") ||
        !json_buffer_append(json, ",\"documentation\":{\"kind\":\"markdown\",\"value\":") ||
        !json_buffer_append_string(json, item->doc ? item->doc : "") ||
        !json_buffer_append(json, "}}")) {
        return;
    }
    *first = false;
}

static void append_completion_symbol(JsonBuffer *json, bool *first,
                                     const char *name, int kind) {
    LspItem item = {name, kind == 12 ? 3 : (kind == 23 ? 22 : kind == 10 ? 13 : 6),
                    "document symbol", "Declared in this document."};
    append_completion_item(json, first, &item);
}

static void append_doc_symbol_completions(OpenDoc *doc, JsonBuffer *json, bool *first) {
    const char *line_start = doc->text;
    while (line_start && *line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char *line = malloc(len + 1);
        if (!line) {
            json->failed = true;
            return;
        }
        memcpy(line, line_start, len);
        line[len] = '\0';
        char name[128];
        int start = 0;
        int kind = 13;
        if (parse_symbol_line(line, name, sizeof(name), &start, &kind)) {
            append_completion_symbol(json, first, name, kind);
        }
        free(line);
        if (!line_end) break;
        line_start = line_end + 1;
    }
}

static bool find_doc_symbol_detail(OpenDoc *doc, const char *needle,
                                   char *detail, size_t detail_size,
                                   int *line_out, int *start_out, int *end_out) {
    if (!doc || !doc->text || !needle || needle[0] == '\0') return false;
    const char *line_start = doc->text;
    int line_no = 0;
    while (*line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char line[2048];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, line_start, len);
        line[len] = '\0';

        char name[128];
        int start = 0;
        int kind = 13;
        if (parse_symbol_line(line, name, sizeof(name), &start, &kind) &&
            strcmp(name, needle) == 0) {
            char tmp[2048];
            memcpy(tmp, line, strlen(line) + 1);
            char *trimmed = trim_line(tmp);
            snprintf(detail, detail_size, "%s", trimmed);
            if (line_out) *line_out = line_no;
            if (start_out) *start_out = start;
            if (end_out) *end_out = start + (int)strlen(name);
            (void)kind;
            return true;
        }
        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }
    return false;
}

static void handle_completion(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    bool first = true;
    int line = extract_int(json, "line");
    int character = extract_int(json, "character");
    char module[64];

    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"isIncomplete\":false,\"items\":[", id);

    if (doc && module_context_at(doc, line, character, module, sizeof(module))) {
        const LspItem *items = NULL;
        int count = 0;
        if (module_items(module, &items, &count)) {
            for (int i = 0; i < count; i++) {
                append_completion_item(&response, &first, &items[i]);
            }
        }
    } else {
        for (size_t i = 0; i < sizeof(keyword_items) / sizeof(keyword_items[0]); i++) {
            append_completion_item(&response, &first, &keyword_items[i]);
        }
        for (size_t i = 0; i < sizeof(builtin_items) / sizeof(builtin_items[0]); i++) {
            append_completion_item(&response, &first, &builtin_items[i]);
        }
        for (size_t i = 0; i < sizeof(type_items) / sizeof(type_items[0]); i++) {
            append_completion_item(&response, &first, &type_items[i]);
        }
        if (doc) append_doc_symbol_completions(doc, &response, &first);
    }

    json_buffer_append(&response, "]}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

static void handle_hover(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    int line = extract_int(json, "line");
    int character = extract_int(json, "character");
    char word[128];
    char qualified[256];
    int start = 0, end = 0;
    JsonBuffer response;
    json_buffer_init(&response, 4096);

    if (!doc || !word_at_position(doc, line, character, word, sizeof(word), &start, &end)) {
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        return;
    }

    char module[64];
    qualified[0] = '\0';
    if (module_context_at(doc, line, character, module, sizeof(module))) {
        snprintf(qualified, sizeof(qualified), "%s.%s", module, word);
    }

    const LspItem *item = qualified[0] ? find_known_item(qualified) : find_known_item(word);
    if (!item) item = find_known_item(word);
    if (!item) {
        char detail_line[2048];
        int def_line = 0, def_start = 0, def_end = 0;
        if (find_doc_symbol_detail(doc, word, detail_line, sizeof(detail_line),
                                   &def_line, &def_start, &def_end)) {
            json_buffer_appendf(&response,
                "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"contents\":{\"kind\":\"markdown\","
                "\"value\":", id);
            JsonBuffer hover_text;
            json_buffer_init(&hover_text, strlen(detail_line) + 64);
            json_buffer_append(&hover_text, "`");
            json_buffer_append(&hover_text, detail_line);
            json_buffer_append(&hover_text, "`\n\nDeclared in this document.");
            if (!hover_text.failed) json_buffer_append_string(&response, hover_text.data);
            else response.failed = true;
            json_buffer_free(&hover_text);
            json_buffer_appendf(&response,
                "},\"range\":{\"start\":{\"line\":%d,"
                "\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}}}",
                line, start, line, end);
            write_buffer_response(&response, id);
            json_buffer_free(&response);
            (void)def_line;
            (void)def_start;
            (void)def_end;
            return;
        }
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        return;
    }

    JsonBuffer hover_text;
    json_buffer_init(&hover_text, 1024);
    json_buffer_append(&hover_text, "`");
    json_buffer_append(&hover_text, item->detail ? item->detail : item->label);
    json_buffer_append(&hover_text, "`\n\n");
    json_buffer_append(&hover_text, item->doc ? item->doc : "");
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"contents\":{\"kind\":\"markdown\","
        "\"value\":", id);
    if (!hover_text.failed) json_buffer_append_string(&response, hover_text.data);
    else response.failed = true;
    json_buffer_free(&hover_text);
    json_buffer_appendf(&response,
        "},\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
        "\"end\":{\"line\":%d,\"character\":%d}}}}",
        line, start, line, end);
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

static void handle_document_symbols(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    bool first = true;
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", id);

    if (doc && doc->text) {
        const char *line_start = doc->text;
        int line_no = 0;
        while (*line_start) {
            const char *line_end = strchr(line_start, '\n');
            size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
            char *line = malloc(len + 1);
            if (!line) {
                response.failed = true;
                break;
            }
            memcpy(line, line_start, len);
            line[len] = '\0';

            char name[128];
            int start = 0;
            int kind = 13;
            if (parse_symbol_line(line, name, sizeof(name), &start, &kind)) {
                int line_utf16 = utf16_units_for_bytes(line, strlen(line));
                int start_utf16 = utf16_units_for_bytes(line, (size_t)start);
                int end_utf16 = utf16_units_for_bytes(line, (size_t)start + strlen(name));
                if (!first) json_buffer_append(&response, ",");
                json_buffer_append(&response, "{\"name\":");
                json_buffer_append_string(&response, name);
                json_buffer_appendf(&response,
                    ",\"kind\":%d,\"range\":{\"start\":{\"line\":%d,\"character\":0},"
                    "\"end\":{\"line\":%d,\"character\":%d}},\"selectionRange\":{\"start\":{\"line\":%d,"
                    "\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}}",
                    kind, line_no, line_no, line_utf16, line_no, start_utf16, line_no,
                    end_utf16);
                first = false;
            }

            free(line);
            if (!line_end) break;
            line_start = line_end + 1;
            line_no++;
        }
    }

    json_buffer_append(&response, "]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

static bool find_definition(OpenDoc *doc, const char *needle, int *line_out,
                            int *start_out, int *end_out) {
    if (!doc || !doc->text || !needle || needle[0] == '\0') return false;
    const char *line_start = doc->text;
    int line_no = 0;
    while (*line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char line[2048];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, line_start, len);
        line[len] = '\0';

        char name[128];
        int start = 0;
        int kind = 13;
        if (parse_symbol_line(line, name, sizeof(name), &start, &kind) &&
            strcmp(name, needle) == 0) {
            *line_out = line_no;
            *start_out = utf16_units_for_bytes(line, (size_t)start);
            *end_out = utf16_units_for_bytes(line, (size_t)start + strlen(name));
            return true;
        }
        (void)kind;
        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }
    return false;
}

static void handle_definition(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    int line = extract_int(json, "line");
    int character = extract_int(json, "character");
    char word[128];
    JsonBuffer response;
    json_buffer_init(&response, 4096);
    int start = 0, end = 0;
    int def_line = 0, def_start = 0, def_end = 0;

    char *uri = extract_string(json, "uri");
    if (!doc || !uri ||
        !word_at_position(doc, line, character, word, sizeof(word), &start, &end) ||
        !find_definition(doc, word, &def_line, &def_start, &def_end)) {
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        free(uri);
        return;
    }

    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"uri\":", id);
    json_buffer_append_string(&response, uri);
    json_buffer_appendf(&response,
        ",\"range\":{\"start\":{\"line\":%d,"
        "\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}}}",
        def_line, def_start, def_line, def_end);
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(uri);
}

static const char *signature_for_name(const char *name) {
    if (strcmp(name, "print") == 0) return "print(...)";
    if (strcmp(name, "len") == 0) return "len(value)";
    if (strcmp(name, "push") == 0) return "push(array, value)";
    if (strcmp(name, "type") == 0) return "type(value)";
    if (strcmp(name, "tostring") == 0) return "tostring(value)";
    if (strcmp(name, "tonumber") == 0) return "tonumber(value)";
    if (strcmp(name, "input") == 0) return "input(prompt?)";
    if (strcmp(name, "math.pow") == 0) return "math.pow(base, exponent)";
    if (strcmp(name, "math.clamp") == 0) return "math.clamp(value, min, max)";
    if (strcmp(name, "bit.band") == 0) return "bit.band(a, b, ...)";
    if (strcmp(name, "bit.bor") == 0) return "bit.bor(a, b, ...)";
    if (strcmp(name, "bit.bxor") == 0) return "bit.bxor(a, b, ...)";
    if (strcmp(name, "bit.bnot") == 0) return "bit.bnot(x)";
    if (strcmp(name, "bit.lshift") == 0) return "bit.lshift(x, n)";
    if (strcmp(name, "bit.rshift") == 0) return "bit.rshift(x, n)";
    if (strcmp(name, "bit.arshift") == 0) return "bit.arshift(x, n)";
    if (strcmp(name, "array.push") == 0) return "array.push(array, value)";
    if (strcmp(name, "array.get") == 0) return "array.get(array, index)";
    if (strcmp(name, "dict.get") == 0) return "dict.get(dict, key, default?)";
    if (strcmp(name, "dict.set") == 0) return "dict.set(dict, key, value)";
    if (strcmp(name, "dict.require") == 0) return "dict.require(dict, key)";
    if (strcmp(name, "string.sub") == 0) return "string.sub(string, start, end?)";
    if (strcmp(name, "string.replace") == 0) return "string.replace(string, old, new)";
    if (strcmp(name, "task.run") == 0) return "task.run(function)";
    if (strcmp(name, "coroutine.resume") == 0) return "coroutine.resume(coroutine, ...)";
    return NULL;
}

static bool call_name_at(OpenDoc *doc, int line, int character, char *name, size_t name_size) {
    char text_line[2048];
    if (!copy_doc_line(doc, line, text_line, sizeof(text_line))) return false;
    int len = (int)strlen(text_line);
    character = byte_offset_from_utf16(text_line, character);
    if (character > len) character = len;
    int paren = -1;
    int depth = 0;
    for (int i = character - 1; i >= 0; i--) {
        if (text_line[i] == ')') depth++;
        else if (text_line[i] == '(') {
            if (depth == 0) { paren = i; break; }
            depth--;
        }
    }
    if (paren <= 0) return false;
    int end = paren;
    int start = end - 1;
    while (start >= 0 && (is_ident_char(text_line[start]) || text_line[start] == '.')) start--;
    start++;
    if (start >= end) return false;
    size_t len_name = (size_t)(end - start);
    if (len_name >= name_size) return false;
    memcpy(name, text_line + start, len_name);
    name[len_name] = '\0';
    return true;
}

static bool find_doc_signature(OpenDoc *doc, const char *needle, char *out, size_t out_size) {
    if (!doc || !doc->text || !needle || strchr(needle, '.')) return false;
    const char *line_start = doc->text;
    while (*line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char line[2048];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, line_start, len);
        line[len] = '\0';
        char tmp[2048];
        memcpy(tmp, line, strlen(line) + 1);
        char *p = trim_line(tmp);
        if (strncmp(p, "export", 6) == 0 && isspace((unsigned char)p[6])) p = (char *)skip_ws(p + 6);
        if (strncmp(p, "extern", 6) == 0 && isspace((unsigned char)p[6])) p = (char *)skip_ws(p + 6);
        if (strncmp(p, "fn", 2) == 0 && isspace((unsigned char)p[2])) {
            const char *name_start = skip_ws(p + 2);
            const char *name_end = name_start;
            while (is_ident_char(*name_end) || *name_end == '.') name_end++;
            size_t name_len = (size_t)(name_end - name_start);
            if (name_len == strlen(needle) && memcmp(name_start, needle, name_len) == 0) {
                snprintf(out, out_size, "%s", p);
                return true;
            }
        }
        if (!line_end) break;
        line_start = line_end + 1;
    }
    return false;
}

static void handle_signature_help(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    int line = extract_int(json, "line");
    int character = extract_int(json, "character");
    char name[160];
    JsonBuffer response;
    json_buffer_init(&response, 4096);
    const char *sig = NULL;
    name[0] = '\0';

    if (doc && call_name_at(doc, line, character, name, sizeof(name))) {
        sig = signature_for_name(name);
    }
    char doc_sig[2048];
    if (!sig && name[0] && doc && find_doc_signature(doc, name, doc_sig, sizeof(doc_sig))) {
        sig = doc_sig;
    }
    if (!sig) {
        json_buffer_appendf(&response,
            "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"signatures\":[],\"activeSignature\":0,\"activeParameter\":0}}",
            id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        return;
    }

    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"signatures\":[{\"label\":", id);
    json_buffer_append_string(&response, sig);
    json_buffer_append(&response, "}],"
        "\"activeSignature\":0,\"activeParameter\":0}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

static void handle_rename(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    int line = extract_int(json, "line");
    int character = extract_int(json, "character");
    char *new_name = extract_string(json, "newName");
    char *uri = extract_string(json, "uri");
    char old_name[128];
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    bool first = true;
    int start = 0, end = 0;

    if (!doc || !uri || !new_name || !word_at_position(doc, line, character, old_name, sizeof(old_name), &start, &end)) {
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        free(new_name);
        free(uri);
        return;
    }

    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"changes\":{", id);
    json_buffer_append_string(&response, uri);
    json_buffer_append(&response, ":[");

    const char *line_start = doc->text;
    int line_no = 0;
    while (*line_start) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        char *line_buf = malloc(len + 1);
        if (!line_buf) {
            response.failed = true;
            break;
        }
        memcpy(line_buf, line_start, len);
        line_buf[len] = '\0';

        const char *p = line_buf;
        while ((p = find_identifier_use(p, old_name)) != NULL) {
            int byte_start = (int)(p - line_buf);
            int byte_end = byte_start + (int)strlen(old_name);
            int s = utf16_units_for_bytes(line_buf, (size_t)byte_start);
            int e = utf16_units_for_bytes(line_buf, (size_t)byte_end);
            if (!first) json_buffer_append(&response, ",");
            first = false;
            json_buffer_appendf(&response,
                "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,"
                "\"character\":%d}},\"newText\":",
                line_no, s, line_no, e);
            json_buffer_append_string(&response, new_name);
            json_buffer_append(&response, "}");
            p += strlen(old_name);
        }

        free(line_buf);
        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }

    json_buffer_append(&response, "]}}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(new_name);
    free(uri);
}

/* Formatting
 *
 * The formatter indents each line by the blocks open at its start. It scans
 * strings and comments the way the lexer does, so keywords inside them do
 * not count, and a line that starts inside a multi-line string or block
 * comment is kept as written, since its leading spaces can be part of a
 * string.
 *
 * Blocks are fn, if, for, while, loop, struct and try, each closed by end, and the
 * brackets ( [ {. else, elseif and catch close one block and open the next.
 * The blocks opened on one line add one indent level together, so the body
 * of `call(fn(x)` is indented once and `end)` closes both. A fn in a type
 * (after ':', on a type or extern line, or inside a function type's
 * parameters) has no body and opens nothing.
 *
 * A dict or shape written over several lines opens with `&<` at the end of
 * a line and closes with a line that starts with `>`. Elsewhere `>` can be a
 * comparison, so a `&< ... >` on one line opens nothing. */

typedef enum {
    FMT_CODE,
    FMT_STRING,        /* "..." */
    FMT_INTERP,        /* _"..." */
    FMT_BLOCK_COMMENT  /* //[[ ... ]] */
} FmtMode;

typedef struct {
    int line;              /* the line that opened the block */
    bool angle;            /* a &< ... > that a leading > closes */
} FmtOpen;

typedef struct {
    FmtMode mode;
    int interp_depth;      /* brace depth of an interpolation in _"..." */
    bool interp_quote;     /* inside a "..." in an interpolation */
    FmtOpen *open;         /* the open blocks, innermost last */
    int open_count;
    int open_capacity;
    int type_floor;        /* open_count inside a function type's (), or -1 */
    bool type_fn_pending;  /* the next ( starts a function type's parameters */
    char prev;             /* last punctuation, 'w' after a word, 's' after a string */
    char prev2;
    bool failed;
} FmtState;

static void fmt_open(FmtState *st, int line, bool angle) {
    if (st->open_count == st->open_capacity) {
        int capacity = st->open_capacity < 16 ? 16 : st->open_capacity * 2;
        FmtOpen *open = realloc(st->open, sizeof(FmtOpen) * (size_t)capacity);
        if (!open) {
            st->failed = true;
            return;
        }
        st->open = open;
        st->open_capacity = capacity;
    }
    st->open[st->open_count++] = (FmtOpen){ line, angle };
}

static void fmt_close(FmtState *st) {
    if (st->open_count > 0) st->open_count--;
    if (st->type_floor >= 0 && st->open_count < st->type_floor) st->type_floor = -1;
}

/* The indent level: the number of distinct lines with an open block. */
static int fmt_indent(const FmtState *st) {
    int levels = 0;
    for (int i = 0; i < st->open_count; i++) {
        if (i == 0 || st->open[i].line != st->open[i - 1].line) levels++;
    }
    return levels;
}

/* True when only spaces or a comment follow position i on the line. */
static bool fmt_rest_is_blank(const char *text, size_t i, size_t length) {
    while (i < length && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r')) i++;
    return i == length || (text[i] == '/' && i + 1 < length && text[i + 1] == '/');
}

static bool fmt_word_is(const char *word, size_t length, const char *keyword) {
    return strlen(keyword) == length && memcmp(word, keyword, length) == 0;
}

static void fmt_note(FmtState *st, char kind) {
    st->prev2 = st->prev;
    st->prev = kind;
}

/* Scans one line, without its newline, and updates the open blocks. Returns
   the line's indent: the open blocks left after its leading closers. */
static int fmt_scan_line(FmtState *st, const char *text, size_t length, int line_no) {
    int indent = -1;
    bool decl_line = false;  /* a type alias or extern declaration */
    size_t i = 0;

    while (i < length && !st->failed) {
        char c = text[i];

        if (st->mode == FMT_BLOCK_COMMENT) {
            if (c == ']' && i + 1 < length && text[i + 1] == ']') {
                st->mode = FMT_CODE;
                i += 2;
            } else {
                i++;
            }
            continue;
        }
        if (st->mode == FMT_STRING) {
            if (c == '\\') {
                i += 2;
            } else {
                if (c == '"') st->mode = FMT_CODE;
                i++;
            }
            continue;
        }
        if (st->mode == FMT_INTERP) {
            if (c == '\\') {
                i += 2;
                continue;
            }
            if (st->interp_depth == 0) {
                if (c == '"') st->mode = FMT_CODE;
                else if (c == '{') st->interp_depth = 1;
            } else if (c == '"') {
                st->interp_quote = !st->interp_quote;
            } else if (!st->interp_quote && c == '{') {
                st->interp_depth++;
            } else if (!st->interp_quote && c == '}') {
                st->interp_depth--;
            }
            i++;
            continue;
        }

        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        if (c == '/' && i + 1 < length && text[i + 1] == '/') {
            if (i + 3 < length && text[i + 2] == '[' && text[i + 3] == '[') {
                st->mode = FMT_BLOCK_COMMENT;
                i += 4;
                continue;
            }
            break; /* a line comment ends the line */
        }

        bool type_fn_pending = st->type_fn_pending;
        st->type_fn_pending = false;

        if (c == '"' || (c == '_' && i + 1 < length && text[i + 1] == '"')) {
            if (indent < 0) indent = fmt_indent(st);
            if (c == '_') {
                st->mode = FMT_INTERP;
                st->interp_depth = 0;
                st->interp_quote = false;
                i += 2;
            } else {
                st->mode = FMT_STRING;
                i++;
            }
            fmt_note(st, 's');
            continue;
        }

        if (is_ident_char(c)) {
            size_t start = i;
            while (i < length && is_ident_char(text[i])) i++;
            const char *word = text + start;
            size_t word_len = i - start;
            bool field = st->prev == '.';

            if (!field && fmt_word_is(word, word_len, "end")) {
                fmt_close(st);
            } else if (!field && (fmt_word_is(word, word_len, "else") ||
                                  fmt_word_is(word, word_len, "elseif") ||
                                  fmt_word_is(word, word_len, "catch"))) {
                fmt_close(st);
                if (indent < 0) indent = fmt_indent(st);
                fmt_open(st, line_no, false);
            } else {
                if (indent < 0) indent = fmt_indent(st);
                if (field) {
                    /* a field or method name, never a keyword */
                } else if (fmt_word_is(word, word_len, "if") ||
                           fmt_word_is(word, word_len, "for") ||
                           fmt_word_is(word, word_len, "while") ||
                           fmt_word_is(word, word_len, "loop") ||
                           fmt_word_is(word, word_len, "struct") ||
                           fmt_word_is(word, word_len, "try")) {
                    fmt_open(st, line_no, false);
                } else if (fmt_word_is(word, word_len, "fn")) {
                    bool in_type = decl_line || st->prev == ':' ||
                                   (st->prev == '[' && st->prev2 == ':') ||
                                   (st->type_floor >= 0 && st->open_count >= st->type_floor);
                    if (in_type) st->type_fn_pending = true;
                    else fmt_open(st, line_no, false);
                } else if (fmt_word_is(word, word_len, "extern")) {
                    decl_line = true;
                } else if (fmt_word_is(word, word_len, "type")) {
                    /* `type Name = ...` declares an alias; `type(x)` is a call. */
                    size_t j = i;
                    while (j < length && (text[j] == ' ' || text[j] == '\t')) j++;
                    if (j < length && (isalpha((unsigned char)text[j]) || text[j] == '_')) {
                        decl_line = true;
                    }
                }
            }
            fmt_note(st, 'w');
            continue;
        }

        if (c == '&' && i + 1 < length && text[i + 1] == '<' &&
            fmt_rest_is_blank(text, i + 2, length)) {
            if (indent < 0) indent = fmt_indent(st);
            fmt_open(st, line_no, true);
            fmt_note(st, '<');
            i += 2;
            continue;
        }

        if (c == ')' || c == ']' || c == '}') {
            fmt_close(st);
        } else if (c == '>' && indent < 0 && st->open_count > 0 &&
                   st->open[st->open_count - 1].angle) {
            fmt_close(st);
        } else {
            if (indent < 0) indent = fmt_indent(st);
            if (c == '(' || c == '[' || c == '{') {
                fmt_open(st, line_no, false);
                if (c == '(' && type_fn_pending && st->type_floor < 0) {
                    st->type_floor = st->open_count;
                }
            }
        }
        fmt_note(st, c);
        i++;
    }

    return indent < 0 ? fmt_indent(st) : indent;
}

static void handle_formatting(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    JsonBuffer formatted;
    JsonBuffer response;
    json_buffer_init(&formatted, doc && doc->text ? strlen(doc->text) + 256 : 256);
    json_buffer_init(&response, doc && doc->text ? strlen(doc->text) + 512 : 512);

    if (!doc || !doc->text) {
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[]}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        json_buffer_free(&formatted);
        return;
    }

    FmtState st = {0};
    st.mode = FMT_CODE;
    st.type_floor = -1;
    const char *line_start = doc->text;
    int line_no = 0;
    while (*line_start && !formatted.failed) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        if (len > 0 && line_start[len - 1] == '\r') len--;

        bool starts_in_code = st.mode == FMT_CODE;
        int indent = fmt_scan_line(&st, line_start, len, line_no);
        if (st.failed) {
            formatted.failed = true;
            break;
        }

        if (!starts_in_code) {
            /* Inside a multi-line string or block comment: keep it as written. */
            json_buffer_append_bytes(&formatted, line_start, len);
        } else {
            size_t begin = 0;
            size_t end = len;
            while (begin < end && (line_start[begin] == ' ' || line_start[begin] == '\t')) begin++;
            /* Trailing spaces belong to the text when the line ends inside a string. */
            if (st.mode == FMT_CODE) {
                while (end > begin && (line_start[end - 1] == ' ' || line_start[end - 1] == '\t')) end--;
            }
            if (begin < end) {
                for (int i = 0; i < indent; i++) {
                    if (!json_buffer_append(&formatted, "    ")) break;
                }
                json_buffer_append_bytes(&formatted, line_start + begin, end - begin);
            }
        }
        json_buffer_append(&formatted, "\n");

        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }
    free(st.open);

    int line_count = count_doc_lines(doc);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":%d,\"character\":0}},\"newText\":",
        id, line_count);
    if (!formatted.failed) json_buffer_append_string(&response, formatted.data);
    else response.failed = true;
    json_buffer_append(&response, "}]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    json_buffer_free(&formatted);
}

/* Semantic tokens
 *
 * Only names get semantic tokens, with the standard token types and
 * modifiers that every color theme styles, light or dark; keywords,
 * strings, numbers and comments are left to the grammar. The real lexer
 * reads the document, so strings, comments and interpolation never look
 * like code. A first pass collects the names the document declares; the
 * second classifies each name by those and by its neighbours: a name after
 * '.' is a property (a method when called), a name before '(' is a
 * function, a name after ':' is a type, and the parameters of each
 * function are known inside its body. */

enum {
    ST_NAMESPACE, ST_TYPE, ST_STRUCT, ST_ENUM, ST_ENUM_MEMBER, ST_FUNCTION,
    ST_METHOD, ST_PARAMETER, ST_VARIABLE, ST_PROPERTY
};
#define SM_DECLARATION 1
#define SM_READONLY 2
#define SM_DEFAULT_LIBRARY 4

/* The legend handle_initialize announces, in the order of the enum above. */
#define LSP_SEMANTIC_TOKEN_TYPES \
    "\"namespace\",\"type\",\"struct\",\"enum\",\"enumMember\",\"function\"," \
    "\"method\",\"parameter\",\"variable\",\"property\""
#define LSP_SEMANTIC_TOKEN_MODIFIERS "\"declaration\",\"readonly\",\"defaultLibrary\""

typedef struct {
    const char *start;
    int length;
} LspName;

typedef struct {
    LspName *items;
    int count;
    int capacity;
    bool failed;
} LspNameSet;

static void name_set_add(LspNameSet *set, const char *start, int length) {
    if (set->count == set->capacity) {
        int capacity = set->capacity < 16 ? 16 : set->capacity * 2;
        LspName *items = realloc(set->items, sizeof(LspName) * (size_t)capacity);
        if (!items) {
            set->failed = true;
            return;
        }
        set->items = items;
        set->capacity = capacity;
    }
    set->items[set->count++] = (LspName){start, length};
}

static bool name_set_has(const LspNameSet *set, const char *start, int length) {
    for (int i = set->count - 1; i >= 0; i--) {
        if (set->items[i].length == length && memcmp(set->items[i].start, start, (size_t)length) == 0) {
            return true;
        }
    }
    return false;
}

static bool token_text_is(const Token *token, const char *text) {
    size_t length = strlen(text);
    return token->type == TOKEN_IDENTIFIER && (size_t)token->length == length &&
           memcmp(token->start, text, length) == 0;
}

static bool name_in_list(const Token *token, const char *const *names, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (token_text_is(token, names[i])) return true;
    }
    return false;
}

static const char *const lsp_std_modules[] = {
    "math", "bit", "string", "array", "dict", "io", "fs", "path", "os", "process",
    "task", "vm", "coroutine"
};
static const char *const lsp_builtin_functions[] = {
    "print", "len", "push", "type", "tostring", "tonumber", "assert", "error", "input",
    "Err", "Error"
};
static const char *const lsp_primitive_types[] = {
    "number", "string", "bool", "any", "unknown"
};

#define LSP_COUNT(array) (sizeof(array) / sizeof((array)[0]))

/* Every token of `text`, without lexical errors. */
static Token *lsp_tokenize(const char *text, int *count) {
    Scanner scanner;
    scanner_init(&scanner, text);
    Token *tokens = NULL;
    int capacity = 0;
    *count = 0;
    for (;;) {
        Token token = scan_token(&scanner);
        if (token.type == TOKEN_EOF) break;
        if (token.type == TOKEN_ERROR) continue;
        if (*count == capacity) {
            capacity = capacity < 256 ? 256 : capacity * 2;
            Token *grown = realloc(tokens, sizeof(Token) * (size_t)capacity);
            if (!grown) {
                free(tokens);
                *count = 0;
                return NULL;
            }
            tokens = grown;
        }
        tokens[(*count)++] = token;
    }
    return tokens;
}

typedef struct {
    const char *text;
    Token *tokens;
    int count;
    /* What the document declares. */
    LspNameSet structs, enums, functions, constants, namespaces, types;
    /* Byte offset of each line's start, for columns. */
    int *line_starts;
    int line_count;
    /* The encoded tokens: five ints each. */
    int *data;
    int data_count;
    int data_capacity;
    int last_line;
    int last_start;
    bool failed;
} LspSemantic;

static bool token_is(const LspSemantic *s, int i, MgTokenType type) {
    return i >= 0 && i < s->count && s->tokens[i].type == type;
}

static void semantic_emit(LspSemantic *s, const Token *token, int type, int modifiers) {
    int line = token->line - 1;
    if (line < 0 || line >= s->line_count) return;
    const char *line_start = s->text + s->line_starts[line];
    if (token->start < line_start) return;
    int start = utf16_units_for_bytes(line_start, (size_t)(token->start - line_start));
    int length = utf16_units_for_bytes(token->start, (size_t)token->length);
    if (length <= 0) return;
    if (s->data_count + 5 > s->data_capacity) {
        int capacity = s->data_capacity < 640 ? 640 : s->data_capacity * 2;
        int *grown = realloc(s->data, sizeof(int) * (size_t)capacity);
        if (!grown) {
            s->failed = true;
            return;
        }
        s->data = grown;
        s->data_capacity = capacity;
    }
    int delta_line = line - s->last_line;
    if (delta_line < 0 || (delta_line == 0 && start < s->last_start)) return;
    s->data[s->data_count++] = delta_line;
    s->data[s->data_count++] = delta_line == 0 ? start - s->last_start : start;
    s->data[s->data_count++] = length;
    s->data[s->data_count++] = type;
    s->data[s->data_count++] = modifiers;
    s->last_line = line;
    s->last_start = start;
}

/* Marks the type that starts at token i, as written after ':' or in
   `type Name = ...`, and returns the index after it. */
static int semantic_type(LspSemantic *s, int i, bool emit) {
    if (i >= s->count) return i;
    Token *token = &s->tokens[i];
    if (token->type == TOKEN_IDENTIFIER) {
        bool primitive = name_in_list(token, lsp_primitive_types, LSP_COUNT(lsp_primitive_types));
        if (emit) {
            int type = name_set_has(&s->structs, token->start, token->length) ? ST_STRUCT
                     : name_set_has(&s->enums, token->start, token->length) ? ST_ENUM
                     : ST_TYPE;
            semantic_emit(s, token, type, primitive ? SM_DEFAULT_LIBRARY : 0);
        }
        return i + 1;
    }
    if (token->type == TOKEN_NULL) return i + 1;
    if (token->type == TOKEN_LEFT_BRACKET) {
        i = semantic_type(s, i + 1, emit);
        return token_is(s, i, TOKEN_RIGHT_BRACKET) ? i + 1 : i;
    }
    if (token->type == TOKEN_AMPERSAND && token_is(s, i + 1, TOKEN_LESS)) {
        i += 2;
        if (token_is(s, i, TOKEN_IDENTIFIER) && token_is(s, i + 1, TOKEN_COLON)) {
            /* A data shape: name: type, ... */
            while (token_is(s, i, TOKEN_IDENTIFIER) && token_is(s, i + 1, TOKEN_COLON)) {
                if (emit) semantic_emit(s, &s->tokens[i], ST_PROPERTY, SM_DECLARATION);
                i = semantic_type(s, i + 2, emit);
                if (!token_is(s, i, TOKEN_COMMA)) break;
                i++;
            }
        } else {
            i = semantic_type(s, i, emit);
            if (token_is(s, i, TOKEN_COMMA)) i = semantic_type(s, i + 1, emit);
        }
        return token_is(s, i, TOKEN_GREATER) ? i + 1 : i;
    }
    if (token->type == TOKEN_FN && token_is(s, i + 1, TOKEN_LEFT_PAREN)) {
        i += 2;
        while (i < s->count && !token_is(s, i, TOKEN_RIGHT_PAREN)) {
            int next = semantic_type(s, i, emit);
            if (next == i) break;
            i = next;
            if (!token_is(s, i, TOKEN_COMMA)) break;
            i++;
        }
        if (token_is(s, i, TOKEN_RIGHT_PAREN)) i++;
        if (token_is(s, i, TOKEN_COLON)) i = semantic_type(s, i + 1, emit);
        return i;
    }
    return i;
}

/* Whether the fn at token i declares a function with a body: not a
   function type, and not `extern fn`, which has none. */
static bool fn_has_body(const LspSemantic *s, int i) {
    if (i > 0 && token_text_is(&s->tokens[i - 1], "extern")) return false;
    return true;
}

/* The parameters of the fn at token i: the indexes of the names right
   after its '(' or a ',' at the list's own depth. Returns the index of the
   list's '(' or -1. */
static int fn_parameter_list(const LspSemantic *s, int i) {
    int j = i + 1;
    if (token_is(s, j, TOKEN_IDENTIFIER)) {
        j++;
        if (token_is(s, j, TOKEN_DOT) && token_is(s, j + 1, TOKEN_IDENTIFIER)) j += 2;
    }
    return token_is(s, j, TOKEN_LEFT_PAREN) ? j : -1;
}

/* First pass: the names the document declares, by kind. */
static void semantic_collect(LspSemantic *s) {
    for (int i = 0; i < s->count; i++) {
        Token *token = &s->tokens[i];
        Token *next = i + 1 < s->count ? &s->tokens[i + 1] : NULL;
        if (!next || next->type != TOKEN_IDENTIFIER) {
            if (token->type == TOKEN_STRING && i > 0 && s->tokens[i - 1].type == TOKEN_IMPORT &&
                !(next && next->type == TOKEN_AS)) {
                /* import "lib/utils" binds utils. */
                const char *path = token->start + 1;
                const char *end = token->start + token->length - 1;
                const char *base = path;
                for (const char *p = path; p < end; p++) {
                    if (*p == '/') base = p + 1;
                }
                const char *dot = end;
                for (const char *p = base; p < end; p++) {
                    if (*p == '.') dot = p;
                }
                if (dot > base) name_set_add(&s->namespaces, base, (int)(dot - base));
            }
            continue;
        }
        switch (token->type) {
            case TOKEN_FN:
                if (i + 2 < s->count && s->tokens[i + 2].type == TOKEN_DOT) {
                    name_set_add(&s->structs, next->start, next->length);
                } else {
                    name_set_add(&s->functions, next->start, next->length);
                }
                break;
            case TOKEN_STRUCT: name_set_add(&s->structs, next->start, next->length); break;
            case TOKEN_ENUM: name_set_add(&s->enums, next->start, next->length); break;
            case TOKEN_CONST: name_set_add(&s->constants, next->start, next->length); break;
            case TOKEN_AS: name_set_add(&s->namespaces, next->start, next->length); break;
            case TOKEN_LET:
                if (token_is(s, i + 2, TOKEN_EQUAL) && token_is(s, i + 3, TOKEN_FN)) {
                    name_set_add(&s->functions, next->start, next->length);
                }
                break;
            case TOKEN_IDENTIFIER:
                if (token_text_is(token, "type") && token_is(s, i + 2, TOKEN_EQUAL)) {
                    name_set_add(&s->types, next->start, next->length);
                }
                break;
            default:
                break;
        }
    }
}

typedef struct {
    bool is_function;
    bool is_struct;
    bool is_method;
    int param_count;   /* parameters on the stack when the block opened */
} LspBlock;

/* Second pass: classifies and emits every name in order. */
static void semantic_classify(LspSemantic *s) {
    LspBlock *blocks = NULL;
    int block_count = 0, block_capacity = 0;
    LspNameSet params = {0};
    /* 1 for a parameter of a function with a body, 2 for one of extern fn. */
    unsigned char *is_param = calloc((size_t)(s->count > 0 ? s->count : 1), 1);
    int enum_brace = -1;   /* the '{' of the enum being declared, or -1 */
    if (!is_param) {
        s->failed = true;
        return;
    }

    for (int i = 0; i < s->count && !s->failed; i++) {
        Token *token = &s->tokens[i];
        Token *prev = i > 0 ? &s->tokens[i - 1] : NULL;
        Token *next = i + 1 < s->count ? &s->tokens[i + 1] : NULL;

        if (token->type == TOKEN_COLON) {
            i = semantic_type(s, i + 1, true) - 1;
            continue;
        }
        if (token->type == TOKEN_LEFT_BRACE && prev && prev->type == TOKEN_IDENTIFIER &&
            i >= 2 && s->tokens[i - 2].type == TOKEN_ENUM) {
            enum_brace = i;
            continue;
        }
        if (token->type == TOKEN_RIGHT_BRACE && enum_brace >= 0) {
            enum_brace = -1;
            continue;
        }

        bool opens = token->type == TOKEN_IF || token->type == TOKEN_FOR ||
                     token->type == TOKEN_WHILE || token->type == TOKEN_LOOP ||
                     token->type == TOKEN_STRUCT || token->type == TOKEN_TRY ||
                     (token->type == TOKEN_FN && fn_has_body(s, i));
        if (token->type == TOKEN_FN) {
            /* The parameters, which are known in the body. */
            int open = fn_parameter_list(s, i);
            if (open >= 0) {
                int depth = 0;
                for (int j = open; j < s->count; j++) {
                    MgTokenType type = s->tokens[j].type;
                    if (type == TOKEN_LEFT_PAREN) depth++;
                    else if (type == TOKEN_RIGHT_PAREN && --depth == 0) break;
                    if (depth == 1 && type == TOKEN_IDENTIFIER &&
                        (s->tokens[j - 1].type == TOKEN_LEFT_PAREN ||
                         s->tokens[j - 1].type == TOKEN_COMMA) &&
                        (token_is(s, j + 1, TOKEN_COLON) || token_is(s, j + 1, TOKEN_COMMA) ||
                         token_is(s, j + 1, TOKEN_RIGHT_PAREN))) {
                        is_param[j] = fn_has_body(s, i) ? 1 : 2;
                    }
                }
            }
        }
        if (opens) {
            if (block_count == block_capacity) {
                block_capacity = block_capacity < 16 ? 16 : block_capacity * 2;
                LspBlock *grown = realloc(blocks, sizeof(LspBlock) * (size_t)block_capacity);
                if (!grown) {
                    s->failed = true;
                    break;
                }
                blocks = grown;
            }
            bool method = token->type == TOKEN_FN && token_is(s, i + 2, TOKEN_DOT);
            blocks[block_count++] = (LspBlock){token->type == TOKEN_FN,
                                               token->type == TOKEN_STRUCT, method,
                                               params.count};
            continue;
        }
        if (token->type == TOKEN_END) {
            if (block_count > 0) {
                block_count--;
                if (blocks[block_count].is_function) params.count = blocks[block_count].param_count;
            }
            continue;
        }
        if (token->type != TOKEN_IDENTIFIER) continue;

        /* Contextual keywords are the grammar's to color. */
        if ((token_text_is(token, "type") && next && next->type == TOKEN_IDENTIFIER &&
             token_is(s, i + 2, TOKEN_EQUAL)) ||
            (token_text_is(token, "extern") && next &&
             (next->type == TOKEN_FN || next->type == TOKEN_CONST)) ||
            ((token_text_is(token, "strict") || token_text_is(token, "nocheck")) && prev &&
             prev->type == TOKEN_BANG)) {
            continue;
        }
        if (token_text_is(token, "step") && prev && prev->type != TOKEN_DOT) {
            /* `step` after a range on a for line. */
            bool range = false;
            bool is_step = false;
            for (int j = i - 1; j >= 0 && s->tokens[j].line == token->line; j--) {
                MgTokenType type = s->tokens[j].type;
                if (type == TOKEN_DOT_DOT || type == TOKEN_DOT_DOT_EQUAL) range = true;
                if (type == TOKEN_FOR) {
                    is_step = range;
                    break;
                }
            }
            if (is_step) continue;
        }

        if (is_param[i]) {
            /* The parameters of `extern fn` have no body to be known in. */
            if (is_param[i] == 1) name_set_add(&params, token->start, token->length);
            semantic_emit(s, token, ST_PARAMETER, SM_DECLARATION);
            continue;
        }

        const char *name = token->start;
        int length = token->length;
        bool called = next && next->type == TOKEN_LEFT_PAREN;
        int type = ST_VARIABLE;
        int modifiers = 0;

        if (prev && prev->type == TOKEN_DOT) {
            Token *owner = i >= 2 ? &s->tokens[i - 2] : NULL;
            bool chained = i >= 3 && s->tokens[i - 3].type == TOKEN_DOT;
            bool owner_name = owner && owner->type == TOKEN_IDENTIFIER && !chained;
            if (i >= 3 && s->tokens[i - 3].type == TOKEN_FN) {
                type = ST_METHOD;
                modifiers = SM_DECLARATION;
            } else if (owner_name && name_set_has(&s->enums, owner->start, owner->length)) {
                type = ST_ENUM_MEMBER;
                modifiers = SM_READONLY;
            } else if (owner_name &&
                       name_in_list(owner, lsp_std_modules, LSP_COUNT(lsp_std_modules)) &&
                       !name_set_has(&params, owner->start, owner->length)) {
                type = called ? ST_FUNCTION : ST_PROPERTY;
                modifiers = SM_DEFAULT_LIBRARY | (called ? 0 : SM_READONLY);
            } else if (owner_name && name_set_has(&s->namespaces, owner->start, owner->length)) {
                type = called ? ST_FUNCTION : ST_PROPERTY;
            } else {
                type = called ? ST_METHOD : ST_PROPERTY;
            }
        } else if (prev && prev->type == TOKEN_FN) {
            type = next && next->type == TOKEN_DOT ? ST_STRUCT : ST_FUNCTION;
            modifiers = next && next->type == TOKEN_DOT ? 0 : SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_STRUCT) {
            type = ST_STRUCT;
            modifiers = SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_ENUM) {
            type = ST_ENUM;
            modifiers = SM_DECLARATION;
        } else if (enum_brace >= 0) {
            type = ST_ENUM_MEMBER;
            modifiers = SM_DECLARATION | SM_READONLY;
        } else if (prev && (prev->type == TOKEN_LET ||
                            (prev->type == TOKEN_AT && i >= 2 && s->tokens[i - 2].type == TOKEN_LET))) {
            bool fn_value = token_is(s, i + 1, TOKEN_EQUAL) && token_is(s, i + 2, TOKEN_FN);
            type = fn_value ? ST_FUNCTION : ST_VARIABLE;
            modifiers = SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_COMMA && i >= 2 &&
                   s->tokens[i - 2].type == TOKEN_IDENTIFIER && i >= 3 &&
                   (s->tokens[i - 3].type == TOKEN_LET || s->tokens[i - 3].type == TOKEN_FOR)) {
            modifiers = SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_CONST) {
            modifiers = SM_DECLARATION | SM_READONLY;
        } else if (prev && (prev->type == TOKEN_FOR || prev->type == TOKEN_CATCH)) {
            modifiers = SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_AS) {
            type = ST_NAMESPACE;
            modifiers = SM_DECLARATION;
        } else if (prev && token_text_is(prev, "type") && token_is(s, i + 1, TOKEN_EQUAL)) {
            type = ST_TYPE;
            modifiers = SM_DECLARATION;
            semantic_emit(s, token, type, modifiers);
            i = semantic_type(s, i + 2, true) - 1;
            continue;
        } else if (block_count > 0 && blocks[block_count - 1].is_struct &&
                   prev && prev->line < token->line) {
            /* A field in a struct declaration. */
            type = ST_PROPERTY;
            modifiers = SM_DECLARATION;
        } else if (prev && prev->type == TOKEN_AT) {
            type = ST_VARIABLE;
        } else if (token_text_is(token, "self") && block_count > 0) {
            type = ST_PARAMETER;
        } else if (name_set_has(&params, name, length)) {
            type = ST_PARAMETER;
        } else if (name_set_has(&s->structs, name, length)) {
            type = ST_STRUCT;
        } else if (name_set_has(&s->enums, name, length)) {
            type = ST_ENUM;
        } else if (name_set_has(&s->namespaces, name, length)) {
            type = ST_NAMESPACE;
        } else if (name_in_list(token, lsp_std_modules, LSP_COUNT(lsp_std_modules)) &&
                   next && next->type == TOKEN_DOT) {
            type = ST_NAMESPACE;
            modifiers = SM_DEFAULT_LIBRARY;
        } else if (name_set_has(&s->functions, name, length)) {
            type = ST_FUNCTION;
        } else if (name_in_list(token, lsp_builtin_functions, LSP_COUNT(lsp_builtin_functions))) {
            type = ST_FUNCTION;
            modifiers = SM_DEFAULT_LIBRARY;
        } else if (name_set_has(&s->constants, name, length)) {
            modifiers = SM_READONLY;
        } else if (name_set_has(&s->types, name, length)) {
            type = ST_TYPE;
        } else if (called) {
            type = ST_FUNCTION;
        }
        semantic_emit(s, token, type, modifiers);
    }

    free(blocks);
    free(params.items);
    free(is_param);
}

static void handle_semantic_tokens(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    JsonBuffer response;
    json_buffer_init(&response, 4096);
    LspSemantic s;
    memset(&s, 0, sizeof(s));

    if (doc && doc->text) {
        s.text = doc->text;
        s.line_count = count_doc_lines(doc);
        s.line_starts = malloc(sizeof(int) * (size_t)s.line_count);
        s.tokens = lsp_tokenize(doc->text, &s.count);
        if (!s.line_starts) {
            s.failed = true;
        } else {
            int line = 0;
            s.line_starts[0] = 0;
            for (const char *p = doc->text; *p; p++) {
                if (*p == '\n' && line + 1 < s.line_count) s.line_starts[++line] = (int)(p - doc->text + 1);
            }
            semantic_collect(&s);
            semantic_classify(&s);
        }
    }

    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"data\":[", id);
    if (!s.failed) {
        for (int i = 0; i < s.data_count; i++) {
            json_buffer_appendf(&response, i == 0 ? "%d" : ",%d", s.data[i]);
        }
    }
    json_buffer_append(&response, "]}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(s.tokens);
    free(s.line_starts);
    free(s.data);
    free(s.structs.items);
    free(s.enums.items);
    free(s.functions.items);
    free(s.constants.items);
    free(s.namespaces.items);
    free(s.types.items);
}

/* Converts a file:// URI to a local path, decoding %XX escapes. Returns
   false for other schemes, such as the untitled: URIs of unsaved files. */
static bool uri_to_path(const char *uri, char *out, size_t out_size) {
    static const char prefix[] = "file://";
    if (strncmp(uri, prefix, sizeof(prefix) - 1) != 0 || out_size < 3) return false;
    const char *p = uri + sizeof(prefix) - 1;
    size_t n = 0;
    if (*p != '/') {
        /* file://server/share/x names a UNC path. */
        out[n++] = '/';
        out[n++] = '/';
    }
    for (; *p; p++) {
        char c = *p;
        if (c == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = {p[1], p[2], '\0'};
            c = (char)strtol(hex, NULL, 16);
            p += 2;
        }
        if (n + 1 >= out_size) return false;
        out[n++] = c;
    }
    out[n] = '\0';
#ifdef _WIN32
    /* file:///C:/x decodes to /C:/x; drop the slash before the drive. */
    if (out[0] == '/' && isalpha((unsigned char)out[1]) && out[2] == ':') {
        memmove(out, out + 1, n);
    }
#endif
    return true;
}

/* A file:// URI for a local path, for errors that point into another file
   such as an imported module. */
static void path_to_uri(const char *path, JsonBuffer *out) {
    json_buffer_append(out, "file://");
    if (path[0] != '/') json_buffer_append(out, "/");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        unsigned char c = *p == '\\' ? '/' : *p;
        if (isalnum(c) || strchr("/._-~:", c)) {
            json_buffer_append_bytes(out, (const char *)&c, 1);
        } else {
            json_buffer_appendf(out, "%%%02X", (unsigned int)c);
        }
    }
}

/* The UTF-16 range of `length` bytes from byte `column` (1-based) of line
   `line` (1-based) of the document; the whole line when column is 0. */
static void diagnostic_range(OpenDoc *doc, int line, int column, int length,
                             int *start, int *end) {
    char text[2048];
    *start = 0;
    *end = 1;
    if (line <= 0 || !copy_doc_line(doc, line - 1, text, sizeof(text))) return;
    size_t text_length = strlen(text);
    if (column <= 0) {
        size_t first = 0;
        while (first < text_length && (text[first] == ' ' || text[first] == '\t')) first++;
        *start = utf16_units_for_bytes(text, first);
        *end = utf16_units_for_bytes(text, text_length);
    } else {
        size_t from = (size_t)column - 1;
        if (from > text_length) from = text_length;
        size_t to = from + (size_t)(length > 0 ? length : 1);
        if (to > text_length) to = text_length;
        *start = utf16_units_for_bytes(text, from);
        *end = utf16_units_for_bytes(text, to);
    }
    if (*end <= *start) *end = *start + 1;
}

static bool same_path(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char x = *a == '\\' ? '/' : *a;
        char y = *b == '\\' ? '/' : *b;
#ifdef _WIN32
        x = (char)tolower((unsigned char)x);
        y = (char)tolower((unsigned char)y);
#endif
        if (x != y) return false;
    }
    return *a == *b;
}

/* Compiles the document and publishes its errors with exact ranges. An
   error in an imported module shows at the import, which links to it. */
static void publish_diagnostics(OpenDoc *doc) {
    if (!doc->text) return;

    VM *vm = calloc(1, sizeof(VM));
    if (!vm) return;
    vm_init(vm);
    vm->suppress_error_output = true;
    /* Compiling under the file's own path lets its imports resolve the way
       they do when the script runs. */
    char path[1024];
    const char *name = uri_to_path(doc->uri, path, sizeof(path)) ? path : "<script>";
    vm_compile_named(vm, doc->text, name);

    JsonBuffer json;
    json_buffer_init(&json, 4096);
    json_buffer_append(&json, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
                              "\"params\":{\"uri\":");
    json_buffer_append_string(&json, doc->uri);
    json_buffer_append(&json, ",\"diagnostics\":[");

    bool first = true;
    int count = vm_compile_error_count(vm);
    for (int i = 0; i < count; i++) {
        MgCompileError error;
        if (!vm_compile_error(vm, i, &error)) continue;
        /* Errors inside an imported module are reported at its import. */
        if (error.file[0] && !same_path(error.file, name)) continue;
        int start, end;
        diagnostic_range(doc, error.line, error.column, error.length, &start, &end);
        int line = error.line > 0 ? error.line - 1 : 0;

        JsonBuffer message;
        json_buffer_init(&message, 256);
        json_buffer_append(&message, error.message);
        if (error.hint[0]) {
            json_buffer_append(&message, "\nhint: ");
            json_buffer_append(&message, error.hint);
        }

        if (!first) json_buffer_append(&json, ",");
        first = false;
        json_buffer_appendf(&json,
            "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
            "\"end\":{\"line\":%d,\"character\":%d}},\"severity\":1,"
            "\"source\":\"magnesium\",\"message\":", line, start, line, end);
        json_buffer_append_string(&json, message.failed ? error.message : message.data);
        json_buffer_free(&message);

        if (error.related_line > 0 && error.related_label[0]) {
            bool here = same_path(error.related_file, name);
            int related_start = 0, related_end = 1;
            if (here) {
                diagnostic_range(doc, error.related_line, error.related_column,
                                 error.related_length, &related_start, &related_end);
            } else if (error.related_column > 0) {
                related_start = error.related_column - 1;
                related_end = related_start + (error.related_length > 0 ? error.related_length : 1);
            }
            json_buffer_append(&json, ",\"relatedInformation\":[{\"location\":{\"uri\":");
            if (here) {
                json_buffer_append_string(&json, doc->uri);
            } else {
                JsonBuffer uri;
                json_buffer_init(&uri, 256);
                path_to_uri(error.related_file, &uri);
                json_buffer_append_string(&json, uri.failed ? "" : uri.data);
                json_buffer_free(&uri);
            }
            json_buffer_appendf(&json,
                ",\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                "\"end\":{\"line\":%d,\"character\":%d}}},\"message\":",
                error.related_line - 1, related_start, error.related_line - 1, related_end);
            json_buffer_append_string(&json, error.related_label);
            json_buffer_append(&json, "}]");
        }
        json_buffer_append(&json, "}");
    }
    json_buffer_append(&json, "]}}");

    vm_free(vm);
    free(vm);
    if (!json.failed) write_response(json.data);
    json_buffer_free(&json);
}

static void handle_initialize(const char *id) {
    char resp[8192];
    snprintf(resp, sizeof(resp),
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{"
        "\"capabilities\":{"
        "\"textDocumentSync\":{"
        "\"openClose\":true,"
        "\"change\":1,"
        "\"save\":true"
        "},"
        "\"completionProvider\":{\"resolveProvider\":false,\"triggerCharacters\":[\".\",\":\",\"!\",\"\\\"\"]},"
        "\"hoverProvider\":true,"
        "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]},"
        "\"documentSymbolProvider\":true,"
        "\"definitionProvider\":true,"
        "\"renameProvider\":true,"
        "\"documentFormattingProvider\":true,"
        "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[" LSP_SEMANTIC_TOKEN_TYPES "],"
        "\"tokenModifiers\":[" LSP_SEMANTIC_TOKEN_MODIFIERS "]},"
        "\"full\":true}"
        "},\"serverInfo\":{\"name\":\"Magnesium Language Server\","
        "\"version\":\"" MG_VERSION_STRING "\"}}}", id);
    write_response(resp);
}

static void handle_did_open(const char *json) {
    char *uri = extract_string(json, "uri");
    if (!uri) return;
    OpenDoc *doc = add_or_find_doc(uri);
    if (!doc) { free(uri); return; }
    char *text = extract_text(json);
    if (text) {
        free(doc->text);
        doc->text = text;
        doc->version = extract_int(json, "version");
        publish_diagnostics(doc);
    }
    free(uri);
}

static void handle_did_change(const char *json) {
    char *uri = extract_string(json, "uri");
    if (!uri) return;
    OpenDoc *doc = find_doc(uri);
    if (!doc) { free(uri); return; }
    char *text = extract_text(json);
    if (text) {
        free(doc->text);
        doc->text = text;
        doc->version = extract_int(json, "version");
        publish_diagnostics(doc);
    }
    free(uri);
}

static void handle_did_close(const char *json) {
    char *uri = extract_string(json, "uri");
    if (!uri) return;
    for (int i = 0; i < open_doc_count; i++) {
        if (strcmp(open_docs[i].uri, uri) == 0) {
            free(open_docs[i].text);
            if (i + 1 < open_doc_count) {
                memmove(&open_docs[i], &open_docs[i + 1],
                        (size_t)(open_doc_count - i - 1) * sizeof(OpenDoc));
            }
            open_doc_count--;
            memset(&open_docs[open_doc_count], 0, sizeof(OpenDoc));
            break;
        }
    }
    free(uri);
}

static void handle_shutdown(const char *id) {
    char resp[256];
    snprintf(resp, sizeof(resp), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
    write_response(resp);
}

static void handle_unknown_request(const char *id, const char *method) {
    JsonBuffer response;
    json_buffer_init(&response, 256);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32601,\"message\":", id);
    JsonBuffer message;
    json_buffer_init(&message, 128);
    json_buffer_append(&message, "Method not found: ");
    json_buffer_append(&message, method);
    json_buffer_append_string(&response, message.failed ? "Method not found" : message.data);
    json_buffer_free(&message);
    json_buffer_append(&response, "}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

/* The request id exactly as the client wrote it, a number or a string, so
   the response can echo it. Returns false for a notification, which has
   none. */
static bool extract_id(const char *json, char *out, size_t out_size) {
    const char *pos = strstr(json, "\"id\"");
    if (!pos) return false;
    pos += 4;
    while (*pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n') pos++;
    if (*pos != ':') return false;
    pos++;
    while (*pos == ' ' || *pos == '\t' || *pos == '\r' || *pos == '\n') pos++;
    const char *end = pos;
    if (*pos == '"') {
        end++;
        while (*end && *end != '"') {
            if (*end == '\\' && end[1]) end++;
            end++;
        }
        if (*end != '"') return false;
        end++;
    } else if (*pos == '-' || isdigit((unsigned char)*pos)) {
        end++;
        while (isdigit((unsigned char)*end)) end++;
    } else {
        return false;
    }
    size_t length = (size_t)(end - pos);
    if (length == 0 || length >= out_size) return false;
    memcpy(out, pos, length);
    out[length] = '\0';
    return true;
}

static bool lsp_shutdown_requested = false;

void mg_lsp_set_sink(MgLspSink sink, void *userdata) {
    lsp_sink = sink;
    lsp_sink_userdata = userdata;
}

void mg_lsp_reset(void) {
    for (int i = 0; i < open_doc_count; i++) free(open_docs[i].text);
    memset(open_docs, 0, sizeof(open_docs));
    open_doc_count = 0;
    lsp_shutdown_requested = false;
}

int mg_lsp_handle_message(const char *msg) {
    char id[128];
    bool has_id = extract_id(msg, id, sizeof(id));
    if (!has_id) snprintf(id, sizeof(id), "null");
    char *method = extract_string(msg, "method");
    /* A response to a request from the server, which never sends one. */
    if (!method) return -1;

    int exit_code = -1;
    if (strcmp(method, "initialize") == 0) handle_initialize(id);
    else if (strcmp(method, "textDocument/didOpen") == 0) handle_did_open(msg);
    else if (strcmp(method, "textDocument/didChange") == 0) handle_did_change(msg);
    else if (strcmp(method, "textDocument/didClose") == 0) handle_did_close(msg);
    else if (strcmp(method, "textDocument/completion") == 0) handle_completion(msg, id);
    else if (strcmp(method, "textDocument/hover") == 0) handle_hover(msg, id);
    else if (strcmp(method, "textDocument/signatureHelp") == 0) handle_signature_help(msg, id);
    else if (strcmp(method, "textDocument/documentSymbol") == 0) handle_document_symbols(msg, id);
    else if (strcmp(method, "textDocument/definition") == 0) handle_definition(msg, id);
    else if (strcmp(method, "textDocument/rename") == 0) handle_rename(msg, id);
    else if (strcmp(method, "textDocument/formatting") == 0) handle_formatting(msg, id);
    else if (strcmp(method, "textDocument/semanticTokens/full") == 0) handle_semantic_tokens(msg, id);
    else if (strcmp(method, "shutdown") == 0) {
        lsp_shutdown_requested = true;
        handle_shutdown(id);
    } else if (strcmp(method, "exit") == 0) {
        /* The spec: exit with 0 after a shutdown request, else 1. */
        exit_code = lsp_shutdown_requested ? 0 : 1;
    } else if (has_id) {
        handle_unknown_request(id, method);
    }
    /* Other notifications, such as initialized and $/cancelRequest, need
       no answer. */
    free(method);
    return exit_code;
}

int mg_lsp_run(void) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    while (true) {
        char *msg = read_message();
        if (!msg) break;
        int exit_code = mg_lsp_handle_message(msg);
        free(msg);
        if (exit_code >= 0) return exit_code;
    }
    /* The client went away without asking the server to exit. */
    return lsp_shutdown_requested ? 0 : 1;
}
