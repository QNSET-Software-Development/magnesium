/* ========================================================================
 * Parser: recursive descent from tokens to the AST in magnesium.h, with
 * precedence climbing for binary operators. `x, ...` below means one or
 * more x separated by commas.
 *
 *   program     -> declaration* EOF
 *   declaration -> '!strict' | '!nocheck'
 *                | 'type' NAME '=' type
 *                | 'extern' 'fn' NAME '(' [NAME ':' type, ...] ')' ':' type
 *                | 'extern' 'const' NAME ':' type
 *                | 'let' ['@'] NAME [':' type] (',' NAME [':' type])* ['=' expression]
 *                | 'const' NAME [':' type] '=' expression
 *                | 'fn' NAME ['.' NAME] '(' [param, ...] ')' [':' type] block 'end'
 *                | 'struct' NAME (NAME [':' type])* 'end'
 *                | 'enum' NAME '{' [NAME, ...] '}'
 *                | 'import' STRING ['as' NAME]
 *                | 'export' declaration
 *                | statement
 *   statement   -> 'if' expression 'then' block
 *                      ('elseif' expression 'then' block)* ['else' block] 'end'
 *                | 'loop' block 'end'
 *                | 'while' expression block 'end'
 *                | 'for' NAME [',' NAME] 'in' expression ['step' expression] block 'end'
 *                | 'return' [expression, ...]
 *                | 'defer' expression
 *                | 'try' block 'catch' NAME block 'end'
 *                | 'break' | 'continue'
 *                | expression [('=' | '+=' | '-=' | '*=' | '/=' | '%=') expression]
 *   block       -> declaration*   (up to 'end', 'else', 'elseif' or 'catch')
 *   param       -> NAME [':' type]
 *   expression  -> binary operators, loosest first: 'or'; 'and'; '==' '!=';
 *                  '<' '>' '<=' '>='; '..' '..='; '+' '-'; '*' '/' '%'
 *   unary       -> ('-' | '!' | 'not') unary | primary postfix*
 *   postfix     -> '(' [expression, ...] ')' | '[' expression ']'
 *                | '<' key '>' | '.' NAME | '?'
 *   primary     -> NUMBER | STRING | INTERP_STRING | 'true' | 'false' | 'null'
 *                | NAME | NAME '{' [NAME '=' expression, ...] '}'
 *                | '@' NAME | '(' expression ')' | '[' [expression, ...] ']'
 *                | '&<' [(NAME | STRING) '=' expression, ...] '>'
 *                | 'fn' '(' [param, ...] ')' [':' type] block 'end'
 *                | 'try' block 'end'
 *   type        -> (NAME ['.' NAME] | 'null' | '[' type ']' | '&<' type ',' type '>'
 *                | '&<' NAME ':' type, ... '>' | 'fn' '(' [type, ...] ')' [':' type]) ['?']
 *
 * A 'for' over a '..' or '..=' range counts through numbers; any other
 * iterable walks an array or dict. A lookup key is a single operand, and
 * parse_postfix decides whether a '<' starts a lookup or a comparison. Dict
 * literal values are parsed at range precedence, so a value that uses a
 * comparison, '==', '!=', 'and' or 'or' needs parentheses.
 * ======================================================================== */
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "magnesium.h"

/* ========================================================================
 * Parser State
 * ======================================================================== */
typedef struct {
    Scanner scanner;
    Token current;
    Token previous;
    bool had_error;
    bool panic_mode;
    /* Start of the token right after a dict lookup's '>' on the same line.
       An error there is most likely a comparison chain like `a < b > c`. */
    const char *after_lookup;
    /* The source text of the last lexical error, whose token holds only
       the message. */
    const char *lex_error_at;
    int lex_error_length;
    /* The text being parsed, for indentation. */
    const char *source;
    /* The first block closed by an 'end' indented left of the block's own
       line, which most likely belongs to an outer block. When the file
       then ends with a block open, this is the block missing its 'end'. */
    bool has_misaligned;
    Token misaligned_opener;
    Token misaligned_end;
    /* The last 'function' that was followed by '(', which is a call unless
       an error shows that a function was meant, as in `function(x) return
       x end`; the text after its ')'; and whether it was reported. */
    Token function_word;
    const char *function_body;
    /* Tokens read ahead to tell a lookup from a comparison. */
    int looked_ahead;
    bool function_reported;
    /* Levels of nesting being read now (see MG_MAX_NESTING). */
    int nesting;
    /* Set by an error that leaves nothing worth reading: the rest of the
       text is skipped, and nothing more is reported. */
    bool stopped;
} ParserState;

static MG_THREAD_LOCAL ParserState ps;

/* ========================================================================
 * AST Allocation Helpers
 * ======================================================================== */
ASTNode *ast_alloc(NodeType type, int line) {
    ASTNode *node = (ASTNode *)calloc(1, sizeof(ASTNode));
    if (!node) {
        mg_fatal("Out of memory allocating AST node.");
    }
    node->type = type;
    node->line = line;
    return node;
}

void node_list_init(NodeList *list) {
    list->nodes = NULL;
    list->count = 0;
    list->capacity = 0;
}

void node_list_write(NodeList *list, ASTNode *node) {
    if (list->capacity < list->count + 1) {
        list->capacity = list->capacity < 8 ? 8 : list->capacity * 2;
        list->nodes = (ASTNode **)mg_xrealloc(list->nodes, sizeof(ASTNode *) * list->capacity);
    }
    list->nodes[list->count++] = node;
}

void node_list_free(NodeList *list) {
    free(list->nodes);
    node_list_init(list);
}

void kv_list_init(KVList *list) {
    list->pairs = NULL;
    list->count = 0;
    list->capacity = 0;
}

void kv_list_write(KVList *list, ASTNode *key, ASTNode *value) {
    if (list->capacity < list->count + 1) {
        list->capacity = list->capacity < 8 ? 8 : list->capacity * 2;
        list->pairs = (KVPair *)mg_xrealloc(list->pairs, sizeof(KVPair) * list->capacity);
    }
    list->pairs[list->count].key = key;
    list->pairs[list->count].value = value;
    list->count++;
}

void kv_list_free(KVList *list) {
    free(list->pairs);
    kv_list_init(list);
}

MgTypeRef *type_ref_alloc(MgTypeKind kind, int line) {
    MgTypeRef *type = (MgTypeRef *)calloc(1, sizeof(MgTypeRef));
    if (!type) {
        mg_fatal("Out of memory allocating type reference.");
    }
    type->kind = kind;
    type->line = line;
    return type;
}

static void type_field_list_write(MgTypeRef *shape, Token name, MgTypeRef *field_type) {
    if (shape->kind != MG_TYPE_SHAPE) return;
    if (shape->as.shape.field_capacity < shape->as.shape.field_count + 1) {
        shape->as.shape.field_capacity = shape->as.shape.field_capacity < 4
            ? 4
            : shape->as.shape.field_capacity * 2;
        shape->as.shape.fields = (MgTypeField *)mg_xrealloc(
            shape->as.shape.fields,
            sizeof(MgTypeField) * shape->as.shape.field_capacity);
    }
    shape->as.shape.fields[shape->as.shape.field_count].name = name;
    shape->as.shape.fields[shape->as.shape.field_count].type = field_type;
    shape->as.shape.field_count++;
}

void type_ref_free(MgTypeRef *type) {
    if (!type) return;
    switch (type->kind) {
        case MG_TYPE_ARRAY:
            type_ref_free(type->as.array.element);
            break;
        case MG_TYPE_OPTIONAL:
            type_ref_free(type->as.optional.element);
            break;
        case MG_TYPE_DICT:
            type_ref_free(type->as.dict.key);
            type_ref_free(type->as.dict.value);
            break;
        case MG_TYPE_FUNCTION:
            for (int i = 0; i < type->as.function.param_count; i++) {
                type_ref_free(type->as.function.params[i]);
            }
            free(type->as.function.params);
            type_ref_free(type->as.function.return_type);
            break;
        case MG_TYPE_SHAPE:
            for (int i = 0; i < type->as.shape.field_count; i++) {
                type_ref_free(type->as.shape.fields[i].type);
            }
            free(type->as.shape.fields);
            break;
        case MG_TYPE_NAME:
            break;
    }
    free(type);
}

/* Nodes still to be visited. Walking a tree with this list takes the same C
   stack however deep the tree is. */
typedef struct {
    ASTNode *node;
    int depth;
} NodeVisit;

typedef struct {
    NodeVisit *items;
    int count;
    int capacity;
    NodeVisit first[16];
} NodeWalk;

static void walk_begin(NodeWalk *walk) {
    walk->items = walk->first;
    walk->count = 0;
    walk->capacity = (int)(sizeof(walk->first) / sizeof(walk->first[0]));
}

static void walk_add(NodeWalk *walk, ASTNode *node, int depth) {
    if (!node) return;
    if (walk->count == walk->capacity) {
        int capacity = walk->capacity * 2;
        NodeVisit *items = walk->items == walk->first ? NULL : walk->items;
        items = (NodeVisit *)mg_xrealloc(items, sizeof(NodeVisit) * (size_t)capacity);
        if (walk->items == walk->first) memcpy(items, walk->first, sizeof(walk->first));
        walk->items = items;
        walk->capacity = capacity;
    }
    walk->items[walk->count++] = (NodeVisit){node, depth};
}

static void walk_add_list(NodeWalk *walk, NodeList *list, int depth) {
    for (int i = 0; i < list->count; i++) walk_add(walk, list->nodes[i], depth);
}

static void walk_end(NodeWalk *walk) {
    if (walk->items != walk->first) free(walk->items);
}

/* A compound assignment (x[i] += v, x.f += v) shares the parsed receiver and
   index between the target and the read on its right, so that the compiler
   evaluates them once. Returns that read, or NULL for any other node. */
static ASTNode *shared_read(ASTNode *node) {
    if (node->type == NODE_ASSIGN) {
        ASTNode *target = node->as.assign.target;
        ASTNode *value = node->as.assign.value;
        if (!target || target->type != NODE_INDEX || !value || value->type != NODE_BINARY) {
            return NULL;
        }
        ASTNode *read = value->as.binary.left;
        return read && read->type == NODE_INDEX &&
               target->as.index_expr.object == read->as.index_expr.object &&
               target->as.index_expr.index == read->as.index_expr.index ? read : NULL;
    }
    if (node->type == NODE_FIELD_SET) {
        ASTNode *value = node->as.field_set.value;
        if (!value || value->type != NODE_BINARY) return NULL;
        ASTNode *read = value->as.binary.left;
        return read && read->type == NODE_FIELD_GET &&
               node->as.field_set.object == read->as.field_get.object ? read : NULL;
    }
    return NULL;
}

/* Adds a node's children. A block is as deep as the statement it belongs to,
   and an elseif as its if. */
static void walk_add_children(NodeWalk *walk, ASTNode *node, int depth) {
    int inner = depth + 1;
    switch (node->type) {
        case NODE_UNARY:
            walk_add(walk, node->as.unary.operand, inner);
            break;
        case NODE_BINARY:
            walk_add(walk, node->as.binary.left, inner);
            walk_add(walk, node->as.binary.right, inner);
            break;
        case NODE_LOGICAL:
            walk_add(walk, node->as.logical.left, inner);
            walk_add(walk, node->as.logical.right, inner);
            break;
        case NODE_ASSIGN:
            walk_add(walk, node->as.assign.target, inner);
            walk_add(walk, node->as.assign.value, inner);
            break;
        case NODE_CALL:
            walk_add(walk, node->as.call.callee, inner);
            walk_add_list(walk, &node->as.call.args, inner);
            break;
        case NODE_INDEX:
            walk_add(walk, node->as.index_expr.object, inner);
            walk_add(walk, node->as.index_expr.index, inner);
            break;
        case NODE_TRY:
            walk_add(walk, node->as.try_expr.expr, inner);
            break;
        case NODE_FIELD_GET:
            walk_add(walk, node->as.field_get.object, inner);
            break;
        case NODE_FIELD_SET:
            walk_add(walk, node->as.field_set.object, inner);
            walk_add(walk, node->as.field_set.value, inner);
            break;
        case NODE_ARRAY_LITERAL:
            walk_add_list(walk, &node->as.array_literal.items, inner);
            break;
        case NODE_DICT_LITERAL:
            for (int i = 0; i < node->as.dict_literal.entries.count; i++) {
                walk_add(walk, node->as.dict_literal.entries.pairs[i].key, inner);
                walk_add(walk, node->as.dict_literal.entries.pairs[i].value, inner);
            }
            break;
        case NODE_STRUCT_LITERAL:
            for (int i = 0; i < node->as.struct_literal.fields.count; i++) {
                walk_add(walk, node->as.struct_literal.fields.pairs[i].key, inner);
                walk_add(walk, node->as.struct_literal.fields.pairs[i].value, inner);
            }
            break;
        case NODE_EXPRESSION_STMT:
            walk_add(walk, node->as.expr_stmt.expr, inner);
            break;
        case NODE_LET:
        case NODE_CONST:
            walk_add(walk, node->as.var_decl.initializer, inner);
            break;
        case NODE_BLOCK:
            walk_add_list(walk, &node->as.block.stmts, inner);
            break;
        case NODE_IF:
            walk_add(walk, node->as.if_stmt.condition, inner);
            walk_add(walk, node->as.if_stmt.then_branch, depth);
            walk_add(walk, node->as.if_stmt.else_branch, depth);
            break;
        case NODE_VALUE_LIST:
            walk_add_list(walk, &node->as.value_list.items, inner);
            break;
        case NODE_MULTI_ASSIGN:
            walk_add_list(walk, &node->as.multi_assign.targets, inner);
            walk_add(walk, node->as.multi_assign.values, inner);
            break;
        case NODE_LOOP:
            walk_add(walk, node->as.loop_stmt.condition, inner);
            walk_add(walk, node->as.loop_stmt.body, depth);
            break;
        case NODE_FOR_RANGE:
            walk_add(walk, node->as.for_range.start, inner);
            walk_add(walk, node->as.for_range.end, inner);
            walk_add(walk, node->as.for_range.step, inner);
            walk_add(walk, node->as.for_range.body, depth);
            break;
        case NODE_FOR_IN:
            walk_add(walk, node->as.for_in.iterable, inner);
            walk_add(walk, node->as.for_in.body, depth);
            break;
        case NODE_RETURN:
            walk_add_list(walk, &node->as.return_stmt.values, inner);
            break;
        case NODE_TRY_BLOCK:
            walk_add(walk, node->as.try_block.body, depth);
            break;
        case NODE_TRY_CATCH:
            walk_add(walk, node->as.try_catch.body, depth);
            walk_add(walk, node->as.try_catch.catch_body, depth);
            break;
        case NODE_DEFER:
            walk_add(walk, node->as.defer_stmt.call, inner);
            break;
        case NODE_FN_DECL:
            walk_add(walk, node->as.fn_decl.body, depth);
            break;
        case NODE_EXPORT:
            walk_add(walk, node->as.export_stmt.declaration, inner);
            break;
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_INTERP_STRING:
        case NODE_BOOL:
        case NODE_NULL:
        case NODE_IDENTIFIER:
        case NODE_REGISTER:
        case NODE_BREAK:
        case NODE_CONTINUE:
        case NODE_STRUCT_DECL:
        case NODE_ENUM_DECL:
        case NODE_IMPORT:
        case NODE_DIRECTIVE:
        case NODE_TYPE_ALIAS:
        case NODE_EXTERN_DECL:
            break;
    }
}

