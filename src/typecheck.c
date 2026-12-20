/* ========================================================================
 * The optional static type checker. Compiling a script, or a module it
 * imports, runs it when the file has a !strict directive; !nocheck turns
 * it off. It infers types from literals and annotations and reports values
 * that cannot match an annotated variable, parameter, return value or
 * field. It only reports errors: the bytecode is the same either way.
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
    TC_STRUCT
} TcKind;

typedef struct TcType TcType;

typedef struct {
    char *name;
    TcType *type;
} TcField;

struct TcType {
    TcKind kind;
    char *name;
    TcType *element;
    TcType *key;
    TcType *value;
    TcType **params;
    int param_count;
    bool variadic;
    TcType *return_type;
    TcField *fields;
    int field_count;
};

typedef struct {
    char *name;
    TcType *type;
    bool annotated;
    bool is_const;
    bool is_global;
    int depth;
} TcSymbol;

typedef struct {
    char *name;
    TcType *type;
} TcAlias;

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
    int errors;
    TcType *current_return;
} Checker;

static char *copy_token_text(Token token) {
    char *out = (char *)malloc((size_t)token.length + 1);
    if (!out) return NULL;
    memcpy(out, token.start, (size_t)token.length);
    out[token.length] = '\0';
    return out;
}

static char *copy_cstr(const char *text) {
    size_t len = strlen(text);
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, text, len + 1);
    return out;
}

/* A type error about `at`, which may be NULL. */
static void checker_error(Checker *checker, ASTNode *at, const char *format, ...) {
    checker->errors++;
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

static TcType *tc_new(Checker *checker, TcKind kind) {
    TcType *type = (TcType *)calloc(1, sizeof(TcType));
    if (!type) {
        mg_fatal("Out of memory allocating checker type.");
    }
    type->kind = kind;
    if (checker->type_capacity < checker->type_count + 1) {
        checker->type_capacity = checker->type_capacity < 32 ? 32 : checker->type_capacity * 2;
        checker->types = (TcType **)mg_xrealloc(checker->types,
                                            sizeof(TcType *) * checker->type_capacity);
    }
    checker->types[checker->type_count++] = type;
    return type;
}

static TcType *tc_named_primitive(Checker *checker, const char *name) {
    if (strcmp(name, "any") == 0) return tc_new(checker, TC_ANY);
    if (strcmp(name, "unknown") == 0) return tc_new(checker, TC_UNKNOWN);
    if (strcmp(name, "null") == 0) return tc_new(checker, TC_NULL);
    if (strcmp(name, "bool") == 0) return tc_new(checker, TC_BOOL);
    if (strcmp(name, "number") == 0) return tc_new(checker, TC_NUMBER);
    if (strcmp(name, "string") == 0) return tc_new(checker, TC_STRING);
    TcType *type = tc_new(checker, TC_STRUCT);
    type->name = copy_cstr(name);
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

static const char *tc_type_name(TcType *type) {
    if (!type) return "unknown";
    switch (type->kind) {
        case TC_ANY: return "any";
        case TC_UNKNOWN: return "unknown";
        case TC_NULL: return "null";
        case TC_BOOL: return "bool";
        case TC_NUMBER: return "number";
        case TC_STRING: return "string";
        case TC_ARRAY: return "array";
        case TC_DICT: return "dict";
        case TC_FUNCTION: return "function";
        case TC_SHAPE: return "data shape";
        case TC_STRUCT: return type->name ? type->name : "struct";
    }
    return "unknown";
}

/* A type as messages write it: "number", "[string]", "&<string, number>",
   "fn(number): string", or the name of a struct or of a data shape alias. */
static void tc_type_text(TcType *type, char *out, size_t size) {
    if (size == 0) return;
    out[0] = '\0';
    if (!type) {
        snprintf(out, size, "unknown");
        return;
    }
    char a[96], b[96];
    switch (type->kind) {
        case TC_ARRAY:
            if (type->element && type->element->kind != TC_UNKNOWN &&
                type->element->kind != TC_ANY) {
                tc_type_text(type->element, a, sizeof(a));
                snprintf(out, size, "[%s]", a);
            } else {
                snprintf(out, size, "array");
            }
            return;
        case TC_DICT:
            if (type->key && type->value && type->value->kind != TC_UNKNOWN &&
                type->value->kind != TC_ANY) {
                tc_type_text(type->key, a, sizeof(a));
                tc_type_text(type->value, b, sizeof(b));
                snprintf(out, size, "&<%s, %s>", a, b);
            } else {
                snprintf(out, size, "dict");
            }
            return;
        case TC_FUNCTION: {
            size_t used = (size_t)snprintf(out, size, "fn(");
            for (int i = 0; i < type->param_count && used < size; i++) {
                tc_type_text(type->params[i], a, sizeof(a));
                used += (size_t)snprintf(out + used, size - used, "%s%s", i ? ", " : "", a);
            }
            if (used < size) {
                tc_type_text(type->return_type, a, sizeof(a));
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
                tc_type_text(type->fields[i].type, a, sizeof(a));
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

/* A type with an article for sentences: "a number", "an array", "null",
   or the written form of a composite type. */
static const char *tc_phrase(TcType *type, char *out, size_t size) {
    char text[160];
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
    MgNameList names;
    mg_names_begin(&names);
    for (int i = 0; i < object->field_count; i++) {
        const char *field = object->fields[i].name;
        if (field) mg_names_add(&names, field, (int)strlen(field));
    }
    char hint[192];
    if (mg_names_hint(&names, "field", "fields", hint, sizeof(hint))) mg_diag_hint("%s", hint);
}

/* Suggests the field of `object` closest to `name`, or else lists its
   fields, as a hint. */
static void hint_field(TcType *object, const char *name) {
    if (!object || (object->kind != TC_STRUCT && object->kind != TC_SHAPE)) return;
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name, (int)strlen(name));
    for (int i = 0; i < object->field_count; i++) {
        mg_suggest_offer(&suggestion, object->fields[i].name, (int)strlen(object->fields[i].name));
    }
    if (suggestion.best) {
        mg_diag_hint("The closest field is '%.*s'.", suggestion.best_length, suggestion.best);
    } else {
        hint_field_list(object);
    }
}

/* The error for field `name`, which `object`, a struct or a data shape,
   does not declare. */
static void field_error(Checker *checker, ASTNode *at, TcType *object, const char *name) {
    char text[160];
    tc_type_text(object, text, sizeof(text));
    checker_error(checker, at, "%s has no field '%s'.", text, name);
    if (object->kind == TC_STRUCT || object->name) {
        mg_diag_label("not a field of %s", text);
    } else {
        mg_diag_label("not declared");
    }
    hint_field(object, name);
}

static void checker_free(Checker *checker) {
    for (int i = 0; i < checker->symbol_count; i++) free(checker->symbols[i].name);
    free(checker->symbols);
    for (int i = 0; i < checker->alias_count; i++) free(checker->aliases[i].name);
    free(checker->aliases);
    for (int i = 0; i < checker->type_count; i++) {
        TcType *type = checker->types[i];
        free(type->name);
        for (int f = 0; f < type->field_count; f++) free(type->fields[f].name);
        free(type->fields);
        free(type->params);
        free(type);
    }
    free(checker->types);
}

static TcAlias *find_alias(Checker *checker, const char *name) {
    for (int i = checker->alias_count - 1; i >= 0; i--) {
        if (strcmp(checker->aliases[i].name, name) == 0) return &checker->aliases[i];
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

static void add_alias(Checker *checker, const char *name, TcType *type) {
    TcAlias *alias = find_alias(checker, name);
    if (alias) {
        alias->type = type;
        return;
    }
    if (checker->alias_capacity < checker->alias_count + 1) {
        checker->alias_capacity = checker->alias_capacity < 16 ? 16 : checker->alias_capacity * 2;
        checker->aliases = (TcAlias *)mg_xrealloc(checker->aliases,
                                              sizeof(TcAlias) * checker->alias_capacity);
    }
    checker->aliases[checker->alias_count].name = copy_cstr(name);
    checker->aliases[checker->alias_count].type = type;
    checker->alias_count++;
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
    return sym;
}

static TcSymbol *add_symbol(Checker *checker, const char *name, TcType *type,
                            bool annotated, bool is_const) {
    return add_symbol_ns(checker, name, type, annotated, is_const, false);
}

static void begin_scope(Checker *checker) {
    checker->depth++;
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
    checker->depth--;
}

static TcType *convert_type_ref(Checker *checker, MgTypeRef *ref);

static TcType *resolve_named_type(Checker *checker, Token token) {
    char *name = copy_token_text(token);
    if (!name) return tc_unknown(checker);
    TcAlias *alias = find_alias(checker, name);
    if (alias) {
        free(name);
        return alias->type;
    }
    TcSymbol *sym = find_symbol(checker, name);
    if (sym && sym->type && sym->type->kind == TC_STRUCT) {
        free(name);
        return sym->type;
    }
    TcType *type = tc_named_primitive(checker, name);
    free(name);
    return type;
}

static TcType *convert_type_ref(Checker *checker, MgTypeRef *ref) {
    if (!ref) return tc_any(checker);
    switch (ref->kind) {
        case MG_TYPE_NAME:
            return resolve_named_type(checker, ref->as.name.name);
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

static TcField *find_field(TcType *type, const char *name);

static bool types_compatible(TcType *expected, TcType *actual) {
    if (!expected || !actual) return true;
    if (expected->kind == TC_ANY || actual->kind == TC_ANY) return true;
    if (expected->kind == TC_UNKNOWN) return true;
    if (actual->kind == TC_UNKNOWN) return expected->kind == TC_UNKNOWN || expected->kind == TC_ANY;
    if (expected->kind == TC_SHAPE) {
        /*
         * An arbitrary dict does not prove that the required fields exist.
         * Dict literals are validated field-by-field at the assignment/call
         * site and are handled separately from this general compatibility
         * check.
         */
        if (actual->kind == TC_DICT) return false;
        if (actual->kind != TC_SHAPE && actual->kind != TC_STRUCT) return false;
        for (int i = 0; i < expected->field_count; i++) {
            TcField *field = find_field(actual, expected->fields[i].name);
            if (!field || !types_compatible(expected->fields[i].type, field->type)) {
                return false;
            }
        }
        return true;
    }
    if (expected->kind == TC_DICT && actual->kind == TC_SHAPE) {
        if (!types_compatible(expected->key, &(TcType){.kind = TC_STRING})) return false;
        for (int i = 0; i < actual->field_count; i++) {
            if (!types_compatible(expected->value, actual->fields[i].type)) return false;
        }
        return true;
    }
    if (expected->kind != actual->kind) return false;
    switch (expected->kind) {
        case TC_ARRAY:
            return types_compatible(expected->element, actual->element);
        case TC_DICT:
            return types_compatible(expected->key, actual->key) &&
                   types_compatible(expected->value, actual->value);
        case TC_FUNCTION:
            if (!expected->variadic && expected->param_count != actual->param_count) return false;
            for (int i = 0; i < expected->param_count && i < actual->param_count; i++) {
                if (!types_compatible(expected->params[i], actual->params[i])) return false;
            }
            return types_compatible(expected->return_type, actual->return_type);
        case TC_STRUCT:
            if (!expected->name || !actual->name) return true;
            return strcmp(expected->name, actual->name) == 0;
        case TC_SHAPE:
            for (int i = 0; i < expected->field_count; i++) {
                TcField *field = find_field(actual, expected->fields[i].name);
                if (!field || !types_compatible(expected->fields[i].type, field->type)) {
                    return false;
                }
            }
            return true;
        default:
            return true;
    }
}

static TcField *find_field(TcType *type, const char *name) {
    if (!type) return NULL;
    for (int i = 0; i < type->field_count; i++) {
        if (strcmp(type->fields[i].name, name) == 0) return &type->fields[i];
    }
    return NULL;
}

static void append_field_type(TcType *type, const char *name, TcType *field_type) {
    if (!type || !name) return;
    TcField *existing = find_field(type, name);
    if (existing) {
        existing->type = field_type;
        return;
    }
    type->fields = (TcField *)mg_xrealloc(type->fields, sizeof(TcField) * (size_t)(type->field_count + 1));
    type->fields[type->field_count].name = copy_cstr(name);
    type->fields[type->field_count].type = field_type;
    type->field_count++;
}

static ASTNode *dict_literal_find_key(ASTNode *dict, const char *name) {
    if (!dict || dict->type != NODE_DICT_LITERAL) return NULL;
    for (int i = 0; i < dict->as.dict_literal.entries.count; i++) {
        ASTNode *key = dict->as.dict_literal.entries.pairs[i].key;
        if (key->type == NODE_STRING &&
            key->as.string.length == (int)strlen(name) &&
            memcmp(key->as.string.value, name, (size_t)key->as.string.length) == 0) {
            return dict->as.dict_literal.entries.pairs[i].value;
        }
    }
    return NULL;
}

static TcType *check_expr(Checker *checker, ASTNode *node);
static void check_stmt(Checker *checker, ASTNode *node);
static TcType *convert_param_type(Checker *checker, Param *param);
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

static void check_dict_literal_against_shape(Checker *checker, ASTNode *literal, TcType *shape) {
    if (!literal || literal->type != NODE_DICT_LITERAL || !shape || shape->kind != TC_SHAPE) return;
    for (int i = 0; i < shape->field_count; i++) {
        ASTNode *value = dict_literal_find_key(literal, shape->fields[i].name);
        if (!value) {
            checker_error(checker, literal,
                          "This dict is missing the field '%s'.",
                          shape->fields[i].name);
            continue;
        }
        TcType *actual = check_expr(checker, value);
        check_assignable(checker, value, shape->fields[i].type, actual, shape->fields[i].name);
    }
}

static void check_literal_against_expected(Checker *checker, ASTNode *literal, TcType *expected) {
    if (!literal || !expected) return;
    if (expected->kind == TC_SHAPE) {
        check_dict_literal_against_shape(checker, literal, expected);
        return;
    }
    if (expected->kind == TC_ARRAY && literal->type == NODE_ARRAY_LITERAL) {
        for (int i = 0; i < literal->as.array_literal.items.count; i++) {
            TcType *actual = check_expr(checker, literal->as.array_literal.items.nodes[i]);
            check_assignable(checker, literal->as.array_literal.items.nodes[i],
                             expected->element, actual, "array element");
        }
        return;
    }
    if (expected->kind == TC_DICT && literal->type == NODE_DICT_LITERAL) {
        for (int i = 0; i < literal->as.dict_literal.entries.count; i++) {
            ASTNode *key = literal->as.dict_literal.entries.pairs[i].key;
            ASTNode *value = literal->as.dict_literal.entries.pairs[i].value;
            TcType *actual_key = check_expr(checker, key);
            TcType *actual = check_expr(checker, value);
            check_assignable(checker, key, expected->key, actual_key, "dict key");
            check_assignable(checker, value, expected->value, actual, "dict value");
        }
    }
}

static TcType *join_element_type(Checker *checker, TcType *a, TcType *b) {
    if (!a) return b;
    if (!b) return a;
    if (types_compatible(a, b) && types_compatible(b, a)) return a;
    return tc_any(checker);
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
    return tc_function(checker, params, param_count, return_type, false);
}

/* The type of field `name` of a value of type object, as in object.name. */
static TcType *check_field_access(Checker *checker, ASTNode *at, TcType *object,
                                  const char *name) {
    if (object->kind == TC_ANY) return tc_any(checker);
    if (object->kind == TC_SHAPE || object->kind == TC_STRUCT) {
        TcField *field = find_field(object, name);
        if (field) return field->type;
        field_error(checker, at, object, name);
        return tc_unknown(checker);
    }
    if (object->kind == TC_DICT) return object->value ? object->value : tc_unknown(checker);
    char what[200];
    checker_error(checker, at, "Cannot read a field of %s.",
                  tc_phrase(object, what, sizeof(what)));
    mg_diag_hint("Only structs and dicts have fields.");
    return tc_unknown(checker);
}

/* The field that object[key] reads or sets for a data shape `object`, as in
   player["name"], or NULL when the key is known only when the code runs.
   Reports a key that is not a field of the shape. */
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

static TcType *check_expr(Checker *checker, ASTNode *node) {
    if (!node) return tc_null(checker);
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
            return sym->type;
        }
        case NODE_ARRAY_LITERAL: {
            TcType *type = tc_new(checker, TC_ARRAY);
            TcType *element = NULL;
            for (int i = 0; i < node->as.array_literal.items.count; i++) {
                element = join_element_type(checker, element,
                                            check_expr(checker, node->as.array_literal.items.nodes[i]));
            }
            type->element = element ? element : tc_unknown(checker);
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
            type->key = key ? key : tc_string(checker);
            type->value = value ? value : tc_unknown(checker);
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
                        TcType *actual = check_expr(checker, node->as.struct_literal.fields.pairs[i].value);
                        check_assignable(checker, node->as.struct_literal.fields.pairs[i].value,
                                         field->type, actual, field->name);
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
                    if (!type_is_numeric(left) || !type_is_numeric(right)) {
                        char a[200], b[200];
                        checker_error(checker, node, "'%.*s' compares two numbers, but these are "
                                      "%s and %s.", node->length, node->start ? node->start : "",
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
            TcType *callee = check_expr(checker, node->as.call.callee);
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
            if (!callee->variadic && node->as.call.args.count != callee->param_count) {
                checker_error(checker, node, "This call passes %d argument%s, but the function "
                              "takes %d.", node->as.call.args.count,
                              node->as.call.args.count == 1 ? "" : "s", callee->param_count);
            } else if (callee->variadic && node->as.call.args.count < callee->param_count) {
                checker_error(checker, node, "This call passes %d argument%s, but the function "
                              "takes at least %d.", node->as.call.args.count,
                              node->as.call.args.count == 1 ? "" : "s", callee->param_count);
            }
            int limit = node->as.call.args.count < callee->param_count
                ? node->as.call.args.count
                : callee->param_count;
            for (int i = 0; i < node->as.call.args.count; i++) {
                TcType *actual = check_expr(checker, node->as.call.args.nodes[i]);
                if (i < limit) {
                    ASTNode *argument = node->as.call.args.nodes[i];
                    check_literal_against_expected(checker,
                                                   argument,
                                                   callee->params[i]);
                    bool checked_shape_literal =
                        callee->params[i]->kind == TC_SHAPE &&
                        argument->type == NODE_DICT_LITERAL;
                    if (!checked_shape_literal) {
                        check_assignable(checker, argument,
                                         callee->params[i], actual, "argument");
                    }
                }
            }
            return callee->return_type ? callee->return_type : tc_any(checker);
        }
        case NODE_INDEX: {
            TcType *object = check_expr(checker, node->as.index_expr.object);
            if (node->as.index_expr.field_syntax) {
                return check_field_access(checker, node, object,
                                          node->as.index_expr.index->as.string.value);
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
            if (object->kind == TC_SHAPE) {
                TcField *field =
                    shape_index_field(checker, node, object, node->as.index_expr.index, index);
                return field ? field->type : tc_unknown(checker);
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
        case NODE_FIELD_GET: {
            TcType *object = check_expr(checker, node->as.field_get.object);
            char *field_name = copy_token_text(node->as.field_get.name);
            TcType *type = check_field_access(checker, node, object,
                                              field_name ? field_name : "");
            free(field_name);
            return type;
        }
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

/* Checks assigning a value of type `actual`, from the expression `value`,
   to `target`. */
static void check_assignment_to(Checker *checker, ASTNode *target, TcType *actual,
                                ASTNode *value) {
    if (target->type == NODE_IDENTIFIER) {
        char *name = copy_token_text(target->as.identifier.name);
        TcSymbol *sym = name
            ? find_symbol_ns(checker, name, target->as.identifier.is_global)
            : NULL;
        if (!sym) {
            checker_error(checker, target, "Undefined variable '%s'.", name ? name : "");
            free(name);
            return;
        }
        if (sym->is_const) {
            checker_error(checker, target, "Cannot assign to '%s': it is a constant.", name);
        }
        if (sym->annotated) {
            check_assignable(checker, value, sym->type, actual, name);
        } else {
            sym->type = actual;
        }
        free(name);
        return;
    }
    if (target->type == NODE_INDEX) {
        TcType *object = check_expr(checker, target->as.index_expr.object);
        TcType *index = check_expr(checker, target->as.index_expr.index);
        if (object->kind == TC_ARRAY) {
            if (!type_is_numeric(index)) {
                char what[200];
                checker_error(checker, target, "An array index must be a number, but this is %s.",
                              tc_phrase(index, what, sizeof(what)));
            }
            check_assignable(checker, value, object->element, actual, "array element");
        } else if (object->kind == TC_DICT) {
            check_assignable(checker, target, object->key, index, "dict key");
            check_assignable(checker, value, object->value, actual, "dict value");
        } else if (object->kind == TC_SHAPE) {
            TcField *field =
                shape_index_field(checker, target, object, target->as.index_expr.index, index);
            if (field) check_assignable(checker, value, field->type, actual, field->name);
        } else if (object->kind != TC_ANY) {
            char what[200];
            checker_error(checker, target, "Cannot set an index on %s.",
                          tc_phrase(object, what, sizeof(what)));
            mg_diag_hint("Only arrays and dicts can be changed by index.");
        }
        return;
    }
    if (target->type == NODE_FIELD_GET) {
        TcType *object = check_expr(checker, target->as.field_get.object);
        if (object->kind == TC_STRUCT || object->kind == TC_SHAPE) {
            char *field_name = copy_token_text(target->as.field_get.name);
            TcField *field = field_name ? find_field(object, field_name) : NULL;
            if (field) {
                check_assignable(checker, value, field->type, actual, field->name);
            } else {
                field_error(checker, target, object, field_name ? field_name : "");
            }
            free(field_name);
        } else if (object->kind != TC_ANY && object->kind != TC_DICT) {
            char what[200];
            checker_error(checker, target, "Cannot set a field on %s.",
                          tc_phrase(object, what, sizeof(what)));
            mg_diag_hint("Only structs and dicts have fields.");
        }
    }
}

static void check_assignment_target(Checker *checker, ASTNode *target, ASTNode *value) {
    check_assignment_to(checker, target, check_expr(checker, value), value);
}

static void check_block(Checker *checker, ASTNode *node) {
    if (!node || node->type != NODE_BLOCK) return;
    for (int i = 0; i < node->as.block.stmts.count; i++) {
        check_stmt(checker, node->as.block.stmts.nodes[i]);
    }
}

static void check_function_body_with_type(Checker *checker, ASTNode *node,
                                          TcType *fn_type) {
    begin_scope(checker);
    for (int i = 0; i < node->as.fn_decl.param_count; i++) {
        char *param_name = copy_token_text(node->as.fn_decl.params[i].name);
        TcType *param_type = convert_param_type(checker, &node->as.fn_decl.params[i]);
        add_symbol(checker, param_name ? param_name : "", param_type,
                   node->as.fn_decl.params[i].type != NULL, false);
        free(param_name);
    }
    TcType *previous_return = checker->current_return;
    checker->current_return = fn_type && fn_type->kind == TC_FUNCTION
        ? fn_type->return_type
        : (node->as.fn_decl.return_type ? convert_type_ref(checker, node->as.fn_decl.return_type) : NULL);
    check_block(checker, node->as.fn_decl.body);
    checker->current_return = previous_return;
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

static void check_stmt(Checker *checker, ASTNode *node) {
    if (!node) return;
    switch (node->type) {
        case NODE_BLOCK:
            begin_scope(checker);
            check_block(checker, node);
            end_scope(checker);
            break;
        case NODE_DIRECTIVE:
        case NODE_TYPE_ALIAS:
        case NODE_EXTERN_DECL:
        case NODE_STRUCT_DECL:
            break;
        case NODE_ENUM_DECL:
            declare_enum(checker, node);
            break;
        case NODE_IMPORT: {
            Token alias = node->as.import_stmt.has_alias ? node->as.import_stmt.alias : node->as.import_stmt.path;
            char *name = NULL;
            if (node->as.import_stmt.has_alias) {
                name = copy_token_text(alias);
            } else {
                int len = alias.length - 2;
                const char *start = alias.start + 1;
                const char *slash = NULL;
                for (int i = 0; i < len; i++) if (start[i] == '/') slash = start + i + 1;
                const char *base = slash ? slash : start;
                const char *dot = NULL;
                for (const char *p = base; p < start + len; p++) if (*p == '.') dot = p;
                int out_len = (int)((dot ? dot : start + len) - base);
                name = (char *)mg_xmalloc((size_t)out_len + 1);
                memcpy(name, base, (size_t)out_len);
                name[out_len] = '\0';
            }
            add_symbol(checker, name ? name : "", tc_any(checker), false, false);
            free(name);
            break;
        }
        case NODE_LET:
        case NODE_CONST: {
            if (node->as.var_decl.initializer &&
                node->as.var_decl.initializer->type == NODE_VALUE_LIST) {
                /* let a, b = x, y: each name is checked against its own value. */
                NodeList *items = &node->as.var_decl.initializer->as.value_list.items;
                for (int i = 0; i < node->as.var_decl.name_count && i < items->count; i++) {
                    Token name_token = i == 0 ? node->as.var_decl.name
                                              : node->as.var_decl.extra_names[i - 1];
                    MgTypeRef *ref = i == 0 ? node->as.var_decl.type_annotation
                        : (node->as.var_decl.extra_type_annotations
                               ? node->as.var_decl.extra_type_annotations[i - 1] : NULL);
                    TcType *actual = check_expr(checker, items->nodes[i]);
                    TcType *decl_type = ref ? convert_type_ref(checker, ref) : actual;
                    if (ref) {
                        check_assignable(checker, items->nodes[i], decl_type, actual,
                                         "initializer");
                    }
                    char *name = copy_token_text(name_token);
                    add_symbol_ns(checker, name ? name : "", decl_type, ref != NULL,
                                  node->type == NODE_CONST, node->as.var_decl.is_global);
                    free(name);
                }
                break;
            }
            TcType *actual = node->as.var_decl.initializer
                ? check_expr(checker, node->as.var_decl.initializer)
                : tc_null(checker);
            TcType *decl_type = node->as.var_decl.type_annotation
                ? convert_type_ref(checker, node->as.var_decl.type_annotation)
                : actual;
            if (node->as.var_decl.type_annotation) {
                check_literal_against_expected(checker, node->as.var_decl.initializer, decl_type);
                bool checked_container_literal =
                    (decl_type->kind == TC_SHAPE && node->as.var_decl.initializer &&
                     node->as.var_decl.initializer->type == NODE_DICT_LITERAL) ||
                    (decl_type->kind == TC_DICT && node->as.var_decl.initializer &&
                     node->as.var_decl.initializer->type == NODE_DICT_LITERAL) ||
                    (decl_type->kind == TC_ARRAY && node->as.var_decl.initializer &&
                     node->as.var_decl.initializer->type == NODE_ARRAY_LITERAL);
                if (!checked_container_literal) {
                    ASTNode *initializer = node->as.var_decl.initializer;
                    check_assignable(checker, initializer ? initializer : node, decl_type,
                                     actual, "initializer");
                }
            }
            char *name = copy_token_text(node->as.var_decl.name);
            add_symbol_ns(checker, name ? name : "", decl_type,
                          node->as.var_decl.type_annotation != NULL,
                          node->type == NODE_CONST, node->as.var_decl.is_global);
            free(name);
            for (int i = 1; i < node->as.var_decl.name_count; i++) {
                char *extra = copy_token_text(node->as.var_decl.extra_names[i - 1]);
                MgTypeRef *extra_ref = node->as.var_decl.extra_type_annotations
                    ? node->as.var_decl.extra_type_annotations[i - 1]
                    : NULL;
                TcType *extra_type = extra_ref ? convert_type_ref(checker, extra_ref) : tc_any(checker);
                add_symbol_ns(checker, extra ? extra : "", extra_type, extra_ref != NULL,
                              node->type == NODE_CONST, node->as.var_decl.is_global);
                free(extra);
            }
            break;
        }
        case NODE_ASSIGN:
            check_assignment_target(checker, node->as.assign.target, node->as.assign.value);
            break;
        case NODE_MULTI_ASSIGN: {
            /* One value per target, or one value (a call's first result)
               for the first target and unknown types for the rest. */
            ASTNode *values = node->as.multi_assign.values;
            NodeList *targets = &node->as.multi_assign.targets;
            if (values->type == NODE_VALUE_LIST) {
                for (int i = 0; i < targets->count && i < values->as.value_list.items.count; i++) {
                    check_assignment_target(checker, targets->nodes[i],
                                            values->as.value_list.items.nodes[i]);
                }
            } else {
                check_assignment_target(checker, targets->nodes[0], values);
                for (int i = 1; i < targets->count; i++) {
                    check_assignment_to(checker, targets->nodes[i], tc_any(checker), values);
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
            check_assignment_target(checker, &fake, node->as.field_set.value);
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
            {
                char *name = copy_token_text(node->as.for_range.var);
                add_symbol(checker, name ? name : "", tc_number(checker), false, false);
                free(name);
            }
            check_stmt(checker, node->as.for_range.body);
            end_scope(checker);
            break;
        case NODE_FOR_IN:
            check_expr(checker, node->as.for_in.iterable);
            begin_scope(checker);
            {
                char *name = copy_token_text(node->as.for_in.var);
                add_symbol(checker, name ? name : "", tc_any(checker), false, false);
                free(name);
                if (node->as.for_in.has_var2) {
                    name = copy_token_text(node->as.for_in.var2);
                    add_symbol(checker, name ? name : "", tc_any(checker), false, false);
                    free(name);
                }
            }
            check_stmt(checker, node->as.for_in.body);
            end_scope(checker);
            break;
        case NODE_RETURN:
            if (node->as.return_stmt.values.count == 0) {
                if (checker->current_return) {
                    check_assignable(checker, node, checker->current_return, tc_null(checker), "return");
                }
            } else {
                TcType *actual = check_expr(checker, node->as.return_stmt.values.nodes[0]);
                if (checker->current_return) {
                    check_assignable(checker, node->as.return_stmt.values.nodes[0],
                                     checker->current_return, actual, "return");
                }
                for (int i = 1; i < node->as.return_stmt.values.count; i++) {
                    check_expr(checker, node->as.return_stmt.values.nodes[i]);
                }
            }
            break;
        case NODE_TRY_CATCH:
            check_stmt(checker, node->as.try_catch.body);
            begin_scope(checker);
            {
                char *err_name = copy_token_text(node->as.try_catch.err_name);
                add_symbol(checker, err_name ? err_name : "", tc_any(checker), false, false);
                free(err_name);
            }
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
            if (!node->as.fn_decl.is_method && node->as.fn_decl.name.length > 0) {
                char *name = copy_token_text(node->as.fn_decl.name);
                add_symbol(checker, name ? name : "", fn_type,
                           node->as.fn_decl.return_type != NULL, true);
                free(name);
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

static void register_builtin_fn(Checker *checker, const char *name, TcType *return_type,
                                int arity, bool variadic) {
    TcType **params = NULL;
    if (arity > 0) {
        params = (TcType **)mg_xcalloc((size_t)arity, sizeof(TcType *));
        for (int i = 0; i < arity; i++) params[i] = tc_any(checker);
    }
    add_symbol_ns(checker, name,
                  tc_function(checker, params, arity, return_type, variadic),
                  true, true, true);
}

static void register_builtins_for_checker(Checker *checker) {
    register_builtin_fn(checker, "print", tc_null(checker), 0, true);
    register_builtin_fn(checker, "len", tc_number(checker), 1, false);
    register_builtin_fn(checker, "push", tc_null(checker), 2, false);
    register_builtin_fn(checker, "type", tc_string(checker), 1, false);
    register_builtin_fn(checker, "tostring", tc_string(checker), 1, false);
    register_builtin_fn(checker, "tonumber", tc_any(checker), 1, false);
    register_builtin_fn(checker, "assert", tc_null(checker), 1, true);
    register_builtin_fn(checker, "error", tc_any(checker), 1, true);
    register_builtin_fn(checker, "input", tc_string(checker), 0, true);
    register_builtin_fn(checker, "Err", tc_any(checker), 2, false);
    register_builtin_fn(checker, "Error", tc_any(checker), 2, false);
    register_builtin_fn(checker, "__ffi_bind", tc_any(checker), 2, false);

    const char *modules[] = {
        "math", "bit", "string", "array", "dict", "io", "fs", "path", "os",
        "process", "task", "vm", "coroutine"
    };
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
        add_symbol_ns(checker, modules[i], tc_any(checker), true, true, true);
    }
}

static TcType *convert_param_type(Checker *checker, Param *param) {
    return param->type ? convert_type_ref(checker, param->type) : tc_any(checker);
}

static void collect_declaration(Checker *checker, ASTNode *node) {
    if (!node) return;
    if (node->type == NODE_BLOCK) {
        for (int i = 0; i < node->as.block.stmts.count; i++) {
            collect_declaration(checker, node->as.block.stmts.nodes[i]);
        }
        return;
    }
    if (node->type == NODE_EXPORT) {
        collect_declaration(checker, node->as.export_stmt.declaration);
        return;
    }
    if (node->type == NODE_TYPE_ALIAS) {
        char *name = copy_token_text(node->as.type_alias.name);
        TcType *type = convert_type_ref(checker, node->as.type_alias.type);
        /* Messages name a data shape by its alias, as they name a struct. */
        if (type->kind == TC_SHAPE && !type->name && name) type->name = copy_cstr(name);
        add_alias(checker, name ? name : "", type);
        free(name);
        return;
    }
    if (node->type == NODE_STRUCT_DECL) {
        char *name = copy_token_text(node->as.struct_decl.name);
        TcType *struct_type = tc_new(checker, TC_STRUCT);
        struct_type->name = name ? copy_cstr(name) : NULL;
        struct_type->field_count = node->as.struct_decl.field_count;
        if (struct_type->field_count > 0) {
            struct_type->fields = (TcField *)mg_xcalloc((size_t)struct_type->field_count, sizeof(TcField));
            for (int i = 0; i < node->as.struct_decl.field_count; i++) {
                struct_type->fields[i].name = copy_token_text(node->as.struct_decl.fields[i].name);
                struct_type->fields[i].type = convert_param_type(checker, &node->as.struct_decl.fields[i]);
            }
        }
        TcType **params = NULL;
        if (node->as.struct_decl.field_count > 0) {
            params = (TcType **)mg_xcalloc((size_t)node->as.struct_decl.field_count, sizeof(TcType *));
            for (int i = 0; i < node->as.struct_decl.field_count; i++) {
                params[i] = struct_type->fields[i].type;
            }
        }
        add_symbol(checker, name ? name : "",
                   tc_function(checker, params, node->as.struct_decl.field_count, struct_type, false),
                   true, true);
        add_alias(checker, name ? name : "", struct_type);
        free(name);
        return;
    }
    if (node->type == NODE_FN_DECL) {
        char *name = copy_token_text(node->as.fn_decl.name);
        TcType *fn_type = function_type_from_decl(checker, node);
        if (node->as.fn_decl.is_method) {
            char *struct_name = copy_token_text(node->as.fn_decl.method_struct);
            TcAlias *alias = struct_name ? find_alias(checker, struct_name) : NULL;
            if (alias && alias->type && alias->type->kind == TC_STRUCT) {
                append_field_type(alias->type, name ? name : "", fn_type);
            }
            free(struct_name);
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

bool mg_typecheck_ast(ASTNode *ast, bool force_check) {
    if (!ast || mg_ast_has_nocheck(ast)) return true;
    if (!force_check && !mg_ast_has_strict(ast)) return true;

    Checker checker;
    memset(&checker, 0, sizeof(checker));
    register_builtins_for_checker(&checker);
    collect_declaration(&checker, ast);
    check_block(&checker, ast);
    bool ok = checker.errors == 0;
    checker_free(&checker);
    return ok;
}
