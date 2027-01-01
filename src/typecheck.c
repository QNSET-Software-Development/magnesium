/* ========================================================================
 * The optional static type checker. Compiling a script, or a module it
 * imports, runs it when the file has a !strict directive; !nocheck turns
 * it off. It infers types from literals and annotations and reports values
 * that cannot match an annotated variable, parameter, return value or
 * field, and names that a module does not export. It only reports errors:
 * the bytecode is the same either way.
 * ======================================================================== */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "magnesium.h"

typedef enum {
    TC_ANY,
    TC_UNKNOWN,
    TC_NULL,
    TC_BOOL,
    TC_NUMBER,
    TC_STRING,
    TC_ARRAY,
    TC_DICT,
    TC_FUNCTION,
    TC_SHAPE,
    TC_STRUCT,
    TC_OPTIONAL
} TcKind;

typedef struct TcType TcType;

typedef struct {
    char *name;
    TcType *type;
    bool open;          /* an export without a written type: it can be set to
                           anything */
} TcField;

/* What the fields of a TC_SHAPE are. */
typedef enum {
    SHAPE_DATA,         /* the fields of a dict */
    SHAPE_ENUM,         /* the members of another file's enum */
    SHAPE_MODULE        /* what an imported file exports */
} TcShapeRole;

struct TcType {
    TcKind kind;
    char *name;
    TcType *element;       /* of an array, or what a T? is when it is not null */
    TcType *key;
    TcType *value;
    TcType **params;
    int param_count;
    int optional;          /* how many of the last params a call can leave out */
    bool variadic;
    TcType *return_type;
    TcType *self;          /* of a method: its first parameter, which is not one of
                              params, or NULL */
    TcType *makes;         /* the struct that a function named like it makes, or NULL */
    TcField *fields;
    int field_count;
    TcField *types;        /* the structs, enums and types that a module exports */
    int type_count;
    TcShapeRole role;
    char **private_names;  /* a module's declarations that it does not export */
    int private_count;
    bool is_library;       /* TC_ANY: a module of the standard library */
    bool is_literal;       /* the type of a [] or &< > with no type written for it */
};

typedef struct {
    char *name;
    TcType *type;
    bool annotated;
    bool is_const;
    bool is_global;
    int depth;
    int function;       /* how many functions it is declared in */
    int variable;       /* its TcVariable, or -1 */
} TcSymbol;

/* A variable without a written type has the type of the value it got last. That
   is known only in code that runs in the order it is written. A branch may not
   run, a loop runs again from its top, and a function runs at any time. So
   when one of those sets the variable to another type, the variable counts as
   any from there on. */
typedef struct {
    const char *declaration;    /* its name where it is declared */
    bool varies;                /* it gets more than one type */
    /* Where the first statement of its block begins that sets it, or NULL: */
    const char *changed_from;   /* to another type, in a block inside of it */
    const char *shared_from;    /* in a function */
} TcVariable;

/* An import statement, by its path, and what the file exports. */
typedef struct {
    const char *path;
    TcType *type;
} TcImport;

/* What the name of a type means. */
typedef enum {
    NAME_KNOWN,
    NAME_EITHER,           /* this type or the one that it hides */
    NAME_LATER             /* still the one that it hides */
} TcNameState;

/* A type that a struct, enum or type statement declares, or the module that an
   import statement gives, whose types are written as in geo.Point. */
typedef struct {
    char *name;
    TcType *type;          /* NULL for type A = B until follow_name finds it */
    ASTNode *declaration;
    bool hides;            /* a type outside its block has the same name */
    TcNameState state;
    int depth;
} TcAlias;

/* What a compound assignment such as x[i] += 1 shares between its target and
   the read on its right, and the types that the target found. */
typedef struct {
    ASTNode *object, *index;
    TcType *object_type, *index_type;
} TcShared;

typedef struct {
    TcType **types;
    int type_count;
    int type_capacity;
    TcSymbol *symbols;
    int symbol_count;
    int symbol_capacity;
    TcAlias *aliases;
    int alias_count;
    int alias_capacity;
    int depth;
    int function;          /* how many functions the code is in */
    const char **places;   /* where the statement of each open scope begins */
    int place_capacity;
    int errors;
    TcType *current_return;
    TcShared shared;       /* while the value of an assignment is checked */
    const char **bad_types;    /* the names of types that were reported */
    int bad_type_count;
    VM *vm;                /* NULL when the modules a file imports are not known */
    const char *file;
    bool quiet;            /* reports nothing: it only finds types */
    bool exports_only;     /* a module: what its `let` variables hold is open */

    /* What one pass over the file finds for the next (see typecheck). */
    TcVariable *variables;
    int variable_count;
    int variable_capacity;
    int next_variable;     /* where to look for the next one */
    TcImport *imports;
    int import_count;
    int passes;
    bool found;            /* this pass found something new */
} Checker;

/* After this many passes any assignment counts as one of another type, which
   ends the search. It takes that many only when variables get their types from
   each other in a chain. */
#define TC_PASSES 4

static char *copy_token_text(Token token) {
    char *out = (char *)mg_xmalloc((size_t)token.length + 1);
    memcpy(out, token.start, (size_t)token.length);
    out[token.length] = '\0';
    return out;
}

static char *copy_cstr(const char *text) {
    size_t len = strlen(text);
    char *out = (char *)mg_xmalloc(len + 1);
    memcpy(out, text, len + 1);
    return out;
}

/* A type error about `at`, which may be NULL. */
static void checker_error(Checker *checker, ASTNode *at, const char *format, ...) {
    checker->errors++;
    if (checker->quiet) {
        mg_diag_detach();
        return;
    }
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (at) {
        mg_diag_error(at->start, at->length, at->line, "%s", message);
    } else {
        mg_diag_error(NULL, 0, 0, "%s", message);
    }
}

/* Makes `type` the checker's, which frees it. */
static void keep_type(Checker *checker, TcType *type) {
    if (checker->type_capacity < checker->type_count + 1) {
        checker->type_capacity = checker->type_capacity < 32 ? 32 : checker->type_capacity * 2;
        checker->types = (TcType **)mg_xrealloc(checker->types,
                                            sizeof(TcType *) * checker->type_capacity);
    }
    checker->types[checker->type_count++] = type;
}

static TcType *tc_new(Checker *checker, TcKind kind) {
    TcType *type = (TcType *)calloc(1, sizeof(TcType));
    if (!type) {
        mg_fatal("Out of memory allocating checker type.");
    }
    type->kind = kind;
    keep_type(checker, type);
    return type;
}

static TcType *tc_function(Checker *checker, TcType **params, int param_count,
                           TcType *return_type, bool variadic) {
    TcType *type = tc_new(checker, TC_FUNCTION);
    type->params = params;
    type->param_count = param_count;
    type->return_type = return_type;
    type->variadic = variadic;
    return type;
}

static TcType *tc_any(Checker *checker) { return tc_new(checker, TC_ANY); }
static TcType *tc_unknown(Checker *checker) { return tc_new(checker, TC_UNKNOWN); }
static TcType *tc_null(Checker *checker) { return tc_new(checker, TC_NULL); }
static TcType *tc_bool(Checker *checker) { return tc_new(checker, TC_BOOL); }
static TcType *tc_number(Checker *checker) { return tc_new(checker, TC_NUMBER); }
static TcType *tc_string(Checker *checker) { return tc_new(checker, TC_STRING); }

/* An array or a dict that can hold anything. */
static TcType *tc_open(Checker *checker, TcKind kind) {
    TcType *type = tc_new(checker, kind);
    if (kind == TC_ARRAY) {
        type->element = tc_any(checker);
    } else {
        type->key = tc_any(checker);
        type->value = tc_any(checker);
    }
    return type;
}

static TcField *append_field_type(TcType *type, const char *name, TcType *field_type);

/* What Err() makes. */
static TcType *tc_error(Checker *checker) {
    TcType *type = tc_new(checker, TC_STRUCT);
    type->name = copy_cstr("error");
    static const char *const texts[] = {"kind", "message", "hint", "report", "file", "function"};
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        append_field_type(type, texts[i], tc_string(checker));
    }
    append_field_type(type, "line", tc_number(checker));
    return type;
}

/* A type that every file knows, or NULL. */
static TcType *tc_builtin_type(Checker *checker, const char *name) {
    static const struct {
        const char *name;
        TcKind kind;
    } plain[] = {{"any", TC_ANY},   {"unknown", TC_UNKNOWN}, {"null", TC_NULL},
                 {"bool", TC_BOOL}, {"number", TC_NUMBER},   {"string", TC_STRING}};
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
        if (strcmp(name, plain[i].name) == 0) return tc_new(checker, plain[i].kind);
    }
    if (strcmp(name, "array") == 0) return tc_open(checker, TC_ARRAY);
    if (strcmp(name, "dict") == 0) return tc_open(checker, TC_DICT);
    if (strcmp(name, "error") == 0) return tc_error(checker);
    if (strcmp(name, "function") == 0) {
        TcType *type = tc_function(checker, NULL, 0, tc_any(checker), true);
        type->name = copy_cstr(name);
        return type;
    }
    return NULL;
}

/* What a value of the type `type` is when it is not null. */
static TcType *without_null(Checker *checker, TcType *type) {
    for (int i = 0; type && type->kind == TC_OPTIONAL; i++) {
        if (i > MG_MAX_NESTING) return tc_any(checker);     /* type T = T? */
        type = type->element;
    }
    return type;
}

static const char *tc_type_name(TcType *type) {
    if (!type) return "unknown";
    switch (type->kind) {
        case TC_ANY: return "any";
        case TC_UNKNOWN: return "unknown";
        case TC_NULL: return "null";
        case TC_BOOL: return "bool";
        case TC_NUMBER: return type->name ? type->name : "number";
        case TC_STRING: return "string";
        case TC_ARRAY: return "array";
        case TC_DICT: return "dict";
        case TC_FUNCTION: return "function";
        case TC_SHAPE: return "data shape";
        case TC_STRUCT: return type->name ? type->name : "struct";
        case TC_OPTIONAL: return "optional";
    }
    return "unknown";
}

/* How deep messages write a type out. It can hold itself: type T = [T]. */
#define TC_TEXT_DEPTH 3

/* A type as messages write it: "number", "[string]", "&<string, number>",
   "fn(number): string", "string?", or the name of a struct, an enum or a data
   shape alias. */
static void write_type(TcType *type, char *out, size_t size, int depth) {
    if (size == 0) return;
    out[0] = '\0';
    if (!type) {
        snprintf(out, size, "unknown");
        return;
    }
    if (depth > TC_TEXT_DEPTH) {
        snprintf(out, size, "...");
        return;
    }
    char a[96], b[96];
    switch (type->kind) {
        case TC_ARRAY:
            if (type->element && type->element->kind != TC_UNKNOWN &&
                type->element->kind != TC_ANY) {
                write_type(type->element, a, sizeof(a), depth + 1);
                snprintf(out, size, "[%s]", a);
            } else {
                snprintf(out, size, "array");
            }
            return;
        case TC_DICT:
            if (type->key && type->value && type->value->kind != TC_UNKNOWN &&
                type->value->kind != TC_ANY) {
                write_type(type->key, a, sizeof(a), depth + 1);
                write_type(type->value, b, sizeof(b), depth + 1);
                size_t used = (size_t)snprintf(out, size, "&<%s, ", a);
                if (used < size) snprintf(out + used, size - used, "%s>", b);
            } else {
                snprintf(out, size, "dict");
            }
            return;
        case TC_OPTIONAL:
            write_type(type->element, a, sizeof(a), depth + 1);
            snprintf(out, size, "%s?", a);
            return;
        case TC_FUNCTION: {
            if (type->name) {
                snprintf(out, size, "%s", type->name);
                return;
            }
            size_t used = (size_t)snprintf(out, size, "fn(");
            for (int i = 0; i < type->param_count && used < size; i++) {
                write_type(type->params[i], a, sizeof(a), depth + 1);
                used += (size_t)snprintf(out + used, size - used, "%s%s%s", i ? ", " : "", a,
                                         i >= type->param_count - type->optional ? "?" : "");
            }
            if (used < size) {
                write_type(type->return_type, a, sizeof(a), depth + 1);
                snprintf(out + used, size - used, "): %s", a);
            }
            return;
        }
        case TC_SHAPE: {
            if (type->name) {
                snprintf(out, size, "%s", type->name);
                return;
            }
            size_t used = (size_t)snprintf(out, size, "&<");
            for (int i = 0; i < type->field_count && used < size; i++) {
                write_type(type->fields[i].type, a, sizeof(a), depth + 1);
                used += (size_t)snprintf(out + used, size - used, "%s%s: %s", i ? ", " : "",
                                         type->fields[i].name, a);
            }
            if (used < size) snprintf(out + used, size - used, ">");
            return;
        }
        default:
            snprintf(out, size, "%s", tc_type_name(type));
            return;
    }
}