/* Frees what a node holds besides its children. */
static void free_node_parts(ASTNode *node) {
    switch (node->type) {
        case NODE_STRING:
        case NODE_INTERP_STRING:
            free(node->as.string.value);
            break;
        case NODE_CALL:
            node_list_free(&node->as.call.args);
            break;
        case NODE_ARRAY_LITERAL:
            node_list_free(&node->as.array_literal.items);
            break;
        case NODE_DICT_LITERAL:
            kv_list_free(&node->as.dict_literal.entries);
            break;
        case NODE_STRUCT_LITERAL:
            kv_list_free(&node->as.struct_literal.fields);
            break;
        case NODE_LET:
        case NODE_CONST:
            free(node->as.var_decl.extra_names);
            if (node->as.var_decl.extra_type_annotations) {
                for (int i = 1; i < node->as.var_decl.name_count; i++) {
                    type_ref_free(node->as.var_decl.extra_type_annotations[i - 1]);
                }
            }
            free(node->as.var_decl.extra_type_annotations);
            type_ref_free(node->as.var_decl.type_annotation);
            break;
        case NODE_BLOCK:
            node_list_free(&node->as.block.stmts);
            break;
        case NODE_VALUE_LIST:
            node_list_free(&node->as.value_list.items);
            break;
        case NODE_MULTI_ASSIGN:
            node_list_free(&node->as.multi_assign.targets);
            break;
        case NODE_RETURN:
            node_list_free(&node->as.return_stmt.values);
            break;
        case NODE_FN_DECL:
            for (int i = 0; i < node->as.fn_decl.param_count; i++) {
                type_ref_free(node->as.fn_decl.params[i].type);
            }
            free(node->as.fn_decl.params);
            type_ref_free(node->as.fn_decl.return_type);
            break;
        case NODE_STRUCT_DECL:
            for (int i = 0; i < node->as.struct_decl.field_count; i++) {
                type_ref_free(node->as.struct_decl.fields[i].type);
            }
            free(node->as.struct_decl.fields);
            break;
        case NODE_ENUM_DECL:
            free(node->as.enum_decl.variants);
            break;
        case NODE_TYPE_ALIAS:
            type_ref_free(node->as.type_alias.type);
            break;
        case NODE_EXTERN_DECL:
            for (int i = 0; i < node->as.extern_decl.param_count; i++) {
                type_ref_free(node->as.extern_decl.params[i].type);
            }
            free(node->as.extern_decl.params);
            type_ref_free(node->as.extern_decl.type);
            break;
        default:
            break;
    }
}

/* Frees a tree. */
void ast_free(ASTNode *node) {
    NodeWalk walk;
    walk_begin(&walk);
    walk_add(&walk, node, 0);
    while (walk.count > 0) {
        node = walk.items[--walk.count].node;
        /* The shared receiver and index are freed through the target. */
        ASTNode *read = shared_read(node);
        if (read && read->type == NODE_INDEX) {
            read->as.index_expr.object = NULL;
            read->as.index_expr.index = NULL;
        } else if (read) {
            read->as.field_get.object = NULL;
        }
        walk_add_children(&walk, node, 0);
        free_node_parts(node);
        free(node);
    }
    walk_end(&walk);
}

ASTNode *ast_fold_literals(ASTNode *node) {
    if (node->type != NODE_BINARY) return node;
    ASTNode *l = node->as.binary.left;
    ASTNode *r = node->as.binary.right;

    if (l->type == NODE_NUMBER && r->type == NODE_NUMBER) {
        double a = l->as.number.value;
        double b = r->as.number.value;
        double result = 0;
        bool is_bool = false;
        bool bool_result = false;
        switch (node->as.binary.op) {
            case TOKEN_PLUS:  result = a + b; break;
            case TOKEN_MINUS: result = a - b; break;
            case TOKEN_STAR:  result = a * b; break;
            case TOKEN_SLASH:
                if (b == 0) return node;
                result = a / b;
                break;
            case TOKEN_PERCENT:
                if (b == 0) return node;
                result = fmod(a, b);
                break;
            case TOKEN_EQUAL_EQUAL:   is_bool = true; bool_result = a == b; break;
            case TOKEN_BANG_EQUAL:    is_bool = true; bool_result = a != b; break;
            case TOKEN_LESS:          is_bool = true; bool_result = a < b; break;
            case TOKEN_LESS_EQUAL:    is_bool = true; bool_result = a <= b; break;
            case TOKEN_GREATER:       is_bool = true; bool_result = a > b; break;
            case TOKEN_GREATER_EQUAL: is_bool = true; bool_result = a >= b; break;
            default: return node;
        }
        ast_free(l);
        ast_free(r);
        if (is_bool) {
            node->type = NODE_BOOL;
            node->as.boolean.value = bool_result;
        } else {
            node->type = NODE_NUMBER;
            node->as.number.value = result;
        }
    } else if (l->type == NODE_STRING && r->type == NODE_STRING &&
               node->as.binary.op == TOKEN_PLUS &&
               r->as.string.length < INT_MAX - l->as.string.length) {
        int length = l->as.string.length + r->as.string.length;
        char *text = (char *)mg_xmalloc((size_t)length + 1);
        memcpy(text, l->as.string.value, (size_t)l->as.string.length);
        memcpy(text + l->as.string.length, r->as.string.value, (size_t)r->as.string.length);
        text[length] = '\0';
        ast_free(l);
        ast_free(r);
        node->type = NODE_STRING;
        node->as.string.value = text;
        node->as.string.length = length;
    }
    return node;
}

/* ========================================================================
 * Error Reporting
 * ======================================================================== */
/* Starts reporting an error. After the first error of a statement the
   parser is in panic mode until it finds the next statement, and reports
   nothing in between, since those errors usually follow from the first. */
static bool begin_error(void) {
    if (ps.panic_mode || ps.stopped) {
        mg_diag_detach();
        return false;
    }
    ps.panic_mode = true;
    ps.had_error = true;
    return true;
}

static int compare_names(const void *left, const void *right) {
    const Token *a = *(const Token *const *)left;
    const Token *b = *(const Token *const *)right;
    if (a->length != b->length) return a->length < b->length ? -1 : 1;
    int order = memcmp(a->start, b->start, (size_t)a->length);
    if (order != 0) return order;
    return a->start < b->start ? -1 : a->start > b->start;
}

/* Reports the first name that a list holds twice. The names are `count`
   Tokens, `stride` bytes apart. `what` is as in "The parameter 'a' is
   declared twice." */
static void check_repeated_names(const Token *names, size_t stride, int count,
                                 const char *what, const char *repeated) {
    if (count < 2 || ps.panic_mode || ps.stopped) return;
    const Token **sorted = (const Token **)mg_xmalloc(sizeof(Token *) * (size_t)count);
    for (int i = 0; i < count; i++) {
        sorted[i] = (const Token *)((const char *)names + stride * (size_t)i);
    }
    qsort(sorted, (size_t)count, sizeof(Token *), compare_names);
    const Token *first = NULL;
    const Token *again = NULL;
    for (int i = 1; i < count; i++) {
        const Token *a = sorted[i - 1];
        const Token *b = sorted[i];
        if (a->length == b->length && memcmp(a->start, b->start, (size_t)a->length) == 0 &&
            (!again || b->start < again->start)) {
            first = a;
            again = b;
        }
    }
    free(sorted);
    if (!again) return;
    ps.had_error = true;
    mg_diag_error(again->start, again->length, again->line, "The %s '%.*s' is %s twice.", what,
                  again->length, again->start, repeated);
    mg_diag_label("the second one");
    mg_diag_related(first->start, first->length, first->line, "the first one is here");
}

static void advance_token(void);
static Token peek_next_token(void);
static bool skip_bracketed(Scanner *scanner);
static int line_indent(const char *at);
static void unparenthesized_key_error(const Token *first);

static bool is_keyword(MgTokenType type) {
    return type >= TOKEN_AND && type <= TOKEN_WHILE;
}

/* Where an error about `token` points. The end of the file points just
   after the last token, on the last line with code. */
static void token_place(Token *token, const char **at, int *length) {
    if (token->type == TOKEN_ERROR) {
        *at = ps.lex_error_at;
        *length = ps.lex_error_length;
    } else if (token->type == TOKEN_EOF && ps.previous.start && ps.previous.line > 0 &&
               ps.previous.type != TOKEN_EOF) {
        *at = ps.previous.start + ps.previous.length;
        *length = 1;
    } else {
        *at = token->start;
        *length = token->length;
    }
}

static void error_at(Token *token, const char *message) {
    if (!begin_error()) return;
    const char *at;
    int length;
    token_place(token, &at, &length);
    mg_diag_error(at, length, token->line, "%s", message);
    if (token->type == TOKEN_EOF) mg_diag_label("the file ends here");
    if (ps.after_lookup != NULL && token->start == ps.after_lookup) {
        mg_diag_hint("'a<b>' reads as a dict lookup. To compare twice, write "
                     "'a < b and b > c'.");
    }
}

static void error(const char *message) {
    error_at(&ps.previous, message);
}

static void error_current(const char *message) {
    error_at(&ps.current, message);
}

/* The error for `token`, a word from another language, where Magnesium
   has `word`. */
static void wrong_word_error(const Token *token, const char *word) {
    if (!begin_error()) return;
    mg_diag_error(token->start, token->length, token->line, "Use '%s', not '%.*s'.", word,
                  token->length, token->start);
    mg_diag_replacement(word, (int)strlen(word), token->length);
}

/* A short description of a token for "found ..." labels. */
static void describe_token(Token *token, char *out, size_t size) {
    switch (token->type) {
        case TOKEN_EOF: snprintf(out, size, "the end of the file"); break;
        case TOKEN_STRING:
        case TOKEN_INTERP_STRING: snprintf(out, size, "a string"); break;
        case TOKEN_NUMBER: snprintf(out, size, "the number %.*s", token->length, token->start); break;
        case TOKEN_IDENTIFIER: snprintf(out, size, "the name '%.*s'", token->length, token->start); break;
        default:
            if (is_keyword(token->type)) {
                snprintf(out, size, "the keyword '%.*s'", token->length, token->start);
            } else {
                snprintf(out, size, "'%.*s'", token->length, token->start);
            }
            break;
    }
}

/* What a token type looks like in "expected ... here" labels, or NULL. */
static const char *expected_text(MgTokenType type) {
    switch (type) {
        case TOKEN_LEFT_PAREN: return "'('";
        case TOKEN_RIGHT_PAREN: return "')'";
        case TOKEN_LEFT_BRACE: return "'{'";
        case TOKEN_RIGHT_BRACE: return "'}'";
        case TOKEN_RIGHT_BRACKET: return "']'";
        case TOKEN_COMMA: return "','";
        case TOKEN_COLON: return "':'";
        case TOKEN_EQUAL: return "'='";
        case TOKEN_GREATER: return "'>'";
        case TOKEN_LESS: return "'<'";
        case TOKEN_IDENTIFIER: return "a name";
        case TOKEN_STRING: return "a string";
        case TOKEN_NUMBER: return "a number";
        case TOKEN_THEN: return "'then'";
        case TOKEN_END: return "'end'";
        case TOKEN_IN: return "'in'";
        case TOKEN_CATCH: return "'catch'";
        default: return NULL;
    }
}

/* The error for a missing `type`: at the token found instead, or just
   after the previous token when the next one starts a new line, since the
   missing text most likely belongs at the end of that line. `hint` may be
   NULL; a hint about what was found instead takes its place. */
static void error_expected_hint(MgTokenType type, const char *message, const char *hint) {
    Token *found = &ps.current;
    if (ps.function_word.start && found->start == ps.function_body && !ps.function_reported) {
        wrong_word_error(&ps.function_word, "fn");
        ps.function_reported = true;
        return;
    }
    /* A keyword followed by what follows a name, as in `let while = 1`,
       was meant as a name. Otherwise, as in `fn f( return 1 end`, something
       before it is missing and the usual error says what. */
    MgTokenType after = TOKEN_EOF;
    if (type == TOKEN_IDENTIFIER && is_keyword(found->type)) after = peek_next_token().type;
    if (type == TOKEN_IDENTIFIER && is_keyword(found->type) &&
        (after == TOKEN_EQUAL || after == TOKEN_COMMA || after == TOKEN_COLON ||
         after == TOKEN_RIGHT_PAREN || after == TOKEN_LEFT_PAREN || after == TOKEN_DOT ||
         after == TOKEN_IN)) {
        if (!begin_error()) return;
        mg_diag_error(found->start, found->length, found->line,
                      "'%.*s' is a keyword, so it cannot be a name.", found->length,
                      found->start);
        mg_diag_label("keyword");
        mg_diag_hint("Use another name, such as '%.*s_value'.", found->length, found->start);
        /* Read on with the keyword as the name, so it does not also start
           a statement of its own. */
        advance_token();
        ps.panic_mode = false;
        return;
    }
    const char *what = expected_text(type);
    bool after_previous = found->type == TOKEN_EOF ||
                          (ps.previous.start && ps.previous.line > 0 &&
                           found->line > ps.previous.line &&
                           ps.previous.type != TOKEN_ERROR);
    if (found->type == TOKEN_ERROR) after_previous = false;
    if (after_previous && ps.previous.start && ps.previous.line > 0) {
        if (!begin_error()) return;
        mg_diag_error(ps.previous.start + ps.previous.length, 1, ps.previous.line, "%s",
                      message);
        if (what) mg_diag_label("expected %s here", what);
    } else {
        if (!begin_error()) return;
        const char *at;
        int length;
        token_place(found, &at, &length);
        mg_diag_error(at, length, found->line, "%s", message);
        char text[96];
        describe_token(found, text, sizeof(text));
        mg_diag_label("found %s", text);
    }
    if (found->type == TOKEN_EQUAL && type != TOKEN_EQUAL) {
        mg_diag_hint("To compare two values, use '=='.");
    } else if (ps.after_lookup != NULL && found->start == ps.after_lookup) {
        mg_diag_hint("'a<b>' reads as a dict lookup. To compare twice, write "
                     "'a < b and b > c'.");
    } else if (hint) {
        mg_diag_hint("%s", hint);
    }
}

