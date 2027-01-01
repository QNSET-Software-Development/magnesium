/* ========================================================================
 * The language server started by `magnesium --lsp`: JSON-RPC over stdio.
 * It compiles open documents for diagnostics and answers completion,
 * hover, signature help, go to definition, document symbols, rename,
 * formatting and semantic token requests. What a name refers to comes from
 * an index of the document's names (see Names below).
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

#define MAX_OPEN_DOCS 256
#define MAX_CAPTURE 65536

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

/* Whether two full paths name the same file. */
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

/* Finding a file's full path asks the system, which can take a millisecond,
   and each import needs one after every key press. So they are remembered. */
#define MAX_KNOWN_PATHS 4096
static struct {
    char *path, *full;
} *known_paths;
static int known_path_count, known_path_capacity;

static void forget_paths(void) {
    for (int i = 0; i < known_path_count; i++) {
        free(known_paths[i].path);
        free(known_paths[i].full);
    }
    free(known_paths);
    known_paths = NULL;
    known_path_count = known_path_capacity = 0;
}

static char *copy_string_text(const char *text) {
    size_t size = strlen(text) + 1;
    char *copy = mg_xmalloc(size);
    memcpy(copy, text, size);
    return copy;
}

/* mg_full_path() with a memory. */
static void full_path(char *path, size_t size) {
    for (int i = 0; i < known_path_count; i++) {
        if (strcmp(known_paths[i].path, path) != 0) continue;
        if (strlen(known_paths[i].full) < size) strcpy(path, known_paths[i].full);
        return;
    }
    char *asked = copy_string_text(path);
    mg_full_path(path, size);
    if (known_path_count >= MAX_KNOWN_PATHS) forget_paths();
    if (known_path_count == known_path_capacity) {
        known_path_capacity = known_path_capacity < 32 ? 32 : known_path_capacity * 2;
        known_paths = mg_xrealloc(known_paths, sizeof(*known_paths) * (size_t)known_path_capacity);
    }
    known_paths[known_path_count].path = asked;
    known_paths[known_path_count++].full = copy_string_text(path);
}

/* A change that repairs one of the published errors or warnings. */
typedef struct {
    int start_line, start_character, end_line, end_character;
    char *action;          /* the CodeAction in JSON */
} QuickFix;

typedef struct {
    char uri[1024];
    char path[1024];       /* its file, or "" for a document without one */
    char *text;
    int version;
    /* What the last compile found: the files it imports, directly or not,
       whether one was missing, and the fixes for its errors and warnings. */
    char **imports;
    int import_count, import_capacity;
    bool misses_import;
    QuickFix *fixes;
    int fix_count, fix_capacity;
} OpenDoc;

static OpenDoc open_docs[MAX_OPEN_DOCS];
static int open_doc_count = 0;

/* The folders the editor has open, where the uses of a name are looked for. */
static char **workspace_folders;
static int workspace_folder_count;

static void forget_results(OpenDoc *doc) {
    for (int i = 0; i < doc->import_count; i++) free(doc->imports[i]);
    free(doc->imports);
    doc->imports = NULL;
    doc->import_count = doc->import_capacity = 0;
    doc->misses_import = false;
    for (int i = 0; i < doc->fix_count; i++) free(doc->fixes[i].action);
    free(doc->fixes);
    doc->fixes = NULL;
    doc->fix_count = doc->fix_capacity = 0;
}

static void forget_workspace_folders(void) {
    for (int i = 0; i < workspace_folder_count; i++) free(workspace_folders[i]);
    free(workspace_folders);
    workspace_folders = NULL;
    workspace_folder_count = 0;
}

static OpenDoc *find_doc(const char *uri) {
    for (int i = 0; i < open_doc_count; i++) {
        if (strcmp(open_docs[i].uri, uri) == 0) return &open_docs[i];
    }
    return NULL;
}

/* The open document of a file, or NULL. */
static OpenDoc *doc_of_file(const char *path) {
    for (int i = 0; i < open_doc_count; i++) {
        if (open_docs[i].path[0] && open_docs[i].text && same_path(open_docs[i].path, path)) {
            return &open_docs[i];
        }
    }
    return NULL;
}

static OpenDoc *add_or_find_doc(const char *uri) {
    OpenDoc *d = find_doc(uri);
    if (d) return d;
    if (open_doc_count >= MAX_OPEN_DOCS) return NULL;
    d = &open_docs[open_doc_count++];
    memset(d, 0, sizeof(*d));
    strncpy(d->uri, uri, sizeof(d->uri) - 1);
    if (uri_to_path(uri, d->path, sizeof(d->path))) full_path(d->path, sizeof(d->path));
    else d->path[0] = '\0';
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

/* The bytes of the UTF-8 character at `p`, or 0 when it is not a whole one. */
static int utf8_character(const unsigned char *p) {
    if (p[0] < 0x80) return 1;
    int length = p[0] >= 0xF0 ? 4 : p[0] >= 0xE0 ? 3 : 2;
    if (p[0] < 0xC2 || p[0] > 0xF4) return 0;
    for (int i = 1; i < length; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
    }
    /* Longer than needed, a surrogate, or past the last character. */
    if ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F) ||
        (p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F)) return 0;
    return length;
}

/* JSON has to be UTF-8, and a message can quote a part of the code that ends
   within a character. Such bytes become U+FFFD. */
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
        } else {
            int length = utf8_character(p);
            if (length == 0) {
                if (!json_buffer_append(buffer, "\\ufffd")) return false;
            } else {
                if (!json_buffer_append_bytes(buffer, (const char *)p, (size_t)length)) return false;
                p += length - 1;
            }
        }
    }
    return json_buffer_append_bytes(buffer, "\"", 1);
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

/* The end of the string that starts at the quote `p`: its closing quote, or
   the end of the message. */
static const char *json_string_end(const char *p) {
    for (p++; *p && *p != '"'; p++) {
        if (*p == '\\' && p[1]) p++;
    }
    return p;
}