static void tc_type_text(TcType *type, char *out, size_t size) {
    write_type(type, out, size, 0);
}

/* A type with an article for sentences: "a number", "an array", "null",
   "a number or null", or the written form of a composite type. */
static const char *tc_phrase(TcType *type, char *out, size_t size) {
    char text[160];
    if (type && type->kind == TC_OPTIONAL && type->element &&
        type->element->kind != TC_OPTIONAL) {
        tc_phrase(type->element, text, sizeof(text));
        snprintf(out, size, "%s or null", text);
        return out;
    }
    tc_type_text(type, text, sizeof(text));
    TcKind kind = type ? type->kind : TC_UNKNOWN;
    if (kind == TC_NULL) {
        snprintf(out, size, "null");
    } else if (kind == TC_ANY) {
        snprintf(out, size, "any value");
    } else if (kind == TC_UNKNOWN) {
        snprintf(out, size, "an unknown value");
    } else if (text[0] == '[' || text[0] == '&' || strncmp(text, "fn(", 3) == 0) {
        snprintf(out, size, "%s", text);
    } else {
        bool vowel = strchr("aeiouAEIOU", text[0]) != NULL;
        snprintf(out, size, "%s %s", vowel ? "an" : "a", text);
    }
    return out;
}

/* Lists the fields of `object`, a struct or a data shape, as a hint. */
static void hint_field_list(TcType *object) {
    if (!object || (object->kind != TC_STRUCT && object->kind != TC_SHAPE)) return;
    static const char *const words[][2] = {
        {"field", "fields"}, {"member", "members"}, {"export", "exports"}};
    MgNameList names;
    mg_names_begin(&names);
    for (int i = 0; i < object->field_count; i++) {
        const char *field = object->fields[i].name;
        if (field) mg_names_add(&names, field, (int)strlen(field));
    }
    char hint[192];
    if (mg_names_hint(&names, words[object->role][0], words[object->role][1], hint,
                      sizeof(hint))) {
        mg_diag_hint("%s", hint);
    }
}

/* Suggests the field of `object` closest to `name`, or else lists its
   fields, as a hint. */
static void hint_field(TcType *object, const char *name) {
    if (!object || (object->kind != TC_STRUCT && object->kind != TC_SHAPE)) return;
    static const char *const words[] = {"field", "member", "export"};
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name, (int)strlen(name));
    for (int i = 0; i < object->field_count; i++) {
        mg_suggest_offer(&suggestion, object->fields[i].name, (int)strlen(object->fields[i].name));
    }
    if (suggestion.best) {
        mg_diag_hint("The closest %s is '%.*s'.", words[object->role], suggestion.best_length,
                     suggestion.best);
        mg_diag_replacement(suggestion.best, suggestion.best_length, (int)strlen(name));
    } else {
        hint_field_list(object);
    }
}

/* Labels an error about `name`, which `module` does not export. Returns whether
   it has a hint, since the file declares the name. */
static bool label_not_exported(TcType *module, const char *name) {
    mg_diag_label("not exported");
    for (int i = 0; i < module->private_count; i++) {
        if (strcmp(module->private_names[i], name) != 0) continue;
        mg_diag_hint("The file declares it. Write 'export' before the declaration.");
        return true;
    }
    return false;
}

/* The error for `name`, which the module `object` does not export. */
static void export_error(Checker *checker, ASTNode *at, TcType *object, const char *name) {
    checker_error(checker, at, "\"%s\" does not export '%s'.", object->name, name);
    if (!label_not_exported(object, name)) hint_field(object, name);
}

/* The error for field `name`, which `object`, a struct or a data shape,
   does not declare. */
static void field_error(Checker *checker, ASTNode *at, TcType *object, const char *name) {
    if (object->role == SHAPE_MODULE) {
        export_error(checker, at, object, name);
        return;
    }
    char text[160];
    tc_type_text(object, text, sizeof(text));
    if (object->role == SHAPE_ENUM) {
        checker_error(checker, at, "Enum '%s' has no member '%s'.", text, name);
        mg_diag_label("not a member of %s", text);
        hint_field(object, name);
        return;
    }
    checker_error(checker, at, "%s has no field '%s'.", text, name);
    if (object->kind == TC_STRUCT || object->name) {
        mg_diag_label("not a field of %s", text);
    } else {
        mg_diag_label("not declared");
    }
    hint_field(object, name);
}

/* Forgets the names of the last pass over the file. */
static void forget_names(Checker *checker) {
    for (int i = 0; i < checker->symbol_count; i++) free(checker->symbols[i].name);
    for (int i = 0; i < checker->alias_count; i++) free(checker->aliases[i].name);
    checker->symbol_count = checker->alias_count = 0;
}

static void checker_free(Checker *checker) {
    forget_names(checker);
    free(checker->symbols);
    free(checker->aliases);
    free(checker->places);
    free(checker->variables);
    free(checker->imports);
    free(checker->bad_types);
    for (int i = 0; i < checker->type_count; i++) {
        TcType *type = checker->types[i];
        free(type->name);
        for (int f = 0; f < type->field_count; f++) free(type->fields[f].name);
        free(type->fields);
        for (int t = 0; t < type->type_count; t++) free(type->types[t].name);
        free(type->types);
        for (int p = 0; p < type->private_count; p++) free(type->private_names[p]);
        free(type->private_names);
        free(type->params);
        free(type);
    }
    free(checker->types);
}

static TcAlias *find_alias(Checker *checker, const char *name) {
    for (int i = checker->alias_count - 1; i >= 0; i--) {
        TcAlias *alias = &checker->aliases[i];
        if (alias->declaration->type != NODE_IMPORT && alias->state != NAME_LATER &&
            strcmp(alias->name, name) == 0) {
            return alias;
        }
    }
    return NULL;
}

/* What the imported file `name` exports, or NULL. */
static TcType *find_module(Checker *checker, const char *name) {
    for (int i = checker->alias_count - 1; i >= 0; i--) {
        TcAlias *alias = &checker->aliases[i];
        if (alias->declaration->type == NODE_IMPORT && strcmp(alias->name, name) == 0) {
            return alias->type;
        }
    }
    return NULL;
}

static TcSymbol *find_symbol_ns(Checker *checker, const char *name, bool explicit_global) {
    if (explicit_global) {
        for (int i = checker->symbol_count - 1; i >= 0; i--) {
            if (checker->symbols[i].is_global &&
                strcmp(checker->symbols[i].name, name) == 0) {
                return &checker->symbols[i];
            }
        }
        return NULL;
    }

    /* Ordinary names resolve lexical bindings before the global namespace. */
    for (int i = checker->symbol_count - 1; i >= 0; i--) {
        if (!checker->symbols[i].is_global &&
            strcmp(checker->symbols[i].name, name) == 0) {
            return &checker->symbols[i];
        }
    }
    for (int i = checker->symbol_count - 1; i >= 0; i--) {
        if (checker->symbols[i].is_global &&
            strcmp(checker->symbols[i].name, name) == 0) {
            return &checker->symbols[i];
        }
    }
    return NULL;
}

static TcSymbol *find_symbol(Checker *checker, const char *name) {
    return find_symbol_ns(checker, name, false);
}

static TcSymbol *add_symbol_ns(Checker *checker, const char *name, TcType *type,
                               bool annotated, bool is_const, bool is_global) {
    TcSymbol *existing = NULL;
    for (int i = checker->symbol_count - 1; i >= 0; i--) {
        if (checker->symbols[i].depth == (is_global ? 0 : checker->depth) &&
            checker->symbols[i].is_global == is_global &&
            strcmp(checker->symbols[i].name, name) == 0) {
            existing = &checker->symbols[i];
            break;
        }
    }
    if (existing) {
        existing->type = type;
        existing->annotated = annotated;
        existing->is_const = is_const;
        existing->function = is_global ? 0 : checker->function;
        existing->variable = -1;
        return existing;
    }
    if (checker->symbol_capacity < checker->symbol_count + 1) {
        checker->symbol_capacity = checker->symbol_capacity < 64 ? 64 : checker->symbol_capacity * 2;
        checker->symbols = (TcSymbol *)mg_xrealloc(checker->symbols,
                                               sizeof(TcSymbol) * checker->symbol_capacity);
    }
    TcSymbol *sym = &checker->symbols[checker->symbol_count++];
    sym->name = copy_cstr(name);
    sym->type = type;
    sym->annotated = annotated;
    sym->is_const = is_const;
    sym->is_global = is_global;
    sym->depth = is_global ? 0 : checker->depth;
    sym->function = is_global ? 0 : checker->function;
    sym->variable = -1;
    return sym;
}

static TcSymbol *add_symbol(Checker *checker, const char *name, TcType *type,
                            bool annotated, bool is_const) {
    return add_symbol_ns(checker, name, type, annotated, is_const, false);
}

static void open_place(Checker *checker) {
    if (checker->depth >= checker->place_capacity) {
        checker->place_capacity = checker->place_capacity < 16 ? 16 : checker->place_capacity * 2;
        checker->places = (const char **)mg_xrealloc(
            checker->places, sizeof(const char *) * (size_t)checker->place_capacity);
    }
    checker->places[checker->depth] =
        checker->depth > 0 ? checker->places[checker->depth - 1] : NULL;
}

static void begin_scope(Checker *checker) {
    checker->depth++;
    open_place(checker);
}

static void end_scope(Checker *checker) {
    int write = 0;
    for (int i = 0; i < checker->symbol_count; i++) {
        if (!checker->symbols[i].is_global &&
            checker->symbols[i].depth == checker->depth) {
            free(checker->symbols[i].name);
            continue;
        }
        if (write != i) checker->symbols[write] = checker->symbols[i];
        write++;
    }
    checker->symbol_count = write;
    while (checker->alias_count > 0 &&
           checker->aliases[checker->alias_count - 1].depth == checker->depth) {
        free(checker->aliases[--checker->alias_count].name);
    }
    checker->depth--;
}

static TcType *convert_type_ref(Checker *checker, MgTypeRef *ref);

static void follow_name(Checker *checker, TcAlias *alias);

/* The type `name` that the module exports, or NULL. */
static TcType *exported_type(TcType *module, const char *name) {
    for (int i = 0; i < module->type_count; i++) {
        if (strcmp(module->types[i].name, name) == 0) return module->types[i].type;
    }
    return NULL;
}

/* The type `name` that an imported file exports, or NULL. It counts as any when
   more than one file can mean it, or when a file could not be read. */
static TcType *imported_type(Checker *checker, const char *name) {
    TcType *found = NULL;
    bool unread = false;
    for (int i = 0; i < checker->alias_count; i++) {
        TcAlias *alias = &checker->aliases[i];
        if (alias->declaration->type != NODE_IMPORT) continue;
        if (alias->type->kind != TC_SHAPE) unread = true;
        TcType *type = exported_type(alias->type, name);
        if (found && type && found != type) return tc_any(checker);
        if (type) found = type;
    }
    return found || !unread ? found : tc_any(checker);
}

/* Reports a type that does not exist, once for the place where it is written.
   Returns false when that is done already. */
static bool bad_type_error(Checker *checker, MgTypeRef *ref, const char *format,
                           const char *module, const char *name) {
    Token token = module ? ref->as.name.name : ref->as.name.module;
    if (!checker->quiet) {
        for (int i = 0; i < checker->bad_type_count; i++) {
            if (checker->bad_types[i] == token.start) return false;
        }
        checker->bad_types = (const char **)mg_xrealloc(
            checker->bad_types, sizeof(char *) * (size_t)(checker->bad_type_count + 1));
        checker->bad_types[checker->bad_type_count++] = token.start;
    }
    ASTNode at = {.line = token.line, .start = token.start, .length = token.length};
    if (module) checker_error(checker, &at, format, module, name);
    else checker_error(checker, &at, format, name);
    return true;
}