static void error_expected(MgTokenType type, const char *message) {
    error_expected_hint(type, message, NULL);
}

/* A lexical error, at the text the scanner could not read. */
static void lexical_error(const char *message) {
    if (!begin_error()) return;
    const char *at = ps.lex_error_at;
    char c = at ? at[0] : '\0';
    if (strcmp(message, "Unexpected character.") == 0) {
        unsigned char byte = (unsigned char)c;
        if (byte >= 0x21 && byte < 0x7f) {
            mg_diag_error(at, 1, ps.current.line, "Unexpected character '%c'.", c);
        } else {
            mg_diag_error(at, 1, ps.current.line, "Unexpected byte 0x%02X.", byte);
            mg_diag_hint("Outside strings and comments, Magnesium uses only ASCII.");
        }
        mg_diag_label("not valid here");
        switch (c) {
            case '#': mg_diag_hint("Comments start with //."); break;
            case '\'': mg_diag_hint("Strings use double quotes, as in \"text\"."); break;
            case '|': mg_diag_hint("Use 'or', or bit.bor(a, b) for a bitwise or."); break;
            case '^': mg_diag_hint("Use math.pow(a, b) for a power, or bit.bxor(a, b) for a "
                                   "bitwise xor."); break;
            case '~': mg_diag_hint("Use bit.bnot(a) for a bitwise not."); break;
            case '$': mg_diag_hint("To put a value in a string, write _\"total: {x}\"."); break;
            case '`': mg_diag_hint("Strings use double quotes. To put a value in one, write "
                                   "_\"total: {x}\"."); break;
            default: break;
        }
        return;
    }
    if (strcmp(message, "This comment is never closed.") == 0) {
        /* Everything after it is inside the comment. */
        mg_diag_error(at, 4, ps.current.line, "%s", message);
        mg_diag_label("no closing ']]'");
        mg_diag_hint("End it with ']]', or write '//' for a comment of one line.");
        ps.stopped = true;
        return;
    }
    mg_diag_error(at, ps.lex_error_length, ps.current.line, "%s", message);
    if (strcmp(message, "This string is never closed.") == 0) {
        mg_diag_label("no closing '\"'");
        mg_diag_hint("End it with '\"'. Inside a string, write a quote as \\\".");
    } else if (strcmp(message, "Expected hex digits after '0x'.") == 0) {
        mg_diag_hint("For example: 0xFF.");
    } else if (strcmp(message, "A '_' in a number must stand between two digits.") == 0) {
        mg_diag_hint("For example: 1_000_000.");
    } else if (strcmp(message, "Expected digits after the 'e' in a number.") == 0) {
        mg_diag_hint("For example: 1e6 or 2.5e-3.");
    } else if (strcmp(message, "A number cannot be followed by a letter.") == 0) {
        mg_diag_hint("Put a space or an operator between them.");
    }
}

/* ========================================================================
 * Token Stream
 * ======================================================================== */
static void advance_token(void) {
    ps.previous = ps.current;

    for (;;) {
        ps.current = scan_token(&ps.scanner);
        if (ps.current.type != TOKEN_ERROR) break;
        ps.lex_error_at = ps.scanner.start;
        ps.lex_error_length = (int)(ps.scanner.current - ps.scanner.start);
        if (ps.lex_error_length < 1) ps.lex_error_length = 1;
        lexical_error(ps.current.start);
    }
}

/* Skips the rest of the text, after an error that nothing can follow. */
static void stop_reading(void) {
    ps.stopped = true;
    ps.scanner.current += strlen(ps.scanner.current);
    advance_token();
}

/* Enters one more level of nesting; the caller leaves it with
   ps.nesting--. Past MG_MAX_NESTING levels it reports that instead, stops
   reading and returns false. */
static bool enter_nesting(void) {
    if (ps.nesting <= MG_MAX_NESTING) {
        ps.nesting++;
        return true;
    }
    if (!ps.stopped) {
        if (begin_error()) {
            mg_diag_error(ps.current.start, ps.current.length, ps.current.line,
                          "This code is nested more than %d levels deep.", MG_MAX_NESTING);
            mg_diag_hint("Move the inner part into a function or a variable of its own.");
        }
        stop_reading();
    }
    return false;
}

static bool check(MgTokenType type) {
    return ps.current.type == type;
}

static bool match_token(MgTokenType type) {
    if (!check(type)) return false;
    advance_token();
    return true;
}

static void consume(MgTokenType type, const char *message) {
    if (ps.current.type == type) {
        advance_token();
        return;
    }
    error_expected(type, message);
}

/* consume, with a hint on how to fix it. */
static void consume_hint(MgTokenType type, const char *message, const char *hint) {
    if (ps.current.type == type) {
        advance_token();
        return;
    }
    error_expected_hint(type, message, hint);
}

/* Consumes the bracket that closes `opener`, or reports it missing and
   points back at where `opener` opened `what` ("the array", ...). */
static void consume_closing(MgTokenType type, Token *opener, const char *message,
                            const char *what) {
    if (ps.current.type == type) {
        advance_token();
        return;
    }
    if (ps.panic_mode) {
        mg_diag_detach();
        return;
    }
    error_expected(type, message);
    if (ps.function_reported && ps.current.start == ps.function_body) return;
    if (opener && opener->start && opener->type != TOKEN_EOF) {
        mg_diag_related(opener->start, opener->length, opener->line, "%s starts here", what);
    }
}

/* The indentation of the line that holds `at`: its leading spaces and
   tabs, a tab counting as four. */
static int line_indent(const char *at) {
    if (!at || !ps.source || at < ps.source) return -1;
    const char *start = at;
    while (start > ps.source && start[-1] != '\n') start--;
    int indent = 0;
    for (const char *p = start; p < at && (*p == ' ' || *p == '\t'); p++) {
        indent += *p == '\t' ? 4 : 1;
    }
    return indent;
}

/* What each opener's block is called in errors. */
static const char *block_name(MgTokenType type) {
    switch (type) {
        case TOKEN_IF: return "'if' block";
        case TOKEN_FOR: return "'for' loop";
        case TOKEN_WHILE: return "'while' loop";
        case TOKEN_LOOP: return "'loop'";
        case TOKEN_TRY: return "'try' block";
        case TOKEN_STRUCT: return "struct";
        default: return "function";
    }
}

/* Consumes the 'end' of the block that `opener` ('if', 'fn', ...) began.
   At the end of the file the error points at the opener, which is the
   block that was left open, or at a block an 'end' indented like an outer
   block closed instead. */
static void consume_end(Token *opener, const char *what) {
    if (ps.current.type == TOKEN_END) {
        if (!ps.has_misaligned && opener && opener->start) {
            int opener_indent = line_indent(opener->start);
            int end_indent = line_indent(ps.current.start);
            if (end_indent >= 0 && end_indent < opener_indent &&
                ps.current.line > opener->line) {
                ps.has_misaligned = true;
                ps.misaligned_opener = *opener;
                ps.misaligned_end = ps.current;
            }
        }
        advance_token();
        return;
    }
    if (ps.panic_mode) {
        mg_diag_detach();
        return;
    }
    if (ps.current.type == TOKEN_EOF && ps.has_misaligned) {
        if (!begin_error()) return;
        Token *open = &ps.misaligned_opener;
        const char *name = block_name(open->type);
        mg_diag_error(open->start, open->length, open->line, "This %s has no 'end'.", name);
        mg_diag_label("never closed");
        mg_diag_related(ps.misaligned_end.start, ps.misaligned_end.length,
                        ps.misaligned_end.line, "this 'end' is indented like the outer block");
        mg_diag_hint("Add 'end' after the last line of the %s.", name);
        return;
    }
    if (ps.current.type == TOKEN_EOF && opener && opener->start) {
        if (!begin_error()) return;
        mg_diag_error(opener->start, opener->length, opener->line, "This %s has no 'end'.",
                      what);
        mg_diag_label("never closed");
        mg_diag_hint("Add 'end' after the last line of the %s.", what);
        return;
    }
    char message[160];
    snprintf(message, sizeof(message), "Expected 'end' to close the %s from line %d.", what,
             opener ? opener->line : ps.previous.line);
    error_expected(TOKEN_END, message);
    if (opener && opener->start) {
        mg_diag_related(opener->start, opener->length, opener->line, "the %s starts here", what);
    }
}

/* Records the source text that errors about `node` point at. */
static ASTNode *place_at(ASTNode *node, const Token *token) {
    node->start = token->start;
    node->length = token->length;
    return node;
}

static ASTNode *place_like(ASTNode *node, const ASTNode *from) {
    if (from) {
        node->start = from->start;
        node->length = from->length;
    }
    return node;
}

/* Marks from `open` through the token just consumed, when both are on one
   line, as for `[i]` or `<key>`. */
static ASTNode *place_span(ASTNode *node, const Token *open) {
    node->start = open->start;
    node->length = open->length;
    if (ps.previous.line == open->line && ps.previous.start >= open->start) {
        node->length = (int)(ps.previous.start + ps.previous.length - open->start);
    }
    return node;
}

/* After an error, skips tokens up to the next statement boundary. */
static void synchronize(void) {
    ps.panic_mode = false;

    while (ps.current.type != TOKEN_EOF) {
        /* Stop at likely statement boundaries */
        switch (ps.current.type) {
            case TOKEN_LET:
            case TOKEN_CONST:
            case TOKEN_FN:
            case TOKEN_STRUCT:
            case TOKEN_ENUM:
            case TOKEN_IF:
            case TOKEN_FOR:
            case TOKEN_LOOP:
            case TOKEN_WHILE:
            case TOKEN_RETURN:
            case TOKEN_DEFER:
            case TOKEN_IMPORT:
            case TOKEN_EXPORT:
            case TOKEN_END:
                return;
            default:
                break;
        }
        advance_token();
    }
}

/* ========================================================================
 * Expression Parsing (Pratt-style precedence climbing)
 * ======================================================================== */
static ASTNode *parse_expression(void);
static ASTNode *parse_precedence(int min_prec);
static ASTNode *parse_declaration(void);
static ASTNode *parse_statement(void);
static MgTypeRef *parse_type_ref(void);

static bool token_matches(Token *token, const char *text) {
    int len = (int)strlen(text);
    return token->length == len && memcmp(token->start, text, (size_t)len) == 0;
}

static Token peek_next_token(void) {
    Scanner lookahead = ps.scanner;
    return scan_token(&lookahead);
}

static bool check_identifier_text(const char *text) {
    return check(TOKEN_IDENTIFIER) && token_matches(&ps.current, text);
}

/* Decodes the escape sequences in the body of a string literal and returns a
 * NUL-terminated copy; the decoded length (which may include \0 bytes) goes to
 * out_length. A backslash before a line break continues the string on the
 * next line. \{ and \} are only valid in interpolated strings. Unknown escapes
 * are reported at `token`. */
static char *decode_string_body(const char *body, int length, bool interpolated,
                                Token *token, int *out_length) {
    if (length < 0) length = 0;
    char *out = (char *)malloc((size_t)length + 1);
    if (!out) {
        mg_fatal("Out of memory decoding string literal.");
    }

    int n = 0;
    for (int i = 0; i < length; i++) {
        char c = body[i];
        if (c != '\\' || i + 1 >= length) {
            out[n++] = c;
            continue;
        }
        char escape = body[++i];
        switch (escape) {
            case 'n':  out[n++] = '\n'; break;
            case 't':  out[n++] = '\t'; break;
            case 'r':  out[n++] = '\r'; break;
            case '0':  out[n++] = '\0'; break;
            case '\\': out[n++] = '\\'; break;
            case '"':  out[n++] = '"'; break;
            case '\n': break;
            case '\r':
                if (i + 1 < length && body[i + 1] == '\n') i++;
                break;
            case '{':
            case '}':
                if (interpolated) {
                    out[n++] = escape;
                    break;
                }
                /* fall through */
            default: {
                char message[96];
                unsigned char byte = (unsigned char)escape;
                if (byte >= 0x20 && byte < 0x7f) {
                    snprintf(message, sizeof(message), "Unknown escape '\\%c'.", escape);
                } else {
                    snprintf(message, sizeof(message), "Unknown escape: '\\' and byte 0x%02X.",
                             byte);
                }
                if (begin_error()) {
                    mg_diag_error(body + i - 1, 2, token->line, "%s", message);
                    mg_diag_label("unknown escape");
                    mg_diag_hint("Write \\\\ for a backslash. The escapes are \\n, \\t, \\r, "
                                 "\\0, \\\\ and \\\"%s.", interpolated ? ", and \\{ and \\}" : "");
                }
                out[n++] = escape;
                break;
            }
        }
    }
    out[n] = '\0';
    *out_length = n;
    return out;
}

static MgTypeRef *parse_type_ref_inner(void);

static MgTypeRef *parse_named_type_from_previous(void) {
    MgTypeRef *type = type_ref_alloc(MG_TYPE_NAME, ps.previous.line);
    type->as.name.name = ps.previous;
    if (ps.previous.type == TOKEN_IDENTIFIER && match_token(TOKEN_DOT)) {
        type->as.name.module = type->as.name.name;
        consume(TOKEN_IDENTIFIER, "Expected the name of a type after '.'.");
        type->as.name.name = ps.previous;
    }
    return type;
}

static MgTypeRef *parse_shape_or_dict_type(void) {
    int line = ps.previous.line;

    if (check(TOKEN_IDENTIFIER)) {
        Token next = peek_next_token();
        if (next.type == TOKEN_COLON) {
            MgTypeRef *shape = type_ref_alloc(MG_TYPE_SHAPE, ps.current.line);
            if (!check(TOKEN_GREATER)) {
                do {
                    if (check(TOKEN_GREATER)) break;  /* a trailing comma */
                    consume(TOKEN_IDENTIFIER, "Expected a field name in the data shape.");
                    Token field_name = ps.previous;
                    consume(TOKEN_COLON, "Expected ':' after the field name.");
                    MgTypeRef *field_type = parse_type_ref();
                    type_field_list_write(shape, field_name, field_type);
                    if (check(TOKEN_GREATER)) break;
                } while (match_token(TOKEN_COMMA));
            }
            consume(TOKEN_GREATER, "Expected '>' to close the data shape.");
            return shape;
        }
    }

    MgTypeRef *dict = type_ref_alloc(MG_TYPE_DICT, line);
    dict->as.dict.key = parse_type_ref();
    consume(TOKEN_COMMA, "Expected ',' between the key and value types.");
    dict->as.dict.value = parse_type_ref();
    consume(TOKEN_GREATER, "Expected '>' to close the dict type.");
    return dict;
}