static const char *skip_json_space(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

/* The value of a member of an object, or NULL. The members of the objects in it
   do not count, such as the id that $/cancelRequest has in its params. */
static const char *message_member(const char *json, const char *key) {
    const char *p = skip_json_space(json);
    if (*p != '{') return NULL;
    size_t key_length = strlen(key);
    do {
        p = skip_json_space(p + 1);
        if (*p != '"') return NULL;
        const char *name = p + 1;
        const char *name_end = json_string_end(p);
        if (*name_end != '"') return NULL;
        p = skip_json_space(name_end + 1);
        if (*p != ':') return NULL;
        p = skip_json_space(p + 1);
        if ((size_t)(name_end - name) == key_length && memcmp(name, key, key_length) == 0) {
            return p;
        }
        for (int depth = 0; *p && (depth > 0 || (*p != ',' && *p != '}')); p++) {
            if (*p == '"') p = json_string_end(p);
            else if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') depth--;
            if (!*p) return NULL;
        }
    } while (*p == ',');
    return NULL;
}

/* The value of params.a.b in a message, or of params.a when `b` is NULL, or
   NULL. */
static const char *params_member(const char *json, const char *a, const char *b) {
    const char *value = message_member(json, "params");
    if (value) value = message_member(value, a);
    return value && b ? message_member(value, b) : value;
}

static char *params_string(const char *json, const char *a, const char *b) {
    const char *value = params_member(json, a, b);
    return value && *value == '"' ? decode_json_string(value + 1) : NULL;
}

static int params_int(const char *json, const char *a, const char *b) {
    const char *value = params_member(json, a, b);
    return value ? atoi(value) : -1;
}

static char *request_uri(const char *json) {
    return params_string(json, "textDocument", "uri");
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

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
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
    {"!nocheck", 14, "directive", "Suppresses all static diagnostics for this file, even when a host asks for checking."},
    {"and", 14, "keyword", "Logical and. Returns the first falsey operand, or the last operand.\n\n```mg\nif x > 0 and x < 100 then ... end\n```"},
    {"or", 14, "keyword", "Logical or. Returns the first truthy operand, or the last operand.\n\n```mg\nlet val = x or default\n```"},
    {"not", 14, "keyword", "Logical negation. Inverts the truthiness of a value; only `false` and `null` are falsey.\n\n```mg\nif not found then ... end\n```"},
    {"true", 12, "bool", "Boolean true value."},
    {"false", 12, "bool", "Boolean false value."},
    {"null", 21, "null", "Represents the absence of a value. Is falsey in conditions."}
};

static const LspItem builtin_items[] = {
    {"print", 3, "fn print(...)", "Prints all arguments separated by tabs, followed by a newline. Collections print their contents. Returns null."},
    {"len", 3, "fn len(value)", "Returns the length of a string (in bytes), array, or dict."},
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
    {"array", 9, "module", "Array functions: new, len, push, pop, insert, remove, get, at, clear, contains, index_of, first, last, extend, slice, sort."},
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
    {"array", 25, "type", "An array with items of every type."},
    {"dict", 25, "type", "A dict with keys and values of every type."},
    {"function", 25, "type", "A function with any parameters."},
    {"error", 25, "type", "An error value, as `Err` makes it."},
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
    {"slice", 3, "array.slice(array, start, end?)", "Returns a new array with the elements from zero-based `start` to `end` (exclusive). A negative `start` counts from the end."},
    {"sort", 3, "array.sort(array, before?)", "Sorts the array in place and returns it: numbers from low to high, or strings byte by byte. `before(a, b)` returns true when `a` goes before `b`. Items that are equal keep their order."}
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
    char *uri = request_uri(json);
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

/* ========================================================================
 * Names
 *
 * What every name in a document refers to, for rename, go to definition,
 * hover, completion, signature help and the outline. The tokens are read in
 * the order the compiler declares names, so a name is visible exactly where
 * the compiler sees it. Reading tokens and not the parser's tree keeps this
 * working in half-typed code: what does not fit the grammar is skipped.
 *
 * A file that is imported is read into an index of its own. A name that comes
 * from there, such as geo.area, gets a symbol here that stands for the one in
 * that index (see foreign_symbol).
 * ======================================================================== */
typedef enum {
    NAME_VARIABLE,
    NAME_CONSTANT,
    NAME_PARAMETER,
    NAME_LOOP_VARIABLE,
    NAME_CAUGHT_ERROR,
    NAME_FUNCTION,
    NAME_STRUCT,
    NAME_ENUM,
    NAME_TYPE,
    NAME_MODULE,
    NAME_FIELD,
    NAME_METHOD,
    NAME_ENUM_MEMBER
} NameKind;

/* What a token refers to when it is not a name the document declares. */
enum {
    REF_NONE = -1,
    REF_TYPE = -2,           /* a type declared elsewhere, such as number */
    REF_OTHER_MEMBER = -3,   /* a member of something that is no struct or enum here */
    REF_UNKNOWN_MEMBER = -4  /* a member of a value whose type is not known */
};

/* What a variable holds, when it is not a struct of the document. */
enum {
    VALUE_UNSET = -1,        /* nothing yet, or null */
    VALUE_NO_STRUCT = -2,    /* a number, a string, an array, a dict or a function */
    VALUE_UNKNOWN = -3
};

/* The written type of a name, when it is not a single type name. */
enum {
    TYPE_NOT_WRITTEN = -1,
    TYPE_COMPOSITE = -2,     /* an array, dict or function type, or null */
    TYPE_SHAPE = -3          /* a data shape, which a struct can fit */
};

/* The braces around an expression in an interpolated string. */
#define TOKEN_PART_START ((MgTokenType)(TOKEN_COUNT + 1))
#define TOKEN_PART_END ((MgTokenType)(TOKEN_COUNT + 2))

/* Interpolated strings inside each other are read this deep. */
#define MAX_INTERPOLATION_DEPTH 8

typedef struct NameIndex NameIndex;

typedef struct {
    NameKind kind;
    const char *name;
    int length;
    int token;                 /* where it is declared */
    int first, last;           /* the tokens of the whole declaration */
    int header_last;           /* its last token before a body */
    int fn_token;              /* the fn of a function, or -1 */
    int container;             /* the declaration it is written in, or -1 */
    int owner;                 /* the struct or enum of a member, the function of a
                                  parameter, or -1 */
    int scope;                 /* -1 for globals and members */
    const char *visible_from;  /* NULL until it can be used */
    bool is_global;            /* declared with @, or by extern */
    bool is_extern;
    bool is_undeclared;        /* a global that is only assigned, never declared */
    bool is_exported;
    bool is_replaced;          /* a function or method that gets another value */
    bool is_used;              /* a module whose types are used without its name */
    int type_token;            /* its written type, or TYPE_* */
    int returns;               /* the written type a function returns, or TYPE_* */
    int parameter_count;       /* of a function */
    int keys_of;               /* the & of the dict or data shape it is, or -1 */
    int value;                 /* the struct it holds, or VALUE_* */
    int older;                 /* the next symbol in its hash bucket */
    int older_type;            /* the same for type names */
    int first_member, last_member, next_member;
    int number;                /* an enum member's value */
    NameIndex *module;         /* the names of an imported file, or NULL */
    NameIndex *home;           /* where it is declared, when that is another file */
    int home_symbol;           /* its symbol there */
} NameSymbol;

typedef struct {
    const char *start, *end;
    bool is_function;
    /* When it opened: the symbols and the types in reach, and the uses of types
       that wait for their declaration. */
    int linked_count, type_count, type_used_count;
} NameScope;

/* A written type name. */
typedef struct {
    int token;
    int declared_in;           /* the scope of the struct or type that it is part of,
                                  or -1 in other code */
} NameTypeUse;

typedef struct {
    int callee;                /* the token of the called name, or -1 */
    const char *open, *end;    /* the text between the parentheses */
    int argument_count;
} NameCall;

typedef struct {
    int call;
    const char *at;
} NameComma;

typedef struct {
    int token;
    int receiver;              /* the token of the name before it, or -1 */
    int value;                 /* what the value before it is, when that has no name */
    bool is_type;              /* it is a type, as in `p: geo.Point` */
} NameMember;

/* Two tokens that belong together. */
typedef struct {
    int first, second;
} TokenPair;

typedef struct {
    TokenPair *items;
    int count, capacity;
} TokenPairs;

typedef struct NameFiles NameFiles;

struct NameIndex {
    const char *path;          /* its file, or "" */
    NameFiles *files;          /* the other files read for the same request */
    bool owns_files;
    const char *text, *text_end;
    int *line_starts;
    int line_count;

    Token *tokens;             /* followed by a TOKEN_EOF */
    int token_count, token_capacity;
    int *refs;                 /* for each token a symbol index, or REF_* */

    NameSymbol *symbols;
    int symbol_count, symbol_capacity;
    int *stand_ins;            /* the symbols that stand for those of other files */
    int stand_in_count, stand_in_capacity;
    NameScope *scopes;
    int scope_count, scope_capacity;
    NameCall *calls;
    int call_count, call_capacity;
    NameComma *commas;         /* between the arguments of calls */
    int comma_count, comma_capacity;

    /* Resolved once the whole document has been read. */
    int *globals_used;
    int global_used_count, global_used_capacity;
    int *globals_assigned;
    int global_assigned_count, global_assigned_capacity;
    NameTypeUse *types_used;
    int type_used_count, type_used_capacity;
    int *type_modules;         /* the geo of each type geo.Point */
    int type_module_count, type_module_capacity;
    NameMember *members;
    int member_count, member_capacity;
    NameMember *dots;          /* the same for each '.', also with no name after it */
    int dot_count, dot_capacity;
    TokenPairs keys;           /* the & of a dict or a data shape, and a key */
    TokenPairs field_spots;    /* the { or , before a field, and the struct's name */
    int *assigned_members;
    int assigned_member_count, assigned_member_capacity;
    TokenPairs unreachable;    /* the first and last token of code after a return */
    int *computed_lookups;     /* the d of each d[key] that is no fixed name */
    int computed_count, computed_capacity;

    /* Hash buckets of the names in reach, the globals and the types. */
    int *local_heads, *global_heads, *type_heads;
    uint32_t bucket_mask;
    int *linked;               /* the names in reach, innermost last */
    int linked_count, linked_capacity;
    int *types;                /* the same for types */
    int type_count, type_capacity;
    int declaring_in;          /* declared_in of the types being read */
    int *targets;              /* the names of the statements being read */
    int target_count, target_capacity;

    int at;                    /* the token being read */
    int depth;
    int scope;
    int container;
    int range_variable;        /* a loop variable that becomes visible at '..' */
    int function_header_last;  /* header_last of the function read last */
    bool has_nocheck;          /* a !nocheck directive */
};

/* The files read for one request. */
typedef struct NameFile {
    struct NameFile *next;
    char *path;
    char *text;                /* NULL for the document the request is about */
    NameIndex *names;
    bool is_read;              /* false while it is being read */
} NameFile;

/* The text a rename would give a file. */
typedef struct {
    const char *path;
    const char *text;
} RenamedText;

struct NameFiles {
    NameFile *first;
    int count;
    int depth;                 /* files being read inside each other */
    const RenamedText *renamed;
    int renamed_count;
};

#define MAX_PROJECT_FILES 2000
#define MAX_IMPORT_DEPTH 64
#define MAX_PROJECT_FILE_BYTES (16 * 1024 * 1024)

/* `items` with room for one more after `count`. */
static void *with_room(void *items, int count, int *capacity, size_t size) {
    if (count < *capacity) return items;
    *capacity = *capacity < 16 ? 16 : *capacity * 2;
    return mg_xrealloc(items, size * (size_t)*capacity);
}

static void push_int(int **items, int *count, int *capacity, int value) {
    *items = with_room(*items, *count, capacity, sizeof(int));
    (*items)[(*count)++] = value;
}

static void push_pair(TokenPairs *pairs, int first, int second) {
    pairs->items = with_room(pairs->items, pairs->count, &pairs->capacity, sizeof(TokenPair));
    pairs->items[pairs->count++] = (TokenPair){first, second};
}

static bool same_text(const char *a, int a_length, const char *b, int b_length) {
    return a_length == b_length && memcmp(a, b, (size_t)a_length) == 0;
}

static bool token_says(const Token *token, const char *text) {
    return same_text(token->start, token->length, text, (int)strlen(text));
}

/* The text of a name token, which is a string's contents in d["name"]. */
static void token_name(const Token *token, const char **name, int *length) {
    bool quoted = token->type == TOKEN_STRING;
    *name = token->start + (quoted ? 1 : 0);
    *length = token->length - (quoted ? 2 : 0);
}

/* A table of items and its length, as two arguments. */
#define ITEMS(items) items, sizeof(items) / sizeof((items)[0])

static const LspItem *find_item(const LspItem *items, size_t count, const char *name,
                                int length) {
    for (size_t i = 0; i < count; i++) {
        if (same_text(items[i].label, (int)strlen(items[i].label), name, length)) {
            return &items[i];
        }
    }
    return NULL;
}

/* The functions of the standard module a token names. */
static bool std_module(const Token *token, const LspItem **items, int *count) {
    char name[32];
    if (token->type != TOKEN_IDENTIFIER || token->length >= (int)sizeof(name)) return false;
    memcpy(name, token->start, (size_t)token->length);
    name[token->length] = '\0';
    return module_items(name, items, count);
}

/* --- Tokens --- */

static void add_token(NameIndex *x, Token token) {
    x->tokens = with_room(x->tokens, x->token_count, &x->token_capacity, sizeof(Token));
    x->tokens[x->token_count++] = token;
}

static void add_tokens(NameIndex *x, Scanner scanner, const char *end, int depth);

/* The tokens of each {expression} in an interpolated string, between two
   part markers. The braces are matched as the parser matches them. */
static void add_interpolation_tokens(NameIndex *x, Token string, int depth) {
    const char *p = string.start + 2;
    const char *end = string.start + string.length - 1;
    while (p < end) {
        if (*p == '\\') {
            p += 2;
            continue;
        }
        if (*p != '{') {
            p++;
            continue;
        }
        const char *open = p++;
        const char *from = p;
        int braces = 1;
        bool in_string = false;
        while (p < end) {
            if (*p == '\\') {
                p += 2;
                continue;
            }
            if (*p == '"') in_string = !in_string;
            else if (!in_string && *p == '{') braces++;
            else if (!in_string && *p == '}' && --braces == 0) break;
            p++;
        }
        if (p > end) p = end;
        add_token(x, (Token){TOKEN_PART_START, open, 1, string.line});
        add_tokens(x, (Scanner){from, from, string.line}, p, depth + 1);
        add_token(x, (Token){TOKEN_PART_END, p, 1, string.line});
        if (p < end) p++;
    }
}

static void add_tokens(NameIndex *x, Scanner scanner, const char *end, int depth) {
    for (;;) {
        Token token = scan_token(&scanner);
        if (token.type == TOKEN_ERROR) {
            /* A string that is still being typed has no closing quote, so it
               reaches the end of the file. Reading goes on after its line. */
            const char *line_end = strchr(scanner.start, '\n');
            if (line_end && scanner.current > line_end) scanner.current = line_end;
            if (scanner.start >= end) return;
            continue;
        }
        if (token.type == TOKEN_EOF || token.start >= end) return;
        add_token(x, token);
        if (token.type == TOKEN_INTERP_STRING && depth < MAX_INTERPOLATION_DEPTH) {
            add_interpolation_tokens(x, token, depth);
        }
    }
}

static MgTokenType next_type(const NameIndex *x) {
    return x->tokens[x->at].type;
}

static MgTokenType type_after(const NameIndex *x) {
    return x->at < x->token_count ? x->tokens[x->at + 1].type : TOKEN_EOF;
}

static bool take(NameIndex *x, MgTokenType type) {
    if (next_type(x) != type) return false;
    x->at++;
    return true;
}

static const char *token_end(const NameIndex *x, int token) {
    return x->tokens[token].start + x->tokens[token].length;
}

/* The end of the last token read. */
static const char *text_read(const NameIndex *x) {
    return x->at > 0 ? token_end(x, x->at - 1) : x->text;
}

/* --- Symbols and scopes --- */

static int *name_bucket(const NameIndex *x, int *heads, const char *name, int length) {
    uint32_t hash = 2166136261u;
    for (int i = 0; i < length; i++) {
        hash ^= (uint8_t)name[i];
        hash *= 16777619;
    }
    return &heads[hash & x->bucket_mask];
}

/* The newest name in reach, or the global, that `heads` holds. */
static int find_symbol(const NameIndex *x, int *heads, const char *name, int length) {
    int i = *name_bucket(x, heads, name, length);
    while (i >= 0 && !same_text(x->symbols[i].name, x->symbols[i].length, name, length)) {
        i = x->symbols[i].older;
    }
    return i;
}

static int find_type(const NameIndex *x, const char *name, int length) {
    int i = *name_bucket(x, x->type_heads, name, length);
    while (i >= 0 && !same_text(x->symbols[i].name, x->symbols[i].length, name, length)) {
        i = x->symbols[i].older_type;
    }
    return i;
}

static int add_symbol(NameIndex *x, NameKind kind, int token) {
    x->symbols = with_room(x->symbols, x->symbol_count, &x->symbol_capacity, sizeof(NameSymbol));
    NameSymbol *symbol = &x->symbols[x->symbol_count];
    memset(symbol, 0, sizeof(*symbol));
    symbol->kind = kind;
    token_name(&x->tokens[token], &symbol->name, &symbol->length);
    symbol->token = symbol->first = symbol->last = symbol->header_last = token;
    symbol->fn_token = -1;
    symbol->container = x->container;
    symbol->owner = -1;
    symbol->scope = x->scope;
    symbol->type_token = symbol->returns = TYPE_NOT_WRITTEN;
    symbol->keys_of = -1;
    symbol->value = kind == NAME_VARIABLE || kind == NAME_CONSTANT ? VALUE_UNSET : VALUE_UNKNOWN;
    symbol->older = symbol->older_type = -1;
    symbol->first_member = symbol->last_member = symbol->next_member = -1;
    x->refs[token] = x->symbol_count;
    return x->symbol_count++;
}

/* A global. Every declaration of the same name is the same global. */
static int add_global(NameIndex *x, NameKind kind, int token) {
    const Token *name = &x->tokens[token];
    int known = find_symbol(x, x->global_heads, name->start, name->length);
    if (known >= 0) {
        x->refs[token] = known;
        return known;
    }
    int added = add_symbol(x, kind, token);
    NameSymbol *symbol = &x->symbols[added];
    symbol->is_global = true;
    symbol->scope = -1;
    symbol->visible_from = x->text;
    symbol->value = VALUE_UNKNOWN;
    int *head = name_bucket(x, x->global_heads, symbol->name, symbol->length);
    symbol->older = *head;
    *head = added;
    return added;
}

/* The symbol that stands for symbol `index` of the file `home`. */
static int foreign_symbol(NameIndex *x, NameIndex *home, int index) {
    if (home->symbols[index].home) {
        const NameSymbol *stand_in = &home->symbols[index];
        home = stand_in->home;
        index = stand_in->home_symbol;
    }
    if (home == x) return index;
    for (int i = 0; i < x->stand_in_count; i++) {
        const NameSymbol *known = &x->symbols[x->stand_ins[i]];
        if (known->home == home && known->home_symbol == index) return x->stand_ins[i];
    }
    x->symbols = with_room(x->symbols, x->symbol_count, &x->symbol_capacity, sizeof(NameSymbol));
    NameSymbol *symbol = &x->symbols[x->symbol_count];
    *symbol = home->symbols[index];
    symbol->home = home;
    symbol->home_symbol = index;
    symbol->container = symbol->owner = symbol->scope = -1;
    symbol->visible_from = NULL;
    symbol->is_global = false;
    symbol->older = symbol->older_type = -1;
    symbol->first_member = symbol->last_member = symbol->next_member = -1;
    push_int(&x->stand_ins, &x->stand_in_count, &x->stand_in_capacity, x->symbol_count);
    return x->symbol_count++;
}

/* The same for what a value of the file `home` is, a symbol or VALUE_*. */
static int foreign_value(NameIndex *x, NameIndex *home, int value) {
    return value >= 0 ? foreign_symbol(x, home, value) : value;
}

/* From a symbol that stands for one of another file to that file and symbol. */
static void go_home(const NameIndex **x, int *symbol) {
    const NameSymbol *stand_in = &(*x)->symbols[*symbol];
    if (!stand_in->home) return;
    *symbol = stand_in->home_symbol;
    *x = stand_in->home;
}

static int find_export(const NameIndex *x, const char *name, int length) {
    for (int i = 0; i < x->symbol_count; i++) {
        const NameSymbol *symbol = &x->symbols[i];
        if (symbol->is_exported && !symbol->home &&
            same_text(symbol->name, symbol->length, name, length)) {
            return i;
        }
    }
    return -1;
}

/* The member of a struct or an enum, or the export of a module, or -1. */
static int find_member(NameIndex *x, int owner, const char *name, int length) {
    const NameSymbol *of = &x->symbols[owner];
    if (of->kind == NAME_MODULE) {
        NameIndex *module = of->module;
        return module ? foreign_value(x, module, find_export(module, name, length)) : -1;
    }
    if (of->home) {
        NameIndex *home = of->home;
        return foreign_value(x, home, find_member(home, of->home_symbol, name, length));
    }
    int i = of->first_member;
    while (i >= 0 && !same_text(x->symbols[i].name, x->symbols[i].length, name, length)) {
        i = x->symbols[i].next_member;
    }
    return i;
}

/* A field, a method or an enum member. `owner` is -1 when the struct is not
   declared in the document. A name declared twice is one member, the first. */
static int add_member(NameIndex *x, NameKind kind, int token, int owner) {
    int added = add_symbol(x, kind, token);
    NameSymbol *symbol = &x->symbols[added];
    symbol->owner = owner;
    symbol->scope = -1;
    if (kind != NAME_METHOD) symbol->container = owner;
    if (owner < 0) return added;
    int known = find_member(x, owner, symbol->name, symbol->length);
    if (known >= 0) {
        x->refs[token] = known;
        x->symbols[known].is_replaced = true;
        return added;
    }
    NameSymbol *of = &x->symbols[owner];
    if (of->last_member >= 0) x->symbols[of->last_member].next_member = added;
    else of->first_member = added;
    of->last_member = added;
    return added;
}

/* Lets the block that declares a type use it. */
static void add_type_name(NameIndex *x, int symbol) {
    int *head = name_bucket(x, x->type_heads, x->symbols[symbol].name, x->symbols[symbol].length);
    x->symbols[symbol].older_type = *head;
    *head = symbol;
    push_int(&x->types, &x->type_count, &x->type_capacity, symbol);
}

/* Finds the types of the innermost scope for the type names used in it, and
   takes them out of reach. A name can stand above its declaration. When it is
   not part of a type there, it means a type outside the scope if that has the
   same name. */
static void close_types(NameIndex *x) {
    const NameScope *scope = &x->scopes[x->scope];
    int waiting = scope->type_used_count;
    for (int i = waiting; i < x->type_used_count; i++) {
        NameTypeUse use = x->types_used[i];
        const Token *name = &x->tokens[use.token];
        int type = find_type(x, name->start, name->length);
        if (type >= 0 && x->symbols[type].scope == x->scope) {
            x->refs[use.token] = type;
            if (use.token > x->symbols[type].token || use.declared_in == x->scope) continue;
        }
        x->types_used[waiting++] = use;
    }
    x->type_used_count = waiting;
    while (x->type_count > scope->type_count) {
        NameSymbol *type = &x->symbols[x->types[--x->type_count]];
        *name_bucket(x, x->type_heads, type->name, type->length) = type->older_type;
    }
}

/* Lets the code from here to the end of the scope use a name. */
static void make_visible(NameIndex *x, int symbol) {
    if (x->symbols[symbol].is_global) return;
    x->symbols[symbol].visible_from = text_read(x);
    int *head = name_bucket(x, x->local_heads, x->symbols[symbol].name, x->symbols[symbol].length);
    x->symbols[symbol].older = *head;
    *head = symbol;
    push_int(&x->linked, &x->linked_count, &x->linked_capacity, symbol);
}

/* Opens a scope and returns the one to go back to. */
static int open_scope(NameIndex *x, bool is_function) {
    int outer = x->scope;
    x->scopes = with_room(x->scopes, x->scope_count, &x->scope_capacity, sizeof(NameScope));
    x->scopes[x->scope_count] =
        (NameScope){text_read(x), x->text_end, is_function, x->linked_count, x->type_count,
                    x->type_used_count};
    x->scope = x->scope_count++;
    return outer;
}

static void close_scope(NameIndex *x, int outer) {
    NameScope *scope = &x->scopes[x->scope];
    scope->end = x->tokens[x->at].start;
    while (x->linked_count > scope->linked_count) {
        NameSymbol *symbol = &x->symbols[x->linked[--x->linked_count]];
        *name_bucket(x, x->local_heads, symbol->name, symbol->length) = symbol->older;
    }
    close_types(x);
    x->scope = outer;
}

/* A name used without '@': the innermost variable, or else a global, which
   may be declared further down. */
static void use_name(NameIndex *x, int token) {
    const Token *name = &x->tokens[token];
    int symbol = find_symbol(x, x->local_heads, name->start, name->length);
    if (symbol >= 0) {
        x->refs[token] = symbol;
        return;
    }
    push_int(&x->globals_used, &x->global_used_count, &x->global_used_capacity, token);
}

static void use_member(NameIndex *x, int token, int receiver, int value) {
    x->members = with_room(x->members, x->member_count, &x->member_capacity, sizeof(NameMember));
    x->members[x->member_count++] = (NameMember){token, receiver, value, false};
}

/* A member of an imported module is known at once, so that what it gives, such
   as the struct in `let p = geo.Point(1, 2)`, is known too. */
static void use_export(NameIndex *x, int token, int receiver) {
    int module = receiver >= 0 ? x->refs[receiver] : REF_NONE;
    if (module < 0 || x->symbols[module].kind != NAME_MODULE) return;
    const char *name;
    int length;
    token_name(&x->tokens[token], &name, &length);
    int member = find_member(x, module, name, length);
    x->refs[token] = member >= 0 ? member : REF_OTHER_MEMBER;
}

/* Adds what one more assignment says about the value of a variable. */
static void note_value(NameIndex *x, int symbol, int value) {
    if (symbol >= 0 && x->symbols[symbol].kind == NAME_FUNCTION) {
        x->symbols[symbol].is_replaced = true;
    }
    if (symbol < 0 || value == VALUE_UNSET) return;
    int *known = &x->symbols[symbol].value;
    if (*known == VALUE_UNSET) *known = value;
    else if (*known != value) *known = VALUE_UNKNOWN;
}

/* --- Reading the document ---
 *
 * Each function reads one part of the grammar in parser.c from x->at. One
 * that does not find its part reads nothing, so the loops over statements
 * skip a token that fits nowhere. */

/* Binary operators from loosest to tightest, as in the parser. */
enum { LEVEL_OR = 1, LEVEL_AND, LEVEL_EQUALITY, LEVEL_COMPARISON, LEVEL_RANGE, LEVEL_TERM,
       LEVEL_FACTOR };

static int operator_level(MgTokenType type) {
    switch (type) {
        case TOKEN_OR:              return LEVEL_OR;
        case TOKEN_AND:             return LEVEL_AND;
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:      return LEVEL_EQUALITY;
        case TOKEN_LESS:
        case TOKEN_GREATER:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:   return LEVEL_COMPARISON;
        case TOKEN_DOT_DOT:
        case TOKEN_DOT_DOT_EQUAL:   return LEVEL_RANGE;
        case TOKEN_PLUS:
        case TOKEN_MINUS:           return LEVEL_TERM;
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:         return LEVEL_FACTOR;
        default:                    return 0;
    }
}

static int read_expression(NameIndex *x, int min_level);
static int read_unary(NameIndex *x);
static void read_block(NameIndex *x);
static void read_function(NameIndex *x, int first, bool is_statement);
static void read_try(NameIndex *x);

/* The index after the bracket that closes the one before token i, or -1. */
static int skip_brackets(const NameIndex *x, int i) {
    int depth = 1;
    for (; i < x->token_count; i++) {
        switch (x->tokens[i].type) {
            case TOKEN_LEFT_PAREN:
            case TOKEN_LEFT_BRACKET:
            case TOKEN_LEFT_BRACE:
                depth++;
                break;
            case TOKEN_RIGHT_PAREN:
            case TOKEN_RIGHT_BRACKET:
            case TOKEN_RIGHT_BRACE:
                if (--depth == 0) return i + 1;
                break;
            default:
                break;
        }
    }
    return -1;
}

/* The index after the operand of a lookup d<key> that starts at token i, or
   -1 when there is none (scan_lookup_operand() in the parser). */
static int skip_lookup_operand(const NameIndex *x, int i, int depth) {
    if (depth > MG_MAX_NESTING) return -1;
    switch (x->tokens[i].type) {
        case TOKEN_AT:
            if (x->tokens[i + 1].type != TOKEN_IDENTIFIER) return -1;
            i += 2;
            break;
        case TOKEN_LEFT_PAREN:
            i = skip_brackets(x, i + 1);
            if (i < 0) return -1;
            break;
        case TOKEN_INTERP_STRING: {
            const char *end = token_end(x, i);
            for (i++; i < x->token_count && x->tokens[i].start < end; i++) {}
            break;
        }
        case TOKEN_IDENTIFIER:
        case TOKEN_STRING:
        case TOKEN_NUMBER:
        case TOKEN_TRUE:
        case TOKEN_FALSE:
        case TOKEN_NULL:
            i++;
            break;
        default:
            return -1;
    }
    for (;;) {
        MgTokenType type = x->tokens[i].type;
        if (type == TOKEN_DOT) {
            if (x->tokens[i + 1].type != TOKEN_IDENTIFIER) return -1;
            i += 2;
        } else if (type == TOKEN_LEFT_BRACKET || type == TOKEN_LEFT_PAREN) {
            i = skip_brackets(x, i + 1);
            if (i < 0) return -1;
        } else if (type == TOKEN_LESS) {
            int after = skip_lookup_operand(x, i + 1, depth + 1);
            if (after < 0 || x->tokens[after].type != TOKEN_GREATER) return i;
            i = after + 1;
        } else {
            return i;
        }
    }
}

static bool starts_lookup(const NameIndex *x) {
    if (next_type(x) != TOKEN_LESS) return false;
    int after = skip_lookup_operand(x, x->at + 1, 0);
    return after >= 0 && x->tokens[after].type == TOKEN_GREATER;
}

/* geo.Point. Returns the token of the type, or TYPE_COMPOSITE. */
static int read_module_type(NameIndex *x) {
    int module = x->at++;
    use_name(x, module);
    push_int(&x->type_modules, &x->type_module_count, &x->type_module_capacity, module);
    x->dots = with_room(x->dots, x->dot_count, &x->dot_capacity, sizeof(NameMember));
    x->dots[x->dot_count++] = (NameMember){x->at++, module, VALUE_UNKNOWN, true};
    if (next_type(x) != TOKEN_IDENTIFIER) return TYPE_COMPOSITE;
    int type = x->at++;
    use_member(x, type, module, VALUE_UNKNOWN);
    use_export(x, type, module);
    return type;
}

/* A type. Returns the token of a plain type name, or TYPE_*. */
static int read_type(NameIndex *x) {
    if (x->depth >= MG_MAX_NESTING) return TYPE_COMPOSITE;
    x->depth++;
    int result = TYPE_COMPOSITE;
    if (next_type(x) == TOKEN_IDENTIFIER && type_after(x) == TOKEN_DOT) {
        result = read_module_type(x);
    } else if (next_type(x) == TOKEN_IDENTIFIER) {
        result = x->at++;
        x->types_used = with_room(x->types_used, x->type_used_count, &x->type_used_capacity,
                                  sizeof(NameTypeUse));
        x->types_used[x->type_used_count++] = (NameTypeUse){result, x->declaring_in};
    } else if (take(x, TOKEN_LEFT_BRACKET)) {
        read_type(x);
        take(x, TOKEN_RIGHT_BRACKET);
    } else if (take(x, TOKEN_AMPERSAND)) {
        int shape = x->at - 1;
        take(x, TOKEN_LESS);
        if (next_type(x) == TOKEN_IDENTIFIER && type_after(x) == TOKEN_COLON) {
            /* A struct fits a shape by its field names, so each of them may be
               a field of any struct. */
            result = TYPE_SHAPE;
            while (next_type(x) == TOKEN_IDENTIFIER && type_after(x) == TOKEN_COLON) {
                use_member(x, x->at, -1, VALUE_UNKNOWN);
                push_pair(&x->keys, shape, x->at);
                x->at += 2;
                read_type(x);
                if (!take(x, TOKEN_COMMA)) break;
            }
        } else {
            read_type(x);
            if (take(x, TOKEN_COMMA)) read_type(x);
        }
        take(x, TOKEN_GREATER);
    } else if (take(x, TOKEN_FN)) {
        if (take(x, TOKEN_LEFT_PAREN)) {
            while (next_type(x) != TOKEN_RIGHT_PAREN) {
                read_type(x);
                if (!take(x, TOKEN_COMMA)) break;
            }
            take(x, TOKEN_RIGHT_PAREN);
        }
        if (take(x, TOKEN_COLON)) read_type(x);
    } else {
        take(x, TOKEN_NULL);
    }
    while (take(x, TOKEN_QUESTION)) {}
    x->depth--;
    return result;
}

/* The written type of a symbol. */
static void read_type_of(NameIndex *x, int symbol) {
    int start = x->at;
    int type = read_type(x);
    x->symbols[symbol].type_token = type;
    if (type == TYPE_SHAPE) x->symbols[symbol].keys_of = start;
}

static void read_dict(NameIndex *x) {
    int dict = x->at++;
    if (!take(x, TOKEN_LESS)) return;
    for (;;) {
        /* The key: a bare name in it is text, not a variable. */
        MgTokenType type = next_type(x);
        if (type == TOKEN_MINUS && type_after(x) == TOKEN_NUMBER) x->at += 2;
        else if (type == TOKEN_IDENTIFIER || type == TOKEN_STRING || type == TOKEN_NUMBER ||
                 type == TOKEN_TRUE || type == TOKEN_FALSE) {
            if (type == TOKEN_IDENTIFIER) push_pair(&x->keys, dict, x->at);
            x->at++;
        } else {
            break;
        }
        take(x, TOKEN_EQUAL);
        read_expression(x, LEVEL_RANGE);
        if (!take(x, TOKEN_COMMA)) break;
    }
    take(x, TOKEN_GREATER);
}

/* { field = value, ... } after the struct's name, the token before. */
static void read_struct_fields(NameIndex *x) {
    int name = x->at - 1;
    push_pair(&x->field_spots, x->at++, name);
    while (next_type(x) == TOKEN_IDENTIFIER) {
        use_member(x, x->at, name, VALUE_UNKNOWN);
        x->at++;
        take(x, TOKEN_EQUAL);
        read_expression(x, LEVEL_OR);
        if (next_type(x) != TOKEN_COMMA) break;
        push_pair(&x->field_spots, x->at++, name);
    }
    take(x, TOKEN_RIGHT_BRACE);
}

static void read_interpolation(NameIndex *x) {
    const char *end = token_end(x, x->at++);
    while (next_type(x) == TOKEN_PART_START && x->tokens[x->at].start < end) {
        x->at++;
        read_expression(x, LEVEL_OR);
        while (next_type(x) != TOKEN_PART_END && next_type(x) != TOKEN_EOF) x->at++;
        take(x, TOKEN_PART_END);
    }
}

/* Whether a token names a struct of the document. */
static bool names_struct(const NameIndex *x, int token) {
    int ref = token >= 0 ? x->refs[token] : REF_NONE;
    return ref >= 0 && x->symbols[ref].kind == NAME_STRUCT;
}

/* A value without the calls and lookups after it. Sets *name to the token of
   a value that is just a name, or -1. */
static int read_primary(NameIndex *x, int *name) {
    *name = -1;
    switch (next_type(x)) {
        case TOKEN_NUMBER:
        case TOKEN_STRING:
        case TOKEN_TRUE:
        case TOKEN_FALSE:
            x->at++;
            return VALUE_NO_STRUCT;
        case TOKEN_NULL:
            x->at++;
            return VALUE_UNSET;
        case TOKEN_INTERP_STRING:
            read_interpolation(x);
            return VALUE_NO_STRUCT;
        case TOKEN_IDENTIFIER: {
            int token = x->at++;
            use_name(x, token);
            if (next_type(x) == TOKEN_LEFT_BRACE) {
                read_struct_fields(x);
                return names_struct(x, token) ? x->refs[token] : VALUE_UNKNOWN;
            }
            *name = token;
            return VALUE_UNKNOWN;
        }
        case TOKEN_AT:
            x->at++;
            if (next_type(x) == TOKEN_IDENTIFIER) {
                push_int(&x->globals_used, &x->global_used_count, &x->global_used_capacity,
                         x->at);
                *name = x->at++;
            }
            return VALUE_UNKNOWN;
        case TOKEN_LEFT_PAREN: {
            x->at++;
            int value = read_expression(x, LEVEL_OR);
            take(x, TOKEN_RIGHT_PAREN);
            return value;
        }
        case TOKEN_LEFT_BRACKET:
            x->at++;
            while (next_type(x) != TOKEN_RIGHT_BRACKET) {
                read_expression(x, LEVEL_OR);
                if (!take(x, TOKEN_COMMA)) break;
            }
            take(x, TOKEN_RIGHT_BRACKET);
            return VALUE_NO_STRUCT;
        case TOKEN_AMPERSAND:
            read_dict(x);
            return VALUE_NO_STRUCT;
        case TOKEN_FN:
            read_function(x, x->at, false);
            return VALUE_NO_STRUCT;
        case TOKEN_TRY:
            read_try(x);
            return VALUE_UNKNOWN;
        default:
            return VALUE_UNKNOWN;
    }
}

static void read_arguments(NameIndex *x, int callee) {
    x->at++;
    int call = x->call_count;
    x->calls = with_room(x->calls, x->call_count, &x->call_capacity, sizeof(NameCall));
    x->calls[x->call_count++] = (NameCall){callee, text_read(x), x->text_end, 0};
    while (next_type(x) != TOKEN_RIGHT_PAREN) {
        read_expression(x, LEVEL_OR);
        x->calls[call].argument_count++;
        if (!take(x, TOKEN_COMMA)) break;
        x->commas = with_room(x->commas, x->comma_count, &x->comma_capacity, sizeof(NameComma));
        x->commas[x->comma_count++] = (NameComma){call, text_read(x)};
    }
    x->calls[call].end = x->tokens[x->at].start;
    take(x, TOKEN_RIGHT_PAREN);
}

/* The key of d[key] or d<key>. A string key is a member, like d.key. Returns
   its token, or -1. */
static int read_key(NameIndex *x, int receiver, int value, MgTokenType closing) {
    x->at++;
    int member = -1;
    if (next_type(x) == TOKEN_STRING && type_after(x) == closing) {
        member = x->at++;
        use_member(x, member, receiver, value);
        use_export(x, member, receiver);
    } else {
        if (receiver >= 0) {
            push_int(&x->computed_lookups, &x->computed_count, &x->computed_capacity, receiver);
        }
        if (closing == TOKEN_GREATER) read_unary(x);
        else read_expression(x, LEVEL_OR);
    }
    take(x, closing);
    return member;
}

static int struct_of_type(NameIndex *x, int type_token, int depth);

/* What calling a symbol gives: a struct, or VALUE_*. */
static int call_result(NameIndex *x, int index) {
    const NameSymbol *symbol = &x->symbols[index];
    if (symbol->home) {
        NameIndex *home = symbol->home;
        return foreign_value(x, home, call_result(home, symbol->home_symbol));
    }
    switch (symbol->kind) {
        case NAME_STRUCT:
            return index;
        case NAME_FUNCTION:
        case NAME_METHOD:
        case NAME_CONSTANT:
            return symbol->returns == TYPE_NOT_WRITTEN ? VALUE_UNKNOWN
                                                       : struct_of_type(x, symbol->returns, 0);
        default:
            return VALUE_UNKNOWN;
    }
}

/* An operand with the operators before it and what follows it. Returns what
   its value is. */
static int read_unary(NameIndex *x) {
    if (x->depth >= MG_MAX_NESTING) return VALUE_UNKNOWN;
    x->depth++;
    bool has_operator = false;
    while (take(x, TOKEN_MINUS) || take(x, TOKEN_BANG) || take(x, TOKEN_NOT)) {
        has_operator = true;
    }
    int name;
    int value = read_primary(x, &name);
    for (;;) {
        if (next_type(x) == TOKEN_LEFT_PAREN) {
            read_arguments(x, name);
            value = name >= 0 && x->refs[name] >= 0 ? call_result(x, x->refs[name])
                                                    : VALUE_UNKNOWN;
            name = -1;
        } else if (next_type(x) == TOKEN_LEFT_BRACKET) {
            name = read_key(x, name, value, TOKEN_RIGHT_BRACKET);
            value = VALUE_UNKNOWN;
        } else if (starts_lookup(x)) {
            name = read_key(x, name, value, TOKEN_GREATER);
            value = VALUE_UNKNOWN;
        } else if (next_type(x) == TOKEN_DOT) {
            int receiver = name;
            name = -1;
            x->dots = with_room(x->dots, x->dot_count, &x->dot_capacity, sizeof(NameMember));
            x->dots[x->dot_count++] = (NameMember){x->at++, receiver, value, false};
            if (next_type(x) == TOKEN_IDENTIFIER) {
                name = x->at++;
                use_member(x, name, receiver, value);
                use_export(x, name, receiver);
            }
            value = VALUE_UNKNOWN;
        } else if (take(x, TOKEN_QUESTION)) {
            /* `make()?` is what make() returned, when it goes on. */
            if (value < 0) value = VALUE_UNKNOWN;
        } else {
            break;
        }
    }
    x->depth--;
    return has_operator ? VALUE_NO_STRUCT : value;
}

static int read_expression(NameIndex *x, int min_level) {
    int value = read_unary(x);
    for (;;) {
        MgTokenType type = next_type(x);
        int level = operator_level(type);
        if (level == 0 || level < min_level) return value;
        if (level == LEVEL_RANGE && x->range_variable >= 0) {
            /* The end of a range can already use the loop variable. */
            make_visible(x, x->range_variable);
            x->range_variable = -1;
        }
        x->at++;
        read_expression(x, level + 1);
        value = type == TOKEN_AND || type == TOKEN_OR ? VALUE_UNKNOWN : VALUE_NO_STRUCT;
    }
}

/* The values of a declaration or an assignment, for the targets from
   `first_target` on. A call can fill several of them. */
static void read_values(NameIndex *x, int first_target) {
    int count = x->target_count;
    int i = first_target;
    do {
        int start = x->at;
        int value = read_expression(x, LEVEL_OR);
        if (i < count) {
            int target = x->targets[i];
            note_value(x, target, value);
            if (target >= 0 && x->tokens[start].type == TOKEN_AMPERSAND &&
                x->symbols[target].keys_of < 0) {
                x->symbols[target].keys_of = start;
            }
        }
        i++;
    } while (take(x, TOKEN_COMMA));
    for (; i < count; i++) note_value(x, x->targets[i], VALUE_UNKNOWN);
}

static void push_target(NameIndex *x, int symbol) {
    push_int(&x->targets, &x->target_count, &x->target_capacity, symbol);
}

/* let or const */
static void read_variables(NameIndex *x, int first) {
    NameKind kind = next_type(x) == TOKEN_CONST ? NAME_CONSTANT : NAME_VARIABLE;
    x->at++;
    bool global = take(x, TOKEN_AT);
    int first_target = x->target_count;
    while (next_type(x) == TOKEN_IDENTIFIER) {
        int token = x->at++;
        int symbol = global ? add_global(x, kind, token) : add_symbol(x, kind, token);
        if (x->symbols[symbol].token == token) x->symbols[symbol].first = first;
        push_target(x, symbol);
        if (take(x, TOKEN_COLON)) {
            if (x->symbols[symbol].token == token) read_type_of(x, symbol);
            else read_type(x);
        }
        if (!take(x, TOKEN_COMMA)) break;
    }

    int header_last = -1;
    if (take(x, TOKEN_EQUAL)) {
        int outer = x->container;
        if (x->target_count == first_target + 1) {
            x->container = x->targets[first_target];
            if (next_type(x) == TOKEN_FN) x->symbols[x->container].fn_token = x->at;
        }
        bool is_function = next_type(x) == TOKEN_FN;
        read_values(x, first_target);
        x->container = outer;
        if (is_function) header_last = x->function_header_last;
    }
    for (int i = first_target; i < x->target_count; i++) {
        NameSymbol *symbol = &x->symbols[x->targets[i]];
        if (symbol->first == first) {
            symbol->last = x->at - 1;
            symbol->header_last = header_last >= 0 ? header_last : symbol->last;
        }
        make_visible(x, x->targets[i]);
    }
    x->target_count = first_target;
}

/* fn, with its name, parameters and body. A function in an expression binds
   its name only inside itself. */
static void read_function(NameIndex *x, int first, bool is_statement) {
    int fn_token = x->at++;
    int symbol = -1;
    int method_of = VALUE_UNKNOWN;
    bool is_method = false;
    int inner_name = -1;
    if (next_type(x) == TOKEN_IDENTIFIER) {
        int name = x->at++;
        if (take(x, TOKEN_DOT)) {
            is_method = true;
            use_name(x, name);
            if (names_struct(x, name)) method_of = x->refs[name];
            if (next_type(x) == TOKEN_IDENTIFIER) {
                symbol = add_member(x, NAME_METHOD, x->at++, method_of >= 0 ? method_of : -1);
            }
        } else if (is_statement) {
            symbol = add_symbol(x, NAME_FUNCTION, name);
            make_visible(x, symbol);
        } else {
            inner_name = name;
        }
    }
    int outer_scope = open_scope(x, true);
    if (inner_name >= 0) {
        symbol = add_symbol(x, NAME_FUNCTION, inner_name);
        make_visible(x, symbol);
    }
    int outer_container = x->container;
    if (symbol >= 0) {
        x->symbols[symbol].first = first;
        x->symbols[symbol].fn_token = fn_token;
        x->container = symbol;
    }
    int function = symbol;
    if (function < 0 && outer_container >= 0 &&
        x->symbols[outer_container].fn_token == fn_token) {
        function = outer_container;
    }

    take(x, TOKEN_LEFT_PAREN);
    bool is_first = true;
    int parameter_count = 0;
    while (next_type(x) == TOKEN_IDENTIFIER) {
        parameter_count++;
        int token = x->at++;
        int parameter = add_symbol(x, NAME_PARAMETER, token);
        x->symbols[parameter].owner = function;
        if (is_method && is_first) x->symbols[parameter].value = method_of;
        if (take(x, TOKEN_COLON)) read_type_of(x, parameter);
        x->symbols[parameter].last = x->symbols[parameter].header_last = x->at - 1;
        make_visible(x, parameter);
        is_first = false;
        if (!take(x, TOKEN_COMMA)) break;
    }
    take(x, TOKEN_RIGHT_PAREN);
    int returns = take(x, TOKEN_COLON) ? read_type(x) : TYPE_NOT_WRITTEN;
    if (function >= 0) {
        x->symbols[function].returns = returns;
        x->symbols[function].parameter_count = parameter_count;
    }
    int header_last = x->at - 1;

    read_block(x);
    close_scope(x, outer_scope);
    take(x, TOKEN_END);
    x->container = outer_container;
    x->function_header_last = header_last;
    if (symbol >= 0) {
        x->symbols[symbol].header_last = header_last;
        x->symbols[symbol].last = x->at - 1;
    }
}

/* A block in a scope of its own. */
static void read_scoped_block(NameIndex *x) {
    int outer = open_scope(x, false);
    read_block(x);
    close_scope(x, outer);
}

/* try, with or without catch */
static void read_try(NameIndex *x) {
    x->at++;
    read_scoped_block(x);
    int first = x->at;
    if (take(x, TOKEN_CATCH)) {
        int outer = open_scope(x, false);
        if (next_type(x) == TOKEN_IDENTIFIER) {
            int error = add_symbol(x, NAME_CAUGHT_ERROR, x->at++);
            x->symbols[error].first = first;
            make_visible(x, error);
        }
        read_block(x);
        close_scope(x, outer);
    }
    take(x, TOKEN_END);
}

static void read_if(NameIndex *x) {
    do {
        x->at++;  /* if or elseif */
        read_expression(x, LEVEL_OR);
        take(x, TOKEN_THEN);
        read_scoped_block(x);
    } while (next_type(x) == TOKEN_ELSEIF);
    if (take(x, TOKEN_ELSE)) read_scoped_block(x);
    take(x, TOKEN_END);
}

static void read_for(NameIndex *x) {
    int first = x->at++;
    int outer_scope = open_scope(x, false);
    int variables[2] = {-1, -1};
    for (int i = 0; i < 2 && next_type(x) == TOKEN_IDENTIFIER; i++) {
        variables[i] = add_symbol(x, NAME_LOOP_VARIABLE, x->at++);
        if (!take(x, TOKEN_COMMA)) break;
    }
    take(x, TOKEN_IN);
    int outer_range = x->range_variable;
    x->range_variable = variables[0];
    read_expression(x, LEVEL_OR);
    bool is_range = variables[0] >= 0 && x->range_variable < 0;
    x->range_variable = outer_range;
    if (is_range && token_says(&x->tokens[x->at], "step") &&
        !memchr(text_read(x), '\n', (size_t)(x->tokens[x->at].start - text_read(x)))) {
        x->at++;
        read_expression(x, LEVEL_OR);
    }
    for (int i = 0; i < 2; i++) {
        if (variables[i] < 0) continue;
        NameSymbol *variable = &x->symbols[variables[i]];
        variable->first = first;
        variable->last = variable->header_last = x->at - 1;
        if (i > 0 || !is_range) make_visible(x, variables[i]);
    }
    read_block(x);
    close_scope(x, outer_scope);
    take(x, TOKEN_END);
}

static void read_struct(NameIndex *x, int first) {
    x->at++;
    if (next_type(x) != TOKEN_IDENTIFIER) return;
    int symbol = add_symbol(x, NAME_STRUCT, x->at++);
    make_visible(x, symbol);
    add_type_name(x, symbol);
    x->declaring_in = x->scope;
    while (next_type(x) == TOKEN_IDENTIFIER) {
        int field = add_member(x, NAME_FIELD, x->at++, symbol);
        if (take(x, TOKEN_COLON)) read_type_of(x, field);
        x->symbols[field].last = x->symbols[field].header_last = x->at - 1;
    }
    x->declaring_in = -1;
    take(x, TOKEN_END);
    x->symbols[symbol].first = first;
    x->symbols[symbol].last = x->at - 1;
}

static void read_enum(NameIndex *x, int first) {
    x->at++;
    if (next_type(x) != TOKEN_IDENTIFIER) return;
    int symbol = add_symbol(x, NAME_ENUM, x->at++);
    make_visible(x, symbol);
    add_type_name(x, symbol);
    if (take(x, TOKEN_LEFT_BRACE)) {
        for (int number = 0; next_type(x) == TOKEN_IDENTIFIER; number++) {
            int token = x->at++;
            add_member(x, NAME_ENUM_MEMBER, token, symbol);
            x->symbols[x->refs[token]].number = number;  /* the last one counts */
            if (!take(x, TOKEN_COMMA)) break;
        }
        take(x, TOKEN_RIGHT_BRACE);
    }
    x->symbols[symbol].first = first;
    x->symbols[symbol].last = x->symbols[symbol].header_last = x->at - 1;
}

static NameIndex *read_module(NameIndex *x, int path);

/* import "path" [as name]. Without a name the module is named after its
   file, so the path is where that name is declared. */
static void read_import(NameIndex *x, int first) {
    x->at++;
    if (next_type(x) != TOKEN_STRING) return;
    int path = x->at++;
    NameIndex *module = read_module(x, path);
    int symbol;
    if (next_type(x) == TOKEN_AS && type_after(x) == TOKEN_IDENTIFIER) {
        x->at++;
        symbol = add_symbol(x, NAME_MODULE, x->at++);
        x->refs[path] = symbol;
    } else {
        take(x, TOKEN_AS);
        symbol = add_symbol(x, NAME_MODULE, path);
        const char *name = x->symbols[symbol].name;
        const char *end = name + x->symbols[symbol].length;
        for (const char *p = name; p < end; p++) {
            if (*p == '/') name = p + 1;
        }
        const char *dot = end;
        for (const char *p = name; p < end; p++) {
            if (*p == '.') dot = p;
        }
        x->symbols[symbol].name = name;
        x->symbols[symbol].length = (int)(dot - name);
    }
    x->symbols[symbol].module = module;
    x->symbols[symbol].first = first;
    x->symbols[symbol].last = x->symbols[symbol].header_last = x->at - 1;
    make_visible(x, symbol);
}

/* type Name = type */
static void read_type_alias(NameIndex *x, int first) {
    x->at++;
    int symbol = add_symbol(x, NAME_TYPE, x->at++);
    x->symbols[symbol].visible_from = x->scopes[x->scope].start;
    add_type_name(x, symbol);
    x->declaring_in = x->scope;
    if (take(x, TOKEN_EQUAL)) read_type_of(x, symbol);
    x->declaring_in = -1;
    x->symbols[symbol].first = first;
    x->symbols[symbol].last = x->symbols[symbol].header_last = x->at - 1;
}

/* extern fn name(parameters): type, or extern const name: type */
static void read_extern(NameIndex *x, int first) {
    x->at++;
    int fn_token = next_type(x) == TOKEN_FN ? x->at : -1;
    x->at++;
    if (next_type(x) != TOKEN_IDENTIFIER) return;
    int token = x->at++;
    int symbol = add_global(x, fn_token >= 0 ? NAME_FUNCTION : NAME_CONSTANT, token);
    bool is_first = x->symbols[symbol].token == token;
    int parameter_count = 0;
    int returns = TYPE_NOT_WRITTEN;
    if (fn_token >= 0) {
        if (take(x, TOKEN_LEFT_PAREN)) {
            while (next_type(x) == TOKEN_IDENTIFIER) {
                parameter_count++;
                x->at++;
                if (take(x, TOKEN_COLON)) read_type(x);
                if (!take(x, TOKEN_COMMA)) break;
            }
            take(x, TOKEN_RIGHT_PAREN);
        }
        if (take(x, TOKEN_COLON)) returns = read_type(x);
    } else if (take(x, TOKEN_COLON)) {
        if (is_first) read_type_of(x, symbol);
        else read_type(x);
    }
    x->symbols[symbol].is_extern = true;
    if (!is_first) return;
    x->symbols[symbol].fn_token = fn_token;
    x->symbols[symbol].returns = returns;
    x->symbols[symbol].parameter_count = parameter_count;
    x->symbols[symbol].first = first;
    x->symbols[symbol].last = x->symbols[symbol].header_last = x->at - 1;
}

/* An expression, or an assignment to one or more targets. */
static void read_expression_statement(NameIndex *x) {
    int first_target = x->target_count;
    do {
        int start = x->at;
        read_expression(x, LEVEL_OR);
        int target = -1;
        if (x->at == start + 1 && x->tokens[start].type == TOKEN_IDENTIFIER &&
            x->refs[start] >= 0) {
            target = x->refs[start];
        } else if (x->at == start + 2 && x->tokens[start].type == TOKEN_AT &&
                   next_type(x) == TOKEN_EQUAL) {
            push_int(&x->globals_assigned, &x->global_assigned_count,
                     &x->global_assigned_capacity, start + 1);
        } else if (x->member_count > 0 && (next_type(x) == TOKEN_EQUAL ||
                                           next_type(x) == TOKEN_COMMA)) {
            /* a.b = value or a["b"] = value */
            int member = x->members[x->member_count - 1].token;
            int last = x->tokens[member].type == TOKEN_STRING ? x->at - 2 : x->at - 1;
            if (member == last) {
                push_int(&x->assigned_members, &x->assigned_member_count,
                         &x->assigned_member_capacity, member);
            }
        }
        push_target(x, target);
    } while (take(x, TOKEN_COMMA));

    if (take(x, TOKEN_EQUAL)) {
        read_values(x, first_target);
    } else if (take(x, TOKEN_PLUS_EQUAL) || take(x, TOKEN_MINUS_EQUAL) ||
               take(x, TOKEN_STAR_EQUAL) || take(x, TOKEN_SLASH_EQUAL) ||
               take(x, TOKEN_PERCENT_EQUAL)) {
        read_expression(x, LEVEL_OR);
        note_value(x, x->targets[first_target], VALUE_NO_STRUCT);
    }
    x->target_count = first_target;
}

static bool ends_block(MgTokenType type) {
    return type == TOKEN_END || type == TOKEN_ELSE || type == TOKEN_ELSEIF ||
           type == TOKEN_CATCH || type == TOKEN_EOF || type == TOKEN_PART_END;
}

/* A statement whose first token, which may be `export`, is `first`. */
static void read_plain_statement(NameIndex *x, int first) {
    switch (next_type(x)) {
        case TOKEN_LET:
        case TOKEN_CONST:
            read_variables(x, first);
            return;
        case TOKEN_FN:
            read_function(x, first, true);
            return;
        case TOKEN_STRUCT:
            read_struct(x, first);
            return;
        case TOKEN_ENUM:
            read_enum(x, first);
            return;
        case TOKEN_IMPORT:
            read_import(x, first);
            return;
        case TOKEN_IF:
            read_if(x);
            return;
        case TOKEN_FOR:
            read_for(x);
            return;
        case TOKEN_LOOP:
            x->at++;
            read_scoped_block(x);
            take(x, TOKEN_END);
            return;
        case TOKEN_WHILE:
            x->at++;
            read_expression(x, LEVEL_OR);
            read_scoped_block(x);
            take(x, TOKEN_END);
            return;
        case TOKEN_TRY:
            read_try(x);
            return;
        case TOKEN_RETURN:
            x->at++;
            if (ends_block(next_type(x))) return;
            do {
                read_expression(x, LEVEL_OR);
            } while (take(x, TOKEN_COMMA));
            return;
        case TOKEN_DEFER:
            x->at++;
            read_expression(x, LEVEL_OR);
            return;
        case TOKEN_BREAK:
        case TOKEN_CONTINUE:
            x->at++;
            return;
        case TOKEN_BANG: {
            const Token *next = &x->tokens[x->at + 1];
            if (next->type == TOKEN_IDENTIFIER &&
                (token_says(next, "strict") || token_says(next, "nocheck"))) {
                if (token_says(next, "nocheck")) x->has_nocheck = true;
                x->at += 2;
                return;
            }
            break;
        }
        case TOKEN_IDENTIFIER: {
            const Token *word = &x->tokens[x->at];
            MgTokenType after = type_after(x);
            if (token_says(word, "type") && after == TOKEN_IDENTIFIER) {
                read_type_alias(x, first);
                return;
            }
            if (token_says(word, "extern") && (after == TOKEN_FN || after == TOKEN_CONST)) {
                read_extern(x, first);
                return;
            }
            break;
        }
        default:
            break;
    }
    read_expression_statement(x);
}

static void read_statement(NameIndex *x) {
    int first = x->at;
    int symbols = x->symbol_count;
    bool exports = take(x, TOKEN_EXPORT) && x->scope == 0;
    read_plain_statement(x, first);
    for (int i = symbols; exports && i < x->symbol_count; i++) {
        NameSymbol *symbol = &x->symbols[i];
        /* A method belongs to its struct, which is what can be exported. */
        symbol->is_exported = symbol->first == first && symbol->scope == 0 && !symbol->home;
    }
}

static void read_block(NameIndex *x) {
    if (x->depth >= MG_MAX_NESTING) return;
    x->depth++;
    int unreachable = -1;
    while (!ends_block(next_type(x))) {
        int before = x->at;
        MgTokenType type = next_type(x);
        read_statement(x);
        if (x->at == before) x->at++;
        bool leaves = type == TOKEN_RETURN || type == TOKEN_BREAK || type == TOKEN_CONTINUE;
        if (leaves && unreachable < 0) unreachable = x->at;
    }
    if (unreachable >= 0 && unreachable < x->at) push_pair(&x->unreachable, unreachable, x->at - 1);
    x->depth--;
}

/* --- What is known only at the end --- */

static int struct_of_type(NameIndex *x, int type_token, int depth) {
    if (type_token == TYPE_COMPOSITE) return VALUE_NO_STRUCT;
    if (type_token < 0 || depth > 16) return VALUE_UNKNOWN;
    int ref = x->refs[type_token];
    const Token *name = &x->tokens[type_token];
    /* While the document is being read, the types above are known. */
    if (ref == REF_NONE) ref = find_type(x, name->start, name->length);
    if (ref < 0) {
        bool plain = token_says(name, "number") || token_says(name, "string") ||
                     token_says(name, "bool") || token_says(name, "array") ||
                     token_says(name, "function");
        return plain ? VALUE_NO_STRUCT : VALUE_UNKNOWN;
    }
    if (x->symbols[ref].kind == NAME_STRUCT) return ref;
    if (x->symbols[ref].kind == NAME_ENUM) return VALUE_NO_STRUCT;
    if (x->symbols[ref].home) {
        NameIndex *home = x->symbols[ref].home;
        int type = home->symbols[x->symbols[ref].home_symbol].type_token;
        return foreign_value(x, home, struct_of_type(home, type, depth + 1));
    }
    return struct_of_type(x, x->symbols[ref].type_token, depth + 1);
}

/* The type that a name means when no type of the document has it: one that an
   imported file exports, unless more than one does. */
static int find_imported_type(NameIndex *x, const char *name, int length) {
    if (find_item(ITEMS(type_items), name, length)) return -1;
    int module = -1;
    int found = -1;
    int count = x->symbol_count;
    for (int i = 0; i < count; i++) {
        NameSymbol *symbol = &x->symbols[i];
        if (symbol->kind != NAME_MODULE || !symbol->module || symbol->home) continue;
        int type = find_export(symbol->module, name, length);
        if (type < 0) continue;
        NameKind kind = symbol->module->symbols[type].kind;
        if (kind != NAME_STRUCT && kind != NAME_ENUM && kind != NAME_TYPE) continue;
        if (found >= 0 && x->symbols[module].module != symbol->module) return -1;
        module = i;
        found = type;
    }
    if (found < 0) return -1;
    x->symbols[module].is_used = true;
    return foreign_symbol(x, x->symbols[module].module, found);
}

/* The struct, enum or module whose members follow a '.' after a symbol, or
   VALUE_NO_STRUCT or VALUE_UNKNOWN. */
static int members_after(NameIndex *x, int index) {
    const NameSymbol *symbol = &x->symbols[index];
    switch (symbol->kind) {
        case NAME_STRUCT:
        case NAME_ENUM:
            return index;
        case NAME_MODULE:
            return symbol->module ? index : VALUE_NO_STRUCT;
        case NAME_FUNCTION:
        case NAME_METHOD:
        case NAME_TYPE:
        case NAME_ENUM_MEMBER:
            return VALUE_NO_STRUCT;
        default:
            break;
    }
    if (symbol->home) {
        NameIndex *home = symbol->home;
        return foreign_value(x, home, members_after(home, symbol->home_symbol));
    }
    if (symbol->type_token != TYPE_NOT_WRITTEN) return struct_of_type(x, symbol->type_token, 0);
    return symbol->value == VALUE_UNSET ? VALUE_NO_STRUCT : symbol->value;
}

static void resolve_names(NameIndex *x) {
    x->container = -1;
    for (int i = 0; i < x->global_assigned_count; i++) {
        int token = x->globals_assigned[i];
        const Token *name = &x->tokens[token];
        if (find_symbol(x, x->global_heads, name->start, name->length) >= 0 ||
            find_item(ITEMS(builtin_items), name->start, name->length)) {
            continue;
        }
        int symbol = add_global(x, NAME_VARIABLE, token);
        x->symbols[symbol].is_undeclared = true;
        x->symbols[symbol].first = token - 1;
    }
    for (int i = 0; i < x->global_used_count; i++) {
        const Token *name = &x->tokens[x->globals_used[i]];
        x->refs[x->globals_used[i]] =
            find_symbol(x, x->global_heads, name->start, name->length);
    }
    close_types(x);
    for (int i = 0; i < x->type_used_count; i++) {
        int token = x->types_used[i].token;
        if (x->refs[token] >= 0) continue;
        int type = find_imported_type(x, x->tokens[token].start, x->tokens[token].length);
        x->refs[token] = type >= 0 ? type : REF_TYPE;
    }
    /* A type can name an import that stands further down. */
    for (int i = 0; i < x->type_module_count; i++) {
        const Token *name = &x->tokens[x->type_modules[i]];
        for (int s = 0; s < x->symbol_count && x->refs[x->type_modules[i]] < 0; s++) {
            const NameSymbol *symbol = &x->symbols[s];
            if (symbol->kind == NAME_MODULE && symbol->scope == 0 && !symbol->home &&
                same_text(symbol->name, symbol->length, name->start, name->length)) {
                x->refs[x->type_modules[i]] = s;
            }
        }
    }
    /* In order, since a.b.c needs what b is before c. */
    for (int i = 0; i < x->member_count; i++) {
        int receiver = x->members[i].receiver;
        int of = x->members[i].value;
        if (receiver >= 0) {
            const LspItem *items;
            int count;
            int ref = x->refs[receiver];
            if (ref >= 0) of = members_after(x, ref);
            else if (ref == REF_NONE && std_module(&x->tokens[receiver], &items, &count)) {
                of = VALUE_NO_STRUCT;
            }
        }
        const char *name;
        int length;
        token_name(&x->tokens[x->members[i].token], &name, &length);
        int member = of >= 0 ? find_member(x, of, name, length) : -1;
        x->refs[x->members[i].token] = member >= 0 ? member
                                     : of == VALUE_UNKNOWN ? REF_UNKNOWN_MEMBER
                                                           : REF_OTHER_MEMBER;
    }
}

/* Reads the names of `text`, the contents of the file `path`. The files it
   imports are read into `files`. */
static void names_build(NameIndex *x, const char *text, const char *path, NameFiles *files) {
    memset(x, 0, sizeof(*x));
    x->path = path;
    x->files = files;
    x->text = text;
    x->text_end = text + strlen(text);
    int capacity = 0;
    push_int(&x->line_starts, &x->line_count, &capacity, 0);
    for (const char *p = strchr(text, '\n'); p; p = strchr(p + 1, '\n')) {
        push_int(&x->line_starts, &x->line_count, &capacity, (int)(p + 1 - text));
    }

    Scanner scanner;
    scanner_init(&scanner, text);
    add_tokens(x, scanner, x->text_end, 0);
    add_token(x, (Token){TOKEN_EOF, x->text_end, 0, 0});
    x->token_count--;

    size_t refs = (size_t)x->token_count + 1;
    x->refs = mg_xmalloc(sizeof(int) * refs);
    for (size_t i = 0; i < refs; i++) x->refs[i] = REF_NONE;
    uint32_t buckets = 64;
    while (buckets < refs / 4) buckets *= 2;
    x->bucket_mask = buckets - 1;
    x->local_heads = mg_xmalloc(sizeof(int) * buckets * 3);
    x->global_heads = x->local_heads + buckets;
    x->type_heads = x->global_heads + buckets;
    for (uint32_t i = 0; i < buckets * 3; i++) x->local_heads[i] = -1;

    x->container = -1;
    x->declaring_in = -1;
    x->range_variable = -1;
    open_scope(x, false);
    while (next_type(x) != TOKEN_EOF) {
        int before = x->at;
        read_statement(x);
        if (x->at == before) x->at++;
    }
    resolve_names(x);
}

static void names_free(NameIndex *x) {
    free(x->line_starts);
    free(x->tokens);
    free(x->refs);
    free(x->symbols);
    free(x->stand_ins);
    free(x->scopes);
    free(x->calls);
    free(x->commas);
    free(x->globals_used);
    free(x->globals_assigned);
    free(x->types_used);
    free(x->type_modules);
    free(x->types);
    free(x->members);
    free(x->dots);
    free(x->keys.items);
    free(x->field_spots.items);
    free(x->unreachable.items);
    free(x->assigned_members);
    free(x->computed_lookups);
    free(x->local_heads);
    free(x->linked);
    free(x->targets);
    if (!x->owns_files) return;
    for (NameFile *file = x->files->first; file;) {
        NameFile *next = file->next;
        if (file->text) {
            names_free(file->names);
            free(file->names);
        }
        free(file->text);
        free(file->path);
        free(file);
        file = next;
    }
    free(x->files);
}

/* --- Other files --- */

static NameFile *add_name_file(NameFiles *files, const char *path, char *text, NameIndex *names) {
    NameFile *file = mg_xcalloc(1, sizeof(NameFile));
    file->path = copy_string_text(path);
    file->text = text;
    file->names = names;
    file->next = files->first;
    files->first = file;
    files->count++;
    return file;
}

/* Reads the names of a document and of the files it imports. `path` is its
   file, or "". names_free() frees all of them. */
static void names_open(NameIndex *x, const char *text, const char *path,
                       const RenamedText *renamed, int renamed_count) {
    NameFiles *files = mg_xcalloc(1, sizeof(NameFiles));
    files->renamed = renamed;
    files->renamed_count = renamed_count;
    NameFile *file = path[0] ? add_name_file(files, path, NULL, x) : NULL;
    names_build(x, text, path, files);
    x->owns_files = true;
    if (file) file->is_read = true;
}

/* The text of a file as the editor has it, or NULL. The caller frees it.
   `files` can be NULL. */
static char *read_project_file(const NameFiles *files, const char *path) {
    const char *known = NULL;
    for (int i = 0; files && i < files->renamed_count; i++) {
        if (same_path(files->renamed[i].path, path)) known = files->renamed[i].text;
    }
    const OpenDoc *doc = known ? NULL : doc_of_file(path);
    if (doc) known = doc->text;
    if (known) return copy_string_text(known);
    FILE *f = mg_fopen(path, "rb");
    if (!f) return NULL;
    char *text = NULL;
    long size = fseek(f, 0L, SEEK_END) == 0 ? ftell(f) : -1;
    if (size >= 0 && size <= MAX_PROJECT_FILE_BYTES) {
        rewind(f);
        text = mg_xmalloc((size_t)size + 1);
        text[fread(text, 1, (size_t)size, f)] = '\0';
    }
    fclose(f);
    return text;
}

/* The names of a file, which are read once for a request, or NULL when it
   cannot be read or is still being read, as in imports that go in a circle. */
static NameIndex *names_of_file(NameFiles *files, const char *path) {
    for (NameFile *file = files->first; file; file = file->next) {
        if (same_path(file->path, path)) return file->is_read ? file->names : NULL;
    }
    if (files->count >= MAX_PROJECT_FILES || files->depth >= MAX_IMPORT_DEPTH) return NULL;
    char *text = read_project_file(files, path);
    if (!text) return NULL;
    NameFile *file = add_name_file(files, path, text, mg_xmalloc(sizeof(NameIndex)));
    files->depth++;
    names_build(file->names, text, file->path, files);
    files->depth--;
    file->is_read = true;
    return file->names;
}

/* The names of the file that the string at token `path` imports, or NULL. */
static NameIndex *read_module(NameIndex *x, int path) {
    const char *name;
    int length;
    token_name(&x->tokens[path], &name, &length);
    if (length <= 0 || length >= 1024 || (length > 2 && memcmp(name + length - 2, ".h", 2) == 0)) {
        return NULL;
    }
    size_t size = 4096;
    char *wanted = mg_xmalloc((size_t)length + 1);
    char *found = mg_xmalloc(size);
    memcpy(wanted, name, (size_t)length);
    wanted[length] = '\0';
    NameIndex *module = NULL;
    if (vm_resolve_module_path(NULL, x->path, wanted, true, found, size)) {
        full_path(found, size);
        module = names_of_file(x->files, found);
    }
    free(wanted);
    free(found);
    return module;
}

/* The last part of a path. */
static const char *file_name(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    return name;
}

/* --- Places in the text --- */

static const char *text_position(const NameIndex *x, int line, int character) {
    if (line < 0) line = 0;
    if (line >= x->line_count) return x->text_end;
    const char *start = x->text + x->line_starts[line];
    const char *end = line + 1 < x->line_count ? x->text + x->line_starts[line + 1] - 1
                                               : x->text_end;
    if (end > start && end[-1] == '\r') end--;
    const char *at = start + byte_offset_from_utf16(start, character);
    return at < end ? at : end;
}

static void find_position(const NameIndex *x, const char *at, int *line, int *character) {
    int low = 0;
    int high = x->line_count - 1;
    while (low < high) {
        int middle = (low + high + 1) / 2;
        if (x->text + x->line_starts[middle] <= at) low = middle;
        else high = middle - 1;
    }
    const char *start = x->text + x->line_starts[low];
    *line = low;
    *character = utf16_units_for_bytes(start, (size_t)(at - start));
}

static void append_position(JsonBuffer *json, const NameIndex *x, const char *at) {
    int line, character;
    find_position(x, at, &line, &character);
    json_buffer_appendf(json, "{\"line\":%d,\"character\":%d}", line, character);
}

static void append_range(JsonBuffer *json, const NameIndex *x, const char *start,
                         const char *end) {
    json_buffer_append(json, "{\"start\":");
    append_position(json, x, start);
    json_buffer_append(json, ",\"end\":");
    append_position(json, x, end);
    json_buffer_append(json, "}");
}

static int line_number(const NameIndex *x, const char *at) {
    int line = 1;
    while (line < x->line_count && x->text + x->line_starts[line] <= at) line++;
    return line;
}

/* The last token that starts at or before `at`, or -1. */
static int token_before(const NameIndex *x, const char *at) {
    int low = -1;
    int high = x->token_count - 1;
    while (low < high) {
        int middle = low + (high - low + 1) / 2;
        if (x->tokens[middle].start <= at) low = middle;
        else high = middle - 1;
    }
    return low;
}

static bool is_keyword_token(MgTokenType type) {
    return type >= TOKEN_AND && type <= TOKEN_WHILE;
}

/* The word or string at `at`, or the word that ends there, or -1. */
static int word_token_at(const NameIndex *x, const char *at) {
    int last = token_before(x, at);
    for (int i = last; i >= 0 && i >= last - 1; i--) {
        MgTokenType type = x->tokens[i].type;
        if (at <= token_end(x, i) && (type == TOKEN_IDENTIFIER || type == TOKEN_STRING ||
                                      is_keyword_token(type))) {
            return i;
        }
    }
    return -1;
}

/* Whether `at` is inside a comment or the text of a string. */
static bool inside_text(const NameIndex *x, const char *at) {
    int i = at > x->text ? token_before(x, at - 1) : -1;
    const char *from = x->text;
    if (i >= 0) {
        MgTokenType type = x->tokens[i].type;
        if (type == TOKEN_PART_END) {
            /* After an expression in an interpolated string, or after the
               string itself. */
            int string = i;
            while (string > 0 && (x->tokens[string].type != TOKEN_INTERP_STRING ||
                                  token_end(x, string) <= x->tokens[i].start)) {
                string--;
            }
            if (at < token_end(x, string)) return true;
            from = token_end(x, string);
        } else {
            from = token_end(x, i);
            if (at < from) return type == TOKEN_STRING || type == TOKEN_INTERP_STRING;
        }
    }
    /* Between tokens there are only spaces, comments, and strings that are
       never closed. */
    for (const char *p = from; p < at; p++) {
        if (*p == '"') return true;
        if (p[0] != '/' || p[1] != '/') continue;
        bool is_block = p[2] == '[' && p[3] == '[';
        const char *end = strstr(p, is_block ? "]]" : "\n");
        if (!end || end >= at) return true;
        p = end + (is_block ? 1 : 0);
    }
    return false;
}

/* --- Describing a declaration --- */

/* The code from one token to another on one line, or only its first line. */
static void append_code(JsonBuffer *out, const NameIndex *x, int first, int last,
                        bool only_first_line) {
    const char *p = x->tokens[first].start;
    const char *end = token_end(x, last);
    if (only_first_line) {
        const char *line_end = memchr(p, '\n', (size_t)(end - p));
        if (line_end) end = line_end;
    }
    bool shortened = end - p > 300;
    if (shortened) {
        end = p + 300;
        while (((unsigned char)*end & 0xC0) == 0x80) end--;
    }
    bool space = false;
    for (; p < end; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            space = true;
            continue;
        }
        if (space) json_buffer_append(out, " ");
        space = false;
        json_buffer_append_bytes(out, p, 1);
    }
    if (shortened) json_buffer_append(out, " ...");
}

static void append_declaration(JsonBuffer *out, const NameIndex *x, const NameSymbol *symbol) {
    append_code(out, x, symbol->first, symbol->header_last, symbol->fn_token < 0);
}

/* What a name is, in a sentence, for a document that is not `x` when the name
   comes from another file. */
static void append_description(JsonBuffer *out, const NameIndex *x, const NameSymbol *symbol,
                               bool is_here) {
    const NameSymbol *owner = symbol->owner >= 0 ? &x->symbols[symbol->owner] : NULL;
    const char *of = NULL;
    switch (symbol->kind) {
        case NAME_PARAMETER:
            of = "Parameter";
            break;
        case NAME_FIELD:
            of = "Field";
            break;
        case NAME_METHOD:
            of = "Method";
            break;
        case NAME_ENUM_MEMBER:
            json_buffer_appendf(out, "Member of `%.*s`, with the value %d.", owner->length,
                                owner->name, symbol->number);
            return;
        case NAME_LOOP_VARIABLE:
            json_buffer_append(out, "Loop variable.");
            return;
        case NAME_CAUGHT_ERROR:
            json_buffer_append(out, "The error that `?` passed on in the `try` block.");
            return;
        case NAME_MODULE: {
            if (!symbol->module) break;
            MgNameList names;
            mg_names_begin(&names);
            for (int i = 0; i < symbol->module->symbol_count; i++) {
                const NameSymbol *name = &symbol->module->symbols[i];
                if (name->is_exported && !name->home) mg_names_add(&names, name->name, name->length);
            }
            char exports[192];
            if (mg_names_hint(&names, "export", "exports", exports, sizeof(exports))) {
                json_buffer_appendf(out, "The file `%s`. %s", file_name(symbol->module->path),
                                    exports);
            } else {
                json_buffer_appendf(out, "The file `%s`, which exports nothing.",
                                    file_name(symbol->module->path));
            }
            return;
        }
        default:
            break;
    }
    if (!of) {
        if (!is_here) {
            json_buffer_appendf(out, "Declared in `%s`.", file_name(x->path));
            return;
        }
        json_buffer_append(out, symbol->is_extern ? "Provided by the host."
                                : symbol->is_undeclared
                                    ? "Global assigned here, but not declared in this document."
                                    : "Declared in this document.");
        return;
    }
    if (owner) json_buffer_appendf(out, "%s of `%.*s`.", of, owner->length, owner->name);
    else json_buffer_appendf(out, "%s.", of);
}

/* --- Requests --- */

static void respond_null(const char *id) {
    char response[256];
    snprintf(response, sizeof(response), "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", id);
    write_response(response);
}

/* The names of the document a request is about, and the place it asks about.
   Returns false, after answering null, when the document is not open. */
static bool request_names(const char *json, const char *id, NameIndex *x, const char **at) {
    OpenDoc *doc = request_doc(json);
    if (!doc || !doc->text) {
        respond_null(id);
        return false;
    }
    names_open(x, doc->text, doc->path, NULL, 0);
    if (at) {
        *at = text_position(x, params_int(json, "position", "line"),
                            params_int(json, "position", "character"));
    }
    return true;
}

/* A built-in function, module, type or keyword at a token, or NULL. */
static const LspItem *known_item_at(const NameIndex *x, int i) {
    const Token *token = &x->tokens[i];
    if (is_keyword_token(token->type)) {
        return find_item(ITEMS(keyword_items), token->start, token->length);
    }
    if (token->type != TOKEN_IDENTIFIER) return NULL;
    MgTokenType before = i > 0 ? x->tokens[i - 1].type : TOKEN_EOF;
    MgTokenType after = x->tokens[i + 1].type;
    if (before == TOKEN_DOT) {
        const LspItem *items;
        int count;
        if (i < 2 || x->refs[i - 2] != REF_NONE || (i > 2 && x->tokens[i - 3].type == TOKEN_DOT) ||
            !std_module(&x->tokens[i - 2], &items, &count)) {
            return NULL;
        }
        return find_item(items, (size_t)count, token->start, token->length);
    }
    if (x->refs[i] == REF_TYPE) return find_item(ITEMS(type_items), token->start, token->length);
    if (x->refs[i] != REF_NONE) return NULL;
    if (before == TOKEN_BANG && token_says(token, "strict")) {
        return find_item(ITEMS(keyword_items), "!strict", 7);
    }
    if (before == TOKEN_BANG && token_says(token, "nocheck")) {
        return find_item(ITEMS(keyword_items), "!nocheck", 8);
    }
    if (after != TOKEN_LEFT_PAREN) {
        const LspItem *keyword = find_item(ITEMS(keyword_items), token->start, token->length);
        if (keyword) return keyword;
    }
    return find_item(ITEMS(builtin_items), token->start, token->length);
}

static void handle_hover(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    int token = word_token_at(&x, at);
    int ref = token >= 0 ? x.refs[token] : REF_NONE;
    const LspItem *item = token >= 0 && ref < 0 ? known_item_at(&x, token) : NULL;
    if (ref < 0 && !item) {
        names_free(&x);
        respond_null(id);
        return;
    }

    JsonBuffer text;
    json_buffer_init(&text, 1024);
    json_buffer_append(&text, "`");
    if (item) {
        json_buffer_append(&text, item->detail);
        json_buffer_append(&text, "`\n\n");
        json_buffer_append(&text, item->doc);
    } else {
        const NameIndex *file = &x;
        go_home(&file, &ref);
        append_declaration(&text, file, &file->symbols[ref]);
        json_buffer_append(&text, "`\n\n");
        append_description(&text, file, &file->symbols[ref], file == &x);
    }
    JsonBuffer response;
    json_buffer_init(&response, 2048);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"contents\":{\"kind\":\"markdown\","
        "\"value\":", id);
    if (text.failed) response.failed = true;
    else json_buffer_append_string(&response, text.data);
    json_buffer_append(&response, "},\"range\":");
    append_range(&response, &x, x.tokens[token].start, token_end(&x, token));
    json_buffer_append(&response, "}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    json_buffer_free(&text);
    names_free(&x);
}

/* The URI of a file, as the editor writes it when the file is open. */
static void append_file_uri(JsonBuffer *json, const char *path) {
    const OpenDoc *doc = doc_of_file(path);
    if (doc) {
        json_buffer_append_string(json, doc->uri);
        return;
    }
    JsonBuffer uri;
    json_buffer_init(&uri, 256);
    path_to_uri(path, &uri);
    if (uri.failed) json->failed = true;
    else json_buffer_append_string(json, uri.data);
    json_buffer_free(&uri);
}

static void handle_definition(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    int token = word_token_at(&x, at);
    char *uri = request_uri(json);
    if (token < 0 || x.refs[token] < 0 || !uri) {
        respond_null(id);
    } else {
        const NameIndex *file = &x;
        int ref = x.refs[token];
        go_home(&file, &ref);
        const NameSymbol *symbol = &file->symbols[ref];
        const char *start = symbol->name;
        const char *end = symbol->name + symbol->length;
        /* The path of an import leads to the file. */
        if (symbol->kind == NAME_MODULE && symbol->module && x.tokens[token].type == TOKEN_STRING) {
            file = symbol->module;
            start = end = file->text;
        }
        JsonBuffer response;
        json_buffer_init(&response, 1024);
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"uri\":", id);
        if (file == &x) json_buffer_append_string(&response, uri);
        else append_file_uri(&response, file->path);
        json_buffer_append(&response, ",\"range\":");
        append_range(&response, file, start, end);
        json_buffer_append(&response, "}}");
        write_buffer_response(&response, id);
        json_buffer_free(&response);
    }
    free(uri);
    names_free(&x);
}