/* The type that is written as in geo.Point. */
static TcType *module_member_type(Checker *checker, MgTypeRef *ref, const char *name) {
    char *module_name = copy_token_text(ref->as.name.module);
    TcType *module = find_module(checker, module_name);
    TcType *type = module ? exported_type(module, name) : NULL;
    if (!module) {
        bad_type_error(checker, ref, "There is no import named '%s'.", NULL, module_name);
    } else if (!type && module->kind == TC_SHAPE &&
               bad_type_error(checker, ref, "\"%s\" does not export the type '%s'.",
                              module->name, name) &&
               !label_not_exported(module, name)) {
        MgSuggestion suggestion;
        mg_suggest_begin(&suggestion, name, (int)strlen(name));
        for (int i = 0; i < module->type_count; i++) {
            const char *known = module->types[i].name;
            mg_suggest_offer(&suggestion, known, (int)strlen(known));
        }
        if (suggestion.best) {
            mg_diag_hint("The closest type is '%.*s'.", suggestion.best_length, suggestion.best);
            mg_diag_replacement(suggestion.best, suggestion.best_length, (int)strlen(name));
        }
    }
    free(module_name);
    return type ? type : tc_any(checker);
}

/* The type that a name alone means: one of this file, one that every file
   knows, or one that an imported file exports. */
static TcType *type_by_name(Checker *checker, const char *name) {
    TcAlias *alias = find_alias(checker, name);
    if (alias) {
        if (alias->state == NAME_EITHER) return tc_any(checker);
        if (!alias->type) follow_name(checker, alias);
        return alias->type;
    }
    TcSymbol *sym = find_symbol(checker, name);
    if (sym && sym->type && sym->type->kind == TC_STRUCT) return sym->type;
    TcType *type = tc_builtin_type(checker, name);
    if (!type) type = imported_type(checker, name);
    if (type) return type;
    type = tc_new(checker, TC_STRUCT);
    type->name = copy_cstr(name);
    return type;
}

static TcType *resolve_named_type(Checker *checker, MgTypeRef *ref) {
    char *name = copy_token_text(ref->as.name.name);
    TcType *type = ref->as.name.module.start ? module_member_type(checker, ref, name)
                                             : type_by_name(checker, name);
    free(name);
    return type;
}

static TcType *convert_type_ref(Checker *checker, MgTypeRef *ref) {
    if (!ref) return tc_any(checker);
    switch (ref->kind) {
        case MG_TYPE_NAME:
            return resolve_named_type(checker, ref);
        case MG_TYPE_OPTIONAL: {
            TcType *type = tc_new(checker, TC_OPTIONAL);
            type->element = convert_type_ref(checker, ref->as.optional.element);
            return type;
        }
        case MG_TYPE_ARRAY: {
            TcType *type = tc_new(checker, TC_ARRAY);
            type->element = convert_type_ref(checker, ref->as.array.element);
            return type;
        }
        case MG_TYPE_DICT: {
            TcType *type = tc_new(checker, TC_DICT);
            type->key = convert_type_ref(checker, ref->as.dict.key);
            type->value = convert_type_ref(checker, ref->as.dict.value);
            return type;
        }
        case MG_TYPE_FUNCTION: {
            TcType **params = NULL;
            if (ref->as.function.param_count > 0) {
                params = (TcType **)mg_xcalloc((size_t)ref->as.function.param_count, sizeof(TcType *));
                for (int i = 0; i < ref->as.function.param_count; i++) {
                    params[i] = convert_type_ref(checker, ref->as.function.params[i]);
                }
            }
            return tc_function(checker, params, ref->as.function.param_count,
                               convert_type_ref(checker, ref->as.function.return_type), false);
        }
        case MG_TYPE_SHAPE: {
            TcType *type = tc_new(checker, TC_SHAPE);
            type->field_count = ref->as.shape.field_count;
            if (type->field_count > 0) {
                type->fields = (TcField *)mg_xcalloc((size_t)type->field_count, sizeof(TcField));
                for (int i = 0; i < type->field_count; i++) {
                    type->fields[i].name = copy_token_text(ref->as.shape.fields[i].name);
                    type->fields[i].type = convert_type_ref(checker, ref->as.shape.fields[i].type);
                }
            }
            return type;
        }
    }
    return tc_unknown(checker);
}

static bool type_is_numeric(TcType *type) {
    return type && (type->kind == TC_NUMBER || type->kind == TC_ANY);
}

static bool type_is_string(TcType *type) {
    return type && (type->kind == TC_STRING || type->kind == TC_ANY);
}

/* Whether a call of `function` can pass `count` arguments. */
static bool takes_arguments(TcType *function, int count) {
    return count >= function->param_count - function->optional &&
           (function->variadic || count <= function->param_count);
}

static TcField *find_field(TcType *type, const char *name);

/* The pairs of types that a comparison has begun. Types can hold themselves, so
   a pair can come up again inside its own comparison, and often. It is taken
   to match then: one mismatch anywhere decides the whole comparison. */
typedef struct {
    TcType *(*pairs)[2];
    int count;
    int capacity;
    bool same;          /* the types must be the same: any is only any */
} TcMatch;

static bool match_types(TcMatch *match, TcType *expected, TcType *actual, int depth);

static bool holds_types(TcType *type) {
    return type->kind == TC_ARRAY || type->kind == TC_DICT || type->kind == TC_FUNCTION ||
           type->kind == TC_SHAPE;
}

/* Whether `actual` has the fields of `expected`. */
static bool match_fields(TcMatch *match, TcType *expected, TcType *actual, int depth) {
    for (int i = 0; i < expected->field_count; i++) {
        TcField *field = find_field(actual, expected->fields[i].name);
        /* A field that is not there reads as null. */
        if (!field && !match->same && expected->fields[i].type->kind == TC_OPTIONAL) continue;
        if (!field || !match_types(match, expected->fields[i].type, field->type, depth)) {
            return false;
        }
    }
    return true;
}

static bool match_types(TcMatch *match, TcType *expected, TcType *actual, int depth) {
    if (!expected || !actual || expected == actual) return true;
    if (match->same) {
        if (expected->kind != actual->kind) return false;
    } else {
        if (expected->kind == TC_ANY || actual->kind == TC_ANY) return true;
        if (expected->kind == TC_UNKNOWN) return true;
        if (actual->kind == TC_UNKNOWN) return false;
    }
    if (depth > MG_MAX_NESTING) return !match->same;
    if (!match->same) {
        /* What the code has tested for null is not known, so a T? fits where a
           T is wanted. */
        if (actual->kind == TC_OPTIONAL) {
            return match_types(match, expected, actual->element, depth + 1);
        }
        if (expected->kind == TC_OPTIONAL) {
            return actual->kind == TC_NULL ||
                   match_types(match, expected->element, actual, depth + 1);
        }
    }

    for (int i = 0; i < match->count; i++) {
        if (match->pairs[i][0] == expected && match->pairs[i][1] == actual) return true;
    }
    if (holds_types(expected) && (holds_types(actual) || actual->kind == TC_STRUCT)) {
        if (match->count == match->capacity) {
            match->capacity = match->capacity < 8 ? 8 : match->capacity * 2;
            match->pairs = mg_xrealloc(match->pairs,
                                       sizeof(*match->pairs) * (size_t)match->capacity);
        }
        match->pairs[match->count][0] = expected;
        match->pairs[match->count++][1] = actual;
    }
    depth++;

    if (expected->kind == TC_SHAPE) {
        if (match->same) {
            return expected->role == actual->role && expected->field_count == actual->field_count &&
                   match_fields(match, expected, actual, depth);
        }
        /*
         * An arbitrary dict does not prove that the required fields exist.
         * check_value compares a dict literal with the shape field by field.
         */
        if (actual->kind != TC_SHAPE && actual->kind != TC_STRUCT) return false;
        return match_fields(match, expected, actual, depth);
    }
    if (expected->kind == TC_DICT && actual->kind == TC_SHAPE) {
        if (!match_types(match, expected->key, &(TcType){.kind = TC_STRING}, depth)) return false;
        for (int i = 0; i < actual->field_count; i++) {
            if (!match_types(match, expected->value, actual->fields[i].type, depth)) return false;
        }
        return true;
    }
    if (expected->kind != actual->kind) return false;
    switch (expected->kind) {
        case TC_ARRAY:
        case TC_OPTIONAL:
            return match_types(match, expected->element, actual->element, depth);
        case TC_DICT:
            return match_types(match, expected->key, actual->key, depth) &&
                   match_types(match, expected->value, actual->value, depth);
        case TC_FUNCTION:
            if (match->same ? expected->param_count != actual->param_count ||
                                  expected->optional != actual->optional ||
                                  expected->variadic != actual->variadic
                            : !expected->variadic &&
                                  !takes_arguments(actual, expected->param_count)) {
                return false;
            }
            for (int i = 0; i < expected->param_count && i < actual->param_count; i++) {
                if (!match_types(match, expected->params[i], actual->params[i], depth)) return false;
            }
            return match_types(match, expected->return_type, actual->return_type, depth);
        case TC_STRUCT:
            if (match->same) return false;
            if (!expected->name || !actual->name) return true;
            return strcmp(expected->name, actual->name) == 0;
        default:
            return true;
    }
}

/* Whether a value of type `actual` fits where `expected` is wanted. */
static bool types_compatible(TcType *expected, TcType *actual) {
    TcMatch match = {0};
    bool fits = match_types(&match, expected, actual, 0);
    free(match.pairs);
    return fits;
}

static bool same_type(TcType *a, TcType *b) {
    TcMatch match = {.same = true};
    bool same = match_types(&match, a, b, 0);
    free(match.pairs);
    return same;
}

/* The TcVariable of the variable whose name is declared at `declaration`.
   Every pass declares the same ones in the same order. */
static int find_variable(Checker *checker, const char *declaration) {
    int count = checker->passes > 0 ? checker->variable_count : 0;
    for (int i = 0; i < count; i++) {
        int at = (checker->next_variable + i) % count;
        if (checker->variables[at].declaration != declaration) continue;
        checker->next_variable = at + 1;
        return at;
    }
    if (checker->variable_count == checker->variable_capacity) {
        checker->variable_capacity =
            checker->variable_capacity < 16 ? 16 : checker->variable_capacity * 2;
        checker->variables = (TcVariable *)mg_xrealloc(
            checker->variables, sizeof(TcVariable) * (size_t)checker->variable_capacity);
    }
    checker->variables[checker->variable_count] = (TcVariable){.declaration = declaration};
    return checker->variable_count++;
}

/* The type of a variable without a written type that gets a value of the type
   `type`. An array or dict from a literal can get items of every type later. */
static TcType *stored_type(Checker *checker, TcType *type) {
    return type->is_literal ? tc_open(checker, type->kind) : type;
}

static void add_variable(Checker *checker, Token name, TcType *type, bool annotated,
                         bool is_const, bool is_global) {
    bool open = !annotated && !is_const;
    type = stored_type(checker, type);
    if (open && checker->exports_only && checker->depth == 0) type = tc_any(checker);
    char *text = copy_token_text(name);
    TcSymbol *symbol = add_symbol_ns(checker, text, type, annotated, is_const, is_global);
    if (open) symbol->variable = find_variable(checker, name.start);
    free(text);
}

/* The type of a variable where the code at `at` reads it. */
static TcType *variable_type(Checker *checker, TcSymbol *symbol, const char *at) {
    if (symbol->variable < 0) return symbol->type;
    TcVariable *variable = &checker->variables[symbol->variable];
    bool open = variable->changed_from && (!at || at >= variable->changed_from);
    if (variable->varies) {
        open = open || checker->function > symbol->function ||
               (variable->shared_from && (!at || at >= variable->shared_from));
    }
    return open ? tc_any(checker) : symbol->type;
}

/* Keeps the first place in the file. */
static void note_place(Checker *checker, const char **first, const char *place) {
    if (*first && *first <= place) return;
    *first = place;
    checker->found = true;
}