static MgTypeRef *parse_function_type(void) {
    MgTypeRef *type = type_ref_alloc(MG_TYPE_FUNCTION, ps.previous.line);
    consume(TOKEN_LEFT_PAREN, "Expected '(' after 'fn'.");

    int capacity = 0;
    if (!check(TOKEN_RIGHT_PAREN)) {
        do {
            if (check(TOKEN_RIGHT_PAREN)) break;  /* a trailing comma */
            if (type->as.function.param_count >= capacity) {
                capacity = capacity < 4 ? 4 : capacity * 2;
                type->as.function.params = (MgTypeRef **)mg_xrealloc(
                    type->as.function.params, sizeof(MgTypeRef *) * capacity);
            }
            type->as.function.params[type->as.function.param_count++] = parse_type_ref();
        } while (match_token(TOKEN_COMMA));
    }

    consume(TOKEN_RIGHT_PAREN, "Expected ')' after the parameter types.");
    if (match_token(TOKEN_COLON)) {
        type->as.function.return_type = parse_type_ref();
    } else {
        Token null_tok = {TOKEN_NULL, "null", 4, ps.previous.line};
        MgTypeRef *ret = type_ref_alloc(MG_TYPE_NAME, ps.previous.line);
        ret->as.name.name = null_tok;
        type->as.function.return_type = ret;
    }
    return type;
}

static MgTypeRef *parse_type_ref(void) {
    if (!enter_nesting()) {
        return type_ref_alloc(MG_TYPE_NAME, ps.previous.line);
    }
    MgTypeRef *type = parse_type_ref_inner();
    ps.nesting--;
    /* T? is T or null. */
    while (match_token(TOKEN_QUESTION)) {
        if (type->kind == MG_TYPE_OPTIONAL) continue;
        MgTypeRef *optional = type_ref_alloc(MG_TYPE_OPTIONAL, type->line);
        optional->as.optional.element = type;
        type = optional;
    }
    return type;
}

static MgTypeRef *parse_type_ref_inner(void) {
    if (match_token(TOKEN_LEFT_BRACKET)) {
        MgTypeRef *type = type_ref_alloc(MG_TYPE_ARRAY, ps.previous.line);
        type->as.array.element = parse_type_ref();
        consume(TOKEN_RIGHT_BRACKET, "Expected ']' after the element type.");
        return type;
    }

    if (match_token(TOKEN_AMPERSAND)) {
        consume(TOKEN_LESS, "Expected '<' after '&'.");
        return parse_shape_or_dict_type();
    }

    if (match_token(TOKEN_FN)) {
        return parse_function_type();
    }

    if (match_token(TOKEN_IDENTIFIER) || match_token(TOKEN_NULL)) {
        return parse_named_type_from_previous();
    }

    error_current("Expected type.");
    advance_token();
    Token any_tok = {TOKEN_IDENTIFIER, "any", 3, ps.previous.line};
    MgTypeRef *fallback = type_ref_alloc(MG_TYPE_NAME, ps.previous.line);
    fallback->as.name.name = any_tok;
    return fallback;
}

/* --- Primary expressions --- */

static ASTNode *parse_number(void) {
    Token token = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_NUMBER, token.line), &token);
    if (token.length > 2 && token.start[0] == '0' &&
        (token.start[1] == 'x' || token.start[1] == 'X')) {
        /* Numbers are doubles, which hold whole numbers exactly up to 2^53. */
        const uint64_t exact_limit = (uint64_t)1 << 53;
        uint64_t value = 0;
        bool too_large = false;
        for (int i = 2; i < token.length; i++) {
            char c = token.start[i];
            if (c == '_') continue;
            int digit = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
            if (value > (exact_limit - (uint64_t)digit) / 16) {
                too_large = true;
                break;
            }
            value = value * 16 + (uint64_t)digit;
        }
        if (too_large) {
            error("This hex number is too large.");
            mg_diag_hint("The limit is 0x20_0000_0000_0000 (2^53). Past it, whole numbers are "
                         "not exact.");
        }
        node->as.number.value = (double)value;
        return node;
    }
    double value = mg_decimal_to_double(token.start, (size_t)token.length);
    if (isinf(value)) {
        error("This number is too large.");
        mg_diag_hint("The largest number is about 1.8e308.");
    }
    node->as.number.value = value;
    return node;
}

static ASTNode *parse_string_node(void) {
    Token token = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_STRING, token.line), &token);
    node->as.string.value = decode_string_body(token.start + 1, token.length - 2, false,
                                               &token, &node->as.string.length);
    return node;
}

static ASTNode *append_interp_part(ASTNode *result, ASTNode *part, int line,
                                   const Token *string) {
    if (!result) return part;
    ASTNode *cat = place_at(ast_alloc(NODE_BINARY, line), string);
    cat->as.binary.op = TOKEN_PLUS;
    cat->as.binary.left = result;
    cat->as.binary.right = part;
    return cat;
}

static ASTNode *parse_interp_string(void) {
    Token token = ps.previous;
    int line = ps.previous.line;
    /* Extract content between _" and " */
    const char *src = ps.previous.start + 2; /* skip _" */
    int total_len = ps.previous.length - 3;  /* exclude _" and closing " */
    if (total_len < 0) total_len = 0;

    /* Build a chain of string concat: "literal" + tostring(expr) + "literal" + ... */
    ASTNode *result = NULL;
    int pos = 0;

    while (pos < total_len) {
        /* Find next '{' */
        int seg_start = pos;
        while (pos < total_len) {
            if (src[pos] == '\\' && pos + 1 < total_len) {
                pos += 2;
                continue;
            }
            if (src[pos] == '{') break;
            pos++;
        }

        /* Emit literal segment if non-empty */
        if (pos > seg_start) {
            ASTNode *lit = place_at(ast_alloc(NODE_STRING, line), &token);
            lit->as.string.value = decode_string_body(src + seg_start, pos - seg_start, true,
                                                      &token, &lit->as.string.length);
            result = append_interp_part(result, lit, line, &token);
        }

        if (pos >= total_len) break;

        /* Skip '{' */
        pos++;
        int expr_start = pos;
        int brace_depth = 1;
        bool in_string = false;
        while (pos < total_len && brace_depth > 0) {
            if (src[pos] == '\\' && pos + 1 < total_len) {
                pos += 2;
                continue;
            }
            if (src[pos] == '"') {
                in_string = !in_string;
            } else if (!in_string && src[pos] == '{') {
                brace_depth++;
            } else if (!in_string && src[pos] == '}') {
                brace_depth--;
            }
            if (brace_depth > 0) pos++;
        }
        int expr_len = pos - expr_start;
        if (pos < total_len) pos++; /* skip '}' */

        if (expr_len > 0) {
            /*
             * Always use the normal lexer/parser.  Besides keeping interpolation
             * semantics in sync with ordinary expressions, this recognizes
             * keyword literals such as true, false, and null correctly.
             * The closing '}' naturally terminates parse_expression().
             */
            ParserState saved = ps;
            ps.scanner.start = src + expr_start;
            ps.scanner.current = src + expr_start;
            ps.scanner.line = line;
            ps.current = (Token){0};
            ps.previous = (Token){0};
            ps.had_error = false;
            ps.panic_mode = false;

            advance_token();
            ASTNode *expr = parse_expression();
            if (!check(TOKEN_RIGHT_BRACE)) {
                error_current("Expected '}' after interpolation expression.");
            }
            bool interpolation_error = ps.had_error;
            bool stopped = ps.stopped;
            int looked_ahead = ps.looked_ahead;
            ps = saved;
            ps.looked_ahead = looked_ahead;
            if (interpolation_error) ps.had_error = true;
            if (stopped) stop_reading();

            /* Wrap in __builtin_tostring() call */
            ASTNode *tostr_id = place_like(ast_alloc(NODE_IDENTIFIER, line), expr);
            Token ts_tok = {TOKEN_IDENTIFIER, "__builtin_tostring", 18, line};
            tostr_id->as.identifier.name = ts_tok;
            tostr_id->as.identifier.is_global = false;

            ASTNode *call = place_like(ast_alloc(NODE_CALL, line), expr);
            call->as.call.callee = tostr_id;
            node_list_init(&call->as.call.args);
            node_list_write(&call->as.call.args, expr);

            result = append_interp_part(result, call, line, &token);
        }
    }

    if (!result) {
        result = place_at(ast_alloc(NODE_STRING, line), &token);
        result->as.string.value = (char *)mg_xmalloc(1);
        result->as.string.value[0] = '\0';
        result->as.string.length = 0;
    }

    return result;
}

static ASTNode *parse_bool(bool value) {
    ASTNode *node = place_at(ast_alloc(NODE_BOOL, ps.previous.line), &ps.previous);
    node->as.boolean.value = value;
    return node;
}

static ASTNode *parse_null(void) {
    return place_at(ast_alloc(NODE_NULL, ps.previous.line), &ps.previous);
}

static ASTNode *parse_identifier_node(void) {
    ASTNode *node = place_at(ast_alloc(NODE_IDENTIFIER, ps.previous.line), &ps.previous);
    node->as.identifier.name = ps.previous;
    node->as.identifier.is_global = false;
    return node;
}

static ASTNode *parse_global_identifier(void) {
    consume(TOKEN_IDENTIFIER, "Expected a name after '@'.");
    ASTNode *node = place_at(ast_alloc(NODE_IDENTIFIER, ps.previous.line), &ps.previous);
    node->as.identifier.name = ps.previous;
    node->as.identifier.is_global = true;
    return node;
}

static ASTNode *parse_grouping(void) {
    Token open = ps.previous;
    ASTNode *expr = parse_expression();
    consume_closing(TOKEN_RIGHT_PAREN, &open, "Expected ')' to close the parenthesis.",
                    "the parenthesis");
    return expr;
}

static ASTNode *parse_array_literal(void) {
    Token open = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_ARRAY_LITERAL, ps.previous.line), &open);
    node_list_init(&node->as.array_literal.items);

    if (!check(TOKEN_RIGHT_BRACKET)) {
        do {
            if (check(TOKEN_RIGHT_BRACKET)) break;  /* a trailing comma */
            node_list_write(&node->as.array_literal.items, parse_expression());
        } while (match_token(TOKEN_COMMA));
    }

    consume_closing(TOKEN_RIGHT_BRACKET, &open, "Expected ']' to close the array.",
                    "the array");
    return node;
}

static ASTNode *parse_dict_literal(Token *open) {
    ASTNode *node = place_at(ast_alloc(NODE_DICT_LITERAL, ps.previous.line), open);
    node->length = (int)(ps.previous.start + ps.previous.length - open->start);
    kv_list_init(&node->as.dict_literal.entries);

    if (!check(TOKEN_GREATER)) {
        do {
            if (check(TOKEN_GREATER)) break;  /* a trailing comma */
            ASTNode *key;
            if (check(TOKEN_IDENTIFIER)) {
                advance_token();
                key = place_at(ast_alloc(NODE_STRING, ps.previous.line), &ps.previous);
                key->as.string.value = (char *)mg_xmalloc(ps.previous.length + 1);
                memcpy(key->as.string.value, ps.previous.start, ps.previous.length);
                key->as.string.value[ps.previous.length] = '\0';
                key->as.string.length = ps.previous.length;
            } else if (check(TOKEN_STRING)) {
                advance_token();
                key = parse_string_node();
            } else if (check(TOKEN_NUMBER)) {
                advance_token();
                key = parse_number();
            } else if (check(TOKEN_MINUS)) {
                advance_token();
                consume(TOKEN_NUMBER, "Expected a number after '-' in a dict key.");
                Token minus_place = ps.previous;
                key = place_at(parse_number(), &minus_place);
                key->as.number.value = -key->as.number.value;
            } else if (check(TOKEN_TRUE) || check(TOKEN_FALSE)) {
                advance_token();
                key = parse_bool(ps.previous.type == TOKEN_TRUE);
            } else {
                error_current("Expected a key in the dict literal: a name, a string, a number, "
                              "true or false. Set any other key with d[key] = value.");
                key = ast_alloc(NODE_NULL, ps.current.line);
            }

            consume_hint(TOKEN_EQUAL, "Expected '=' after the key.",
                 "A dict entry is written as 'name = value'.");
            ASTNode *value = parse_precedence(6); /* PREC_RANGE, so the closing '>' is not read as greater-than */
            kv_list_write(&node->as.dict_literal.entries, key, value);

            if (check(TOKEN_GREATER)) break;
        } while (match_token(TOKEN_COMMA));
    }

    consume_closing(TOKEN_GREATER, open, "Expected '>' to close the dict.", "the dict");
    return node;
}

static ASTNode *parse_expression_block(ASTNode *(*read)(void));
static ASTNode *parse_fn_declaration(void);
static ASTNode *parse_try_expression(void);

/* The error for a token that cannot start an expression, saying what it
   most likely means. */
static void expected_expression_error(void) {
    Token *found = &ps.current;
    if (found->type == TOKEN_END && ps.function_word.start &&
        (found->line == ps.function_word.line ||
         line_indent(found->start) == line_indent(ps.function_word.start))) {
        /* This 'end' closes a function written with 'function'. */
        if (ps.function_reported) {
            ps.panic_mode = true;
            mg_diag_detach();
        } else {
            wrong_word_error(&ps.function_word, "fn");
        }
        ps.function_word.start = NULL;
        return;
    }
    const char *message = "Expected an expression.";
    const char *hint = NULL;
    switch (found->type) {
        case TOKEN_END:
            message = "This 'end' does not close anything.";
            hint = "Remove it, or check that the block it should close starts with 'if', "
                   "'fn', 'for', 'while', 'loop', 'try' or 'struct'.";
            break;
        case TOKEN_ELSE:
        case TOKEN_ELSEIF:
            message = found->type == TOKEN_ELSE ? "This 'else' has no 'if' before it."
                                                : "This 'elseif' has no 'if' before it.";
            hint = "An 'if' ends at its 'end', so put 'elseif' and 'else' before that 'end'.";
            break;
        case TOKEN_CATCH:
            message = "This 'catch' has no 'try' before it.";
            break;
        case TOKEN_THEN:
            message = "This 'then' has no 'if' before it.";
            break;
        case TOKEN_PLUS:
            if (ps.previous.type == TOKEN_PLUS) {
                message = "Magnesium has no '++' operator.";
                hint = "Write x += 1.";
            }
            break;
        case TOKEN_EOF:
            message = "Expected an expression, but the file ends here.";
            break;
        default:
            break;
    }
    if (!begin_error()) return;
    const char *at;
    int length;
    token_place(found, &at, &length);
    mg_diag_error(at, length, found->line, "%s", message);
    if (found->type != TOKEN_EOF) {
        char text[96];
        describe_token(found, text, sizeof(text));
        mg_diag_label("found %s", text);
    }
    if (hint) mg_diag_hint("%s", hint);
}