/* The LSP CompletionItemKind and SymbolKind of each NameKind. */
static const int completion_kinds[] = {6, 21, 6, 6, 6, 3, 22, 13, 7, 9, 5, 2, 20};
static const int symbol_kinds[] = {13, 14, 13, 13, 13, 12, 23, 10, 5, 2, 8, 6, 22};

static int lsp_kind(const NameSymbol *symbol, const int *kinds) {
    return kinds[symbol->fn_token >= 0 && symbol->kind != NAME_METHOD ? NAME_FUNCTION
                                                                      : symbol->kind];
}

/* `insert` is what is written, when that is not the label. */
static void append_completion(JsonBuffer *json, bool *first, const char *label, int kind,
                              const char *detail, const char *doc, const char *insert) {
    json_buffer_append(json, *first ? "{\"label\":" : ",{\"label\":");
    *first = false;
    json_buffer_append_string(json, label);
    json_buffer_appendf(json, ",\"kind\":%d,\"detail\":", kind);
    json_buffer_append_string(json, detail);
    json_buffer_append(json, ",\"documentation\":{\"kind\":\"markdown\",\"value\":");
    json_buffer_append_string(json, doc);
    json_buffer_append(json, "}");
    if (insert) {
        json_buffer_append(json, ",\"insertText\":");
        json_buffer_append_string(json, insert);
    }
    json_buffer_append(json, "}");
}