/* Gives a variable without a written type a value of type `type`. */
static void set_variable(Checker *checker, TcSymbol *symbol, TcType *type) {
    type = stored_type(checker, type);
    if (symbol->variable >= 0) {
        TcVariable *variable = &checker->variables[symbol->variable];
        const char *place = checker->places[symbol->depth];
        if (!place) place = variable->declaration;
        if (checker->passes >= TC_PASSES || !same_type(symbol->type, type)) {
            if (!variable->varies) variable->varies = checker->found = true;
            if (checker->depth > symbol->depth) {
                note_place(checker, &variable->changed_from, place);
            }
        }
        if (checker->function > symbol->function) {
            note_place(checker, &variable->shared_from, place);
        }
    }
    symbol->type = type;
}

static TcField *find_field(TcType *type, const char *name) {
    if (!type) return NULL;
    for (int i = 0; i < type->field_count; i++) {
        if (strcmp(type->fields[i].name, name) == 0) return &type->fields[i];
    }
    return NULL;
}

static TcField *append_field_type(TcType *type, const char *name, TcType *field_type) {
    if (!type || !name) return NULL;
    TcField *field = find_field(type, name);
    if (!field) {
        type->fields = (TcField *)mg_xrealloc(type->fields, sizeof(TcField) * (size_t)(type->field_count + 1));
        field = &type->fields[type->field_count++];
        field->name = copy_cstr(name);
        field->open = false;
    }
    field->type = field_type;
    return field;
}

/* Whether the standard module `library` has a member `name`: one that the VM
   defines, which knows what the host and earlier scripts added, or one that
   this file adds. */
static bool library_has(Checker *checker, TcType *library, const char *name) {
    if (find_field(library, name)) return true;
    Value module;
    if (!vm_get_global_value(checker->vm, library->name, &module) || !IS_DICT(module)) return true;
    Value member;
    return dict_get(AS_DICT(module), copy_string(checker->vm, name, (int)strlen(name)), &member);
}

static void library_error(Checker *checker, ASTNode *at, TcType *library, const char *name) {
    checker_error(checker, at, "The module '%s' has no '%s'.", library->name, name);
    mg_diag_label("not in %s", library->name);
    Value module;
    if (!vm_get_global_value(checker->vm, library->name, &module) || !IS_DICT(module)) return;
    ObjDict *dict = AS_DICT(module);
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name, (int)strlen(name));
    for (int i = 0; i < dict->entry_count; i++) {
        Value key = dict->entries[i].key;
        if (key == DICT_DELETED_KEY || !IS_STRING(key)) continue;
        const char *known = string_chars(checker->vm, AS_STRING(key));
        mg_suggest_offer(&suggestion, known, (int)strlen(known));
    }
    if (suggestion.best) {
        mg_diag_hint("The closest name is '%.*s'.", suggestion.best_length, suggestion.best);
        mg_diag_replacement(suggestion.best, suggestion.best_length, (int)strlen(name));
    }
}

static bool dict_literal_has_key(ASTNode *literal, const char *name) {
    for (int i = 0; i < literal->as.dict_literal.entries.count; i++) {
        ASTNode *key = literal->as.dict_literal.entries.pairs[i].key;
        if (key->type == NODE_STRING &&
            key->as.string.length == (int)strlen(name) &&
            memcmp(key->as.string.value, name, (size_t)key->as.string.length) == 0) {
            return true;
        }
    }
    return false;
}

static TcType *check_expr(Checker *checker, ASTNode *node);
static void check_stmt(Checker *checker, ASTNode *node);
static void check_shape_literal(Checker *checker, ASTNode *literal, TcType *shape);
static TcType *convert_param_type(Checker *checker, Param *param);
static void collect_declaration(Checker *checker, ASTNode *node);
static void check_function_body_with_type(Checker *checker, ASTNode *node,
                                          TcType *fn_type);

/* Reports a value of type `actual` where `expected` is wanted. `context`
   says where: "initializer", "return", "argument", "array element",
   "dict key", "dict value", or the name of a variable or field. */
static void check_assignable(Checker *checker, ASTNode *at, TcType *expected, TcType *actual,
                             const char *context) {
    if (types_compatible(expected, actual)) return;
    char want[200], got[200];
    tc_phrase(expected, want, sizeof(want));
    tc_phrase(actual, got, sizeof(got));
    if (strcmp(context, "initializer") == 0) {
        checker_error(checker, at, "This value is %s, but the variable is declared as %s.",
                      got, want);
    } else if (strcmp(context, "return") == 0) {
        checker_error(checker, at, "This function returns %s, but this value is %s.", want, got);
    } else if (strcmp(context, "argument") == 0) {
        checker_error(checker, at, "This argument is %s, but the function expects %s.", got,
                      want);
    } else if (strcmp(context, "array element") == 0) {
        checker_error(checker, at, "This element is %s, but the array holds %s.", got, want);
    } else if (strcmp(context, "dict key") == 0) {
        checker_error(checker, at, "This key is %s, but a key of this dict is %s.", got, want);
    } else if (strcmp(context, "dict value") == 0) {
        checker_error(checker, at, "This value is %s, but the dict holds %s.", got, want);
    } else {
        checker_error(checker, at, "'%s' is declared as %s, but this value is %s.", context,
                      want, got);
    }
    mg_diag_label("this is %s", got);
}

/* Checks the expression `value` where a value of type `expected` is wanted;
   any value fits when that is NULL. `context` is that of check_assignable.
   Returns the type of `value`.

   The items of an array or dict literal are checked one by one. That way
   &< x = 1 > fits a data shape with the field x, [] fits every array type,
   and an error points at the item that is wrong. */
static TcType *check_value(Checker *checker, ASTNode *value, TcType *expected,
                           const char *context) {
    TcType *wanted = without_null(checker, expected);
    if (value && wanted) {
        if (value->type == NODE_ARRAY_LITERAL && wanted->kind == TC_ARRAY) {
            NodeList *items = &value->as.array_literal.items;
            for (int i = 0; i < items->count; i++) {
                check_value(checker, items->nodes[i], wanted->element, "array element");
            }
            return wanted;
        }
        if (value->type == NODE_DICT_LITERAL && wanted->kind == TC_DICT) {
            for (int i = 0; i < value->as.dict_literal.entries.count; i++) {
                check_value(checker, value->as.dict_literal.entries.pairs[i].key,
                            wanted->key, "dict key");
                check_value(checker, value->as.dict_literal.entries.pairs[i].value,
                            wanted->value, "dict value");
            }
            return wanted;
        }
        if (value->type == NODE_DICT_LITERAL && wanted->kind == TC_SHAPE) {
            check_shape_literal(checker, value, wanted);
            return wanted;
        }
    }
    TcType *actual = check_expr(checker, value);
    check_assignable(checker, value, expected, actual, context);
    return actual;
}

/* Checks a dict literal where a dict with the fields of `shape` is wanted. It
   may have more fields than those. */
static void check_shape_literal(Checker *checker, ASTNode *literal, TcType *shape) {
    for (int i = 0; i < literal->as.dict_literal.entries.count; i++) {
        ASTNode *key = literal->as.dict_literal.entries.pairs[i].key;
        ASTNode *value = literal->as.dict_literal.entries.pairs[i].value;
        check_expr(checker, key);
        TcField *field =
            key->type == NODE_STRING ? find_field(shape, key->as.string.value) : NULL;
        check_value(checker, value, field ? field->type : NULL, field ? field->name : "");
    }
    for (int i = 0; i < shape->field_count; i++) {
        if (dict_literal_has_key(literal, shape->fields[i].name) ||
            shape->fields[i].type->kind == TC_OPTIONAL) {
            continue;
        }
        checker_error(checker, literal, "This dict is missing the field '%s'.",
                      shape->fields[i].name);
    }
}

/* The type of a value that is an `a` or a `b`. */
static TcType *join_element_type(Checker *checker, TcType *a, TcType *b) {
    if (!a) return b;
    if (!b) return a;
    return same_type(a, b) ? a : tc_any(checker);
}

static TcType *function_type_from_decl(Checker *checker, ASTNode *node) {
    int exposed_start =
        node->as.fn_decl.is_method && node->as.fn_decl.param_count > 0 ? 1 : 0;
    int param_count = node->as.fn_decl.param_count - exposed_start;
    if (param_count < 0) param_count = 0;

    TcType **params = NULL;
    if (param_count > 0) {
        params = (TcType **)mg_xcalloc((size_t)param_count, sizeof(TcType *));
        for (int i = 0; i < param_count; i++) {
            params[i] =
                convert_param_type(checker, &node->as.fn_decl.params[i + exposed_start]);
        }
    }
    TcType *return_type = node->as.fn_decl.return_type
        ? convert_type_ref(checker, node->as.fn_decl.return_type)
        : tc_any(checker);
    TcType *type = tc_function(checker, params, param_count, return_type, false);
    if (exposed_start) type->self = convert_param_type(checker, &node->as.fn_decl.params[0]);
    return type;
}

/* The type of a method that is read but not called, as in `let add = p.add`.
   The object is then its first argument. */
static TcType *method_value(Checker *checker, TcType *type) {
    if (type->kind != TC_FUNCTION || !type->self) return type;
    TcType **params =
        (TcType **)mg_xcalloc((size_t)type->param_count + 1, sizeof(TcType *));
    params[0] = type->self;
    for (int i = 0; i < type->param_count; i++) params[i + 1] = type->params[i];
    return tc_function(checker, params, type->param_count + 1, type->return_type, false);
}

/* The type of field `name` of a value of type object, as in object.name. */
static TcType *check_field_access(Checker *checker, ASTNode *at, TcType *object,
                                  const char *name) {
    if (object->kind == TC_ANY) {
        if (object->is_library && checker->vm && !library_has(checker, object, name)) {
            library_error(checker, at, object, name);
        }
        return tc_any(checker);
    }
    if (object->kind == TC_SHAPE || object->kind == TC_STRUCT) {
        TcField *field = find_field(object, name);
        if (field) return field->type;
        field_error(checker, at, object, name);
        /* No second error for calling a function that is not exported. */
        return object->role == SHAPE_DATA ? tc_unknown(checker) : tc_any(checker);
    }
    if (object->kind == TC_DICT) return object->value ? object->value : tc_unknown(checker);
    char what[200];
    checker_error(checker, at, "Cannot read a field of %s.",
                  tc_phrase(object, what, sizeof(what)));
    mg_diag_hint("Only structs and dicts have fields.");
    return tc_unknown(checker);
}

/* The field that object[key] reads or sets for a struct or a data shape, as in
   player["name"], or NULL when the key is known only when the code runs.
   Reports a key that is not one of its fields. */
static TcField *shape_index_field(Checker *checker, ASTNode *at, TcType *object, ASTNode *key,
                                  TcType *key_type) {
    if (!type_is_string(key_type)) {
        char text[160], what[200];
        tc_type_text(object, text, sizeof(text));
        checker_error(checker, at, "The fields of %s have string names, but this key is %s.",
                      text, tc_phrase(key_type, what, sizeof(what)));
        hint_field_list(object);
        return NULL;
    }
    if (key->type != NODE_STRING) return NULL;
    TcField *field = find_field(object, key->as.string.value);
    if (!field) field_error(checker, at, object, key->as.string.value);
    return field;
}

/* object.name, where a method has no parameter for the object. */
static TcType *check_field_get(Checker *checker, ASTNode *node) {
    TcType *object = check_expr(checker, node->as.field_get.object);
    char *name = copy_token_text(node->as.field_get.name);
    TcType *type = check_field_access(checker, node, object, name);
    free(name);
    return type;
}

static TcType *check_any_expr(Checker *checker, ASTNode *node);

/* The type of a value that is not null: where the code tests a T? for null is
   not known, so it can be used as a T everywhere. */
static TcType *check_expr(Checker *checker, ASTNode *node) {
    if (!node) return tc_null(checker);
    if (node == checker->shared.object) return checker->shared.object_type;
    if (node == checker->shared.index) return checker->shared.index_type;
    return without_null(checker, check_any_expr(checker, node));
}