/* Primary */
static ASTNode *parse_primary(void) {
    if (match_token(TOKEN_NUMBER)) return parse_number();
    if (match_token(TOKEN_STRING)) return parse_string_node();
    if (match_token(TOKEN_INTERP_STRING)) return parse_interp_string();
    if (match_token(TOKEN_TRUE)) return parse_bool(true);
    if (match_token(TOKEN_FALSE)) return parse_bool(false);
    if (match_token(TOKEN_NULL)) return parse_null();
    if (match_token(TOKEN_IDENTIFIER)) {
        /* Check for struct literal: Name { field = val, ... } */
        if (check(TOKEN_LEFT_BRACE)) {
            Token name = ps.previous;
            advance_token(); /* consume '{' */
            Token open = ps.previous;
            ASTNode *node = place_at(ast_alloc(NODE_STRUCT_LITERAL, name.line), &name);
            node->as.struct_literal.name = name;
            kv_list_init(&node->as.struct_literal.fields);

            if (!check(TOKEN_RIGHT_BRACE)) {
                do {
                    if (check(TOKEN_RIGHT_BRACE)) break;  /* a trailing comma */
                    consume(TOKEN_IDENTIFIER, "Expected a field name.");
                    ASTNode *key = place_at(ast_alloc(NODE_STRING, ps.previous.line), &ps.previous);
                    key->as.string.value = (char *)mg_xmalloc(ps.previous.length + 1);
                    memcpy(key->as.string.value, ps.previous.start, ps.previous.length);
                    key->as.string.value[ps.previous.length] = '\0';
                    key->as.string.length = ps.previous.length;

                    consume_hint(TOKEN_EQUAL, "Expected '=' after the field name.",
                                 "Set each field as in 'Point { x = 1 }'.");
                    ASTNode *value = parse_expression();
                    kv_list_write(&node->as.struct_literal.fields, key, value);
                } while (match_token(TOKEN_COMMA));
            }

            consume_closing(TOKEN_RIGHT_BRACE, &open, "Expected '}' to close the struct value.",
                            "the struct value");
            int count = node->as.struct_literal.fields.count;
            if (count > 1) {
                Token *fields = (Token *)mg_xmalloc(sizeof(Token) * (size_t)count);
                for (int i = 0; i < count; i++) {
                    ASTNode *key = node->as.struct_literal.fields.pairs[i].key;
                    fields[i] = (Token){TOKEN_IDENTIFIER, key->start, key->length, key->line};
                }
                check_repeated_names(fields, sizeof(Token), count, "field", "given a value");
                free(fields);
            }
            return node;
        }
        if (check(TOKEN_LEFT_PAREN) && token_matches(&ps.previous, "function")) {
            Scanner lookahead = ps.scanner;
            ps.function_word = ps.previous;
            ps.function_body =
                skip_bracketed(&lookahead) ? scan_token(&lookahead).start : NULL;
            ps.function_reported = false;
        }
        return parse_identifier_node();
    }
    if (match_token(TOKEN_AT)) return parse_global_identifier();
    if (match_token(TOKEN_LEFT_PAREN)) return parse_grouping();
    if (match_token(TOKEN_LEFT_BRACKET)) return parse_array_literal();
    if (match_token(TOKEN_AMPERSAND)) {
        Token open = ps.previous;
        consume_hint(TOKEN_LESS, "Expected '<' after '&'.", "A dict is written as &< a = 1 >.");
        return parse_dict_literal(&open);
    }
    if (match_token(TOKEN_FN)) return parse_expression_block(parse_fn_declaration);
    if (match_token(TOKEN_TRY)) return parse_expression_block(parse_try_expression);

    expected_expression_error();
    advance_token();
    return place_at(ast_alloc(NODE_NULL, ps.previous.line), &ps.previous);
}

/* Postfix: calls, indexing, dict lookups, field access and '?'.
 *
 * A '<' after an expression is either a dict lookup or a comparison. The
 * rule is decided from the key's own tokens only: `expr<KEY>` is a lookup
 * exactly when KEY is one operand immediately followed by '>'. An operand is
 * an optional '@' global or a name, literal or parenthesized expression,
 * followed by any chain of '.name', '[...]', '(...)' and nested '<operand>'
 * lookups. Whitespace and line breaks never change the result. */

typedef enum {
    LESS_IS_COMPARISON,
    LESS_IS_LOOKUP,
    LESS_IS_UNPARENTHESIZED_LOOKUP
} LessKind;

/* How far the search for a badly written lookup key reads, and how many
   tokens all lookups read ahead once the code has an error. Both only affect
   which error is reported, and keep the time to read bad code linear. */
#define LOOKUP_KEY_TOKENS 200
#define LOOK_AHEAD_AFTER_ERROR 100000

static Token look_ahead(Scanner *scanner) {
    if (ps.looked_ahead < INT_MAX) ps.looked_ahead++;
    return scan_token(scanner);
}

/* Consumes tokens up to and including the bracket that closes the one just
 * consumed. Fails at the end of input or on a lexical error. */
static bool skip_bracketed(Scanner *scanner) {
    int depth = 1;
    for (;;) {
        Token token = look_ahead(scanner);
        switch (token.type) {
            case TOKEN_EOF:
            case TOKEN_ERROR:
                return false;
            case TOKEN_LEFT_PAREN:
            case TOKEN_LEFT_BRACKET:
            case TOKEN_LEFT_BRACE:
                depth++;
                break;
            case TOKEN_RIGHT_PAREN:
            case TOKEN_RIGHT_BRACKET:
            case TOKEN_RIGHT_BRACE:
                if (--depth == 0) return true;
                break;
            default:
                break;
        }
    }
}

/* Scans one lookup operand and leaves the scanner just after it. `depth`
   counts the lookups around it, which nest no deeper than other code. */
static bool scan_lookup_operand(Scanner *scanner, int depth) {
    if (depth > MG_MAX_NESTING) return false;
    Token token = look_ahead(scanner);
    switch (token.type) {
        case TOKEN_AT:
            if (look_ahead(scanner).type != TOKEN_IDENTIFIER) return false;
            break;
        case TOKEN_LEFT_PAREN:
            if (!skip_bracketed(scanner)) return false;
            break;
        case TOKEN_IDENTIFIER:
        case TOKEN_STRING:
        case TOKEN_INTERP_STRING:
        case TOKEN_NUMBER:
        case TOKEN_TRUE:
        case TOKEN_FALSE:
        case TOKEN_NULL:
            break;
        default:
            return false;
    }

    for (;;) {
        Scanner before = *scanner;
        token = look_ahead(scanner);
        if (token.type == TOKEN_DOT) {
            if (look_ahead(scanner).type != TOKEN_IDENTIFIER) return false;
        } else if (token.type == TOKEN_LEFT_BRACKET || token.type == TOKEN_LEFT_PAREN) {
            if (!skip_bracketed(scanner)) return false;
        } else if (token.type == TOKEN_LESS) {
            Scanner nested = *scanner;
            if (!scan_lookup_operand(&nested, depth + 1) ||
                look_ahead(&nested).type != TOKEN_GREATER) {
                *scanner = before;
                return true;
            }
            *scanner = nested;
        } else {
            *scanner = before;
            return true;
        }
    }
}

/* `d<"a" + b>` is not a lookup under the rule above. When the '>' closes the
 * line or is followed by something that cannot continue an expression, the
 * code would otherwise be read as a comparison chain, possibly running into
 * the next line, so it is reported instead. This only chooses between an
 * error and a comparison; it never turns valid code into a lookup. */
static bool unparenthesized_lookup_key(Scanner scanner, Token after_operand, int line) {
    switch (after_operand.type) {
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
        case TOKEN_DOT_DOT:
        case TOKEN_DOT_DOT_EQUAL:
        case TOKEN_AND:
        case TOKEN_OR:
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:
        case TOKEN_LESS:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:
            break;
        default:
            return false;
    }

    int depth = 0;
    for (int read = 0; read < LOOKUP_KEY_TOKENS; read++) {
        Token token = look_ahead(&scanner);
        if (token.type == TOKEN_EOF || token.type == TOKEN_ERROR || token.line != line) {
            return false;
        }
        switch (token.type) {
            case TOKEN_LEFT_PAREN:
            case TOKEN_LEFT_BRACKET:
            case TOKEN_LEFT_BRACE:
                depth++;
                continue;
            case TOKEN_RIGHT_PAREN:
            case TOKEN_RIGHT_BRACKET:
            case TOKEN_RIGHT_BRACE:
                if (depth == 0) return false;
                depth--;
                continue;
            default:
                break;
        }
        if (depth > 0) continue;

        switch (token.type) {
            case TOKEN_GREATER: {
                Token next = scan_token(&scanner);
                if (next.type == TOKEN_EOF || next.line != token.line) return true;
                switch (next.type) {
                    case TOKEN_RIGHT_PAREN:
                    case TOKEN_RIGHT_BRACKET:
                    case TOKEN_RIGHT_BRACE:
                    case TOKEN_COMMA:
                    case TOKEN_EQUAL:
                    case TOKEN_QUESTION:
                    case TOKEN_DOT:
                    case TOKEN_THEN:
                    case TOKEN_END:
                    case TOKEN_ELSE:
                    case TOKEN_ELSEIF:
                        return true;
                    default:
                        return false;
                }
            }
            case TOKEN_THEN:
            case TOKEN_END:
            case TOKEN_ELSE:
            case TOKEN_ELSEIF:
            case TOKEN_CATCH:
            case TOKEN_IN:
            case TOKEN_COMMA:
            case TOKEN_SEMICOLON:
            case TOKEN_COLON:
            case TOKEN_EQUAL:
            case TOKEN_PLUS_EQUAL:
            case TOKEN_MINUS_EQUAL:
            case TOKEN_STAR_EQUAL:
            case TOKEN_SLASH_EQUAL:
            case TOKEN_PERCENT_EQUAL:
            case TOKEN_RETURN:
            case TOKEN_LET:
            case TOKEN_CONST:
            case TOKEN_FN:
            case TOKEN_IF:
            case TOKEN_FOR:
            case TOKEN_LOOP:
            case TOKEN_WHILE:
            case TOKEN_BREAK:
            case TOKEN_CONTINUE:
            case TOKEN_DEFER:
            case TOKEN_TRY:
            case TOKEN_IMPORT:
            case TOKEN_EXPORT:
            case TOKEN_STRUCT:
            case TOKEN_ENUM:
                return false;
            default:
                break;
        }
    }
    return false;
}

static LessKind classify_less(void) {
    if (ps.had_error && ps.looked_ahead > LOOK_AHEAD_AFTER_ERROR) return LESS_IS_COMPARISON;
    Scanner lookahead = ps.scanner;
    if (!scan_lookup_operand(&lookahead, 0)) return LESS_IS_COMPARISON;
    Token after = scan_token(&lookahead);
    if (after.type == TOKEN_GREATER) return LESS_IS_LOOKUP;
    if (unparenthesized_lookup_key(lookahead, after, ps.current.line)) {
        return LESS_IS_UNPARENTHESIZED_LOOKUP;
    }
    return LESS_IS_COMPARISON;
}

static ASTNode *parse_unary(void);

static ASTNode *parse_postfix(ASTNode *left) {
    LessKind less_kind = LESS_IS_COMPARISON;
    for (;;) {
        if (match_token(TOKEN_LEFT_PAREN)) {
            Token open = ps.previous;
            ASTNode *node = ast_alloc(NODE_CALL, ps.previous.line);
            place_like(node, left);
            if (!node->start) place_at(node, &open);
            node->as.call.callee = left;
            node_list_init(&node->as.call.args);

            if (!check(TOKEN_RIGHT_PAREN)) {
                do {
                    if (check(TOKEN_RIGHT_PAREN)) break;  /* a trailing comma */
                    node_list_write(&node->as.call.args, parse_expression());
                } while (match_token(TOKEN_COMMA));
            }

            consume_closing(TOKEN_RIGHT_PAREN, &open,
                            "Expected ')' to close the call.", "the call");
            left = node;
        } else if (match_token(TOKEN_LEFT_BRACKET)) {
            Token open = ps.previous;
            ASTNode *node = ast_alloc(NODE_INDEX, ps.previous.line);
            node->as.index_expr.object = left;
            node->as.index_expr.index = parse_expression();
            consume_closing(TOKEN_RIGHT_BRACKET, &open, "Expected ']' to close the index.",
                            "the index");
            place_span(node, &open);
            left = node;
        } else if (check(TOKEN_LESS) &&
                   (less_kind = classify_less()) != LESS_IS_COMPARISON) {
            advance_token(); /* consume '<' */
            Token open = ps.previous;
            Token key_first = ps.current;
            ASTNode *node = ast_alloc(NODE_INDEX, ps.previous.line);
            node->as.index_expr.object = left;
            node->as.index_expr.index = less_kind == LESS_IS_LOOKUP
                ? parse_unary()
                : parse_precedence(6); /* PREC_RANGE, to recover from the error */
            if (less_kind == LESS_IS_UNPARENTHESIZED_LOOKUP) unparenthesized_key_error(&key_first);
            consume_closing(TOKEN_GREATER, &open, "Expected '>' to close the dict lookup.",
                            "the lookup");
            place_span(node, &open);
            ps.after_lookup = ps.current.line == ps.previous.line ? ps.current.start : NULL;
            left = node;
        } else if (match_token(TOKEN_DOT)) {
            consume(TOKEN_IDENTIFIER, "Expected a field name after '.'.");
            ASTNode *node = place_at(ast_alloc(NODE_FIELD_GET, ps.previous.line), &ps.previous);
            node->as.field_get.object = left;
            node->as.field_get.name = ps.previous;
            left = node;
        } else if (match_token(TOKEN_QUESTION)) {
            if (left->type == NODE_FIELD_GET) {
                /* d.name? is d["name"]?: a lookup that fails with a KeyError,
                   or a FieldError on a struct. */
                Token name = left->as.field_get.name;
                ASTNode *key = place_at(ast_alloc(NODE_STRING, name.line), &name);
                key->as.string.value = (char *)mg_xmalloc((size_t)name.length + 1);
                memcpy(key->as.string.value, name.start, (size_t)name.length);
                key->as.string.value[name.length] = '\0';
                key->as.string.length = name.length;
                ASTNode *index = place_like(ast_alloc(NODE_INDEX, left->line), left);
                index->as.index_expr.object = left->as.field_get.object;
                index->as.index_expr.index = key;
                index->as.index_expr.field_syntax = true;
                free(left);
                left = index;
            }
            ASTNode *node = place_at(ast_alloc(NODE_TRY, ps.previous.line), &ps.previous);
            node->as.try_expr.expr = left;
            left = node;
        } else {
            break;
        }
    }
    return left;
}