static void append_items(JsonBuffer *json, bool *first, const LspItem *items, size_t count) {
    for (size_t i = 0; i < count; i++) {
        append_completion(json, first, items[i].label, items[i].kind, items[i].detail,
                          items[i].doc, NULL);
    }
}

/* Symbol `index` of `file` for the document `x`, with `suffix` after its name
   in what is written. */
static void append_symbol_completion(JsonBuffer *json, bool *first, const NameIndex *x,
                                     const NameIndex *file, int index, const char *suffix) {
    go_home(&file, &index);
    const NameSymbol *symbol = &file->symbols[index];
    JsonBuffer label, detail, doc, insert;
    json_buffer_init(&label, 64);
    json_buffer_init(&detail, 256);
    json_buffer_init(&doc, 256);
    json_buffer_init(&insert, 64);
    json_buffer_append_bytes(&label, symbol->name, (size_t)symbol->length);
    append_declaration(&detail, file, symbol);
    append_description(&doc, file, symbol, file == x);
    json_buffer_append_bytes(&insert, symbol->name, (size_t)symbol->length);
    json_buffer_append(&insert, suffix);
    if (label.failed || detail.failed || doc.failed || insert.failed) {
        json->failed = true;
    } else {
        append_completion(json, first, label.data, lsp_kind(symbol, completion_kinds),
                          detail.data, doc.data, suffix[0] ? insert.data : NULL);
    }
    json_buffer_free(&label);
    json_buffer_free(&detail);
    json_buffer_free(&doc);
    json_buffer_free(&insert);
}