static TcType *check_any_expr(Checker *checker, ASTNode *node) {
    switch (node->type) {
        case NODE_NUMBER:
            return tc_number(checker);
        case NODE_STRING:
        case NODE_INTERP_STRING:
            return tc_string(checker);
        case NODE_BOOL:
            return tc_bool(checker);
        case NODE_NULL:
            return tc_null(checker);
        case NODE_IDENTIFIER: {
            char *name = copy_token_text(node->as.identifier.name);
            TcSymbol *sym = name
                ? find_symbol_ns(checker, name, node->as.identifier.is_global)
                : NULL;
            if (!sym) {
                checker_error(checker, node, "Undefined variable '%s'.", name ? name : "");
                free(name);
                return tc_unknown(checker);
            }
            free(name);
            return variable_type(checker, sym, node->start);
        }
        case NODE_ARRAY_LITERAL: {
            TcType *type = tc_new(checker, TC_ARRAY);
            TcType *element = NULL;
            for (int i = 0; i < node->as.array_literal.items.count; i++) {
                element = join_element_type(checker, element,
                                            check_expr(checker, node->as.array_literal.items.nodes[i]));
            }
            type->element = element ? element : tc_any(checker);
            type->is_literal = true;
            return type;
        }
        case NODE_DICT_LITERAL: {
            TcType *type = tc_new(checker, TC_DICT);
            TcType *key = NULL;
            TcType *value = NULL;
            for (int i = 0; i < node->as.dict_literal.entries.count; i++) {
                key = join_element_type(checker, key,
                                        check_expr(checker, node->as.dict_literal.entries.pairs[i].key));
                value = join_element_type(checker, value,
                                          check_expr(checker, node->as.dict_literal.entries.pairs[i].value));
            }
            type->key = key ? key : tc_any(checker);
            type->value = value ? value : tc_any(checker);
            type->is_literal = true;
            return type;
        }
        case NODE_STRUCT_LITERAL: {
            char *name = copy_token_text(node->as.struct_literal.name);
            TcSymbol *sym = name ? find_symbol(checker, name) : NULL;
            if (sym && sym->type && sym->type->kind == TC_FUNCTION && sym->type->return_type) {
                TcType *out = sym->type->return_type;
                for (int i = 0; out->kind == TC_STRUCT && i < node->as.struct_literal.fields.count; i++) {
                    ASTNode *key = node->as.struct_literal.fields.pairs[i].key;
                    if (key->type != NODE_STRING) continue;
                    TcField *field = find_field(out, key->as.string.value);
                    if (field) {
                        check_value(checker, node->as.struct_literal.fields.pairs[i].value,
                                    field->type, field->name);
                    } else {
                        field_error(checker, key, out, key->as.string.value);
                    }
                }
                free(name);
                return out;
            }
            checker_error(checker, node, "There is no struct named '%s'.", name ? name : "");
            free(name);
            return tc_unknown(checker);
        }
        case NODE_UNARY: {
            TcType *operand = check_expr(checker, node->as.unary.operand);
            if (node->as.unary.op == TOKEN_MINUS && !type_is_numeric(operand)) {
                char what[200];
                checker_error(checker, node, "'-' needs a number, but this is %s.",
                              tc_phrase(operand, what, sizeof(what)));
            }
            return node->as.unary.op == TOKEN_BANG ? tc_bool(checker) : tc_number(checker);
        }
        case NODE_BINARY: {
            TcType *left = check_expr(checker, node->as.binary.left);
            TcType *right = check_expr(checker, node->as.binary.right);
            switch (node->as.binary.op) {
                case TOKEN_PLUS:
                    if (type_is_numeric(left) && type_is_numeric(right)) return tc_number(checker);
                    if (type_is_string(left) && type_is_string(right)) return tc_string(checker);
                    if (left->kind != TC_ANY && right->kind != TC_ANY) {
                        char a[200], b[200];
                        checker_error(checker, node,
                                      "'+' needs two numbers or two strings, but these are "
                                      "%s and %s.", tc_phrase(left, a, sizeof(a)),
                                      tc_phrase(right, b, sizeof(b)));
                        if ((type_is_string(left) && type_is_numeric(right)) ||
                            (type_is_numeric(left) && type_is_string(right))) {
                            mg_diag_hint("Turn the number into text first: "
                                         "tostring(n) + \" items\".");
                        }
                    }
                    return tc_any(checker);
                case TOKEN_MINUS:
                case TOKEN_STAR:
                case TOKEN_SLASH:
                case TOKEN_PERCENT:
                    if (!type_is_numeric(left) || !type_is_numeric(right)) {
                        char a[200], b[200];
                        checker_error(checker, node, "'%.*s' needs two numbers, but these are "
                                      "%s and %s.", node->length, node->start ? node->start : "",
                                      tc_phrase(left, a, sizeof(a)), tc_phrase(right, b, sizeof(b)));
                    }
                    return tc_number(checker);
                case TOKEN_LESS:
                case TOKEN_LESS_EQUAL:
                case TOKEN_GREATER:
                case TOKEN_GREATER_EQUAL:
                    if ((!type_is_numeric(left) || !type_is_numeric(right)) &&
                        (!type_is_string(left) || !type_is_string(right))) {
                        char a[200], b[200];
                        checker_error(checker, node, "'%.*s' compares two numbers or two strings, "
                                      "but these are %s and %s.", node->length, node->start ? node->start : "",
                                      tc_phrase(left, a, sizeof(a)), tc_phrase(right, b, sizeof(b)));
                    }
                    return tc_bool(checker);
                case TOKEN_EQUAL_EQUAL:
                case TOKEN_BANG_EQUAL:
                    return tc_bool(checker);
                case TOKEN_DOT_DOT:
                case TOKEN_DOT_DOT_EQUAL:
                    if (!type_is_numeric(left) || !type_is_numeric(right)) {
                        char a[200], b[200];
                        checker_error(checker, node, "A range needs a number at each end, but "
                                      "these are %s and %s.", tc_phrase(left, a, sizeof(a)),
                                      tc_phrase(right, b, sizeof(b)));
                    }
                    return tc_any(checker);
                default:
                    return tc_unknown(checker);
            }
        }
        case NODE_LOGICAL: {
            TcType *left = check_expr(checker, node->as.logical.left);
            TcType *right = check_expr(checker, node->as.logical.right);
            if (node->as.logical.left->type == NODE_BOOL) {
                bool value = node->as.logical.left->as.boolean.value;
                if (node->as.logical.op == TOKEN_AND) return value ? right : left;
                return value ? left : right;
            }
            return join_element_type(checker, left, right);
        }
        case NODE_CALL: {
            ASTNode *called = node->as.call.callee;
            TcType *callee = called->type == NODE_FIELD_GET
                ? without_null(checker, check_field_get(checker, called))
                : check_expr(checker, called);
            if (callee->kind == TC_ANY) {
                for (int i = 0; i < node->as.call.args.count; i++) check_expr(checker, node->as.call.args.nodes[i]);
                return tc_any(checker);
            }
            if (callee->kind != TC_FUNCTION) {
                char what[200];
                checker_error(checker, node, "Cannot call %s.",
                              tc_phrase(callee, what, sizeof(what)));
                mg_diag_hint("Only functions and structs can be called.");
                for (int i = 0; i < node->as.call.args.count; i++) check_expr(checker, node->as.call.args.nodes[i]);
                return tc_unknown(checker);
            }
            if (!takes_arguments(callee, node->as.call.args.count)) {
                int least = callee->param_count - callee->optional;
                char takes[48];
                if (callee->variadic) {
                    snprintf(takes, sizeof(takes), "at least %d", least);
                } else if (callee->optional > 0) {
                    snprintf(takes, sizeof(takes), "%d %s %d", least,
                             callee->optional == 1 ? "or" : "to", callee->param_count);
                } else {
                    snprintf(takes, sizeof(takes), "%d", least);
                }
                checker_error(checker, node, "This call passes %d argument%s, but the function "
                              "takes %s.", node->as.call.args.count,
                              node->as.call.args.count == 1 ? "" : "s", takes);
            }
            int limit = node->as.call.args.count < callee->param_count
                ? node->as.call.args.count
                : callee->param_count;
            for (int i = 0; i < node->as.call.args.count; i++) {
                check_value(checker, node->as.call.args.nodes[i],
                            i < limit ? callee->params[i] : NULL, "argument");
            }
            return callee->return_type ? callee->return_type : tc_any(checker);
        }
        case NODE_INDEX: {
            TcType *object = check_expr(checker, node->as.index_expr.object);
            if (node->as.index_expr.field_syntax) {
                return method_value(checker,
                                    check_field_access(checker, node, object,
                                                       node->as.index_expr.index->as.string.value));
            }
            TcType *index = check_expr(checker, node->as.index_expr.index);
            if (object->kind == TC_ANY) return tc_any(checker);
            if (object->kind == TC_ARRAY) {
                if (!type_is_numeric(index)) {
                    char what[200];
                    checker_error(checker, node, "An array index must be a number, but this is %s.",
                                  tc_phrase(index, what, sizeof(what)));
                }
                return object->element ? object->element : tc_unknown(checker);
            }
            if (object->kind == TC_DICT) {
                check_assignable(checker, node, object->key, index, "dict key");
                return object->value ? object->value : tc_unknown(checker);
            }
            if (object->kind == TC_SHAPE || object->kind == TC_STRUCT) {
                if (object->role != SHAPE_DATA && node->as.index_expr.index->type != NODE_STRING) {
                    return tc_any(checker);
                }
                TcField *field =
                    shape_index_field(checker, node, object, node->as.index_expr.index, index);
                if (field) return method_value(checker, field->type);
                return object->role == SHAPE_DATA ? tc_unknown(checker) : tc_any(checker);
            }
            if (object->kind == TC_STRING) {
                if (!type_is_numeric(index)) {
                    char what[200];
                    checker_error(checker, node, "A string index must be a number, but this is %s.",
                                  tc_phrase(index, what, sizeof(what)));
                }
                return tc_string(checker);
            }
            char what[200];
            checker_error(checker, node, "Cannot index %s.", tc_phrase(object, what, sizeof(what)));
            mg_diag_hint("Only arrays, strings and dicts can be indexed.");
            return tc_unknown(checker);
        }
        case NODE_FIELD_GET:
            return method_value(checker, check_field_get(checker, node));
        case NODE_TRY:
            return check_expr(checker, node->as.try_expr.expr);
        case NODE_TRY_BLOCK:
            check_stmt(checker, node);
            return tc_any(checker);
        case NODE_FN_DECL: {
            TcType *fn_type = function_type_from_decl(checker, node);
            check_function_body_with_type(checker, node, fn_type);
            return fn_type;
        }
        default:
            return tc_unknown(checker);
    }
}

/* What a target of an assignment takes. */
typedef struct {
    TcType *expected;       /* the type its value must have, or NULL for any */
    const char *context;    /* that of check_assignable */
    char *name;
    TcType *module;         /* the module in which `name` is new, or NULL */
    int symbol;             /* the index of a variable without a written type,
                               which takes the type of its value, or -1 */
    TcShared shared;
} TcTarget;