/* Unary */
static ASTNode *parse_unary(void) {
    if (!enter_nesting()) {
        return place_at(ast_alloc(NODE_NULL, ps.previous.line), &ps.previous);
    }
    ASTNode *node;
    if (match_token(TOKEN_MINUS) || match_token(TOKEN_BANG) || match_token(TOKEN_NOT)) {
        MgTokenType op = ps.previous.type;
        if (op == TOKEN_NOT) op = TOKEN_BANG; /* normalize not to ! */
        int line = ps.previous.line;
        Token op_token = ps.previous;
        ASTNode *operand = parse_unary();
        node = place_at(ast_alloc(NODE_UNARY, line), &op_token);
        node->as.unary.op = op;
        node->as.unary.operand = operand;
    } else {
        node = parse_postfix(parse_primary());
    }
    ps.nesting--;
    return node;
}

/* Binary operators by precedence */
enum {
    PREC_NONE = 0,
    PREC_ASSIGNMENT,
    PREC_OR,
    PREC_AND,
    PREC_EQUALITY,
    PREC_COMPARISON,
    PREC_RANGE,
    PREC_TERM,
    PREC_FACTOR,
    PREC_UNARY_LVL,
    PREC_CALL,
    PREC_PRIMARY
};

static int get_infix_precedence(MgTokenType type) {
    switch (type) {
        case TOKEN_OR:              return PREC_OR;
        case TOKEN_AND:             return PREC_AND;
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:      return PREC_EQUALITY;
        case TOKEN_LESS:
        case TOKEN_GREATER:
        case TOKEN_LESS_EQUAL:
        case TOKEN_GREATER_EQUAL:   return PREC_COMPARISON;
        case TOKEN_DOT_DOT:
        case TOKEN_DOT_DOT_EQUAL:   return PREC_RANGE;
        case TOKEN_PLUS:
        case TOKEN_MINUS:           return PREC_TERM;
        case TOKEN_STAR:
        case TOKEN_SLASH:
        case TOKEN_PERCENT:         return PREC_FACTOR;
        default:                    return PREC_NONE;
    }
}

static ASTNode *parse_precedence(int min_prec) {
    ASTNode *left = parse_unary();

    while (get_infix_precedence(ps.current.type) >= min_prec) {
        advance_token();
        MgTokenType op = ps.previous.type;
        int line = ps.previous.line;
        Token op_token = ps.previous;

        if (op == TOKEN_AND || op == TOKEN_OR) {
            ASTNode *right = parse_precedence(get_infix_precedence(op) + 1);
            ASTNode *node = place_at(ast_alloc(NODE_LOGICAL, line), &op_token);
            node->as.logical.op = op;
            node->as.logical.left = left;
            node->as.logical.right = right;
            left = node;
        } else {
            ASTNode *right = parse_precedence(get_infix_precedence(op) + 1);
            ASTNode *node = place_at(ast_alloc(NODE_BINARY, line), &op_token);
            node->as.binary.op = op;
            node->as.binary.left = left;
            node->as.binary.right = right;
            /* A long sum or text built from literals stays one node. */
            left = ast_fold_literals(node);
        }
    }

    return left;
}

static ASTNode *parse_expression(void) {
    return parse_precedence(PREC_OR);
}

/* The right side of let a, b = ... or a, b = ...: one expression, or one
   for each of the count names or targets, separated by commas. One
   expression may be a call that returns several values. */
static ASTNode *parse_value_list(int count, const char *singular, const char *plural) {
    ASTNode *first = parse_expression();
    if (!check(TOKEN_COMMA)) return first;
    ASTNode *list = place_like(ast_alloc(NODE_VALUE_LIST, first->line), first);
    node_list_init(&list->as.value_list.items);
    node_list_write(&list->as.value_list.items, first);
    while (match_token(TOKEN_COMMA)) {
        node_list_write(&list->as.value_list.items, parse_expression());
    }
    int values = list->as.value_list.items.count;
    if (values != count && begin_error()) {
        /* Mark the values, or the first one when they span lines. */
        const char *at = first->start ? first->start : ps.previous.start;
        int length = first->start ? first->length : ps.previous.length;
        if (first->start && ps.previous.line == first->line && ps.previous.start > at) {
            length = (int)(ps.previous.start + ps.previous.length - at);
        }
        mg_diag_error(at, length, first->line, "This gives %d value%s to %d %s.", values,
                      values == 1 ? "" : "s", count, count == 1 ? singular : plural);
        mg_diag_label("%d values", values);
        if (values > count) {
            mg_diag_hint("Remove the extra value%s, or add a %s for %s.",
                         values - count == 1 ? "" : "s", singular,
                         values - count == 1 ? "it" : "each");
        } else {
            mg_diag_hint("Give each %s a value, or use one call that returns them all.",
                         singular);
        }
    }
    return list;
}

/* The error for a lookup key that is an expression, as in d<a + b>. The
   key runs from `first` through the token just read. */
static void unparenthesized_key_error(const Token *first) {
    if (!begin_error()) return;
    int length = first->length;
    if (ps.previous.line == first->line && ps.previous.start >= first->start) {
        length = (int)(ps.previous.start + ps.previous.length - first->start);
    }
    mg_diag_error(first->start, length, first->line,
                  "A lookup key that is an expression needs parentheses.");
    mg_diag_label("an expression");
    mg_diag_hint("Use '[%.*s]' or '<(%.*s)>'.", length, first->start, length, first->start);
}

/* ========================================================================
 * Assignment (expression statements can also be assignments)
 * ======================================================================== */
static bool is_assignment_target(ASTNode *node) {
    return node->type == NODE_IDENTIFIER || node->type == NODE_FIELD_GET ||
           (node->type == NODE_INDEX && !node->as.index_expr.field_syntax);
}

/* The error for an assignment to something that cannot hold a value. */
static void invalid_target_error(ASTNode *target, Token *op) {
    if (!begin_error()) return;
    const char *what;
    switch (target->type) {
        case NODE_CALL: what = "the result of a call"; break;
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_BOOL:
        case NODE_NULL: what = "a literal value"; break;
        case NODE_INDEX: what = "a lookup with '?'"; break;
        case NODE_TRY: what = "an expression with '?'"; break;
        default: what = "an expression"; break;
    }
    const char *at = target->start ? target->start : op->start;
    int length = target->start ? target->length : op->length;
    mg_diag_error(at, length, target->line, "Cannot assign to %s.", what);
    mg_diag_label("this cannot hold a value");
    mg_diag_hint("The left side of '%.*s' must be a variable (x), a field (p.x) or an index "
                 "(a[i]).", op->length, op->start);
}

static ASTNode *parse_expression_or_assignment(void) {
    ASTNode *expr = parse_precedence(PREC_OR);

    if (check(TOKEN_COMMA)) {
        /* a, b = <values>: every value is computed first, then the targets
           are assigned from left to right, so a, b = b, a swaps. */
        ASTNode *node = place_like(ast_alloc(NODE_MULTI_ASSIGN, expr->line), expr);
        node_list_init(&node->as.multi_assign.targets);
        node_list_write(&node->as.multi_assign.targets, expr);
        while (match_token(TOKEN_COMMA)) {
            node_list_write(&node->as.multi_assign.targets, parse_precedence(PREC_OR));
        }
        for (int i = 0; i < node->as.multi_assign.targets.count; i++) {
            if (!is_assignment_target(node->as.multi_assign.targets.nodes[i])) {
                invalid_target_error(node->as.multi_assign.targets.nodes[i], &ps.current);
                break;
            }
        }
        if (match_token(TOKEN_PLUS_EQUAL) || match_token(TOKEN_MINUS_EQUAL) ||
            match_token(TOKEN_STAR_EQUAL) || match_token(TOKEN_SLASH_EQUAL) ||
            match_token(TOKEN_PERCENT_EQUAL)) {
            char message[96];
            snprintf(message, sizeof(message), "'%.*s' can change only one variable at a time.",
                     ps.previous.length, ps.previous.start);
            error(message);
            mg_diag_hint("Write one '%.*s' line for each variable.", ps.previous.length,
                         ps.previous.start);
            node->as.multi_assign.values = parse_expression();
            return node;
        }
        consume(TOKEN_EQUAL, "Expected '=' after the variables.");
        node->as.multi_assign.values = parse_value_list(node->as.multi_assign.targets.count,
                                                        "variable", "variables");
        return node;
    }

    if (match_token(TOKEN_EQUAL)) {
        int line = ps.previous.line;
        Token equal = ps.previous;
        ASTNode *value = parse_expression();

        if (expr->type == NODE_IDENTIFIER || expr->type == NODE_INDEX) {
            ASTNode *node = place_like(ast_alloc(NODE_ASSIGN, line), expr);
            node->as.assign.target = expr;
            node->as.assign.value = value;
            return node;
        }

        if (expr->type == NODE_FIELD_GET) {
            ASTNode *set = place_like(ast_alloc(NODE_FIELD_SET, line), expr);
            set->as.field_set.object = expr->as.field_get.object;
            set->as.field_set.name = expr->as.field_get.name;
            set->as.field_set.value = value;
            free(expr);
            return set;
        }

        invalid_target_error(expr, &equal);
        ast_free(value);
    } else if (match_token(TOKEN_PLUS_EQUAL) || match_token(TOKEN_MINUS_EQUAL) ||
               match_token(TOKEN_STAR_EQUAL) || match_token(TOKEN_SLASH_EQUAL) ||
               match_token(TOKEN_PERCENT_EQUAL)) {
        int line = ps.previous.line;
        MgTokenType compound_op = ps.previous.type;
        Token op_token = ps.previous;
        ASTNode *value = parse_expression();

        MgTokenType base_op;
        switch (compound_op) {
            case TOKEN_PLUS_EQUAL:    base_op = TOKEN_PLUS; break;
            case TOKEN_MINUS_EQUAL:   base_op = TOKEN_MINUS; break;
            case TOKEN_STAR_EQUAL:    base_op = TOKEN_STAR; break;
            case TOKEN_SLASH_EQUAL:   base_op = TOKEN_SLASH; break;
            case TOKEN_PERCENT_EQUAL: base_op = TOKEN_PERCENT; break;
            default: base_op = TOKEN_PLUS; break;
        }

        if (expr->type == NODE_IDENTIFIER) {
            ASTNode *read = place_like(ast_alloc(NODE_IDENTIFIER, line), expr);
            read->as.identifier = expr->as.identifier;
            ASTNode *rhs = place_at(ast_alloc(NODE_BINARY, line), &op_token);
            rhs->as.binary.op = base_op;
            rhs->as.binary.left = read;
            rhs->as.binary.right = value;
            ASTNode *node = place_like(ast_alloc(NODE_ASSIGN, line), expr);
            node->as.assign.target = expr;
            node->as.assign.value = rhs;
            return node;
        }

        if (expr->type == NODE_FIELD_GET) {
            ASTNode *read = ast_alloc(NODE_FIELD_GET, line);
            read->as.field_get.object = expr->as.field_get.object;
            read->as.field_get.name = expr->as.field_get.name;
            ASTNode *rhs = place_at(ast_alloc(NODE_BINARY, line), &op_token);
            rhs->as.binary.op = base_op;
            rhs->as.binary.left = expr;
            rhs->as.binary.right = value;
            ASTNode *set = place_like(ast_alloc(NODE_FIELD_SET, line), expr);
            set->as.field_set.object = read->as.field_get.object;
            set->as.field_set.name = read->as.field_get.name;
            set->as.field_set.value = rhs;
            free(read);
            return set;
        }

        if (expr->type == NODE_INDEX) {
            ASTNode *read = place_like(ast_alloc(NODE_INDEX, line), expr);
            read->as.index_expr.object = expr->as.index_expr.object;
            read->as.index_expr.index = expr->as.index_expr.index;
            ASTNode *rhs = place_at(ast_alloc(NODE_BINARY, line), &op_token);
            rhs->as.binary.op = base_op;
            rhs->as.binary.left = expr;
            rhs->as.binary.right = value;
            ASTNode *node = place_like(ast_alloc(NODE_ASSIGN, line), expr);
            node->as.assign.target = read;
            node->as.assign.value = rhs;
            return node;
        }

        invalid_target_error(expr, &op_token);
        ast_free(value);
    }

    return expr;
}

/* ========================================================================
 * Statement Parsing
 * ======================================================================== */

/* Whether a function starts here with another language's word for 'fn', as
   in `function add(a, b)`: the word, a name and '(' or '.' on one line. A
   statement that only names a variable does nothing, so no program means
   anything else by it. */
static bool starts_foreign_function(void) {
    if (!check(TOKEN_IDENTIFIER) ||
        !(token_matches(&ps.current, "function") || token_matches(&ps.current, "def") ||
          token_matches(&ps.current, "func") || token_matches(&ps.current, "fun"))) {
        return false;
    }
    Scanner lookahead = ps.scanner;
    Token name = scan_token(&lookahead);
    Token after = scan_token(&lookahead);
    return name.type == TOKEN_IDENTIFIER && name.line == ps.current.line &&
           (after.type == TOKEN_LEFT_PAREN || after.type == TOKEN_DOT);
}

/* Whether 'elif' or 'elsif' stands here for 'elseif': a 'then' follows on
   its line with no 'if' before it, which is an error for any other name. */
static bool starts_foreign_elseif(void) {
    if (!check(TOKEN_IDENTIFIER) ||
        !(token_matches(&ps.current, "elif") || token_matches(&ps.current, "elsif"))) {
        return false;
    }
    Scanner lookahead = ps.scanner;
    for (;;) {
        Token token = scan_token(&lookahead);
        if (token.line != ps.current.line || token.type == TOKEN_IF ||
            token.type == TOKEN_ERROR || token.type == TOKEN_EOF) {
            return false;
        }
        if (token.type == TOKEN_THEN) return true;
    }
}

/* Reports the word at the current token and reads on as if it were `word`,
   so the rest of the file is still checked. */
static void replace_wrong_word(const char *word) {
    wrong_word_error(&ps.current, word);
    advance_token();
    ps.panic_mode = false;
}