static bool symbol_listed(const NameIndex *x, const int *listed, int count, const char *name,
                          int length) {
    for (int i = 0; i < count; i++) {
        const NameSymbol *symbol = &x->symbols[listed[i]];
        if (same_text(symbol->name, symbol->length, name, length)) return true;
    }
    return false;
}

/* Whether code at `at` can use a name. */
static bool in_reach(const NameIndex *x, const NameSymbol *symbol, const char *at) {
    if (!symbol->visible_from || symbol->visible_from > at) return false;
    if (symbol->scope < 0) return true;
    const NameScope *scope = &x->scopes[symbol->scope];
    return scope->start <= at && at <= scope->end;
}

/* Every name in reach, the innermost of each name, and the keywords and
   built-ins that no such name hides. After '@' only the globals. */
static void append_completions_in_reach(JsonBuffer *json, const NameIndex *x, const char *at,
                                        bool only_globals) {
    bool first = true;
    int *listed = NULL;
    int count = 0;
    int capacity = 0;
    for (int i = x->symbol_count - 1; i >= 0; i--) {
        const NameSymbol *symbol = &x->symbols[i];
        if (!in_reach(x, symbol, at) ||
            (only_globals ? !symbol->is_global : symbol->is_undeclared) ||
            symbol_listed(x, listed, count, symbol->name, symbol->length)) {
            continue;
        }
        push_int(&listed, &count, &capacity, i);
        append_symbol_completion(json, &first, x, x, i, "");
    }
    static const struct {
        const LspItem *items;
        size_t count;
    } tables[] = {{ITEMS(keyword_items)}, {ITEMS(builtin_items)}, {ITEMS(type_items)}};
    for (size_t t = 0; !only_globals && t < sizeof(tables) / sizeof(tables[0]); t++) {
        for (size_t i = 0; i < tables[t].count; i++) {
            const LspItem *item = &tables[t].items[i];
            if (symbol_listed(x, listed, count, item->label, (int)strlen(item->label))) continue;
            append_items(json, &first, item, 1);
        }
    }
    free(listed);
}

static bool is_type_kind(NameKind kind) {
    return kind == NAME_STRUCT || kind == NAME_ENUM || kind == NAME_TYPE;
}

/* After ':' only a type can follow, or an import that exports one. */
static void append_type_completions(JsonBuffer *json, const NameIndex *x, const char *at) {
    bool first = true;
    for (int i = 0; i < x->symbol_count; i++) {
        const NameSymbol *symbol = &x->symbols[i];
        if (symbol->home || symbol->scope < 0 || at < x->scopes[symbol->scope].start ||
            at > x->scopes[symbol->scope].end) {
            continue;
        }
        bool fits = is_type_kind(symbol->kind);
        for (int e = 0; symbol->module && !fits && e < symbol->module->symbol_count; e++) {
            const NameSymbol *other = &symbol->module->symbols[e];
            fits = other->is_exported && !other->home && is_type_kind(other->kind);
        }
        if (fits) append_symbol_completion(json, &first, x, x, i, "");
    }
    append_items(json, &first, ITEMS(type_items));
}

/* The fields that a struct literal can still set. `name` is the token of the
   struct's name, and `word` the one being typed, or -1. */
static void append_field_completions(JsonBuffer *json, NameIndex *x, int name, int word) {
    const NameIndex *file = x;
    int of = x->refs[name];
    go_home(&file, &of);
    bool first = true;
    for (int i = file->symbols[of].first_member; i >= 0; i = file->symbols[i].next_member) {
        const NameSymbol *field = &file->symbols[i];
        if (field->kind != NAME_FIELD) continue;
        bool is_set = false;
        for (int m = 0; m < x->member_count && !is_set; m++) {
            const Token *used = &x->tokens[x->members[m].token];
            is_set = x->members[m].receiver == name && x->members[m].token != word &&
                     same_text(used->start, used->length, field->name, field->length);
        }
        if (!is_set) append_symbol_completion(json, &first, x, file, i, " = ");
    }
}

/* What a caught error has. */
static const LspItem error_items[] = {
    {"kind", 5, "kind: string", "The stable category of the error, such as \"KeyError\"."},
    {"message", 5, "message: string", "What went wrong."},
    {"hint", 5, "hint: string", "What to do about it, or null."},
    {"file", 5, "file: string", "The source file the error comes from."},
    {"line", 5, "line: number", "The line the error comes from."},
    {"function", 5, "function: string", "The function the error comes from."},
    {"report", 5, "report: string", "The whole error as text, as `print` shows it."}
};

/* The dict literal or data shape whose keys a symbol has, as the token of its
   &, or -1. *x becomes the file it is in. */
static int keys_of_symbol(const NameIndex **x, int index) {
    for (int depth = 0; depth < 16; depth++) {
        go_home(x, &index);
        const NameSymbol *symbol = &(*x)->symbols[index];
        if (symbol->keys_of >= 0 || symbol->type_token < 0) return symbol->keys_of;
        index = (*x)->refs[symbol->type_token];
        if (index < 0) return -1;
    }
    return -1;
}

/* A dict's keys: those of its literal or its data shape, and those the
   document uses elsewhere. */
static void append_key_completions(JsonBuffer *json, const NameIndex *x, int symbol, int word) {
    const NameIndex *file = x;
    bool first = true;
    int *listed = NULL;
    int count = 0, capacity = 0;
    int literal = keys_of_symbol(&file, symbol);
    int from_literal = literal >= 0 ? file->keys.count : 0;
    for (int i = 0; i < from_literal + x->member_count; i++) {
        const Token *key;
        if (i < from_literal) {
            if (file->keys.items[i].first != literal) continue;
            key = &file->tokens[file->keys.items[i].second];
        } else {
            const NameMember *member = &x->members[i - from_literal];
            if (member->receiver < 0 || member->token == word ||
                x->refs[member->receiver] != symbol) {
                continue;
            }
            key = &x->tokens[member->token];
        }
        const char *name;
        int length;
        token_name(key, &name, &length);
        bool is_known = length == 0 || !(isalpha((unsigned char)name[0]) || name[0] == '_');
        for (int c = 0; c < length && !is_known; c++) is_known = !is_ident_char(name[c]);
        for (int l = 0; l < count && !is_known; l++) {
            const Token *other = listed[l] < from_literal
                ? &file->tokens[file->keys.items[listed[l]].second]
                : &x->tokens[x->members[listed[l] - from_literal].token];
            const char *other_name;
            int other_length;
            token_name(other, &other_name, &other_length);
            is_known = same_text(name, length, other_name, other_length);
        }
        if (is_known) continue;
        push_int(&listed, &count, &capacity, i);
        JsonBuffer label;
        json_buffer_init(&label, 64);
        json_buffer_append_bytes(&label, name, (size_t)length);
        if (label.failed) json->failed = true;
        else append_completion(json, &first, label.data, 5, "key",
                               i < from_literal ? "A key of this dict."
                                                : "A key this document uses.", NULL);
        json_buffer_free(&label);
    }
    free(listed);
}

/* What can follow the '.' at token `dot`. `word` is the token of the name being
   typed after it, or -1. */
static void append_member_completions(JsonBuffer *json, NameIndex *x, int dot, int word) {
    const NameMember *place = NULL;
    for (int i = 0; i < x->dot_count && !place; i++) {
        if (x->dots[i].token == dot) place = &x->dots[i];
    }
    if (!place) return;
    int receiver = place->receiver;
    int ref = receiver >= 0 ? x->refs[receiver] : REF_NONE;
    bool first = true;
    const LspItem *items;
    int count;
    if (receiver >= 0 && ref == REF_NONE && std_module(&x->tokens[receiver], &items, &count)) {
        append_items(json, &first, items, (size_t)count);
        return;
    }
    int of = ref >= 0 ? members_after(x, ref) : receiver < 0 ? place->value : VALUE_UNKNOWN;
    if (of < 0) {
        if (ref >= 0 && x->symbols[ref].kind == NAME_CAUGHT_ERROR) {
            append_items(json, &first, ITEMS(error_items));
        } else if (ref >= 0) {
            append_key_completions(json, x, ref, word);
        }
        return;
    }
    if (x->symbols[of].kind == NAME_MODULE) {
        const NameIndex *module = x->symbols[of].module;
        for (int i = 0; i < module->symbol_count; i++) {
            if (!module->symbols[i].is_exported || module->symbols[i].home) continue;
            if (place->is_type && !is_type_kind(module->symbols[i].kind)) continue;
            append_symbol_completion(json, &first, x, module, i, "");
        }
        return;
    }
    /* A struct's own name has its methods; a value of it has its fields too. */
    bool only_methods = ref == of && x->symbols[of].kind == NAME_STRUCT;
    const NameIndex *file = x;
    go_home(&file, &of);
    for (int i = file->symbols[of].first_member; i >= 0; i = file->symbols[i].next_member) {
        if (only_methods && file->symbols[i].kind != NAME_METHOD) continue;
        append_symbol_completion(json, &first, x, file, i, "");
    }
}

static void handle_completion(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"isIncomplete\":false,\"items\":[", id);

    /* The word being typed is not one of the names in reach yet. */
    const char *word = at;
    while (word > x.text && is_ident_char(word[-1])) word--;
    if (!inside_text(&x, word)) {
        int before = word > x.text ? token_before(&x, word - 1) : -1;
        MgTokenType type = before >= 0 ? x.tokens[before].type : TOKEN_EOF;
        int typed = before + 1 < x.token_count && x.tokens[before + 1].start == word ? before + 1
                                                                                     : -1;
        int struct_name = -1;
        for (int i = 0; i < x.field_spots.count; i++) {
            if (x.field_spots.items[i].first == before) struct_name = x.field_spots.items[i].second;
        }
        if (type == TOKEN_DOT) append_member_completions(&response, &x, before, typed);
        else if (type == TOKEN_COLON) append_type_completions(&response, &x, word);
        else if (names_struct(&x, struct_name)) {
            append_field_completions(&response, &x, struct_name, typed);
        } else {
            append_completions_in_reach(&response, &x, word, type == TOKEN_AT);
        }
    }
    json_buffer_append(&response, "]}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    names_free(&x);
}

/* Whether the outline lists a declaration. */
static bool in_outline(const NameSymbol *symbol) {
    return symbol->kind != NAME_PARAMETER && symbol->kind != NAME_LOOP_VARIABLE &&
           symbol->kind != NAME_CAUGHT_ERROR && !symbol->is_undeclared && !symbol->home;
}

/* The declarations written in `container`, each with its own inside it.
   `next` links the declarations of one container. */
static void append_outline(JsonBuffer *json, const NameIndex *x, const int *first_child,
                           const int *next, int container) {
    json_buffer_append(json, "[");
    for (int i = first_child[container + 1]; i >= 0; i = next[i]) {
        const NameSymbol *symbol = &x->symbols[i];
        if (i != first_child[container + 1]) json_buffer_append(json, ",");
        JsonBuffer name;
        json_buffer_init(&name, 64);
        if (symbol->kind == NAME_METHOD) {
            const Token *of = &x->tokens[symbol->fn_token + 1];
            json_buffer_append_bytes(&name, of->start, (size_t)of->length);
            json_buffer_append(&name, ".");
        }
        json_buffer_append_bytes(&name, symbol->name, (size_t)symbol->length);
        json_buffer_append(json, "{\"name\":");
        /* An import of "" has no name, which the protocol does not allow. */
        json_buffer_append_string(json, name.failed || name.length == 0 ? "?" : name.data);
        json_buffer_free(&name);
        json_buffer_appendf(json, ",\"kind\":%d,\"range\":", lsp_kind(symbol, symbol_kinds));
        append_range(json, x, x->tokens[symbol->first].start, token_end(x, symbol->last));
        json_buffer_append(json, ",\"selectionRange\":");
        append_range(json, x, symbol->name, symbol->name + symbol->length);
        if (first_child[i + 1] >= 0) {
            json_buffer_append(json, ",\"children\":");
            append_outline(json, x, first_child, next, i);
        }
        json_buffer_append(json, "}");
    }
    json_buffer_append(json, "]");
}

static void handle_document_symbols(const char *json, const char *id) {
    NameIndex x;
    if (!request_names(json, id, &x, NULL)) return;
    size_t count = (size_t)x.symbol_count;
    int *first_child = mg_xmalloc(sizeof(int) * (count + 1));
    int *next = mg_xmalloc(sizeof(int) * (count + 1));
    for (size_t i = 0; i <= count; i++) first_child[i] = next[i] = -1;
    for (int i = x.symbol_count - 1; i >= 0; i--) {
        if (!in_outline(&x.symbols[i])) continue;
        int container = x.symbols[i].container;
        next[i] = first_child[container + 1];
        first_child[container + 1] = i;
    }
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":", id);
    append_outline(&response, &x, first_child, next, -1);
    json_buffer_append(&response, "}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(first_child);
    free(next);
    names_free(&x);
}

/* One signature, "name(a, b: type)", with its parameters. Returns how many
   it has. */
static int append_signature(JsonBuffer *json, const char *text, size_t length) {
    JsonBuffer label;
    json_buffer_init(&label, length + 1);
    json_buffer_append_bytes(&label, text, length);
    if (label.failed) {
        json->failed = true;
        json_buffer_free(&label);
        return 0;
    }
    json_buffer_append(json, "{\"label\":");
    json_buffer_append_string(json, label.data);
    json_buffer_append(json, ",\"parameters\":[");
    int count = 0;
    char *p = strchr(label.data, '(');
    char *start = p ? p + 1 : NULL;
    for (int depth = 0; p && *p; p++) {
        if (*p == '(' || *p == '[' || *p == '<') depth++;
        bool closes = *p == ')' || *p == ']' || *p == '>';
        if (closes) depth--;
        if (!(closes && depth == 0) && !(*p == ',' && depth == 1)) continue;
        while (*start == ' ') start++;
        char ended_by = *p;
        *p = '\0';
        if (start < p) {
            json_buffer_append(json, count > 0 ? ",{\"label\":" : "{\"label\":");
            json_buffer_append_string(json, start);
            json_buffer_append(json, "}");
            count++;
        }
        *p = ended_by;
        start = p + 1;
        if (depth == 0) break;
    }
    json_buffer_append(json, "]}");
    json_buffer_free(&label);
    return count;
}

/* The call whose arguments `at` is in, or -1. The body of a function among
   the arguments is not one of them. */
static int call_at(const NameIndex *x, const char *at) {
    int found = -1;
    for (int i = 0; i < x->call_count; i++) {
        const NameCall *call = &x->calls[i];
        if (call->open <= at && at <= call->end &&
            (found < 0 || call->open > x->calls[found].open)) {
            found = i;
        }
    }
    if (found < 0) return -1;
    for (int i = 0; i < x->scope_count; i++) {
        const NameScope *scope = &x->scopes[i];
        if (scope->is_function && scope->start >= x->calls[found].open && scope->start <= at &&
            at <= scope->end) {
            return -1;
        }
    }
    return found;
}