static TcTarget check_target(Checker *checker, ASTNode *target) {
    TcType *expected = NULL;
    const char *context = "";
    char *name = NULL;
    TcType *module = NULL;
    int symbol = -1;
    TcShared shared = {0};

    if (target->type == NODE_IDENTIFIER) {
        name = copy_token_text(target->as.identifier.name);
        TcSymbol *sym = name
            ? find_symbol_ns(checker, name, target->as.identifier.is_global)
            : NULL;
        if (!sym) {
            checker_error(checker, target, "Undefined variable '%s'.", name ? name : "");
        } else {
            if (sym->is_const) {
                checker_error(checker, target, "Cannot assign to '%s': it is a constant.", name);
            }
            if (sym->annotated) {
                expected = sym->type;
                context = name;
            } else {
                symbol = (int)(sym - checker->symbols);
            }
        }
    } else if (target->type == NODE_INDEX) {
        TcType *object = check_expr(checker, target->as.index_expr.object);
        TcType *index = check_expr(checker, target->as.index_expr.index);
        shared = (TcShared){target->as.index_expr.object, target->as.index_expr.index, object,
                            index};
        if (object->kind == TC_ARRAY) {
            if (!type_is_numeric(index)) {
                char what[200];
                checker_error(checker, target, "An array index must be a number, but this is %s.",
                              tc_phrase(index, what, sizeof(what)));
            }
            expected = object->element;
            context = "array element";
        } else if (object->kind == TC_DICT) {
            check_assignable(checker, target, object->key, index, "dict key");
            expected = object->value;
            context = "dict value";
        } else if (object->kind == TC_SHAPE && object->role == SHAPE_MODULE) {
            if (target->as.index_expr.index->type == NODE_STRING) {
                module = object;
                name = copy_cstr(target->as.index_expr.index->as.string.value);
            }
        } else if (object->kind == TC_SHAPE) {
            TcField *field =
                shape_index_field(checker, target, object, target->as.index_expr.index, index);
            if (field) {
                expected = field->type;
                context = field->name;
            }
        } else if (object->kind != TC_ANY) {
            char what[200];
            checker_error(checker, target, "Cannot set an index on %s.",
                          tc_phrase(object, what, sizeof(what)));
            mg_diag_hint("Only arrays and dicts can be changed by index.");
        }
    } else if (target->type == NODE_FIELD_GET) {
        TcType *object = check_expr(checker, target->as.field_get.object);
        shared = (TcShared){.object = target->as.field_get.object, .object_type = object};
        name = copy_token_text(target->as.field_get.name);
        if (object->is_library || object->role == SHAPE_MODULE) {
            module = object;
        } else if (object->makes) {
            /* P.area = fn(self) ... end gives the struct another method. */
            TcField *field = find_field(object->makes, name);
            if (!field || (field->type->kind == TC_FUNCTION && field->type->self)) {
                append_field_type(object->makes, name, tc_any(checker));
            }
        } else if (object->kind == TC_STRUCT || object->kind == TC_SHAPE) {
            TcField *field = name ? find_field(object, name) : NULL;
            if (field) {
                expected = field->type;
                context = field->name;
            } else {
                field_error(checker, target, object, name ? name : "");
            }
        } else if (object->kind != TC_ANY && object->kind != TC_DICT) {
            char what[200];
            checker_error(checker, target, "Cannot set a field on %s.",
                          tc_phrase(object, what, sizeof(what)));
            mg_diag_hint("Only structs and dicts have fields.");
        }
    }

    /* A module is a dict that any file can add names to, so a new name is no
       error, and the file can read it from then on. */
    if (module && name) {
        TcField *field = find_field(module, name);
        if (field && !field->open) {
            expected = field->type;
            context = field->name;
            module = NULL;
        }
    }

    return (TcTarget){expected, context, name, module, symbol, shared};
}

/* Sets the target to a value of type `actual`. */
static void set_target(Checker *checker, TcTarget *target, TcType *actual) {
    if (target->module && target->name) {
        append_field_type(target->module, target->name, tc_any(checker))->open = true;
    } else if (target->symbol >= 0) {
        set_variable(checker, &checker->symbols[target->symbol], actual);
    }
    free(target->name);
}

/* Checks assigning the expression `value` to `target`. `value` is NULL for a
   target that gets a later result of a call, which can be anything. */
static void check_assignment(Checker *checker, ASTNode *target, ASTNode *value) {
    TcTarget place = check_target(checker, target);
    checker->shared = place.shared;
    TcType *actual = value ? check_value(checker, value, place.expected, place.context)
                           : tc_any(checker);
    checker->shared = (TcShared){0};
    set_target(checker, &place, actual);
}

/* A variable whose type an assignment changed, and the type that it does not
   have now: the one from before, or the new one. */
typedef struct {
    int symbol;
    TcType *type;
} TcChange;

static void swap_type(Checker *checker, TcChange *change) {
    TcSymbol *symbol = &checker->symbols[change->symbol];
    TcType *type = symbol->type;
    symbol->type = change->type;
    change->type = type;
}

/* Checks a, b = x, y. Every value is computed before the first target is set,
   but the places that a target like a[i] names are found after the targets
   to its left are set. */
static void check_assignments(Checker *checker, NodeList *targets, NodeList *values) {
    int count = targets->count < values->count ? targets->count : values->count;
    TcChange *changes = (TcChange *)mg_xcalloc((size_t)count + 1, sizeof(TcChange));
    int changed = 0;
    for (int i = 0; i < count; i++) {
        TcTarget place = check_target(checker, targets->nodes[i]);
        for (int c = changed - 1; c >= 0; c--) swap_type(checker, &changes[c]);
        TcType *actual = check_value(checker, values->nodes[i], place.expected, place.context);
        for (int c = 0; c < changed; c++) swap_type(checker, &changes[c]);
        if (place.symbol >= 0) {
            changes[changed++] = (TcChange){place.symbol, checker->symbols[place.symbol].type};
        }
        set_target(checker, &place, actual);
    }
    free(changes);
}

/* The struct that `fn Name.method` adds a method to, or NULL when Name is no
   struct that the file declares. */
static TcAlias *method_struct(Checker *checker, ASTNode *method) {
    char *name = copy_token_text(method->as.fn_decl.method_struct);
    TcAlias *alias = find_alias(checker, name);
    free(name);
    return alias && alias->type->kind == TC_STRUCT ? alias : NULL;
}

/* Adds the method that `method` declares, with the type `type`, to its
   struct. */
static void add_method(Checker *checker, ASTNode *method, TcType *type) {
    TcAlias *alias = method_struct(checker, method);
    char *name = copy_token_text(method->as.fn_decl.name);
    if (alias) append_field_type(alias->type, name, type);
    free(name);
}

/* Adds the methods from statement `first` of a block on to the structs of the
   block, as code can call a method above its declaration. Their types are
   known once their declarations are checked. */
static void expect_methods(Checker *checker, NodeList *stmts, int first) {
    for (int i = first; i < stmts->count; i++) {
        ASTNode *stmt = stmts->nodes[i];
        if (stmt->type != NODE_FN_DECL || !stmt->as.fn_decl.is_method) continue;
        TcAlias *alias = method_struct(checker, stmt);
        if (alias && alias->depth == checker->depth) add_method(checker, stmt, tc_any(checker));
    }
}

/* The struct, enum, type or import that a statement declares, or NULL. */
static ASTNode *type_declaration(ASTNode *stmt) {
    if (stmt->type == NODE_EXPORT) stmt = stmt->as.export_stmt.declaration;
    return stmt && (stmt->type == NODE_STRUCT_DECL || stmt->type == NODE_ENUM_DECL ||
                    stmt->type == NODE_TYPE_ALIAS || stmt->type == NODE_IMPORT) ? stmt : NULL;
}

/* The name that an import gives the module: the one after `as`, or that of the
   file. */
static char *import_name(ASTNode *node) {
    if (node->as.import_stmt.has_alias) return copy_token_text(node->as.import_stmt.alias);
    Token path = node->as.import_stmt.path;
    const char *name = path.start + 1;
    const char *end = path.start + path.length - 1;
    for (const char *p = name; p < end; p++) {
        if (*p == '/') name = p + 1;
    }
    const char *dot = end;
    for (const char *p = name; p < end; p++) {
        if (*p == '.') dot = p;
    }
    return copy_token_text((Token){TOKEN_IDENTIFIER, name, (int)(dot - name), path.line});
}

static TcType *module_type(Checker *checker, const Token *path);

/* Gives a name to the type that `declaration` declares. Its content comes
   later, from define_type, so it can hold types whose names come after it, and
   itself. */
static void name_type(Checker *checker, ASTNode *declaration) {
    if (checker->alias_capacity < checker->alias_count + 1) {
        checker->alias_capacity = checker->alias_capacity < 16 ? 16 : checker->alias_capacity * 2;
        checker->aliases = (TcAlias *)mg_xrealloc(checker->aliases,
                                              sizeof(TcAlias) * checker->alias_capacity);
    }
    TcAlias alias = {.declaration = declaration, .depth = checker->depth};
    if (declaration->type == NODE_STRUCT_DECL) {
        alias.name = copy_token_text(declaration->as.struct_decl.name);
        alias.type = tc_new(checker, TC_STRUCT);
        alias.type->name = copy_cstr(alias.name);
    } else if (declaration->type == NODE_ENUM_DECL) {
        /* Its members are numbers. */
        alias.name = copy_token_text(declaration->as.enum_decl.name);
        alias.type = tc_number(checker);
        alias.type->name = copy_cstr(alias.name);
    } else if (declaration->type == NODE_IMPORT) {
        alias.name = import_name(declaration);
        alias.type = module_type(checker, &declaration->as.import_stmt.path);
    } else {
        alias.name = copy_token_text(declaration->as.type_alias.name);
        if (declaration->as.type_alias.type->kind != MG_TYPE_NAME) alias.type = tc_any(checker);
    }
    alias.hides = checker->depth > 0 && declaration->type != NODE_IMPORT &&
                  find_alias(checker, alias.name);
    alias.state = alias.hides ? NAME_EITHER : NAME_KNOWN;
    checker->aliases[checker->alias_count++] = alias;
}

/* The type of this file that `type A = B` gives another name to, or NULL. */
static TcAlias *next_name(Checker *checker, TcAlias *alias) {
    MgTypeRef *ref = alias->declaration->as.type_alias.type;
    if (ref->as.name.module.start) return NULL;
    char *name = copy_token_text(ref->as.name.name);
    TcAlias *next = find_alias(checker, name);
    free(name);
    return next;
}

/* Finds the type of `type A = B`, where B can be a name of the same kind. */
static void follow_name(Checker *checker, TcAlias *alias) {
    TcType *type = NULL;
    TcAlias *at = alias;
    for (int steps = 0; !type; steps++) {
        TcAlias *next = next_name(checker, at);
        if (!next || next->type || next->state == NAME_EITHER) {
            type = resolve_named_type(checker, at->declaration->as.type_alias.type);
        } else if (steps > checker->alias_count) {
            type = tc_any(checker);     /* type A = B and type B = A */
        } else {
            at = next;
        }
    }
    for (; alias && !alias->type; alias = next_name(checker, alias)) alias->type = type;
}

/* Fills in the type that `declaration` declares. */
static void define_type(Checker *checker, ASTNode *declaration, TcType *type) {
    if (declaration->type == NODE_ENUM_DECL || declaration->type == NODE_IMPORT) return;
    if (declaration->type == NODE_TYPE_ALIAS) {
        if (declaration->as.type_alias.type->kind == MG_TYPE_NAME) return;
        TcType *content = convert_type_ref(checker, declaration->as.type_alias.type);
        /* Messages name a data shape by its alias, as they name a struct. */
        if (content->kind == TC_SHAPE) {
            content->name = copy_token_text(declaration->as.type_alias.name);
        }
        TcType empty = *type;
        *type = *content;
        *content = empty;
        return;
    }
    type->field_count = declaration->as.struct_decl.field_count;
    type->fields = (TcField *)mg_xcalloc((size_t)type->field_count + 1, sizeof(TcField));
    for (int i = 0; i < type->field_count; i++) {
        Param *field = &declaration->as.struct_decl.fields[i];
        type->fields[i].name = copy_token_text(field->name);
        type->fields[i].type = convert_param_type(checker, field);
    }
}

/* Declares the types of a block before the code in it is checked, so that they
   and the code can name any of them. A name that hides a type outside the
   block does so from its own statement on. A type declared above that can mean
   either of the two by it, so there the name counts as any. */
static void declare_types(Checker *checker, NodeList *stmts) {
    int first = checker->alias_count;
    for (int i = 0; i < stmts->count; i++) {
        ASTNode *declaration = type_declaration(stmts->nodes[i]);
        if (declaration) name_type(checker, declaration);
    }
    for (int i = first; i < checker->alias_count; i++) {
        checker->aliases[i].state = NAME_KNOWN;
        if (!checker->aliases[i].type) follow_name(checker, &checker->aliases[i]);
        define_type(checker, checker->aliases[i].declaration, checker->aliases[i].type);
    }
    for (int i = first; i < checker->alias_count; i++) {
        if (checker->aliases[i].hides) checker->aliases[i].state = NAME_LATER;
    }
}

/* Declares the function that creates a struct. */
static void declare_constructor(Checker *checker, TcAlias *alias) {
    if (alias->declaration->type != NODE_STRUCT_DECL) return;
    TcType *type = alias->type;
    int count = alias->declaration->as.struct_decl.field_count;
    TcType **params = (TcType **)mg_xcalloc((size_t)count + 1, sizeof(TcType *));
    for (int i = 0; i < count; i++) params[i] = type->fields[i].type;
    TcType *constructor = tc_function(checker, params, count, type, false);
    constructor->makes = type;
    add_symbol(checker, type->name, constructor, true, true);
}