static ASTNode *parse_block(void) {
    ASTNode *block = ast_alloc(NODE_BLOCK, ps.current.line);
    node_list_init(&block->as.block.stmts);
    if (!enter_nesting()) return block;

    while (!check(TOKEN_END) && !check(TOKEN_ELSE) && !check(TOKEN_ELSEIF) &&
           !check(TOKEN_CATCH) && !check(TOKEN_EOF) && !starts_foreign_elseif()) {
        ASTNode *decl = parse_declaration();
        if (decl) {
            node_list_write(&block->as.block.stmts, decl);
        }
        if (ps.panic_mode) synchronize();
    }

    ps.nesting--;
    return block;
}

/* Reads a block that belongs to an expression. The two count as one level of
   nesting. */
static ASTNode *parse_expression_block(ASTNode *(*read)(void)) {
    ps.nesting--;
    ASTNode *node = read();
    ps.nesting++;
    return node;
}

/* try <body> end, used as an expression */
static ASTNode *parse_try_expression(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_TRY_BLOCK, ps.previous.line), &opener);
    node->as.try_block.body = parse_block();
    consume_end(&opener, "'try' block");
    return node;
}

/* try <body> catch <name> <body> end */
static ASTNode *parse_try_statement(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_TRY_CATCH, ps.previous.line), &opener);
    node->as.try_catch.body = parse_block();
    if (check(TOKEN_EOF)) {
        consume_end(&opener, "'try' block");
        node->as.try_catch.catch_body = ast_alloc(NODE_BLOCK, ps.previous.line);
        node_list_init(&node->as.try_catch.catch_body->as.block.stmts);
        return node;
    }
    consume_hint(TOKEN_CATCH, "Expected 'catch' after the 'try' block.",
                 "Handle the error after 'catch err', then close with 'end'.");
    consume_hint(TOKEN_IDENTIFIER, "Expected a name after 'catch'.",
                 "Name the error, as in 'catch err'.");
    node->as.try_catch.err_name = ps.previous;
    node->as.try_catch.catch_body = parse_block();
    consume_end(&opener, "'try' block");
    return node;
}

/* let [@]name [: type] [, name [: type] ...] [= expr] */
static ASTNode *parse_let_declaration(void) {
    ASTNode *node = place_at(ast_alloc(NODE_LET, ps.previous.line), &ps.previous);
    node->as.var_decl.is_const = false;
    node->as.var_decl.extra_names = NULL;
    node->as.var_decl.extra_type_annotations = NULL;
    node->as.var_decl.type_annotation = NULL;
    node->as.var_decl.name_count = 1;

    if (match_token(TOKEN_AT)) {
        node->as.var_decl.is_global = true;
        consume(TOKEN_IDENTIFIER, "Expected a variable name after '@'.");
    } else {
        node->as.var_decl.is_global = false;
        consume(TOKEN_IDENTIFIER, "Expected a variable name after 'let'.");
    }

    node->as.var_decl.name = ps.previous;
    if (ps.previous.type == TOKEN_IDENTIFIER) place_at(node, &ps.previous);
    if (match_token(TOKEN_COLON)) {
        node->as.var_decl.type_annotation = parse_type_ref();
    }

    /* Check for additional names: let a, b, c = ... */
    int extra_cap = 0;
    while (match_token(TOKEN_COMMA)) {
        consume(TOKEN_IDENTIFIER, "Expected a variable name after ','.");
        if (node->as.var_decl.name_count - 1 >= extra_cap) {
            extra_cap = extra_cap < 4 ? 4 : extra_cap * 2;
            node->as.var_decl.extra_names = (Token *)mg_xrealloc(
                node->as.var_decl.extra_names, sizeof(Token) * extra_cap);
            node->as.var_decl.extra_type_annotations = (MgTypeRef **)mg_xrealloc(
                node->as.var_decl.extra_type_annotations, sizeof(MgTypeRef *) * extra_cap);
        }
        int extra_index = node->as.var_decl.name_count - 1;
        node->as.var_decl.extra_names[extra_index] = ps.previous;
        node->as.var_decl.extra_type_annotations[extra_index] = NULL;
        if (match_token(TOKEN_COLON)) {
            node->as.var_decl.extra_type_annotations[extra_index] = parse_type_ref();
        }
        node->as.var_decl.name_count++;
    }

    if (match_token(TOKEN_EQUAL)) {
        node->as.var_decl.initializer =
            parse_value_list(node->as.var_decl.name_count, "variable", "variables");
    } else {
        node->as.var_decl.initializer = NULL;
    }

    return node;
}

/* const name [: type] = expr */
static ASTNode *parse_const_declaration(void) {
    ASTNode *node = place_at(ast_alloc(NODE_CONST, ps.previous.line), &ps.previous);
    node->as.var_decl.is_const = true;
    node->as.var_decl.is_global = false;
    node->as.var_decl.extra_names = NULL;
    node->as.var_decl.extra_type_annotations = NULL;
    node->as.var_decl.type_annotation = NULL;
    node->as.var_decl.name_count = 1;

    consume(TOKEN_IDENTIFIER, "Expected a constant name after 'const'.");
    node->as.var_decl.name = ps.previous;
    if (ps.previous.type == TOKEN_IDENTIFIER) place_at(node, &ps.previous);

    if (match_token(TOKEN_COLON)) {
        node->as.var_decl.type_annotation = parse_type_ref();
    }

    if (!check(TOKEN_EQUAL)) {
        char hint[160];
        snprintf(hint, sizeof(hint), "Give it one, as in 'const %.*s = 10'.",
                 node->as.var_decl.name.length < 64 ? node->as.var_decl.name.length : 64,
                 node->as.var_decl.name.start);
        consume_hint(TOKEN_EQUAL, "A constant needs a value.", hint);
    } else {
        advance_token();
    }
    node->as.var_decl.initializer = parse_expression();

    return node;
}

/* if <cond> then <body> [elseif <cond> then <body>]* [else <body>] end.
   `opener` is the 'if' that the final 'end' closes. */
static ASTNode *parse_if_rest(Token *opener) {
    ASTNode *first = NULL;
    ASTNode **next = &first;
    for (;;) {
        ASTNode *node = place_at(ast_alloc(NODE_IF, ps.previous.line), &ps.previous);
        *next = node;

        node->as.if_stmt.condition = parse_expression();
        consume(TOKEN_THEN, "Expected 'then' after the condition.");

        node->as.if_stmt.then_branch = parse_block();

        next = &node->as.if_stmt.else_branch;
        if (match_token(TOKEN_ELSEIF)) continue;
        if (starts_foreign_elseif()) {
            replace_wrong_word("elseif");
            continue;
        }
        if (match_token(TOKEN_ELSE)) {
            bool else_if = check(TOKEN_IF) && ps.current.line == ps.previous.line;
            Token else_token = ps.previous;
            Token if_token = ps.current;
            *next = parse_block();
            if (else_if && !check(TOKEN_END) && !ps.panic_mode && begin_error()) {
                /* 'else if' opens a second if inside the else, which needs
                   its own 'end'. Usually 'elseif' was meant. */
                mg_diag_error(else_token.start,
                              (int)(if_token.start + if_token.length - else_token.start),
                              else_token.line, "Use 'elseif', not 'else if'.");
                mg_diag_replacement("elseif", 6,
                                    (int)(if_token.start + if_token.length - else_token.start));
                mg_diag_label("this starts a new 'if' that needs its own 'end'");
                return first;
            }
        }
        consume_end(opener, "'if' block");
        return first;
    }
}

static ASTNode *parse_if_statement(void) {
    Token opener = ps.previous;
    return parse_if_rest(&opener);
}

/* loop <body> end */
static ASTNode *parse_loop_statement(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_LOOP, ps.previous.line), &opener);
    node->as.loop_stmt.condition = NULL;
    node->as.loop_stmt.body = parse_block();
    consume_end(&opener, "'loop'");
    return node;
}

/* while <condition> <body> end */
static ASTNode *parse_while_statement(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_LOOP, ps.previous.line), &opener);
    node->as.loop_stmt.condition = parse_expression();
    if (check(TOKEN_THEN) && ps.current.line == ps.previous.line) {
        /* Only 'if' takes 'then'. Report it, then read on as if it were not
           there, so the body does not add errors of its own. */
        error_current("A 'while' loop does not use 'then'.");
        mg_diag_hint("Remove 'then'. The body starts after the condition.");
        advance_token();
        ps.panic_mode = false;
    }
    node->as.loop_stmt.body = parse_block();
    consume_end(&opener, "'while' loop");
    return node;
}

static bool is_step_word(Token *token) {
    return token->type == TOKEN_IDENTIFIER && token->length == 4 &&
           memcmp(token->start, "step", 4) == 0;
}

/* for <var> [, <var2>] in <expr> <body> end; a '..' or '..=' range makes a
   range loop, which can add `step <expr>` */
static ASTNode *parse_for_statement(void) {
    int line = ps.previous.line;
    Token opener = ps.previous;

    consume(TOKEN_IDENTIFIER, "Expected a loop variable after 'for'.");
    Token var1 = ps.previous;

    Token var2 = {0};
    bool has_var2 = false;
    if (match_token(TOKEN_COMMA)) {
        consume(TOKEN_IDENTIFIER, "Expected a second loop variable after ','.");
        var2 = ps.previous;
        has_var2 = true;
    }

    consume(TOKEN_IN, "Expected 'in' after the loop variable.");

    ASTNode *iterable = parse_expression();

    /* Check for range expression */
    if (iterable->type == NODE_BINARY &&
        (iterable->as.binary.op == TOKEN_DOT_DOT ||
         iterable->as.binary.op == TOKEN_DOT_DOT_EQUAL)) {
        if (has_var2) {
            error_at(&var2, "A range loop takes one variable.");
            mg_diag_hint("Two variables work with an array or a dict, as in "
                         "'for i, item in list'.");
        }
        ASTNode *node = place_like(ast_alloc(NODE_FOR_RANGE, line), iterable);
        node->as.for_range.var = var1;
        node->as.for_range.start = iterable->as.binary.left;
        node->as.for_range.end = iterable->as.binary.right;
        node->as.for_range.inclusive = (iterable->as.binary.op == TOKEN_DOT_DOT_EQUAL);
        free(iterable);

        /* `step` is a keyword only here, on the line of the range, so a
           body may still use `step` as a name. */
        node->as.for_range.step = NULL;
        if (is_step_word(&ps.current) && ps.current.line == ps.previous.line) {
            advance_token();
            node->as.for_range.step = parse_expression();
        }

        node->as.for_range.body = parse_block();
        consume_end(&opener, "'for' loop");
        return node;
    }

    if (is_step_word(&ps.current) && ps.current.line == ps.previous.line) {
        error_current("'step' works only on a range, as in 'for i in 0..10 step 2'.");
    }

    ASTNode *node = place_like(ast_alloc(NODE_FOR_IN, line), iterable);
    node->as.for_in.var = var1;
    node->as.for_in.var2 = var2;
    node->as.for_in.has_var2 = has_var2;
    node->as.for_in.iterable = iterable;
    node->as.for_in.body = parse_block();
    consume_end(&opener, "'for' loop");
    return node;
}

/* return [expr [, expr]*] */
static ASTNode *parse_return_statement(void) {
    ASTNode *node = place_at(ast_alloc(NODE_RETURN, ps.previous.line), &ps.previous);
    node_list_init(&node->as.return_stmt.values);

    if (!check(TOKEN_END) && !check(TOKEN_ELSE) && !check(TOKEN_ELSEIF) &&
        !check(TOKEN_CATCH) &&
        !check(TOKEN_EOF)) {
        do {
            node_list_write(&node->as.return_stmt.values, parse_expression());
        } while (match_token(TOKEN_COMMA));
    }

    return node;
}

/* defer <expr> */
static ASTNode *parse_defer_statement(void) {
    ASTNode *node = place_at(ast_alloc(NODE_DEFER, ps.previous.line), &ps.previous);
    node->as.defer_stmt.call = parse_expression();
    return node;
}

/* fn [Name[.method]](params) [: type] <body> end; without a name it is a
   function literal */
static ASTNode *parse_fn_declaration(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_FN_DECL, ps.previous.line), &opener);
    node->as.fn_decl.is_method = false;
    node->as.fn_decl.params = NULL;
    node->as.fn_decl.param_count = 0;
    node->as.fn_decl.return_type = NULL;

    if (check(TOKEN_IDENTIFIER)) {
        advance_token();
        node->as.fn_decl.name = ps.previous;
        place_at(node, &ps.previous);

        if (match_token(TOKEN_DOT)) {
            node->as.fn_decl.method_struct = node->as.fn_decl.name;
            consume(TOKEN_IDENTIFIER, "Expected a method name after '.'.");
            node->as.fn_decl.name = ps.previous;
            if (ps.previous.type == TOKEN_IDENTIFIER) place_at(node, &ps.previous);
            node->as.fn_decl.is_method = true;
        }
    } else {
        node->as.fn_decl.name.start = "";
        node->as.fn_decl.name.length = 0;
        node->as.fn_decl.name.line = ps.previous.line;
        node->as.fn_decl.name.type = TOKEN_IDENTIFIER;
    }

    consume(TOKEN_LEFT_PAREN, node->as.fn_decl.name.length > 0
                                  ? "Expected '(' after the function name."
                                  : "Expected '(' after 'fn'.");
    Token params_open = ps.previous;

    int param_capacity = 8;
    node->as.fn_decl.params = (Param *)mg_xmalloc(sizeof(Param) * param_capacity);

    if (!check(TOKEN_RIGHT_PAREN)) {
        do {
            if (check(TOKEN_RIGHT_PAREN)) break;  /* a trailing comma */
            if (node->as.fn_decl.param_count >= param_capacity) {
                param_capacity *= 2;
                node->as.fn_decl.params = (Param *)mg_xrealloc(
                    node->as.fn_decl.params, sizeof(Param) * param_capacity);
            }
            consume(TOKEN_IDENTIFIER, "Expected a parameter name.");
            node->as.fn_decl.params[node->as.fn_decl.param_count].name = ps.previous;
            node->as.fn_decl.params[node->as.fn_decl.param_count].type = NULL;
            if (match_token(TOKEN_COLON)) {
                node->as.fn_decl.params[node->as.fn_decl.param_count].type = parse_type_ref();
            }
            node->as.fn_decl.param_count++;
        } while (match_token(TOKEN_COMMA));
    }

    consume_closing(TOKEN_RIGHT_PAREN, &params_open, "Expected ')' after the parameters.",
                    "the parameter list");
    check_repeated_names(&node->as.fn_decl.params[0].name, sizeof(Param),
                         node->as.fn_decl.param_count, "parameter", "declared");

    if (match_token(TOKEN_COLON)) {
        node->as.fn_decl.return_type = parse_type_ref();
    } else {
        node->as.fn_decl.return_type = NULL;
    }

    node->as.fn_decl.body = parse_block();
    consume_end(&opener, "function");

    return node;
}