static void handle_signature_help(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    int call = call_at(&x, at);
    int callee = call >= 0 ? x.calls[call].callee : -1;
    int ref = callee >= 0 ? x.refs[callee] : REF_NONE;

    JsonBuffer signature;
    json_buffer_init(&signature, 256);
    int argument = 0;
    if (ref >= 0 && x.symbols[ref].fn_token >= 0) {
        const NameIndex *file = &x;
        int index = ref;
        go_home(&file, &index);
        const NameSymbol *symbol = &file->symbols[index];
        if (symbol->kind == NAME_VARIABLE || symbol->kind == NAME_CONSTANT) {
            int open = symbol->fn_token;
            while (open < symbol->header_last && file->tokens[open].type != TOKEN_LEFT_PAREN) open++;
            json_buffer_append(&signature, "fn ");
            json_buffer_append_bytes(&signature, symbol->name, (size_t)symbol->length);
            append_code(&signature, file, open, symbol->header_last, false);
        } else {
            append_code(&signature, file, symbol->fn_token, symbol->header_last, false);
        }
        /* p.length() passes p as the first parameter. */
        if (symbol->kind == NAME_METHOD) argument = 1;
    } else if (ref >= 0 && x.symbols[ref].kind == NAME_STRUCT) {
        /* Point(1, 2) sets the fields in their order. */
        const NameIndex *file = &x;
        int index = ref;
        go_home(&file, &index);
        json_buffer_append_bytes(&signature, file->symbols[index].name,
                                 (size_t)file->symbols[index].length);
        json_buffer_append(&signature, "(");
        bool first = true;
        for (int i = file->symbols[index].first_member; i >= 0; i = file->symbols[i].next_member) {
            if (file->symbols[i].kind != NAME_FIELD) continue;
            json_buffer_append(&signature, first ? "" : ", ");
            append_code(&signature, file, file->symbols[i].first, file->symbols[i].last, false);
            first = false;
        }
        json_buffer_append(&signature, ")");
    } else if (callee >= 0 && ref < 0) {
        const LspItem *item = known_item_at(&x, callee);
        if (item && item->kind == 3) {
            json_buffer_append(&signature, strncmp(item->detail, "fn ", 3) == 0
                                               ? item->detail + 3 : item->detail);
        }
    }

    JsonBuffer response;
    json_buffer_init(&response, 1024);
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":", id);
    if (signature.failed) {
        response.failed = true;
    } else if (signature.length == 0) {
        json_buffer_append(&response, "null}");
    } else {
        json_buffer_append(&response, "{\"signatures\":[");
        /* The built-in table writes the forms of one function as "a / b". */
        const char *other = ref < 0 ? strstr(signature.data, " / ") : NULL;
        size_t length = other ? (size_t)(other - signature.data) : signature.length;
        int count = append_signature(&response, signature.data, length);
        if (other) {
            json_buffer_append(&response, ",");
            append_signature(&response, other + 3, strlen(other + 3));
        }
        for (int i = 0; i < x.comma_count; i++) {
            if (x.commas[i].call == call && x.commas[i].at <= at) argument++;
        }
        if (argument >= count) argument = count > 0 ? count - 1 : 0;
        json_buffer_appendf(&response, "],\"activeSignature\":0,\"activeParameter\":%d}}",
                            argument);
    }
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    json_buffer_free(&signature);
    names_free(&x);
}

/* --- Rename --- */

/* Answers a request that cannot be done with an error the editor shows. */
static void respond_failed(const char *id, const char *format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    JsonBuffer response;
    json_buffer_init(&response, 1024);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32803,\"message\":", id);
    json_buffer_append_string(&response, message);
    json_buffer_append(&response, "}}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

static bool is_name(const char *text) {
    Scanner scanner;
    scanner_init(&scanner, text);
    Token token = scan_token(&scanner);
    return token.type == TOKEN_IDENTIFIER && token.start == text &&
           (size_t)token.length == strlen(text);
}

/* A symbol whose uses are wanted: its number in the file that declares it. */
typedef struct {
    NameIndex *file;
    int symbol;
} Target;

/* A file that can use the symbol, and what a rename makes of it. */
typedef struct {
    NameIndex *names;
    JsonBuffer renamed;        /* its text afterwards */
    int import_token;          /* the import that gets an `as`, or -1 */
    int edit_count;
} UsingFile;

static Target target_of(NameIndex *x, int ref) {
    NameIndex *home = x->symbols[ref].home;
    return (Target){home ? home : x, home ? x->symbols[ref].home_symbol : ref};
}

/* Whether a token refers to the symbol. */
static bool is_target(const NameIndex *x, int token, Target target) {
    int ref = x->refs[token];
    if (ref < 0) return false;
    go_home(&x, &ref);
    return x == target.file && ref == target.symbol;
}

/* Whether a token is the path of an import that has a name of its own after
   `as`. */
static bool is_named_path(const NameIndex *x, int token) {
    int ref = x->refs[token];
    return x->tokens[token].type == TOKEN_STRING && ref >= 0 &&
           x->symbols[ref].kind == NAME_MODULE && x->symbols[ref].token != token;
}

/* Where a rename writes the new name at a token of the symbol. Returns false
   for a token to leave alone. An import without `as` gets one, which
   *is_import tells. */
static bool rename_place(const NameIndex *x, int token, Target target, const char **start,
                         int *length, bool *is_import) {
    if (!is_target(x, token, target)) return false;
    *is_import = false;
    if (is_named_path(x, token)) return false;
    if (x->symbols[x->refs[token]].kind == NAME_MODULE && x->tokens[token].type == TOKEN_STRING) {
        *is_import = true;
        *start = token_end(x, token);
        *length = 0;
        return true;
    }
    token_name(&x->tokens[token], start, length);
    return true;
}

/* Whether every name in a renamed file refers to what it did before. An added
   `as name` is two tokens after the import. */
static bool rename_keeps_meaning(const UsingFile *file, const RenamedText *texts, int count) {
    const NameIndex *before = file->names;
    NameIndex after;
    names_open(&after, file->renamed.data, before->path, texts, count);
    int added = file->import_token >= 0 ? 2 : 0;
    bool same = after.token_count == before->token_count + added;
    for (int i = 0; same && i < before->token_count; i++) {
        int j = file->import_token >= 0 && i > file->import_token ? i + added : i;
        int was = before->refs[i];
        int is = after.refs[j];
        same = after.tokens[j].type == before->tokens[i].type && (was < 0) == (is < 0);
        if (!same || was < 0) {
            same = same && was == is;
            continue;
        }
        /* The symbols of other files are numbered in the order of their use. */
        const NameIndex *was_in = before;
        const NameIndex *is_in = &after;
        go_home(&was_in, &was);
        go_home(&is_in, &is);
        same = was == is && same_path(was_in->path, is_in->path);
    }
    names_free(&after);
    return same;
}

/* " of main.mg" when `x` is not the document the request is about. */
static const char *in_file(const NameIndex *x, const NameIndex *document, char *out, size_t size) {
    if (x == document) return "";
    snprintf(out, size, " of %.200s", file_name(x->path));
    return out;
}

/* Answers why the name at a token cannot be renamed, or returns true. */
static bool names_a_symbol(const NameIndex *x, const char *id, int token) {
    if (token < 0) {
        respond_failed(id, "There is no name here to rename.");
        return false;
    }
    const char *name;
    int length;
    token_name(&x->tokens[token], &name, &length);
    int ref = x->refs[token];
    for (int i = 0; i < length; i++) {
        /* The key of a dict can be any text. */
        if (is_ident_char(name[i])) continue;
        respond_failed(id, "There is no name here to rename.");
        return false;
    }
    if (length > 100) length = 100;
    if (ref == REF_UNKNOWN_MEMBER || ref == REF_OTHER_MEMBER) {
        respond_failed(id, "Cannot rename '%.*s': it is not known to belong to a struct, an enum "
                       "or a module.", length, name);
        return false;
    }
    if (ref < 0) {
        respond_failed(id, "Cannot rename '%.*s': this file does not declare it.", length, name);
        return false;
    }
    return true;
}

/* Answers why a symbol cannot get any new name, or returns true. */
static bool is_declared_here(Target target, const char *id) {
    const NameSymbol *symbol = &target.file->symbols[target.symbol];
    if (symbol->is_extern) {
        respond_failed(id, "Cannot rename '%.*s': the host provides it under this name.",
                       symbol->length, symbol->name);
        return false;
    }
    if (symbol->is_undeclared) {
        respond_failed(id, "Cannot rename '@%.*s': this file does not declare it with 'let'.",
                       symbol->length, symbol->name);
        return false;
    }
    return true;
}

/* Answers why a symbol cannot get this new name, or returns true. `document`
   is what the request is about. */
static bool can_rename(Target target, const NameIndex *document, const char *id,
                       const char *new_name) {
    if (!is_declared_here(target, id)) return false;
    const NameIndex *x = target.file;
    const NameSymbol *symbol = &x->symbols[target.symbol];
    char where[256];
    if (!is_name(new_name)) {
        respond_failed(id, "'%.100s' cannot be a name.", new_name);
        return false;
    }
    int new_length = (int)strlen(new_name);
    for (int i = 0; i < x->symbol_count; i++) {
        const NameSymbol *other = &x->symbols[i];
        if (i != target.symbol && !other->home && other->scope == symbol->scope &&
            other->owner == symbol->owner && other->is_global == symbol->is_global &&
            same_text(other->name, other->length, new_name, new_length)) {
            respond_failed(id, "Line %d%s already declares '%s'.", line_number(x, other->name),
                           in_file(x, document, where, sizeof(where)), new_name);
            return false;
        }
    }
    return true;
}

static bool is_member_kind(NameKind kind) {
    return kind == NAME_FIELD || kind == NAME_METHOD || kind == NAME_ENUM_MEMBER;
}

/* Whether a file uses the module `module` as a value, so that a variable whose
   type is not known can hold it. */
static bool module_escapes(const NameIndex *x, const NameIndex *module) {
    for (int i = 0; i < x->token_count; i++) {
        int ref = x->refs[i];
        if (ref < 0 || x->symbols[ref].module != module || x->symbols[ref].home ||
            i <= x->symbols[ref].last) {
            continue;
        }
        MgTokenType after = x->tokens[i + 1].type;
        if (after != TOKEN_DOT && after != TOKEN_LEFT_BRACKET && after != TOKEN_LESS) return true;
    }
    return false;
}

/* Answers why a use of the symbol in the file `x` cannot be told, or returns
   true: a member of a value whose type is not known, or one looked up by a
   name that is known only when the code runs. */
static bool uses_are_known(NameIndex *x, Target target, const NameIndex *document,
                           const char *id) {
    const NameSymbol *symbol = &target.file->symbols[target.symbol];
    bool is_member = is_member_kind(symbol->kind);
    char where[256];
    in_file(x, document, where, sizeof(where));
    if (x == document) where[0] = '\0';
    bool can_be_unknown = is_member || (x != target.file && module_escapes(x, target.file));
    for (int i = 0; can_be_unknown && i < x->token_count; i++) {
        if (x->refs[i] != REF_UNKNOWN_MEMBER) continue;
        const char *used;
        int used_length;
        token_name(&x->tokens[i], &used, &used_length);
        if (!same_text(used, used_length, symbol->name, symbol->length)) continue;
        respond_failed(id, "Cannot rename '%.*s': line %d%s uses this name on a value whose type "
                       "is not known.", symbol->length, symbol->name, line_number(x, used), where);
        return false;
    }
    for (int i = 0; i < x->computed_count; i++) {
        int receiver = x->computed_lookups[i];
        if (x->refs[receiver] < 0) continue;
        int of = members_after(x, x->refs[receiver]);
        if (of < 0) continue;
        const NameSymbol *owner = &x->symbols[of];
        bool looked_up;
        if (owner->kind == NAME_MODULE) {
            looked_up = owner->module == target.file && symbol->is_exported;
        } else {
            const NameIndex *file = x;
            int index = of;
            go_home(&file, &index);
            looked_up = is_member && file == target.file && index == symbol->owner;
        }
        if (!looked_up) continue;
        respond_failed(id, "Cannot rename '%.*s': line %d%s looks up a member of '%.*s' by a name "
                       "that is known only when the code runs.", symbol->length, symbol->name,
                       line_number(x, x->tokens[receiver].start), where, owner->length,
                       owner->name);
        return false;
    }
    return true;
}

/* Whether other files can use a symbol: an export, or a member of a struct in
   a file that exports something, since a function can return the struct. */
static bool reaches_other_files(const NameIndex *x, int index) {
    const NameSymbol *symbol = &x->symbols[index];
    if (!x->path[0]) return false;
    if (symbol->is_exported) return true;
    if (!is_member_kind(symbol->kind)) return false;
    for (int i = 0; i < x->symbol_count; i++) {
        if (x->symbols[i].is_exported && !x->symbols[i].home) return true;
    }
    return false;
}

/* The .mg files of a folder. */
typedef struct {
    char **paths;
    int count, capacity;
    int entry_count;
    char **folders;            /* still to be looked into */
    int folder_count, folder_capacity;
    const char *folder;
    bool only_this_folder;
    bool has_too_many;
} ProjectFiles;

#define MAX_PROJECT_ENTRIES 100000

static void push_path(char ***paths, int *count, int *capacity, const char *folder,
                      const char *name) {
    size_t size = strlen(folder) + strlen(name) + 2;
    char *path = mg_xmalloc(size);
    snprintf(path, size, "%s%s%s", folder, folder[0] ? "/" : "", name);
    *paths = with_room(*paths, *count, capacity, sizeof(char *));
    (*paths)[(*count)++] = path;
}

static void visit_project_entry(const char *name, bool is_directory, void *userdata) {
    ProjectFiles *project = userdata;
    if (name[0] == '.' || project->has_too_many) return;
    size_t length = strlen(name);
    if (++project->entry_count > MAX_PROJECT_ENTRIES) {
        project->has_too_many = true;
    } else if (is_directory) {
        if (project->only_this_folder || strcmp(name, "node_modules") == 0) return;
        push_path(&project->folders, &project->folder_count, &project->folder_capacity,
                  project->folder, name);
    } else if (length > 3 && strcmp(name + length - 3, ".mg") == 0) {
        push_path(&project->paths, &project->count, &project->capacity, project->folder, name);
        if (project->count >= MAX_PROJECT_FILES) project->has_too_many = true;
    }
}

/* Finds the .mg files of the open folders, or of the file's own folder when no
   folder is open, and the open documents. `path` is the file, or "". */
static void find_project_files(ProjectFiles *project, const char *path) {
    memset(project, 0, sizeof(*project));
    for (int i = 0; i < workspace_folder_count; i++) {
        push_path(&project->folders, &project->folder_count, &project->folder_capacity, "",
                  workspace_folders[i]);
    }
    if (project->folder_count == 0 && path[0]) {
        project->only_this_folder = true;
        push_path(&project->folders, &project->folder_count, &project->folder_capacity, "", path);
        char *folder = project->folders[0];
        size_t length = (size_t)(file_name(folder) - folder);
        folder[length > 1 ? length - 1 : length] = '\0';
    }
    while (project->folder_count > 0 && !project->has_too_many) {
        char *folder = project->folders[--project->folder_count];
        project->folder = folder;
        mg_list_directory(folder, visit_project_entry, project);
        free(folder);
    }
    for (int i = 0; i < open_doc_count; i++) {
        if (!open_docs[i].path[0]) continue;
        push_path(&project->paths, &project->count, &project->capacity, "", open_docs[i].path);
    }
}

static void free_project_files(ProjectFiles *project) {
    for (int i = 0; i < project->count; i++) free(project->paths[i]);
    for (int i = 0; i < project->folder_count; i++) free(project->folders[i]);
    free(project->paths);
    free(project->folders);
}

static bool imports_file(const NameIndex *x, const NameIndex *module) {
    for (int i = 0; i < x->symbol_count; i++) {
        if (x->symbols[i].kind == NAME_MODULE && x->symbols[i].module == module) return true;
    }
    return false;
}

static void push_using_file(UsingFile **files, int *count, int *capacity, NameIndex *names) {
    for (int i = 0; i < *count; i++) {
        if ((*files)[i].names == names) return;
    }
    *files = with_room(*files, *count, capacity, sizeof(UsingFile));
    UsingFile *file = &(*files)[(*count)++];
    memset(file, 0, sizeof(*file));
    file->names = names;
    file->import_token = -1;
}

/* The names of a project file whose text has `word` in it, or NULL. */
static NameIndex *names_of_file_with(NameFiles *files, const char *path, const char *word) {
    char *text = read_project_file(files, path);
    bool has_word = text && strstr(text, word);
    free(text);
    return has_word ? names_of_file(files, path) : NULL;
}

/* Adds the file that declares the symbol, and the files that import it when
   they can use the symbol. Answers that there are too many files to look
   into, or returns true. */
static bool add_using_files(UsingFile **files, int *count, int *capacity, Target target,
                            const char *id) {
    push_using_file(files, count, capacity, target.file);
    if (!reaches_other_files(target.file, target.symbol)) return true;
    ProjectFiles project;
    find_project_files(&project, target.file->path);
    bool too_many = project.has_too_many;
    for (int i = 0; i < project.count && !too_many; i++) {
        if (same_path(project.paths[i], target.file->path)) continue;
        NameIndex *names = names_of_file_with(target.file->files, project.paths[i], "import");
        if (names && imports_file(names, target.file)) {
            push_using_file(files, count, capacity, names);
        }
    }
    free_project_files(&project);
    if (too_many) {
        respond_failed(id, "The open folder has too many files to look for the uses of '%.*s'.",
                       target.file->symbols[target.symbol].length,
                       target.file->symbols[target.symbol].name);
    }
    return !too_many;
}

/* Writes the edits of one file, and its text after them. */
static void append_file_edits(JsonBuffer *edits, UsingFile *file, Target target,
                              const char *new_name) {
    const NameIndex *x = file->names;
    json_buffer_init(&file->renamed, (size_t)(x->text_end - x->text) + 256);
    const char *copied = x->text;
    for (int i = 0; i < x->token_count; i++) {
        const char *start;
        int length;
        bool is_import;
        if (!rename_place(x, i, target, &start, &length, &is_import)) continue;
        if (is_import) file->import_token = i;
        json_buffer_append(edits, file->edit_count++ == 0 ? "{\"range\":" : ",{\"range\":");
        append_range(edits, x, start, start + length);
        json_buffer_append(edits, ",\"newText\":\"");
        json_buffer_append(edits, is_import ? " as " : "");
        json_buffer_append(edits, new_name);
        json_buffer_append(edits, "\"}");

        json_buffer_append_bytes(&file->renamed, copied, (size_t)(start - copied));
        json_buffer_append(&file->renamed, is_import ? " as " : "");
        json_buffer_append(&file->renamed, new_name);
        copied = start + length;
    }
    json_buffer_append(&file->renamed, copied);
}

/* Answers a rename: the edits of every file that uses the symbol, or why it
   cannot be renamed. */
static void rename_symbol(NameIndex *document, const char *uri, const char *id,
                          Target target, const char *new_name) {
    if (!can_rename(target, document, id, new_name)) return;
    UsingFile *files = NULL;
    int count = 0, capacity = 0;
    bool possible = add_using_files(&files, &count, &capacity, target, id);
    for (int i = 0; possible && i < count; i++) {
        possible = uses_are_known(files[i].names, target, document, id);
    }
    if (possible) {
        const NameSymbol *symbol = &target.file->symbols[target.symbol];
        JsonBuffer response;
        json_buffer_init(&response, MAX_CAPTURE);
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"changes\":{",
                            id);
        RenamedText *texts = mg_xcalloc((size_t)count, sizeof(RenamedText));
        bool is_first = true;
        for (int i = 0; i < count; i++) {
            JsonBuffer edits;
            json_buffer_init(&edits, 1024);
            append_file_edits(&edits, &files[i], target, new_name);
            if (files[i].renamed.failed || edits.failed) response.failed = true;
            if (files[i].edit_count > 0 && !response.failed) {
                if (!is_first) json_buffer_append(&response, ",");
                is_first = false;
                if (files[i].names == document) json_buffer_append_string(&response, uri);
                else append_file_uri(&response, files[i].names->path);
                json_buffer_append(&response, ":[");
                json_buffer_append(&response, edits.data);
                json_buffer_append(&response, "]");
            }
            json_buffer_free(&edits);
            texts[i] = (RenamedText){files[i].names->path, files[i].renamed.data};
        }
        json_buffer_append(&response, "}}}");
        const UsingFile *changed = NULL;
        for (int i = 0; i < count && !changed && !response.failed; i++) {
            if (!rename_keeps_meaning(&files[i], texts, count)) changed = &files[i];
        }
        if (changed) {
            char where[256];
            const char *of = in_file(changed->names, document, where, sizeof(where));
            respond_failed(id, "Cannot rename '%.*s' to '%s': some code %s%s would then refer to "
                           "something else.", symbol->length, symbol->name, new_name,
                           of[0] ? "in" : "here", of[0] ? of + 3 : "");
        } else {
            write_buffer_response(&response, id);
        }
        json_buffer_free(&response);
        free(texts);
    }
    for (int i = 0; i < count; i++) json_buffer_free(&files[i].renamed);
    free(files);
}

static void handle_rename(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    char *new_name = params_string(json, "newName", NULL);
    char *uri = request_uri(json);
    int token = word_token_at(&x, at);
    if (!uri || !new_name) {
        respond_null(id);
    } else if (names_a_symbol(&x, id, token)) {
        rename_symbol(&x, uri, id, target_of(&x, x.refs[token]), new_name);
    }
    free(new_name);
    free(uri);
    names_free(&x);
}

/* The name a rename would change, so that the editor asks for a new one only
   where that is possible. */
static void handle_prepare_rename(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    int token = word_token_at(&x, at);
    if (token >= 0 && is_named_path(&x, token)) token = -1;
    if (names_a_symbol(&x, id, token) && is_declared_here(target_of(&x, x.refs[token]), id)) {
        const NameSymbol *symbol = &x.symbols[x.refs[token]];
        const char *start;
        int length;
        token_name(&x.tokens[token], &start, &length);
        JsonBuffer response;
        json_buffer_init(&response, 256);
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"range\":",
                            id);
        append_range(&response, &x, start, start + length);
        json_buffer_append(&response, ",\"placeholder\":\"");
        json_buffer_append_bytes(&response, symbol->name, (size_t)symbol->length);
        json_buffer_append(&response, "\"}}");
        write_buffer_response(&response, id);
        json_buffer_free(&response);
    }
    names_free(&x);
}