/* From the struct or type statement `node` of a block on, its name hides an
   outer one, and the code can create the struct. */
static void reach_type(Checker *checker, ASTNode *node) {
    int i = checker->alias_count - 1;
    while (i >= 0 && checker->aliases[i].declaration != node) i--;
    if (i < 0) return;
    checker->aliases[i].state = NAME_KNOWN;
    declare_constructor(checker, &checker->aliases[i]);
}

static void check_block(Checker *checker, ASTNode *node) {
    if (!node || node->type != NODE_BLOCK) return;
    NodeList *stmts = &node->as.block.stmts;
    if (checker->depth > 0) {
        declare_types(checker, stmts);
        expect_methods(checker, stmts, 0);
    }
    for (int i = 0; i < stmts->count; i++) {
        check_stmt(checker, stmts->nodes[i]);
        if (checker->depth > 0 && stmts->nodes[i]->type == NODE_STRUCT_DECL) {
            expect_methods(checker, stmts, i + 1);
        }
    }
}

static void check_function_body_with_type(Checker *checker, ASTNode *node,
                                          TcType *fn_type) {
    begin_scope(checker);
    checker->function++;
    for (int i = 0; i < node->as.fn_decl.param_count; i++) {
        Param *param = &node->as.fn_decl.params[i];
        add_variable(checker, param->name, convert_param_type(checker, param),
                     param->type != NULL, false, false);
    }
    TcType *previous_return = checker->current_return;
    checker->current_return = fn_type && fn_type->kind == TC_FUNCTION
        ? fn_type->return_type
        : (node->as.fn_decl.return_type ? convert_type_ref(checker, node->as.fn_decl.return_type) : NULL);
    check_block(checker, node->as.fn_decl.body);
    checker->current_return = previous_return;
    checker->function--;
    end_scope(checker);
}

/* An enum is a constant dict from member names to numbers. The compiler
   checks the member names themselves, in every mode. */
static void declare_enum(Checker *checker, ASTNode *node) {
    char *name = copy_token_text(node->as.enum_decl.name);
    TcType *type = tc_new(checker, TC_DICT);
    type->key = tc_string(checker);
    type->value = tc_number(checker);
    add_symbol(checker, name ? name : "", type, true, true);
    free(name);
}

/* Name number `i` of a let or const, and its written type or NULL. */
static Token declared_name(ASTNode *node, int i) {
    return i == 0 ? node->as.var_decl.name : node->as.var_decl.extra_names[i - 1];
}

static MgTypeRef *declared_type(ASTNode *node, int i) {
    if (i == 0) return node->as.var_decl.type_annotation;
    return node->as.var_decl.extra_type_annotations
        ? node->as.var_decl.extra_type_annotations[i - 1] : NULL;
}

/* The written return type is that of the first value. A function that fails
   returns null and an error, whatever that type is. */
static void check_return(Checker *checker, ASTNode *node) {
    TcType *wanted = checker->current_return;
    NodeList *values = &node->as.return_stmt.values;
    if (values->count == 0) {
        check_assignable(checker, node, wanted, tc_null(checker), "return");
        return;
    }
    ASTNode *first = values->nodes[0];
    int next = 1;
    if (first->type == NODE_ARRAY_LITERAL || first->type == NODE_DICT_LITERAL) {
        check_value(checker, first, wanted, "return");
    } else {
        TcType *actual = check_expr(checker, first);
        bool fails = false;
        if (actual->kind == TC_NULL && values->count > 1) {
            TcType *error = check_expr(checker, values->nodes[next++]);
            fails = types_compatible(tc_error(checker), error) || error->kind == TC_UNKNOWN;
        }
        if (!fails) check_assignable(checker, first, wanted, actual, "return");
    }
    for (; next < values->count; next++) check_expr(checker, values->nodes[next]);
}

static void check_stmt(Checker *checker, ASTNode *node) {
    if (!node) return;
    if (node->start) checker->places[checker->depth] = node->start;
    switch (node->type) {
        case NODE_BLOCK:
            begin_scope(checker);
            check_block(checker, node);
            end_scope(checker);
            break;
        case NODE_DIRECTIVE:
            break;
        /* Those of the top level are known from the start of the file. */
        case NODE_TYPE_ALIAS:
        case NODE_STRUCT_DECL:
            if (checker->depth > 0) reach_type(checker, node);
            break;
        case NODE_EXTERN_DECL:
            if (checker->depth > 0) collect_declaration(checker, node);
            break;
        case NODE_ENUM_DECL:
            if (checker->depth > 0) reach_type(checker, node);
            declare_enum(checker, node);
            break;
        case NODE_IMPORT: {
            char *name = import_name(node);
            add_symbol(checker, name, module_type(checker, &node->as.import_stmt.path), false,
                       false);
            free(name);
            break;
        }
        case NODE_LET:
        case NODE_CONST: {
            if (node->as.var_decl.initializer &&
                node->as.var_decl.initializer->type == NODE_VALUE_LIST) {
                /* let a, b = x, y: each name is checked against its own value,
                   and the values cannot use the new names. */
                NodeList *items = &node->as.var_decl.initializer->as.value_list.items;
                int count = node->as.var_decl.name_count < items->count
                    ? node->as.var_decl.name_count : items->count;
                TcType **types = (TcType **)mg_xcalloc((size_t)count + 1, sizeof(TcType *));
                for (int i = 0; i < count; i++) {
                    MgTypeRef *ref = declared_type(node, i);
                    types[i] = ref ? convert_type_ref(checker, ref) : NULL;
                    TcType *actual =
                        check_value(checker, items->nodes[i], types[i], "initializer");
                    if (!types[i]) types[i] = actual;
                }
                for (int i = 0; i < count; i++) {
                    add_variable(checker, declared_name(node, i), types[i],
                                 declared_type(node, i) != NULL, node->type == NODE_CONST,
                                 node->as.var_decl.is_global);
                }
                free(types);
                break;
            }
            TcType *decl_type = node->as.var_decl.type_annotation
                ? convert_type_ref(checker, node->as.var_decl.type_annotation)
                : NULL;
            TcType *actual;
            if (node->as.var_decl.initializer) {
                actual = check_value(checker, node->as.var_decl.initializer, decl_type,
                                     "initializer");
            } else {
                /* It is null until it gets its first value, whatever its type. */
                actual = tc_null(checker);
            }
            if (!decl_type) decl_type = actual;
            for (int i = 0; i < node->as.var_decl.name_count; i++) {
                MgTypeRef *ref = declared_type(node, i);
                /* The later results of a call can be anything. */
                TcType *type = i == 0 ? decl_type : convert_type_ref(checker, ref);
                add_variable(checker, declared_name(node, i), type, ref != NULL,
                             node->type == NODE_CONST, node->as.var_decl.is_global);
            }
            break;
        }
        case NODE_ASSIGN:
            check_assignment(checker, node->as.assign.target, node->as.assign.value);
            break;
        case NODE_MULTI_ASSIGN: {
            /* One value per target, or one value (a call's first result)
               for the first target and unknown types for the rest. */
            ASTNode *values = node->as.multi_assign.values;
            NodeList *targets = &node->as.multi_assign.targets;
            if (values->type == NODE_VALUE_LIST) {
                check_assignments(checker, targets, &values->as.value_list.items);
            } else {
                check_assignment(checker, targets->nodes[0], values);
                for (int i = 1; i < targets->count; i++) {
                    check_assignment(checker, targets->nodes[i], NULL);
                }
            }
            break;
        }
        case NODE_FIELD_SET: {
            ASTNode fake;
            memset(&fake, 0, sizeof(fake));
            fake.type = NODE_FIELD_GET;
            fake.line = node->line;
            fake.start = node->start;
            fake.length = node->length;
            fake.as.field_get.object = node->as.field_set.object;
            fake.as.field_get.name = node->as.field_set.name;
            check_assignment(checker, &fake, node->as.field_set.value);
            break;
        }
        case NODE_EXPRESSION_STMT: {
            /* Assignments are statements wrapped like expressions. */
            ASTNode *expr = node->as.expr_stmt.expr;
            if (expr->type == NODE_ASSIGN || expr->type == NODE_FIELD_SET ||
                expr->type == NODE_MULTI_ASSIGN) {
                check_stmt(checker, expr);
            } else {
                check_expr(checker, expr);
            }
            break;
        }
        case NODE_IF:
            for (; node && node->type == NODE_IF; node = node->as.if_stmt.else_branch) {
                check_expr(checker, node->as.if_stmt.condition);
                check_stmt(checker, node->as.if_stmt.then_branch);
            }
            check_stmt(checker, node);
            break;
        case NODE_LOOP:
            if (node->as.loop_stmt.condition) check_expr(checker, node->as.loop_stmt.condition);
            check_stmt(checker, node->as.loop_stmt.body);
            break;
        case NODE_FOR_RANGE:
            check_expr(checker, node->as.for_range.start);
            check_expr(checker, node->as.for_range.end);
            if (node->as.for_range.step) {
                TcType *step = check_expr(checker, node->as.for_range.step);
                if (!type_is_numeric(step) && step->kind != TC_UNKNOWN) {
                    char what[200];
                    checker_error(checker, node->as.for_range.step,
                                  "A range step must be a number, but this is %s.",
                                  tc_phrase(step, what, sizeof(what)));
                }
            }
            begin_scope(checker);
            add_variable(checker, node->as.for_range.var, tc_number(checker), false, false, false);
            check_stmt(checker, node->as.for_range.body);
            end_scope(checker);
            break;
        case NODE_FOR_IN:
            check_expr(checker, node->as.for_in.iterable);
            begin_scope(checker);
            add_variable(checker, node->as.for_in.var, tc_any(checker), false, false, false);
            if (node->as.for_in.has_var2) {
                add_variable(checker, node->as.for_in.var2, tc_any(checker), false, false, false);
            }
            check_stmt(checker, node->as.for_in.body);
            end_scope(checker);
            break;
        case NODE_RETURN:
            check_return(checker, node);
            break;
        case NODE_TRY_CATCH:
            check_stmt(checker, node->as.try_catch.body);
            begin_scope(checker);
            add_variable(checker, node->as.try_catch.err_name, tc_any(checker), false, false,
                         false);
            check_stmt(checker, node->as.try_catch.catch_body);
            end_scope(checker);
            break;
        case NODE_TRY_BLOCK:
            check_stmt(checker, node->as.try_block.body);
            break;
        case NODE_DEFER:
            check_expr(checker, node->as.defer_stmt.call);
            break;
        case NODE_FN_DECL: {
            TcType *fn_type = function_type_from_decl(checker, node);
            if (node->as.fn_decl.is_method) {
                add_method(checker, node, fn_type);
            } else if (node->as.fn_decl.name.length > 0) {
                /* Only a function of the top level is a constant. */
                add_variable(checker, node->as.fn_decl.name, fn_type, false,
                             checker->depth == 0, false);
            }
            check_function_body_with_type(checker, node, fn_type);
            break;
        }
        case NODE_EXPORT:
            check_stmt(checker, node->as.export_stmt.declaration);
            break;
        case NODE_BREAK:
        case NODE_CONTINUE:
            break;
        default:
            check_expr(checker, node);
            break;
    }
}

static TcType *register_builtin_fn(Checker *checker, const char *name, TcType *return_type,
                                   int arity, bool variadic) {
    TcType **params = NULL;
    if (arity > 0) {
        params = (TcType **)mg_xcalloc((size_t)arity, sizeof(TcType *));
        for (int i = 0; i < arity; i++) params[i] = tc_any(checker);
    }
    TcType *type = tc_function(checker, params, arity, return_type, variadic);
    add_symbol_ns(checker, name, type, true, true, true);
    return type;
}