/* struct Name field [: type] ... end */
static ASTNode *parse_struct_declaration(void) {
    Token opener = ps.previous;
    ASTNode *node = place_at(ast_alloc(NODE_STRUCT_DECL, ps.previous.line), &opener);

    consume(TOKEN_IDENTIFIER, "Expected a struct name after 'struct'.");
    node->as.struct_decl.name = ps.previous;
    if (ps.previous.type == TOKEN_IDENTIFIER) place_at(node, &ps.previous);

    int field_capacity = 8;
    node->as.struct_decl.fields = (Param *)mg_xmalloc(sizeof(Param) * field_capacity);
    node->as.struct_decl.field_count = 0;

    while (!check(TOKEN_END) && !check(TOKEN_EOF)) {
        if (node->as.struct_decl.field_count >= field_capacity) {
            field_capacity *= 2;
            node->as.struct_decl.fields = (Param *)mg_xrealloc(
                node->as.struct_decl.fields, sizeof(Param) * field_capacity);
        }

        if (!check(TOKEN_IDENTIFIER)) {
            /* A field starts its own line, so the error is at what stands
               there instead; skip to the struct's 'end'. */
            if (is_keyword(ps.current.type)) {
                error_expected(TOKEN_IDENTIFIER, "Expected a field name in the struct.");
            } else if (begin_error()) {
                char text[96];
                describe_token(&ps.current, text, sizeof(text));
                const char *at;
                int length;
                token_place(&ps.current, &at, &length);
                mg_diag_error(at, length, ps.current.line, "Expected a field name in the struct.");
                mg_diag_label("found %s", text);
                mg_diag_hint("List the field names, one per line.");
            }
            while (!check(TOKEN_END) && !check(TOKEN_EOF)) advance_token();
            break;
        }
        advance_token();
        node->as.struct_decl.fields[node->as.struct_decl.field_count].name = ps.previous;
        node->as.struct_decl.fields[node->as.struct_decl.field_count].type = NULL;
        if (match_token(TOKEN_COLON)) {
            node->as.struct_decl.fields[node->as.struct_decl.field_count].type = parse_type_ref();
        }
        node->as.struct_decl.field_count++;
    }

    consume_end(&opener, "struct");
    check_repeated_names(&node->as.struct_decl.fields[0].name, sizeof(Param),
                         node->as.struct_decl.field_count, "field", "declared");
    return node;
}

/* enum Name { Variant1, Variant2, ... } */
static ASTNode *parse_enum_declaration(void) {
    ASTNode *node = place_at(ast_alloc(NODE_ENUM_DECL, ps.previous.line), &ps.previous);

    consume(TOKEN_IDENTIFIER, "Expected an enum name after 'enum'.");
    node->as.enum_decl.name = ps.previous;
    if (ps.previous.type == TOKEN_IDENTIFIER) place_at(node, &ps.previous);

    consume_hint(TOKEN_LEFT_BRACE, "Expected '{' after the enum name.",
                 "An enum is written as 'enum Color { Red, Green }'.");
    Token open = ps.previous;

    int var_capacity = 8;
    node->as.enum_decl.variants = (Token *)mg_xmalloc(sizeof(Token) * var_capacity);
    node->as.enum_decl.variant_count = 0;

    if (!check(TOKEN_RIGHT_BRACE)) {
        do {
            if (check(TOKEN_RIGHT_BRACE)) break;  /* a trailing comma */
            if (node->as.enum_decl.variant_count >= var_capacity) {
                var_capacity *= 2;
                node->as.enum_decl.variants = (Token *)mg_xrealloc(
                    node->as.enum_decl.variants, sizeof(Token) * var_capacity);
            }
            consume(TOKEN_IDENTIFIER, "Expected an enum member name.");
            node->as.enum_decl.variants[node->as.enum_decl.variant_count++] = ps.previous;
        } while (match_token(TOKEN_COMMA));
    }

    consume_closing(TOKEN_RIGHT_BRACE, &open, "Expected '}' to close the enum.", "the enum");
    check_repeated_names(node->as.enum_decl.variants, sizeof(Token),
                         node->as.enum_decl.variant_count, "enum member", "declared");
    return node;
}

/* import "path" [as alias] */
static ASTNode *parse_import(void) {
    ASTNode *node = place_at(ast_alloc(NODE_IMPORT, ps.previous.line), &ps.previous);
    consume_hint(TOKEN_STRING, "Expected a module path after 'import'.",
                 "Write the path in quotes, as in 'import \"utils\"'.");
    node->as.import_stmt.path = ps.previous;
    if (ps.previous.type == TOKEN_STRING) place_at(node, &ps.previous);
    if (ps.previous.type == TOKEN_STRING &&
        memchr(ps.previous.start, '\\', (size_t)ps.previous.length) != NULL) {
        error("An import path cannot contain '\\'.");
        mg_diag_hint("Use '/' between folders.");
    }
    node->as.import_stmt.has_alias = false;
    if (match_token(TOKEN_AS)) {
        consume(TOKEN_IDENTIFIER, "Expected a name after 'as'.");
        node->as.import_stmt.alias = ps.previous;
        node->as.import_stmt.has_alias = true;
    }
    return node;
}

/* export <declaration> */
static ASTNode *parse_export(void) {
    ASTNode *node = place_at(ast_alloc(NODE_EXPORT, ps.previous.line), &ps.previous);
    node->as.export_stmt.declaration = parse_declaration();
    return node;
}

/* !strict or !nocheck */
static ASTNode *parse_directive(void) {
    int line = ps.previous.line; /* '!' already consumed */
    consume(TOKEN_IDENTIFIER, "Expected a directive name after '!'.");
    ASTNode *node = place_at(ast_alloc(NODE_DIRECTIVE, line), &ps.previous);
    node->as.directive.name = ps.previous;
    if (token_matches(&ps.previous, "strict")) {
        node->as.directive.kind = MG_DIRECTIVE_STRICT;
    } else if (token_matches(&ps.previous, "nocheck")) {
        node->as.directive.kind = MG_DIRECTIVE_NOCHECK;
    } else {
        char message[96];
        snprintf(message, sizeof(message), "Unknown directive '!%.*s'.",
                 ps.previous.length < 48 ? ps.previous.length : 48, ps.previous.start);
        error(message);
        mg_diag_hint("The directives are !strict and !nocheck.");
        node->as.directive.kind = MG_DIRECTIVE_NOCHECK;
    }
    return node;
}

/* type Name = <type> */
static ASTNode *parse_type_alias(void) {
    consume(TOKEN_IDENTIFIER, "Expected 'type'.");
    int line = ps.previous.line;
    ASTNode *node = ast_alloc(NODE_TYPE_ALIAS, line);
    consume(TOKEN_IDENTIFIER, "Expected a name for the type.");
    node->as.type_alias.name = ps.previous;
    place_at(node, &ps.previous);
    consume(TOKEN_EQUAL, "Expected '=' after the type name.");
    node->as.type_alias.type = parse_type_ref();
    return node;
}

/* extern fn name(param: type, ...): type, or extern const name: type */
static ASTNode *parse_extern_declaration(void) {
    consume(TOKEN_IDENTIFIER, "Expected 'extern'.");
    int line = ps.previous.line;
    ASTNode *node = ast_alloc(NODE_EXTERN_DECL, line);
    node->as.extern_decl.params = NULL;
    node->as.extern_decl.param_count = 0;
    node->as.extern_decl.type = NULL;

    if (match_token(TOKEN_FN)) {
        node->as.extern_decl.is_function = true;
        consume(TOKEN_IDENTIFIER, "Expected a function name after 'extern fn'.");
        node->as.extern_decl.name = ps.previous;
        place_at(node, &ps.previous);
        consume(TOKEN_LEFT_PAREN, "Expected '(' after the function name.");

        int param_capacity = 0;
        if (!check(TOKEN_RIGHT_PAREN)) {
            do {
                if (check(TOKEN_RIGHT_PAREN)) break;  /* a trailing comma */
                if (node->as.extern_decl.param_count >= param_capacity) {
                    param_capacity = param_capacity < 4 ? 4 : param_capacity * 2;
                    node->as.extern_decl.params = (Param *)mg_xrealloc(
                        node->as.extern_decl.params, sizeof(Param) * param_capacity);
                }
                consume(TOKEN_IDENTIFIER, "Expected a parameter name.");
                node->as.extern_decl.params[node->as.extern_decl.param_count].name = ps.previous;
                node->as.extern_decl.params[node->as.extern_decl.param_count].type = NULL;
                consume(TOKEN_COLON, "Expected ':' and a type after the parameter name.");
                node->as.extern_decl.params[node->as.extern_decl.param_count].type = parse_type_ref();
                node->as.extern_decl.param_count++;
            } while (match_token(TOKEN_COMMA));
        }

        consume(TOKEN_RIGHT_PAREN, "Expected ')' after the parameters.");
        if (node->as.extern_decl.param_count > 0) {
            check_repeated_names(&node->as.extern_decl.params[0].name, sizeof(Param),
                                 node->as.extern_decl.param_count, "parameter", "declared");
        }
        consume(TOKEN_COLON, "Expected ':' and the return type after ')'.");
        node->as.extern_decl.type = parse_type_ref();
        return node;
    }

    if (match_token(TOKEN_CONST)) {
        node->as.extern_decl.is_function = false;
        consume(TOKEN_IDENTIFIER, "Expected a name after 'extern const'.");
        node->as.extern_decl.name = ps.previous;
        place_at(node, &ps.previous);
        consume(TOKEN_COLON, "Expected ':' and a type after the name.");
        node->as.extern_decl.type = parse_type_ref();
        return node;
    }

    error_current("Expected 'fn' or 'const' after 'extern'.");
    node->as.extern_decl.is_function = false;
    node->as.extern_decl.name = ps.current;
    return node;
}

static bool starts_directive(void) {
    if (!check(TOKEN_BANG)) return false;
    Token next = peek_next_token();
    return next.type == TOKEN_IDENTIFIER &&
           (token_matches(&next, "strict") || token_matches(&next, "nocheck"));
}

static bool starts_type_alias(void) {
    if (!check_identifier_text("type")) return false;
    Token next = peek_next_token();
    return next.type == TOKEN_IDENTIFIER;
}

static bool starts_extern_declaration(void) {
    if (!check_identifier_text("extern")) return false;
    Token next = peek_next_token();
    return next.type == TOKEN_FN || next.type == TOKEN_CONST;
}

/* ========================================================================
 * Top-level: declaration / statement
 * ======================================================================== */
static ASTNode *parse_declaration(void) {
    if (starts_directive()) {
        advance_token(); /* consume '!' */
        return parse_directive();
    }
    if (starts_type_alias()) return parse_type_alias();
    if (starts_extern_declaration()) return parse_extern_declaration();
    if (match_token(TOKEN_LET)) return parse_let_declaration();
    if (match_token(TOKEN_CONST)) return parse_const_declaration();
    if (match_token(TOKEN_FN)) return parse_fn_declaration();
    if (match_token(TOKEN_STRUCT)) return parse_struct_declaration();
    if (match_token(TOKEN_ENUM)) return parse_enum_declaration();
    if (match_token(TOKEN_IMPORT)) return parse_import();
    if (match_token(TOKEN_EXPORT)) return parse_export();
    if (starts_foreign_function()) {
        replace_wrong_word("fn");
        return parse_fn_declaration();
    }

    return parse_statement();
}

static ASTNode *parse_statement(void) {
    if (match_token(TOKEN_IF)) return parse_if_statement();
    if (match_token(TOKEN_LOOP)) return parse_loop_statement();
    if (match_token(TOKEN_WHILE)) return parse_while_statement();
    if (match_token(TOKEN_FOR)) return parse_for_statement();
    if (match_token(TOKEN_RETURN)) return parse_return_statement();
    if (match_token(TOKEN_DEFER)) return parse_defer_statement();
    if (match_token(TOKEN_TRY)) return parse_try_statement();
    if (match_token(TOKEN_BREAK)) {
        return place_at(ast_alloc(NODE_BREAK, ps.previous.line), &ps.previous);
    }
    if (match_token(TOKEN_CONTINUE)) {
        return place_at(ast_alloc(NODE_CONTINUE, ps.previous.line), &ps.previous);
    }

    ASTNode *expr = parse_expression_or_assignment();
    ASTNode *stmt = place_like(ast_alloc(NODE_EXPRESSION_STMT, expr->line), expr);
    stmt->as.expr_stmt.expr = expr;
    return stmt;
}

/* ========================================================================
 * Entry Point
 * ======================================================================== */
/* Reports a chain of operations so long that its tree is deeper than
   MG_MAX_TREE_DEPTH, which everything that reads the tree relies on. */
static void check_tree_depth(ASTNode *program) {
    NodeWalk walk;
    walk_begin(&walk);
    walk_add(&walk, program, 0);
    while (walk.count > 0) {
        NodeVisit visit = walk.items[--walk.count];
        ASTNode *node = visit.node;
        if (visit.depth > MG_MAX_TREE_DEPTH) {
            ps.had_error = true;
            mg_diag_error(node->start, node->length, node->line, "This expression is too long.");
            mg_diag_hint("Split it into parts, with a variable for each part.");
            break;
        }
        /* What a compound assignment shares is visited once. */
        if (!shared_read(node)) {
            walk_add_children(&walk, node, visit.depth);
        } else if (node->type == NODE_ASSIGN) {
            walk_add(&walk, node->as.assign.target, visit.depth + 1);
            walk_add(&walk, node->as.assign.value->as.binary.right, visit.depth + 2);
        } else {
            walk_add(&walk, node->as.field_set.object, visit.depth + 1);
            walk_add(&walk, node->as.field_set.value->as.binary.right, visit.depth + 2);
        }
    }
    walk_end(&walk);
}

ASTNode *parse(const char *source, bool *had_error) {
    scanner_init(&ps.scanner, source);
    ps.had_error = false;
    ps.looked_ahead = 0;
    ps.panic_mode = false;
    ps.after_lookup = NULL;
    ps.source = source;
    ps.has_misaligned = false;
    ps.function_word.start = NULL;
    ps.function_body = NULL;
    ps.function_reported = false;
    ps.nesting = 0;
    ps.stopped = false;

    advance_token();

    ASTNode *program = ast_alloc(NODE_BLOCK, 1);
    node_list_init(&program->as.block.stmts);

    while (!check(TOKEN_EOF)) {
        ASTNode *decl = parse_declaration();
        if (decl) {
            node_list_write(&program->as.block.stmts, decl);
        }
        if (ps.panic_mode) synchronize();
    }

    if (!ps.had_error) check_tree_depth(program);
    *had_error = ps.had_error;
    return program;
}