/* --- Uses of a name --- */

/* Whether a token names what the request is about: a symbol, or else a
   built-in function, module or type. */
static bool is_use(const NameIndex *x, int token, Target target, const LspItem *item) {
    if (!item) return is_target(x, token, target) && !is_named_path(x, token);
    const Token *t = &x->tokens[token];
    return t->type == TOKEN_IDENTIFIER && known_item_at(x, token) == item;
}

/* What the word at a place of the document is, as is_use() takes it. Returns
   false for a keyword and a name that nothing is known about. */
static bool find_use(NameIndex *x, const char *at, Target *target, const LspItem **item) {
    int token = word_token_at(x, at);
    *target = (Target){NULL, -1};
    *item = NULL;
    if (token < 0) return false;
    if (x->refs[token] >= 0) {
        *target = target_of(x, x->refs[token]);
        return true;
    }
    if (x->tokens[token].type == TOKEN_IDENTIFIER) *item = known_item_at(x, token);
    return *item != NULL;
}

static void append_uses(JsonBuffer *json, bool *first, const NameIndex *x, const char *uri,
                        Target target, const LspItem *item, bool with_declaration) {
    for (int i = 0; i < x->token_count; i++) {
        if (!is_use(x, i, target, item)) continue;
        if (!with_declaration && !item && x == target.file &&
            i == target.file->symbols[target.symbol].token) {
            continue;
        }
        const char *start;
        int length;
        token_name(&x->tokens[i], &start, &length);
        json_buffer_append(json, *first ? "{\"uri\":" : ",{\"uri\":");
        *first = false;
        if (uri) json_buffer_append_string(json, uri);
        else append_file_uri(json, x->path);
        json_buffer_append(json, ",\"range\":");
        append_range(json, x, start, start + length);
        json_buffer_append(json, "}");
    }
}

/* Every place that uses a name, in all files of the open folder. A member of
   a value whose type is not known does not count. */
static void handle_references(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    Target target;
    const LspItem *item;
    char *uri = request_uri(json);
    if (!uri || !find_use(&x, at, &target, &item)) {
        respond_null(id);
        free(uri);
        names_free(&x);
        return;
    }
    const char *params = message_member(json, "params");
    const char *context = params ? message_member(params, "context") : NULL;
    const char *include = context ? message_member(context, "includeDeclaration") : NULL;
    bool with_declaration = !include || *include != 'f';

    UsingFile *files = NULL;
    int count = 0, capacity = 0;
    bool possible = true;
    if (item) {
        push_using_file(&files, &count, &capacity, &x);
        ProjectFiles project;
        find_project_files(&project, x.path);
        for (int i = 0; i < project.count && x.path[0]; i++) {
            NameIndex *names = names_of_file_with(x.files, project.paths[i], item->label);
            if (names) push_using_file(&files, &count, &capacity, names);
        }
        free_project_files(&project);
    } else {
        possible = add_using_files(&files, &count, &capacity, target, id);
    }
    if (possible) {
        JsonBuffer response;
        json_buffer_init(&response, MAX_CAPTURE);
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", id);
        bool first = true;
        for (int i = 0; i < count; i++) {
            append_uses(&response, &first, files[i].names, files[i].names == &x ? uri : NULL,
                        target, item, with_declaration);
        }
        json_buffer_append(&response, "]}");
        write_buffer_response(&response, id);
        json_buffer_free(&response);
    }
    free(files);
    free(uri);
    names_free(&x);
}

/* The places in the document that use the name at the cursor: 3 where it gets
   a value, and 2 where it is read. */
static void handle_document_highlight(const char *json, const char *id) {
    NameIndex x;
    const char *at;
    if (!request_names(json, id, &x, &at)) return;
    Target target;
    const LspItem *item;
    if (!find_use(&x, at, &target, &item)) {
        respond_null(id);
        names_free(&x);
        return;
    }
    JsonBuffer response;
    json_buffer_init(&response, 1024);
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", id);
    bool first = true;
    for (int i = 0; i < x.token_count; i++) {
        if (!is_use(&x, i, target, item)) continue;
        const char *start;
        int length;
        token_name(&x.tokens[i], &start, &length);
        MgTokenType after = x.tokens[i + 1].type;
        bool is_written = after == TOKEN_EQUAL ||
                          (after >= TOKEN_PLUS_EQUAL && after <= TOKEN_PERCENT_EQUAL) ||
                          (!item && &x == target.file &&
                           i == target.file->symbols[target.symbol].token);
        json_buffer_append(&response, first ? "{\"range\":" : ",{\"range\":");
        first = false;
        append_range(&response, &x, start, start + length);
        json_buffer_appendf(&response, ",\"kind\":%d}", is_written ? 3 : 2);
    }
    json_buffer_append(&response, "]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    names_free(&x);
}

/* Whether the letters of `query` occur in a name in this order. */
static bool matches_query(const char *name, int length, const char *query) {
    for (int i = 0; i < length && *query; i++) {
        if (tolower((unsigned char)name[i]) == tolower((unsigned char)*query)) query++;
    }
    return *query == '\0';
}

#define MAX_FOUND_SYMBOLS 1000

/* The functions, structs, enums, types and top-level variables of the open
   folder whose names match. */
static void handle_workspace_symbol(const char *json, const char *id) {
    char *query = params_string(json, "query", NULL);
    NameIndex x;
    names_open(&x, "", "", NULL, 0);
    ProjectFiles project;
    find_project_files(&project, "");
    JsonBuffer response;
    json_buffer_init(&response, MAX_CAPTURE);
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", id);
    int found = 0;
    /* An open document can be one of the files in a folder too. */
    const NameIndex **searched = mg_xcalloc((size_t)project.count + 1, sizeof(NameIndex *));
    for (int i = 0; i < project.count && found < MAX_FOUND_SYMBOLS; i++) {
        const NameIndex *names = names_of_file(x.files, project.paths[i]);
        for (int o = 0; o < i && names; o++) {
            if (searched[o] == names) names = NULL;
        }
        searched[i] = names;
        for (int s = 0; names && s < names->symbol_count && found < MAX_FOUND_SYMBOLS; s++) {
            const NameSymbol *symbol = &names->symbols[s];
            if (!in_outline(symbol) || symbol->kind == NAME_MODULE || symbol->scope > 0 ||
                symbol->length == 0 || (symbol->container >= 0 && !is_member_kind(symbol->kind)) ||
                !matches_query(symbol->name, symbol->length, query ? query : "")) {
                continue;
            }
            json_buffer_append(&response, found++ > 0 ? ",{\"name\":\"" : "{\"name\":\"");
            json_buffer_append_bytes(&response, symbol->name, (size_t)symbol->length);
            json_buffer_appendf(&response, "\",\"kind\":%d,\"location\":{\"uri\":",
                                lsp_kind(symbol, symbol_kinds));
            append_file_uri(&response, names->path);
            json_buffer_append(&response, ",\"range\":");
            append_range(&response, names, symbol->name, symbol->name + symbol->length);
            json_buffer_append(&response, "}");
            if (symbol->owner >= 0) {
                const NameSymbol *owner = &names->symbols[symbol->owner];
                json_buffer_append(&response, ",\"containerName\":\"");
                json_buffer_append_bytes(&response, owner->name, (size_t)owner->length);
                json_buffer_append(&response, "\"");
            }
            json_buffer_append(&response, "}");
        }
    }
    json_buffer_append(&response, "]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(searched);
    free_project_files(&project);
    free(query);
    names_free(&x);
}

/* --- Warnings ---
 *
 * What a script that compiles gets wrong. The compiler cannot reject these: a
 * module is a dict that other code can add names to, and code that is not
 * used does no harm. */
typedef struct {
    const char *start, *end;
    bool is_unused;            /* code that can be removed */
    char message[256];
    char hint[192];
    /* The change that repairs it, or a NULL title: the text from fix_start to
       fix_end becomes `replacement`. */
    const char *fix_title;
    const char *fix_start, *fix_end;
    char replacement[64];
} Warning;

typedef struct {
    Warning *items;
    int count, capacity;
} Warnings;

static Warning *add_warning(Warnings *warnings, const char *start, const char *end,
                            bool is_unused, const char *format, ...) {
    warnings->items = with_room(warnings->items, warnings->count, &warnings->capacity,
                                sizeof(Warning));
    Warning *warning = &warnings->items[warnings->count++];
    memset(warning, 0, sizeof(*warning));
    warning->start = start;
    warning->end = end;
    warning->is_unused = is_unused;
    va_list args;
    va_start(args, format);
    vsnprintf(warning->message, sizeof(warning->message), format, args);
    va_end(args);
    return warning;
}

/* The warning goes away when its code is removed: with the whole lines, when
   nothing else is on them. */
static void fix_by_removing(Warning *warning, const NameIndex *x, const char *title) {
    const char *start = warning->fix_start;
    const char *end = warning->fix_end;
    while (start > x->text && (start[-1] == ' ' || start[-1] == '\t')) start--;
    while (*end == ' ' || *end == '\t' || *end == '\r') end++;
    if ((start == x->text || start[-1] == '\n') && (*end == '\n' || *end == '\0')) {
        warning->fix_start = start;
        warning->fix_end = *end ? end + 1 : end;
    }
    warning->fix_title = title;
}

/* Whether the document assigns module.name itself. */
static bool assigns_member(const NameIndex *x, int receiver, const char *name, int length) {
    for (int i = 0; i < x->assigned_member_count; i++) {
        const char *other;
        int other_length;
        token_name(&x->tokens[x->assigned_members[i]], &other, &other_length);
        if (!same_text(name, length, other, other_length)) continue;
        for (int m = 0; m < x->member_count; m++) {
            int of = x->members[m].receiver;
            if (x->members[m].token == x->assigned_members[i] && of >= 0 &&
                same_text(x->tokens[of].start, x->tokens[of].length, x->tokens[receiver].start,
                          x->tokens[receiver].length)) {
                return true;
            }
        }
    }
    return false;
}

/* module.name for a name that the module, an imported file or one of the
   standard library, does not have. */
static void warn_of_unknown_members(const NameIndex *x, Warnings *warnings) {
    for (int i = 0; i < x->member_count; i++) {
        int token = x->members[i].token;
        int receiver = x->members[i].receiver;
        if (receiver < 0 || x->tokens[receiver].type != TOKEN_IDENTIFIER) continue;
        const char *name;
        int length;
        token_name(&x->tokens[token], &name, &length);
        int ref = x->refs[receiver];
        const LspItem *items;
        int count;
        MgSuggestion suggestion;
        mg_suggest_begin(&suggestion, name, length);
        Warning *warning = NULL;
        if (ref >= 0 && x->symbols[ref].kind == NAME_MODULE && x->symbols[ref].module) {
            if (x->refs[token] != REF_OTHER_MEMBER || assigns_member(x, receiver, name, length)) {
                continue;
            }
            const NameIndex *module = x->symbols[ref].module;
            bool is_private = false;
            for (int s = 0; s < module->symbol_count; s++) {
                const NameSymbol *symbol = &module->symbols[s];
                if (symbol->home || symbol->scope != 0) continue;
                if (symbol->is_exported) {
                    mg_suggest_offer(&suggestion, symbol->name, symbol->length);
                } else if (same_text(symbol->name, symbol->length, name, length)) {
                    is_private = true;
                }
            }
            warning = add_warning(warnings, name, name + length, false,
                                  "%.100s does not export '%.*s'.", file_name(module->path),
                                  length > 60 ? 60 : length, name);
            if (is_private) {
                snprintf(warning->hint, sizeof(warning->hint),
                         "The file declares it. Write 'export' before the declaration.");
                continue;
            }
        } else if (ref == REF_NONE && std_module(&x->tokens[receiver], &items, &count)) {
            if (find_item(items, (size_t)count, name, length) ||
                assigns_member(x, receiver, name, length)) {
                continue;
            }
            for (int m = 0; m < count; m++) {
                mg_suggest_offer(&suggestion, items[m].label, (int)strlen(items[m].label));
            }
            warning = add_warning(warnings, name, name + length, false,
                                  "The module '%.*s' has no '%.*s'.", x->tokens[receiver].length,
                                  x->tokens[receiver].start, length > 60 ? 60 : length, name);
        }
        if (warning && suggestion.best) {
            snprintf(warning->hint, sizeof(warning->hint), "The closest name is '%.*s'.",
                     suggestion.best_length, suggestion.best);
            if (suggestion.best_length < (int)sizeof(warning->replacement)) {
                warning->fix_title = "Change to '%s'";
                warning->fix_start = warning->start;
                warning->fix_end = warning->end;
                snprintf(warning->replacement, sizeof(warning->replacement), "%.*s",
                         suggestion.best_length, suggestion.best);
            }
        }
    }
}

/* Whether the document may set the function or method `index` to another one,
   as in `P.area = fn(self) ... end`. */
static bool may_be_replaced(const NameIndex *x, int index) {
    const NameSymbol *symbol = &x->symbols[index];
    if (symbol->is_replaced) return true;
    for (int i = 0; i < x->assigned_member_count; i++) {
        int token = x->assigned_members[i];
        const char *name;
        int length;
        token_name(&x->tokens[token], &name, &length);
        if (x->refs[token] == index ||
            (x->refs[token] == REF_UNKNOWN_MEMBER &&
             same_text(name, length, symbol->name, symbol->length))) {
            return true;
        }
    }
    return false;
}

/* Calls that always fail, since they pass more or fewer values than the
   function takes. */
static void warn_of_wrong_calls(const NameIndex *x, Warnings *warnings) {
    for (int i = 0; i < x->call_count; i++) {
        const NameCall *call = &x->calls[i];
        int ref = call->callee >= 0 ? x->refs[call->callee] : REF_NONE;
        if (ref < 0) continue;
        const NameIndex *file = x;
        go_home(&file, &ref);
        const NameSymbol *symbol = &file->symbols[ref];
        const char *at = x->tokens[call->callee].start;
        int passed = call->argument_count;
        if (symbol->kind == NAME_STRUCT) {
            int fields = 0;
            for (int m = symbol->first_member; m >= 0; m = file->symbols[m].next_member) {
                if (file->symbols[m].kind == NAME_FIELD) fields++;
            }
            if (passed <= fields) continue;
            add_warning(warnings, at, token_end(x, call->callee), false,
                        "%.*s has %d field%s, but this call passes %d value%s.", symbol->length,
                        symbol->name, fields, fields == 1 ? "" : "s", passed,
                        passed == 1 ? "" : "s");
            continue;
        }
        if (symbol->is_extern || symbol->fn_token < 0 ||
            (symbol->kind != NAME_FUNCTION && symbol->kind != NAME_METHOD &&
             symbol->kind != NAME_CONSTANT)) {
            continue;
        }
        int takes = symbol->parameter_count - (symbol->kind == NAME_METHOD ? 1 : 0);
        if (takes < 0 || passed == takes || may_be_replaced(file, ref) ||
            may_be_replaced(x, x->refs[call->callee])) {
            continue;
        }
        add_warning(warnings, at, token_end(x, call->callee), false,
                    "%.*s() takes %d argument%s, but this call passes %d.", symbol->length,
                    symbol->name, takes, takes == 1 ? "" : "s", passed);
    }
}

/* Variables, functions and imports that nothing uses. A name that starts with
   '_' says that this is meant. */
static void warn_of_unused_names(const NameIndex *x, Warnings *warnings) {
    bool *used = mg_xcalloc((size_t)x->symbol_count + 1, sizeof(bool));
    for (int i = 0; i < x->token_count; i++) {
        int ref = x->refs[i];
        if (ref < 0) continue;
        const NameSymbol *symbol = &x->symbols[ref];
        /* Neither the declaration nor a function's calls of itself count. */
        bool own = symbol->kind == NAME_FUNCTION || symbol->kind == NAME_MODULE
            ? i >= symbol->first && i <= symbol->last : i == symbol->token;
        if (symbol->home || !own) used[ref] = true;
    }
    for (int i = 0; i < x->symbol_count; i++) {
        const NameSymbol *symbol = &x->symbols[i];
        if (used[i] || symbol->is_used || symbol->home || symbol->scope < 0 || symbol->is_exported ||
            symbol->length == 0 || symbol->name[0] == '_') {
            continue;
        }
        const char *what;
        switch (symbol->kind) {
            case NAME_VARIABLE: what = "variable"; break;
            case NAME_CONSTANT: what = "constant"; break;
            case NAME_FUNCTION: what = "function"; break;
            case NAME_MODULE:
                /* A file that exports nothing is imported to run it. */
                if (!symbol->module) continue;
                what = NULL;
                for (int m = 0; m < symbol->module->symbol_count; m++) {
                    if (symbol->module->symbols[m].is_exported) what = "import";
                }
                if (!what) continue;
                break;
            default:
                continue;
        }
        /* let value, err = f() needs each name for the one after it. */
        bool any_used = false;
        for (int o = i + 1; o < x->symbol_count && x->symbols[o].first == symbol->first; o++) {
            if (used[o]) any_used = true;
        }
        for (int o = i - 1; o >= 0 && x->symbols[o].first == symbol->first; o--) {
            if (used[o]) any_used = true;
        }
        if (any_used) continue;
        Warning *warning = add_warning(warnings, symbol->name, symbol->name + symbol->length,
                                       true, "The %s '%.*s' is never used.", what,
                                       symbol->length > 60 ? 60 : symbol->length, symbol->name);
        if (symbol->kind == NAME_VARIABLE || symbol->kind == NAME_CONSTANT) {
            snprintf(warning->hint, sizeof(warning->hint),
                     "Remove it, or start its name with '_' to keep it.");
            warning->fix_title = "Start the name with '_'";
            warning->fix_start = warning->fix_end = symbol->name;
            snprintf(warning->replacement, sizeof(warning->replacement), "_");
        } else if (symbol->kind == NAME_MODULE) {
            warning->fix_start = x->tokens[symbol->first].start;
            warning->fix_end = token_end(x, symbol->last);
            fix_by_removing(warning, x, "Remove the import");
        }
    }
    free(used);
}

/* The warnings about a document that compiles, or none with !nocheck. */
static void find_warnings(const NameIndex *x, Warnings *warnings) {
    memset(warnings, 0, sizeof(*warnings));
    if (x->has_nocheck) return;
    warn_of_unknown_members(x, warnings);
    warn_of_wrong_calls(x, warnings);
    warn_of_unused_names(x, warnings);
    for (int i = 0; i < x->unreachable.count; i++) {
        Warning *warning = add_warning(warnings, x->tokens[x->unreachable.items[i].first].start,
                                       token_end(x, x->unreachable.items[i].second), true,
                                       "This code never runs: the line before it leaves the "
                                       "block.");
        warning->fix_start = warning->start;
        warning->fix_end = warning->end;
        fix_by_removing(warning, x, "Remove the code that never runs");
    }
}

static int compare_warnings(const void *a, const void *b) {
    const Warning *x = a;
    const Warning *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

int mg_print_warnings(const char *source, const char *path, bool color) {
    char *full = mg_xmalloc(4096);
    snprintf(full, 4096, "%s", path);
    mg_full_path(full, 4096);
    NameIndex x;
    names_open(&x, source, full, NULL, 0);
    Warnings warnings;
    find_warnings(&x, &warnings);
    if (warnings.count > 0) {
        qsort(warnings.items, (size_t)warnings.count, sizeof(Warning), compare_warnings);
    }
    MgDiagSource frame;
    mg_diag_begin(&frame, source, path);
    for (int i = 0; i < warnings.count; i++) {
        const Warning *warning = &warnings.items[i];
        const char *line_end = memchr(warning->start, '\n', (size_t)(warning->end - warning->start));
        mg_diag_error(warning->start,
                      (int)((line_end ? line_end : warning->end) - warning->start), 0, "%s",
                      warning->message);
        if (warning->hint[0]) mg_diag_hint("%s", warning->hint);
    }
    mg_diag_end(&frame);
    int count = 0;
    MgDiagnostic *diagnostics = mg_diag_take(&count);
    for (int i = 0; i < count; i++) {
        if (i > 0) fputc('\n', stderr);
        mg_diag_print(stderr, &diagnostics[i], "warning", color);
    }
    mg_diag_free(diagnostics, count);
    free(warnings.items);
    names_free(&x);
    free(full);
    return warnings.count;
}
#undef ITEMS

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
 * of `call(fn(x)` is indented once and `end)` closes both. A type starts after
 * ':' or after `type Name =`, and the brackets in it hold more types. A fn in a
 * type has no body and opens nothing, and neither does the one of `extern fn`.
 *
 * A dict or shape written over several lines opens with `&<` at the end of
 * a line and closes with a line that starts with `>`. Elsewhere `>` can be a
 * comparison, so a `&< ... >` on one line opens nothing. */

#define LSP_COUNT(array) (sizeof(array) / sizeof((array)[0]))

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
    bool type_next;        /* a type starts here */
    int type_depth;        /* the open brackets of the type being read */
    char prev;             /* last punctuation, 'w' after a word, 's' after a string */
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

/* The length of `Name =` after the word `type`, with the spaces around it, or 0
   when the line declares no type. */
static size_t fmt_type_name(const char *text, size_t i, size_t length) {
    size_t at = i;
    while (at < length && (text[at] == ' ' || text[at] == '\t')) at++;
    size_t name = at;
    while (at < length && is_ident_char(text[at])) at++;
    if (at == name || name == i) return 0;
    while (at < length && (text[at] == ' ' || text[at] == '\t')) at++;
    if (at == length || text[at] != '=' || (at + 1 < length && text[at + 1] == '=')) return 0;
    return at + 1 - i;
}

/* Scans one line, without its newline, and updates the open blocks. Returns
   the line's indent: the open blocks left after its leading closers. */
static int fmt_scan_line(FmtState *st, const char *text, size_t length, int line_no) {
    int indent = -1;
    bool after_extern = false;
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

        bool in_type = st->type_next || st->type_depth > 0;
        bool was_extern = after_extern;
        st->type_next = false;
        after_extern = false;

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
            st->prev = 's';
            continue;
        }

        if (is_ident_char(c)) {
            size_t start = i;
            while (i < length && is_ident_char(text[i])) i++;
            const char *word = text + start;
            size_t word_len = i - start;
            bool field = st->prev == '.';

            /* No type holds these words, so one that is not finished ends. */
            static const char *const statements[] = {"end", "else", "elseif", "catch", "if",
                                                     "for", "while", "loop", "struct", "try",
                                                     "let", "const", "return", "enum"};
            for (size_t w = 0; !field && w < LSP_COUNT(statements); w++) {
                if (fmt_word_is(word, word_len, statements[w])) st->type_depth = 0;
            }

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
                    if (in_type) st->type_next = true;  /* its '(' holds types */
                    else if (!was_extern) fmt_open(st, line_no, false);
                } else if (fmt_word_is(word, word_len, "extern")) {
                    after_extern = true;
                } else if (fmt_word_is(word, word_len, "type")) {
                    size_t name = fmt_type_name(text, i, length);
                    i += name;
                    st->type_next = name > 0;
                }
            }
            st->prev = 'w';
            continue;
        }

        if (c == '&' && i + 1 < length && text[i + 1] == '<') {
            if (indent < 0) indent = fmt_indent(st);
            if (fmt_rest_is_blank(text, i + 2, length)) fmt_open(st, line_no, true);
            if (in_type) st->type_depth++;
            st->prev = '<';
            i += 2;
            continue;
        }

        if (st->type_depth > 0 && (c == ')' || c == ']' || c == '>')) st->type_depth--;
        if (c == ':') st->type_next = true;
        if (c == ')' || c == ']' || c == '}') {
            fmt_close(st);
        } else if (c == '>' && indent < 0 && st->open_count > 0 &&
                   st->open[st->open_count - 1].angle) {
            fmt_close(st);
        } else {
            if (indent < 0) indent = fmt_indent(st);
            if (c == '(' || c == '[' || c == '{') {
                fmt_open(st, line_no, false);
                if (in_type) st->type_depth++;
            }
        }
        st->prev = c;
        i++;
    }

    return indent < 0 ? fmt_indent(st) : indent;
}