static void register_builtins_for_checker(Checker *checker) {
    register_builtin_fn(checker, "print", tc_null(checker), 0, true);
    register_builtin_fn(checker, "len", tc_number(checker), 1, false);
    register_builtin_fn(checker, "push", tc_null(checker), 2, false);
    register_builtin_fn(checker, "type", tc_string(checker), 1, false);
    register_builtin_fn(checker, "tostring", tc_string(checker), 1, false);
    register_builtin_fn(checker, "tonumber", tc_any(checker), 1, false);
    register_builtin_fn(checker, "assert", tc_null(checker), 1, true);
    register_builtin_fn(checker, "error", tc_any(checker), 0, true);
    register_builtin_fn(checker, "input", tc_string(checker), 0, true);
    /* The hint is optional. */
    register_builtin_fn(checker, "Err", tc_any(checker), 3, false)->optional = 1;
    register_builtin_fn(checker, "Error", tc_any(checker), 3, false)->optional = 1;
    register_builtin_fn(checker, "__ffi_bind", tc_any(checker), 2, false);
    /* The parser calls it for every value in _"text {value}". */
    register_builtin_fn(checker, "__builtin_tostring", tc_string(checker), 1, false);

    const char *modules[] = {
        "math", "bit", "string", "array", "dict", "io", "fs", "path", "os",
        "process", "task", "vm", "coroutine"
    };
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
        TcType *library = tc_any(checker);
        library->name = copy_cstr(modules[i]);
        library->is_library = true;
        add_symbol_ns(checker, modules[i], library, true, true, true);
    }
}

static TcType *convert_param_type(Checker *checker, Param *param) {
    return param->type ? convert_type_ref(checker, param->type) : tc_any(checker);
}

/* Declares a function of the top level, or an extern. */
static void collect_declaration(Checker *checker, ASTNode *node) {
    if (node->type == NODE_EXPORT) node = node->as.export_stmt.declaration;
    if (!node) return;
    if (node->type == NODE_FN_DECL) {
        char *name = copy_token_text(node->as.fn_decl.name);
        TcType *fn_type = function_type_from_decl(checker, node);
        if (node->as.fn_decl.is_method) {
            add_method(checker, node, fn_type);
        } else if (name && name[0] != '\0') {
            add_symbol(checker, name, fn_type, node->as.fn_decl.return_type != NULL, true);
        }
        free(name);
        return;
    }
    if (node->type == NODE_EXTERN_DECL) {
        char *name = copy_token_text(node->as.extern_decl.name);
        if (node->as.extern_decl.is_function) {
            TcType **params = NULL;
            if (node->as.extern_decl.param_count > 0) {
                params = (TcType **)mg_xcalloc((size_t)node->as.extern_decl.param_count, sizeof(TcType *));
                for (int i = 0; i < node->as.extern_decl.param_count; i++) {
                    params[i] = convert_param_type(checker, &node->as.extern_decl.params[i]);
                }
            }
            add_symbol_ns(checker, name ? name : "",
                          tc_function(checker, params, node->as.extern_decl.param_count,
                                      convert_type_ref(checker, node->as.extern_decl.type), false),
                          true, true, true);
        } else {
            add_symbol_ns(checker, name ? name : "",
                          convert_type_ref(checker, node->as.extern_decl.type),
                          true, true, true);
        }
        free(name);
    }
}

/* Declares what every place in a file knows: its types, functions, methods and
   externs. */
static void collect_declarations(Checker *checker, ASTNode *file) {
    if (file->type != NODE_BLOCK) return;
    NodeList *stmts = &file->as.block.stmts;
    declare_types(checker, stmts);
    for (int i = 0; i < checker->alias_count; i++) {
        declare_constructor(checker, &checker->aliases[i]);
    }
    for (int i = 0; i < stmts->count; i++) collect_declaration(checker, stmts->nodes[i]);
}

static bool scan_directive(ASTNode *node, MgDirectiveKind kind) {
    if (!node) return false;
    if (node->type == NODE_DIRECTIVE && node->as.directive.kind == kind) return true;
    if (node->type == NODE_BLOCK) {
        for (int i = 0; i < node->as.block.stmts.count; i++) {
            if (scan_directive(node->as.block.stmts.nodes[i], kind)) return true;
        }
    }
    return false;
}

bool mg_ast_has_nocheck(ASTNode *ast) {
    return scan_directive(ast, MG_DIRECTIVE_NOCHECK);
}

bool mg_ast_has_strict(ASTNode *ast) {
    return scan_directive(ast, MG_DIRECTIVE_STRICT);
}

/* Adds what `export <declaration>` exports to the type of the module, with
   the types that `file`, the checker of the module's own file, found. */
static void add_exports(Checker *checker, Checker *file, TcType *module, ASTNode *declaration) {
    for (int i = 0; i < file->alias_count; i++) {
        TcAlias *alias = &file->aliases[i];
        if (alias->declaration != declaration || declaration->type == NODE_IMPORT) continue;
        module->types = (TcField *)mg_xrealloc(
            module->types, sizeof(TcField) * (size_t)(module->type_count + 1));
        module->types[module->type_count++] =
            (TcField){.name = copy_cstr(alias->name), .type = alias->type};
    }
    if (declaration->type == NODE_ENUM_DECL) {
        TcType *type = tc_new(checker, TC_SHAPE);
        type->role = SHAPE_ENUM;
        type->name = copy_token_text(declaration->as.enum_decl.name);
        for (int i = 0; i < declaration->as.enum_decl.variant_count; i++) {
            char *member = copy_token_text(declaration->as.enum_decl.variants[i]);
            append_field_type(type, member, tc_number(checker));
            free(member);
        }
        append_field_type(module, type->name, type);
        return;
    }
    if (declaration->type != NODE_LET && declaration->type != NODE_CONST &&
        declaration->type != NODE_STRUCT_DECL && declaration->type != NODE_FN_DECL) {
        return;
    }
    if (declaration->type == NODE_FN_DECL && declaration->as.fn_decl.is_method) return;
    bool is_variable = declaration->type == NODE_LET || declaration->type == NODE_CONST;
    int count = is_variable ? declaration->as.var_decl.name_count : 1;
    for (int i = 0; i < count; i++) {
        Token token = declaration->type == NODE_STRUCT_DECL ? declaration->as.struct_decl.name
                    : declaration->type == NODE_FN_DECL     ? declaration->as.fn_decl.name
                    : i == 0                                ? declaration->as.var_decl.name
                                                            : declaration->as.var_decl.extra_names[i - 1];
        char *name = copy_token_text(token);
        TcSymbol *symbol = find_symbol(file, name);
        /* A `let` without a written type can hold something else by the time
           it is read. */
        bool known = symbol && (declaration->type != NODE_LET || symbol->annotated);
        TcField *field = append_field_type(module, name, known ? symbol->type : tc_any(checker));
        field->open = is_variable && !(symbol && symbol->annotated);
        free(name);
    }
}

/* What the module at `path` exports, or any when it cannot be read. The
   import statement reports that when it is compiled. */
static TcType *read_module_type(Checker *checker, const Token *path) {
    char name[4096];
    char *source = checker->vm
        ? mg_read_module(checker->vm, checker->file, path, name, sizeof(name)) : NULL;
    if (!source) return tc_any(checker);
    size_t length = strlen(name);
    if (length > 2 && strcmp(name + length - 2, ".h") == 0) {
        free(source);
        return tc_any(checker);
    }

    int errors = mg_diag_count();
    MgDiagSource frame;
    mg_diag_begin(&frame, source, name);
    bool failed = false;
    ASTNode *ast = parse(source, &failed);
    TcType *type = NULL;
    if (!failed && ast && ast->type == NODE_BLOCK) {
        type = tc_new(checker, TC_SHAPE);
        type->role = SHAPE_MODULE;
        type->name = copy_token_text((Token){TOKEN_STRING, path->start + 1, path->length - 2, 0});
        Checker file;
        memset(&file, 0, sizeof(file));
        file.quiet = true;
        file.exports_only = true;
        open_place(&file);
        register_builtins_for_checker(&file);
        collect_declarations(&file, ast);
        for (int i = 0; i < ast->as.block.stmts.count; i++) {
            ASTNode *stmt = ast->as.block.stmts.nodes[i];
            ASTNode *declaration =
                stmt->type == NODE_EXPORT ? stmt->as.export_stmt.declaration : stmt;
            if (declaration->type == NODE_LET || declaration->type == NODE_CONST ||
                declaration->type == NODE_ENUM_DECL || declaration->type == NODE_IMPORT) {
                check_stmt(&file, declaration);
            }
            if (stmt->type == NODE_EXPORT) add_exports(checker, &file, type, declaration);
        }
        for (int i = 0; i < file.symbol_count; i++) {
            if (file.symbols[i].is_global || find_field(type, file.symbols[i].name)) continue;
            type->private_names = (char **)mg_xrealloc(
                type->private_names, sizeof(char *) * (size_t)(type->private_count + 1));
            type->private_names[type->private_count++] = copy_cstr(file.symbols[i].name);
        }
        /* The types of the exports refer to those of the file. */
        for (int i = 0; i < file.type_count; i++) keep_type(checker, file.types[i]);
        file.type_count = 0;
        checker_free(&file);
    }
    ast_free(ast);
    mg_diag_end(&frame);
    mg_diag_forget(errors);
    free(source);
    return type ? type : tc_any(checker);
}

static TcField *copy_fields(const TcField *fields, int count) {
    TcField *copy = (TcField *)mg_xcalloc((size_t)count + 1, sizeof(TcField));
    for (int i = 0; i < count; i++) {
        copy[i] = fields[i];
        copy[i].name = copy_cstr(fields[i].name);
    }
    return copy;
}

/* The type of the module that the import statement with `path` gives. The file
   is read once. Every pass gets a type of its own, since setting a new name in
   a module adds a field to it. */
static TcType *module_type(Checker *checker, const Token *path) {
    TcType *type = NULL;
    for (int i = 0; i < checker->import_count && !type; i++) {
        if (checker->imports[i].path == path->start) type = checker->imports[i].type;
    }
    if (!type) {
        type = read_module_type(checker, path);
        checker->imports = (TcImport *)mg_xrealloc(
            checker->imports, sizeof(TcImport) * (size_t)(checker->import_count + 1));
        checker->imports[checker->import_count++] = (TcImport){path->start, type};
    }
    if (type->kind != TC_SHAPE) return type;
    TcType *copy = tc_new(checker, TC_SHAPE);
    copy->role = type->role;
    copy->name = copy_cstr(type->name);
    copy->fields = copy_fields(type->fields, type->field_count);
    copy->field_count = type->field_count;
    copy->types = copy_fields(type->types, type->type_count);
    copy->type_count = type->type_count;
    copy->private_names = (char **)mg_xcalloc((size_t)type->private_count + 1, sizeof(char *));
    copy->private_count = type->private_count;
    for (int i = 0; i < type->private_count; i++) {
        copy->private_names[i] = copy_cstr(type->private_names[i]);
    }
    return copy;
}

/* Goes over the file once. */
static void check_file(Checker *checker, ASTNode *ast) {
    forget_names(checker);
    checker->errors = 0;
    checker->found = false;
    checker->next_variable = 0;
    open_place(checker);
    register_builtins_for_checker(checker);
    collect_declarations(checker, ast);
    check_block(checker, ast);
    checker->passes++;
}

/* What a variable can hold depends on every assignment to it, also on those
   below. So the file is gone over without a report until that is known, which
   is mostly at once, and then again only to report errors. */
static bool typecheck(VM *vm, ASTNode *ast, const char *name) {
    Checker checker;
    memset(&checker, 0, sizeof(checker));
    checker.vm = vm;
    checker.file = name;
    checker.quiet = true;
    do {
        check_file(&checker, ast);
    } while (checker.found);
    if (checker.errors > 0) {
        checker.quiet = false;
        check_file(&checker, ast);
    }
    bool ok = checker.errors == 0;
    checker_free(&checker);
    return ok;
}

bool mg_typecheck_ast(ASTNode *ast, bool force_check) {
    if (!ast || mg_ast_has_nocheck(ast)) return true;
    if (!force_check && !mg_ast_has_strict(ast)) return true;
    return typecheck(NULL, ast, NULL);
}

bool mg_typecheck_file(VM *vm, ASTNode *ast, const char *name) {
    if (!ast || mg_ast_has_nocheck(ast) || !mg_ast_has_strict(ast)) return true;
    return typecheck(vm, ast, name);
}