char *mg_format_source(const char *source, bool *unfinished) {
    JsonBuffer formatted;
    json_buffer_init(&formatted, strlen(source) + 256);
    FmtState st = {0};
    st.mode = FMT_CODE;
    const char *line_start = source;
    int line_no = 0;
    while (*line_start && !formatted.failed) {
        const char *line_end = strchr(line_start, '\n');
        size_t len = line_end ? (size_t)(line_end - line_start) : strlen(line_start);
        bool has_cr = len > 0 && line_start[len - 1] == '\r';
        if (has_cr) len--;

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
        json_buffer_append(&formatted, has_cr ? "\r\n" : "\n");

        if (!line_end) break;
        line_start = line_end + 1;
        line_no++;
    }
    free(st.open);
    if (unfinished) *unfinished = st.mode != FMT_CODE || st.open_count > 0;
    if (!formatted.failed) return formatted.data;
    json_buffer_free(&formatted);
    return NULL;
}

static void handle_formatting(const char *json, const char *id) {
    OpenDoc *doc = request_doc(json);
    JsonBuffer response;
    json_buffer_init(&response, doc && doc->text ? strlen(doc->text) + 512 : 512);
    if (!doc || !doc->text) {
        json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[]}", id);
        write_buffer_response(&response, id);
        json_buffer_free(&response);
        return;
    }

    char *formatted = mg_format_source(doc->text, NULL);
    int line_count = count_doc_lines(doc);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":%d,\"character\":0}},\"newText\":",
        id, line_count);
    if (formatted) json_buffer_append_string(&response, formatted);
    else response.failed = true;
    json_buffer_append(&response, "}]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    free(formatted);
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
    "number", "string", "bool", "any", "unknown", "array", "dict", "function", "error"
};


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

static int semantic_type(LspSemantic *s, int i, bool emit);

/* A type without the '?' that can follow it. */
static int semantic_plain_type(LspSemantic *s, int i, bool emit) {
    if (i >= s->count) return i;
    Token *token = &s->tokens[i];
    if (token->type == TOKEN_IDENTIFIER && token_is(s, i + 1, TOKEN_DOT) &&
        token_is(s, i + 2, TOKEN_IDENTIFIER)) {
        if (emit) {
            semantic_emit(s, token, ST_NAMESPACE, 0);
            semantic_emit(s, &s->tokens[i + 2], ST_TYPE, 0);
        }
        return i + 3;
    }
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

/* Marks the type that starts at token i, as written after ':' or in
   `type Name = ...`, and returns the index after it. */
static int semantic_type(LspSemantic *s, int i, bool emit) {
    i = semantic_plain_type(s, i, emit);
    while (token_is(s, i, TOKEN_QUESTION)) i++;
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

/* Gives an import the text the editor has when the file is open, or else what
   is on the disk, and notes which files a document imports. */
static bool provide_file(VM *vm, const char *importer, const char *path, void *userdata) {
    OpenDoc *doc = userdata;
    char *found = mg_xmalloc(4096);
    bool provided = false;
    if (!vm_resolve_module_path(vm, importer, path, true, found, 4096)) {
        doc->misses_import = true;
    } else {
        full_path(found, 4096);
        bool is_known = false;
        for (int i = 0; i < doc->import_count; i++) {
            if (strcmp(doc->imports[i], found) == 0) is_known = true;
        }
        if (!is_known) {
            push_path(&doc->imports, &doc->import_count, &doc->import_capacity, "", found);
        }
        char *text = read_project_file(NULL, found);
        provided = text && vm_provide_module(vm, found, text, strlen(text));
        free(text);
    }
    free(found);
    return provided;
}

/* Keeps a fix for handle_code_action. Lines and characters count from 0, and
   those of `fix` are where the editor shows the error. `title` can hold one %s
   for the replacement. */
static void add_quick_fix(OpenDoc *doc, QuickFix fix, const char *title, const char *edit_range,
                          const char *replacement) {
    char name[256];
    snprintf(name, sizeof(name), title, replacement);
    JsonBuffer action;
    json_buffer_init(&action, 512);
    json_buffer_append(&action, "{\"title\":");
    json_buffer_append_string(&action, name);
    json_buffer_append(&action, ",\"kind\":\"quickfix\",\"isPreferred\":true,"
                                "\"edit\":{\"changes\":{");
    json_buffer_append_string(&action, doc->uri);
    json_buffer_append(&action, ":[{\"range\":");
    json_buffer_append(&action, edit_range);
    json_buffer_append(&action, ",\"newText\":");
    json_buffer_append_string(&action, replacement);
    json_buffer_append(&action, "}]}}}");
    if (action.failed) {
        json_buffer_free(&action);
        return;
    }
    fix.action = action.data;
    doc->fixes = with_room(doc->fixes, doc->fix_count, &doc->fix_capacity, sizeof(QuickFix));
    doc->fixes[doc->fix_count++] = fix;
}

static void append_warnings(JsonBuffer *json, OpenDoc *doc) {
    NameIndex x;
    names_open(&x, doc->text, doc->path, NULL, 0);
    Warnings warnings;
    find_warnings(&x, &warnings);
    for (int i = 0; i < warnings.count; i++) {
        const Warning *warning = &warnings.items[i];
        json_buffer_append(json, i > 0 ? ",{\"range\":" : "{\"range\":");
        append_range(json, &x, warning->start, warning->end);
        json_buffer_appendf(json, ",\"severity\":2,%s\"source\":\"magnesium\",\"message\":",
                            warning->is_unused ? "\"tags\":[1]," : "");
        char message[512];
        snprintf(message, sizeof(message), "%s%s%s", warning->message,
                 warning->hint[0] ? "\nhint: " : "", warning->hint);
        json_buffer_append_string(json, message);
        json_buffer_append(json, "}");
        if (!warning->fix_title) continue;
        QuickFix fix = {0};
        find_position(&x, warning->start, &fix.start_line, &fix.start_character);
        find_position(&x, warning->end, &fix.end_line, &fix.end_character);
        JsonBuffer range;
        json_buffer_init(&range, 256);
        append_range(&range, &x, warning->fix_start, warning->fix_end);
        if (!range.failed) {
            add_quick_fix(doc, fix, warning->fix_title, range.data, warning->replacement);
        }
        json_buffer_free(&range);
    }
    free(warnings.items);
    names_free(&x);
}

/* Compiles the document and publishes its errors with exact ranges, or the
   warnings about it when it has none. An error in an imported module shows at
   the import, which links to it. */
static void publish_diagnostics(OpenDoc *doc) {
    if (!doc->text) return;
    forget_results(doc);

    VM *vm = calloc(1, sizeof(VM));
    if (!vm) return;
    vm_init(vm);
    vm->suppress_error_output = true;
    /* Compiling under the file's own path lets its imports resolve the way
       they do when the script runs. */
    char path[1024];
    const char *name = uri_to_path(doc->uri, path, sizeof(path)) ? path : "<script>";
    vm_set_module_resolver(vm, provide_file, doc);
    mg_check_file(vm, doc->text, name);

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
        const char *replacement = vm->compile_errors[i].replacement;
        if (replacement) {
            char range[160];
            snprintf(range, sizeof(range),
                     "{\"start\":{\"line\":%d,\"character\":%d},"
                     "\"end\":{\"line\":%d,\"character\":%d}}", line, start, line, end);
            add_quick_fix(doc, (QuickFix){line, start, line, end, NULL}, "Change to '%s'", range,
                          replacement);
        }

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
    if (count == 0) append_warnings(&json, doc);
    json_buffer_append(&json, "]}}");

    vm_free(vm);
    free(vm);
    if (!json.failed) write_response(json.data);
    json_buffer_free(&json);
}

/* Publishes again for the open documents that import a file, after its text
   changed. A file that was opened or closed may also be one that an import did
   not find before. */
static void publish_importers(const char *path, bool may_be_new) {
    if (!path[0]) return;
    for (int i = 0; i < open_doc_count; i++) {
        OpenDoc *doc = &open_docs[i];
        if (same_path(doc->path, path)) continue;
        bool imports = may_be_new && doc->misses_import;
        for (int m = 0; m < doc->import_count && !imports; m++) {
            imports = same_path(doc->imports[m], path);
        }
        if (imports) publish_diagnostics(doc);
    }
}

static void add_workspace_folder(const char *uri) {
    char *path = mg_xmalloc(4096);
    if (uri_to_path(uri, path, 4096)) {
        mg_full_path(path, 4096);
        size_t length = strlen(path);
        if (length > 1 && (path[length - 1] == '/' || path[length - 1] == '\\')) {
            path[length - 1] = '\0';
        }
        int capacity = workspace_folder_count;
        push_path(&workspace_folders, &workspace_folder_count, &capacity, "", path);
    }
    free(path);
}

/* The folders the editor opened: workspaceFolders, or rootUri from a client
   that does not have those. */
static void read_workspace_folders(const char *json) {
    forget_workspace_folders();
    const char *folders = strstr(json, "\"workspaceFolders\"");
    /* The word is also the name of a capability, which is true or false. */
    while (folders) {
        const char *value = skip_json_space(folders + strlen("\"workspaceFolders\""));
        if (*value == ':') value = skip_json_space(value + 1);
        if (*value == '[') {
            int depth = 0;
            for (const char *p = value; *p; p++) {
                if (*p == '"') {
                    const char *end = json_string_end(p);
                    if (end - p == 4 && memcmp(p, "\"uri\"", 5) == 0) {
                        const char *value = skip_json_space(end + 1);
                        if (*value == ':') value = skip_json_space(value + 1);
                        char *uri = *value == '"' ? decode_json_string(value + 1) : NULL;
                        if (uri) add_workspace_folder(uri);
                        free(uri);
                    }
                    if (!*end) break;
                    p = end;
                } else if (*p == '[' || *p == '{') {
                    depth++;
                } else if ((*p == ']' || *p == '}') && --depth == 0) {
                    break;
                }
            }
            break;
        }
        folders = strstr(folders + 1, "\"workspaceFolders\"");
    }
    if (workspace_folder_count > 0) return;
    char *root = params_string(json, "rootUri", NULL);
    if (root) add_workspace_folder(root);
    free(root);
}

static void handle_initialize(const char *json, const char *id) {
    read_workspace_folders(json);
    /* The options of a rename are only for an editor that knows them. */
    const char *prepare = strstr(json, "\"prepareSupport\"");
    if (prepare) prepare += strlen("\"prepareSupport\"");
    bool can_prepare = prepare && prepare[strspn(prepare, " \t\r\n:")] == 't';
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
        "\"referencesProvider\":true,"
        "\"documentHighlightProvider\":true,"
        "\"workspaceSymbolProvider\":true,"
        "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\"]},"
        "\"renameProvider\":%s,"
        "\"documentFormattingProvider\":true,"
        "\"documentRangeFormattingProvider\":true,"
        "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[" LSP_SEMANTIC_TOKEN_TYPES "],"
        "\"tokenModifiers\":[" LSP_SEMANTIC_TOKEN_MODIFIERS "]},"
        "\"full\":true}"
        "},\"serverInfo\":{\"name\":\"Magnesium Language Server\","
        "\"version\":\"" MG_VERSION_STRING "\"}}}", id,
        can_prepare ? "{\"prepareProvider\":true}" : "true");
    write_response(resp);
}

static void handle_did_open(const char *json) {
    char *uri = request_uri(json);
    if (!uri) return;
    OpenDoc *doc = add_or_find_doc(uri);
    if (!doc) { free(uri); return; }
    char *text = extract_text(json);
    if (text) {
        free(doc->text);
        doc->text = text;
        doc->version = params_int(json, "textDocument", "version");
        publish_diagnostics(doc);
        publish_importers(doc->path, true);
    }
    free(uri);
}

static void handle_did_change(const char *json) {
    char *uri = request_uri(json);
    if (!uri) return;
    OpenDoc *doc = find_doc(uri);
    if (!doc) { free(uri); return; }
    char *text = extract_text(json);
    if (text) {
        free(doc->text);
        doc->text = text;
        doc->version = params_int(json, "textDocument", "version");
        publish_diagnostics(doc);
        publish_importers(doc->path, false);
    }
    free(uri);
}

static void handle_did_close(const char *json) {
    char *uri = request_uri(json);
    if (!uri) return;
    OpenDoc *doc = find_doc(uri);
    free(uri);
    if (!doc) return;
    char path[sizeof(doc->path)];
    memcpy(path, doc->path, sizeof(path));
    free(doc->text);
    forget_results(doc);
    int after = open_doc_count - (int)(doc - open_docs) - 1;
    memmove(doc, doc + 1, (size_t)after * sizeof(OpenDoc));
    memset(&open_docs[--open_doc_count], 0, sizeof(OpenDoc));
    /* From now on the file is what is on the disk. */
    publish_importers(path, true);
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
    const char *pos = message_member(json, "id");
    if (!pos) return false;
    const char *end = pos;
    if (*pos == '"') {
        end = json_string_end(pos);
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
    for (int i = 0; i < open_doc_count; i++) {
        free(open_docs[i].text);
        forget_results(&open_docs[i]);
    }
    forget_workspace_folders();
    forget_paths();
    memset(open_docs, 0, sizeof(open_docs));
    open_doc_count = 0;
    lsp_shutdown_requested = false;
}

/* Reads the start or the end of a range in the params of a request. */
static bool range_position(const char *range, const char *which, int *line, int *character) {
    const char *position = range ? message_member(range, which) : NULL;
    const char *line_value = position ? message_member(position, "line") : NULL;
    const char *character_value = position ? message_member(position, "character") : NULL;
    if (!line_value || !character_value) return false;
    *line = atoi(line_value);
    *character = atoi(character_value);
    return true;
}

static bool request_range(const char *json, QuickFix *range) {
    const char *params = message_member(json, "params");
    const char *value = params ? message_member(params, "range") : NULL;
    return range_position(value, "start", &range->start_line, &range->start_character) &&
           range_position(value, "end", &range->end_line, &range->end_character);
}

/* Whether the editor asks for this kind of action. Without a list it asks for
   every kind. */
static bool wants_quick_fixes(const char *json) {
    const char *params = message_member(json, "params");
    const char *context = params ? message_member(params, "context") : NULL;
    const char *only = context ? message_member(context, "only") : NULL;
    if (!only || *only != '[') return true;
    const char *end = strchr(only, ']');
    const char *kind = strstr(only, "\"quickfix");
    return kind && end && kind < end;
}

/* The fixes for the errors and warnings that touch a range. */
static void handle_code_action(const char *json, const char *id) {
    const OpenDoc *doc = request_doc(json);
    QuickFix range;
    JsonBuffer response;
    json_buffer_init(&response, 1024);
    json_buffer_appendf(&response, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", id);
    bool first = true;
    bool wanted = doc && request_range(json, &range) && wants_quick_fixes(json);
    for (int i = 0; wanted && i < doc->fix_count; i++) {
        const QuickFix *fix = &doc->fixes[i];
        bool ends_before = fix->end_line < range.start_line ||
                           (fix->end_line == range.start_line &&
                            fix->end_character < range.start_character);
        bool starts_after = fix->start_line > range.end_line ||
                            (fix->start_line == range.end_line &&
                             fix->start_character > range.end_character);
        if (ends_before || starts_after) continue;
        if (!first) json_buffer_append(&response, ",");
        first = false;
        json_buffer_append(&response, fix->action);
    }
    json_buffer_append(&response, "]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
}

/* The start of line `line` of a text, which counts from 0, or its end. */
static const char *line_of_text(const char *text, int line) {
    while (line > 0 && *text) {
        text += strcspn(text, "\n");
        if (*text) text++;
        line--;
    }
    return text;
}

/* Formats the lines of a range. The formatter needs the text before them, and
   changes each line on its own. */
static void handle_range_formatting(const char *json, const char *id) {
    const OpenDoc *doc = request_doc(json);
    QuickFix range;
    char *formatted = doc && doc->text && request_range(json, &range)
                          ? mg_format_source(doc->text, NULL) : NULL;
    if (!formatted) {
        respond_null(id);
        return;
    }
    /* A range that ends at the start of a line does not hold that line. */
    int end = range.end_line;
    if (range.end_character > 0 || end == range.start_line) end++;
    const char *from = line_of_text(formatted, range.start_line);
    const char *to = line_of_text(formatted, end);
    /* The last line of a text can have no line break, and keeps that. */
    bool to_the_end = *line_of_text(doc->text, end) == '\0';
    size_t length = (size_t)(to - from);
    size_t text_length = strlen(doc->text);
    if (to_the_end && length > 0 && text_length > 0 && doc->text[text_length - 1] != '\n') {
        length--;
    }
    JsonBuffer text;
    json_buffer_init(&text, length + 1);
    json_buffer_append_bytes(&text, from, length);
    JsonBuffer response;
    json_buffer_init(&response, length + 256);
    json_buffer_appendf(&response,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[{\"range\":{"
        "\"start\":{\"line\":%d,\"character\":0},\"end\":{\"line\":%d,\"character\":0}},"
        "\"newText\":", id, range.start_line, end);
    json_buffer_append_string(&response, text.data);
    json_buffer_append(&response, "}]}");
    write_buffer_response(&response, id);
    json_buffer_free(&response);
    json_buffer_free(&text);
    free(formatted);
}

int mg_lsp_handle_message(const char *msg) {
    char id[128];
    bool has_id = extract_id(msg, id, sizeof(id));
    if (!has_id) snprintf(id, sizeof(id), "null");
    const char *method_value = message_member(msg, "method");
    char *method = method_value && *method_value == '"' ? decode_json_string(method_value + 1)
                                                        : NULL;
    /* A response to a request from the server, which never sends one. */
    if (!method) return -1;

    int exit_code = -1;
    if (strcmp(method, "initialize") == 0) handle_initialize(msg, id);
    else if (strcmp(method, "textDocument/didOpen") == 0) handle_did_open(msg);
    else if (strcmp(method, "textDocument/didChange") == 0) handle_did_change(msg);
    else if (strcmp(method, "textDocument/didClose") == 0) handle_did_close(msg);
    else if (strcmp(method, "textDocument/completion") == 0) handle_completion(msg, id);
    else if (strcmp(method, "textDocument/hover") == 0) handle_hover(msg, id);
    else if (strcmp(method, "textDocument/signatureHelp") == 0) handle_signature_help(msg, id);
    else if (strcmp(method, "textDocument/documentSymbol") == 0) handle_document_symbols(msg, id);
    else if (strcmp(method, "textDocument/definition") == 0) handle_definition(msg, id);
    else if (strcmp(method, "textDocument/references") == 0) handle_references(msg, id);
    else if (strcmp(method, "textDocument/documentHighlight") == 0) handle_document_highlight(msg, id);
    else if (strcmp(method, "textDocument/prepareRename") == 0) handle_prepare_rename(msg, id);
    else if (strcmp(method, "textDocument/rename") == 0) handle_rename(msg, id);
    else if (strcmp(method, "textDocument/codeAction") == 0) handle_code_action(msg, id);
    else if (strcmp(method, "textDocument/formatting") == 0) handle_formatting(msg, id);
    else if (strcmp(method, "textDocument/rangeFormatting") == 0) handle_range_formatting(msg, id);
    else if (strcmp(method, "workspace/symbol") == 0) handle_workspace_symbol(msg, id);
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
