/* ========================================================================
 * Compiler: walks the AST and emits register bytecode, one ObjFunction per
 * function. It allocates registers, tracks scopes, upvalues and defers,
 * compiles imports, and picks the fused and typed opcodes where the
 * operands allow. Also holds the constant folder (optimize_ast) and the
 * debug disassembler.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "magnesium.h"

/* ========================================================================
 * Chunk Management
 * ======================================================================== */
void chunk_init(Chunk *chunk) {
    chunk->count = 0;
    chunk->capacity = 0;
    chunk->code = NULL;
    chunk->lines = NULL;
    chunk->columns = NULL;
    chunk->const_count = 0;
    chunk->const_capacity = 0;
    chunk->constants = NULL;
}

void chunk_free(Chunk *chunk) {
    free(chunk->code);
    free(chunk->lines);
    free(chunk->columns);
    free(chunk->constants);
    chunk_init(chunk);
}

void chunk_write(Chunk *chunk, Instruction inst, int line) {
    if (chunk->capacity < chunk->count + 1) {
        chunk->capacity = chunk->capacity < 8 ? 8 : chunk->capacity * 2;
        chunk->code = mg_xrealloc(chunk->code, sizeof(Instruction) * chunk->capacity);
        chunk->lines = mg_xrealloc(chunk->lines, sizeof(int) * chunk->capacity);
        chunk->columns = mg_xrealloc(chunk->columns, sizeof(int) * chunk->capacity);
    }
    chunk->code[chunk->count] = inst;
    chunk->lines[chunk->count] = line;
    chunk->columns[chunk->count] = 0;
    chunk->count++;
}

/* Whether a new constant can share an existing one's slot. Equal numbers
   share, but 0.0 and -0.0 compare equal while behaving differently
   (1 / -0.0 is -inf), so they never merge. */
static bool constants_match(Value existing, Value value) {
    if (IS_NUMERIC(existing) && IS_NUMERIC(value) &&
        AS_NUMBER(existing) == AS_NUMBER(value) &&
        !signbit(AS_NUMBER(existing)) == !signbit(AS_NUMBER(value))) {
        return true;
    }
    return existing == value;
}

static int chunk_append_constant(Chunk *chunk, Value value) {
    if (chunk->const_capacity < chunk->const_count + 1) {
        chunk->const_capacity = chunk->const_capacity < 8 ? 8 : chunk->const_capacity * 2;
        chunk->constants = mg_xrealloc(chunk->constants, sizeof(Value) * chunk->const_capacity);
    }
    chunk->constants[chunk->const_count] = value;
    return chunk->const_count++;
}

int chunk_add_constant(Chunk *chunk, Value value) {
    for (int i = 0; i < chunk->const_count; i++) {
        if (constants_match(chunk->constants[i], value)) return i;
    }
    return chunk_append_constant(chunk, value);
}

/* A hash that matching constants share: numbers hash by their double
   value, so an int and the equal double do too (and 0.0 and -0.0 do not). */
static uint32_t constant_hash(Value value) {
    uint64_t bits = value;
    if (IS_NUMERIC(value)) {
        double number = AS_NUMBER(value);
        memcpy(&bits, &number, sizeof(bits));
    }
    bits ^= bits >> 33;
    bits *= 0xff51afd7ed558ccdULL;
    bits ^= bits >> 33;
    return (uint32_t)bits;
}

/* ========================================================================
 * Compiler State
 * ======================================================================== */
typedef struct {
    Token name;
    int reg;         /* register slot for this local */
    int depth;       /* scope depth */
    bool is_const;
    bool is_captured; /* captured by a closure? */
    /* Declaration of the struct this local most likely holds, or NULL. Field
       access on it uses GETFIELD_IDX/SETFIELD_IDX, which check the guess. */
    ASTNode *struct_decl;
    /* The enum declaration that created this (constant) local, or NULL. */
    ASTNode *enum_decl;
    /* What declared a constant other than 'const', for its error: "a
       function", "a struct", "an imported module" or "the caught error". */
    const char *declared_as;
} Local;

typedef struct {
    int index;
    bool is_local;
} UpvalueInfo;

typedef enum {
    FUNC_SCRIPT,
    FUNC_FUNCTION,
    FUNC_METHOD
} FunctionType;

typedef struct {
    ASTNode *expr;   /* the deferred call expression */
    int depth;       /* scope depth when defer was declared */
    int local_count; /* locals declared before it: the names it can use */
    bool can_fail;   /* it has a `?` that can fail */
} DeferEntry;

/* Where a failing `?` inside a try goes: it leaves the scopes deeper than
   `depth`, puts the error in `reg` and jumps to the catch. */
typedef struct ErrorHandler {
    struct ErrorHandler *outer;
    int reg;
    int depth;
    int first_reg;      /* the first register the try can use */
    int capture_count;  /* Compiler.capture_count when the try started */
    int *jumps;         /* patch list */
    int jump_count;
    int jump_capacity;
} ErrorHandler;

typedef struct {
    Token name;
    ASTNode *fn_decl;
    int binding_reg;
} InlineCandidate;

/* Constants hoisted out of the loops of one function at once */
#define MAX_HOISTED_CONSTANTS 8

typedef struct Compiler Compiler;
typedef struct {
    int offset;
    bool is_plain_jump;
} JumpPatch;

/* Jumps that all go to the same place, patched once it is known. */
typedef struct {
    JumpPatch *items;
    int count;
    int capacity;
} JumpList;

struct Compiler {
    Compiler *enclosing;
    ObjFunction *function;
    VMRoot *function_root;
    FunctionType type;
    VM *vm;

    Local locals[MAX_LOCALS];
    int local_count;
    /* Locals in [hidden_from, hidden_to) cannot be named. A deferred call is
       compiled where its block ends, but sees only the names declared before
       the defer. */
    int hidden_from;
    int hidden_to;
    int capture_count;   /* times a local was captured by a closure */
    int scope_depth;
    int next_reg;        /* next free register */
    int max_reg;         /* high watermark */
    bool register_overflow_reported;
    bool constant_overflow_reported;
    /* make_constant's hash index of this function's constants: each slot
       holds a constant index + 1, or 0 when empty. */
    int *constant_index;
    int constant_index_capacity;
    int constant_index_count;   /* constants indexed so far */

    UpvalueInfo upvalues[MAX_UPVALUES];

    /* Known global names, for compile-time undefined-variable errors */
    ObjString** globals;
    int global_count;
    int global_capacity;
    /* Set when the script defines its own push, tostring, len, string,
       array or dict, so calls through that name are no longer compiled to
       the built-in's opcode. */
    bool push_shadowed;
    bool tostring_shadowed;
    bool len_shadowed;
    bool string_shadowed;
    bool array_shadowed;
    bool dict_shadowed;
    InlineCandidate *inline_candidates;
    int inline_count;
    int inline_capacity;
    char **owned_strings;
    int owned_string_count;
    int owned_string_capacity;
    bool self_call_safe;
    bool module_mode;
    int module_exports_reg;
    /* Struct declarations at the top level of the file (root compiler only). */
    ASTNode **struct_decls;
    int struct_decl_count;
    /* The interactive session this script is an entry of, or NULL (root
       compiler only). */
    MgSession *session;

    /* Constants the loops being compiled load once, before they start, and
       the hidden locals that hold them (see hoist_loop_constants). */
    ASTNode *hoisted_nodes[MAX_HOISTED_CONSTANTS];
    int hoisted_regs[MAX_HOISTED_CONSTANTS];
    int hoisted_count;

    /* Loop state for break/continue */
    int loop_start;      /* instruction offset of loop top */
    int loop_scope_depth;/* scope depth to restore on break/continue */
    int *break_jumps;    /* patch list for break statements */
    int break_count;
    int break_capacity;
    /* In a range loop, continue jumps forward to the loop's FORLOOP;
       elsewhere it jumps back to loop_start. */
    bool continue_forward;
    int *continue_jumps; /* patch list for continue in a range loop */
    int continue_count;
    int continue_capacity;

    ErrorHandler *handler;   /* the innermost try being compiled, or NULL */

    /* Defer tracking. Entries in [defer_skip_from, defer_skip_to) are not
       pending: their calls have run, or are being compiled right now. */
    DeferEntry *defers;
    int defer_count;
    int defer_capacity;
    int defer_skip_from;
    int defer_skip_to;

    bool had_error;
};

static MG_THREAD_LOCAL Compiler *current = NULL;

/* The innermost node being compiled that has a place in the source. The
   instructions emitted for it get its column, so a runtime error points at
   the operator, call or name that failed, and errors with no place of their
   own point here. */
static MG_THREAD_LOCAL ASTNode *focus_node = NULL;
static MG_THREAD_LOCAL const char *focus_column_start = NULL;
static MG_THREAD_LOCAL int focus_column_value = 0;

/* The place of the focus node for an instruction on `line`: its column in
   the low 16 bits and the length of its text in the next 15 (see Chunk). */
static int focus_column(int line) {
    if (!focus_node || !focus_node->start || focus_node->line != line) return 0;
    if (focus_node->start != focus_column_start) {
        focus_column_start = focus_node->start;
        int column = mg_diag_column(focus_node->start);
        int length = focus_node->length;
        if (column > 0xFFFF) column = 0;
        if (length < 0) length = 0;
        if (length > 0x7FFF) length = 0x7FFF;
        focus_column_value = column > 0 ? column | (length << 16) : 0;
    }
    return focus_column_value;
}

static void error_here(const char *message);

/* Helpers */
static Chunk *current_chunk(void) {
    return &current->function->chunk;
}

static int alloc_reg(void) {
    int r = current->next_reg++;
    if (current->next_reg > current->max_reg)
        current->max_reg = current->next_reg;
    if (r >= MAX_REGISTERS) {
        if (!current->register_overflow_reported) {
            char message[160];
            snprintf(message, sizeof(message),
                     "This function uses more than %d registers.", MAX_REGISTERS);
            error_here(message);
            mg_diag_hint("Move part of the function into another function.");
            current->register_overflow_reported = true;
        }
        current->had_error = true;
        current->next_reg = MAX_REGISTERS;
        return MAX_REGISTERS - 1;
    }
    return r;
}

static bool is_temp_reg(int reg) {
    for (int i = 0; i < current->local_count; i++) {
        if (current->locals[i].reg == reg) return false;
    }
    return true;
}

static void free_temp(int reg) {
    if (reg >= 0 && reg == current->next_reg - 1 && is_temp_reg(reg)) {
        current->next_reg--;
    }
}

static void emit(Instruction inst, int line) {
    Chunk *chunk = current_chunk();
    chunk_write(chunk, inst, line);
    chunk->columns[chunk->count - 1] = focus_column(line);
}

static void error_at(Token *token, const char *message) {
    current->had_error = true;
    mg_diag_error(token->start, token->length, token->line, "%s", message);
}

/* An error at the source text of `node` (see ASTNode.start). */
static void error_node(ASTNode *node, const char *message) {
    current->had_error = true;
    mg_diag_error(node->start, node->length, node->line, "%s", message);
}

/* An error at the code being compiled, for limits that have no place of
   their own. */
static void error_here(const char *message) {
    current->had_error = true;
    if (focus_node) {
        mg_diag_error(focus_node->start, focus_node->length, focus_node->line, "%s", message);
    } else {
        mg_diag_error(NULL, 0, 0, "%s", message);
    }
}

/* R[dest] = R[obj].K[k]. GETFIELD's C operand holds 8 bits, so a name
   constant past 255 takes the wide form with the name in an AUX word. */
static void emit_getfield_k(int dest, int obj, int k, int line) {
    if (k <= UINT8_MAX) {
        emit(ENCODE_ABC(OP_GETFIELD, dest, obj, k), line);
    } else {
        emit(ENCODE_ABC(OP_GETFIELD_W, dest, obj, 0), line);
        emit(ENCODE_ABx(OP_AUX, 0, k), line);
    }
}

/* R[obj].K[k] = R[val], with the same wide form as emit_getfield_k. */
static void emit_setfield_k(int obj, int k, int val, int line) {
    if (k <= UINT8_MAX) {
        emit(ENCODE_ABC(OP_SETFIELD, obj, k, val), line);
    } else {
        emit(ENCODE_ABC(OP_SETFIELD_W, obj, val, 0), line);
        emit(ENCODE_ABx(OP_AUX, 0, k), line);
    }
}

/* The offset of a jump that patch_jump() has yet to fill in: a jump to itself,
   which no finished one is, so shorten_jumps() leaves it alone. */
#define UNPATCHED_JUMP (-1)

/* Emits a jump to be filled in, and returns where it is. */
static int emit_jump(OpCode op, int line) {
    emit(ENCODE_sBx(op, UNPATCHED_JUMP), line);
    return current_chunk()->count - 1;
}

static void patch_jump(int offset) {
    int jump = current_chunk()->count - offset - 1;
    current_chunk()->code[offset] = ENCODE_sBx(OP_JMP, jump);
}

static int emit_test_jump(int cond_reg, int line) {
    emit(ENCODE_AsBx(OP_TESTJMP, cond_reg, 0), line);
    return current_chunk()->count - 1;
}

static int emit_error_test_jump(int err_reg, int line) {
    emit(ENCODE_AsBx(OP_TESTERRJMP, err_reg, 0), line);
    return current_chunk()->count - 1;
}

static int emit_asbx_jump(OpCode op, int a, int line) {
    emit(ENCODE_AsBx(op, a, 0), line);
    return current_chunk()->count - 1;
}

/* TESTJMP, TESTERRJMP and the FORLOOP family hold a 16-bit jump. */
static bool asbx_jump_fits(int jump, int offset) {
    if (jump >= -0x8000 && jump <= 0x7FFF) return true;
    current->had_error = true;
    mg_diag_error(NULL, 0, current_chunk()->lines[offset],
                  "This block is too long: it compiles to more than 32767 instructions.");
    mg_diag_hint("Move part of the block into a function.");
    return false;
}

static void patch_test_jump(int offset) {
    int jump = current_chunk()->count - offset - 1;
    if (!asbx_jump_fits(jump, offset)) return;
    current_chunk()->code[offset] &= 0x0000FFFF;
    current_chunk()->code[offset] |= ((uint32_t)(jump + 0x8000)) << 16;
}

static void patch_asbx_jump(int offset) {
    int jump = current_chunk()->count - offset - 1;
    if (!asbx_jump_fits(jump, offset)) return;
    Instruction inst = current_chunk()->code[offset];
    current_chunk()->code[offset] = ENCODE_AsBx(GET_OPCODE(inst), GET_AsBx_A(inst), jump);
}

/* The index slot holding a constant that matches value, or the empty slot
   where value belongs. */
static int constant_index_slot(Compiler *compiler, Chunk *chunk, Value value) {
    uint32_t mask = (uint32_t)compiler->constant_index_capacity - 1;
    uint32_t slot = constant_hash(value) & mask;
    for (;;) {
        int entry = compiler->constant_index[slot];
        if (entry == 0 || constants_match(chunk->constants[entry - 1], value)) return (int)slot;
        slot = (slot + 1) & mask;
    }
}

/* chunk_add_constant through the compiler's hash index instead of a scan of
   every constant, which made a function with many distinct constants
   compile in quadratic time. Same matching rule and the same indexes. */
static int indexed_add_constant(Compiler *compiler, Value value) {
    Chunk *chunk = &compiler->function->chunk;
    if (compiler->constant_index_count != chunk->const_count ||
        (chunk->const_count + 1) * 2 > compiler->constant_index_capacity) {
        int capacity = compiler->constant_index_capacity < 64 ? 64 : compiler->constant_index_capacity;
        while ((chunk->const_count + 1) * 2 > capacity) capacity *= 2;
        free(compiler->constant_index);
        compiler->constant_index = mg_xcalloc((size_t)capacity, sizeof(int));
        compiler->constant_index_capacity = capacity;
        /* The first of two matching constants keeps the slot, as in the scan. */
        for (int i = 0; i < chunk->const_count; i++) {
            int slot = constant_index_slot(compiler, chunk, chunk->constants[i]);
            if (compiler->constant_index[slot] == 0) compiler->constant_index[slot] = i + 1;
        }
        compiler->constant_index_count = chunk->const_count;
    }
    int slot = constant_index_slot(compiler, chunk, value);
    if (compiler->constant_index[slot] != 0) return compiler->constant_index[slot] - 1;
    int index = chunk_append_constant(chunk, value);
    compiler->constant_index[slot] = index + 1;
    compiler->constant_index_count++;
    return index;
}

static int make_constant(Value value) {
    /*
     * Keep a newly-created object alive until it is owned by the active
     * function.  This also covers imported module functions, whose own
     * compiler root has already been released when they are returned here.
     */
    vm_push(current->vm, value);
    int constant = indexed_add_constant(current, value);
    /*
     * A compiler function can be promoted while a large source is still being
     * compiled.  Host-rooting keeps the function itself alive, while this
     * barrier keeps constants appended after promotion alive across minor GC.
     */
    gc_write_barrier(current->vm, (Obj *)current->function, value);
    vm_pop(current->vm);
    /* Instructions name a constant in 16 bits; past that the index would
       wrap to another constant. */
    if (constant >= MAX_CONSTANTS) {
        if (!current->constant_overflow_reported) {
            char message[160];
            snprintf(message, sizeof(message),
                     "This function has more than %d constants.", MAX_CONSTANTS);
            error_here(message);
            mg_diag_hint("Move part of the function into another function.");
            current->constant_overflow_reported = true;
        }
        current->had_error = true;
        return 0;
    }
    return constant;
}

static int string_constant(VM *vm, const char *chars, int length) {
    ObjString *str = copy_string(vm, chars, length);
    return make_constant(OBJ_VAL(str));
}

static int identifier_constant(VM *vm, Token *name) {
    return string_constant(vm, name->start, name->length);
}

/* Forward declarations */
static int compile_node(ASTNode *node);
static void compile_stmt(ASTNode *node);
static void compile_block(ASTNode *node);
static int compile_try_block(ASTNode *node);
static void compile_try_catch(ASTNode *node);
static void compile_propagate_error(int err_reg, int line);
static void compile_fused_error_path(int err_reg, int line);
static bool error_path_is_plain(void);
static void leave_scopes(int target_depth, int line, bool failing);
static ObjFunction *compile_with_options(VM *vm, ASTNode *ast,
                                         bool module_mode,
                                         const char *name,
                                         int name_len);

/* ========================================================================
 * Scope & Local Variable Management
 * ======================================================================== */
static void begin_scope(void) {
    current->scope_depth++;
}

static void end_scope(int line) {
    leave_scopes(current->scope_depth - 1, line, false);
    while (current->defer_count > 0 &&
           current->defers[current->defer_count - 1].depth >= current->scope_depth) {
        current->defer_count--;
    }

    current->scope_depth--;
    while (current->local_count > 0 &&
           current->locals[current->local_count - 1].depth > current->scope_depth) {
        Local *local = &current->locals[current->local_count - 1];
        current->local_count--;
        if (local->reg == current->next_reg - 1) {
            current->next_reg--;
        }
    }
}

static Local *add_local(Token name, int reg, bool is_const) {
    if (current->local_count >= MAX_LOCALS) {
        char message[128];
        snprintf(message, sizeof(message),
                 "This function has more than %d local variables.", MAX_LOCALS);
        error_at(&name, message);
        mg_diag_hint("Move part of the function into another function, or group values in "
                     "a dict or struct.");
        return NULL;
    }
    Local *local = &current->locals[current->local_count++];
    local->name = name;
    local->reg = reg;
    local->depth = current->scope_depth;
    local->is_const = is_const;
    local->is_captured = false;
    local->struct_decl = NULL;
    local->enum_decl = NULL;
    local->declared_as = NULL;
    return local;
}

static bool identifiers_equal(Token *a, Token *b) {
    return a->length == b->length && memcmp(a->start, b->start, a->length) == 0;
}

static Compiler *get_root_compiler(void) {
    Compiler *c = current;
    while (c->enclosing != NULL) c = c->enclosing;
    return c;
}

static void add_global_str(ObjString* name) {
    Compiler *root = get_root_compiler();
    if (root->global_count >= MAX_CONSTANTS) return;

    for (int i = 0; i < root->global_count; i++) {
        if (name == root->globals[i]) return;
    }

    if (root->global_count >= root->global_capacity) {
        root->global_capacity = root->global_capacity < 16 ? 16 : root->global_capacity * 2;
        root->globals = mg_xrealloc(root->globals, sizeof(ObjString*) * root->global_capacity);
    }
    /*
     * The compiler's analysis tables are ordinary C allocations and are not
     * visited by GC. Keep every unique name on the VM stack for the lifetime
     * of the root compiler.
     */
    vm_push(root->vm, OBJ_VAL(name));
    root->globals[root->global_count++] = name;
}

static void release_compiler_globals(Compiler *compiler) {
    for (int i = compiler->global_count - 1; i >= 0; i--) {
        Value rooted = vm_pop(compiler->vm);
        if (rooted != OBJ_VAL(compiler->globals[i])) {
            mg_fatal("Compiler global-root stack became unbalanced.");
        }
    }
    free(compiler->globals);
    compiler->globals = NULL;
    compiler->global_count = 0;
    compiler->global_capacity = 0;
}

static void add_global(Token name) {
    ObjString* str = copy_string(current->vm, name.start, name.length);
    add_global_str(str);
    if (name.length == 4 && memcmp(name.start, "push", 4) == 0) {
        get_root_compiler()->push_shadowed = true;
    } else if (name.length == 8 && memcmp(name.start, "tostring", 8) == 0) {
        get_root_compiler()->tostring_shadowed = true;
    } else if (name.length == 3 && memcmp(name.start, "len", 3) == 0) {
        get_root_compiler()->len_shadowed = true;
    } else if (name.length == 6 && memcmp(name.start, "string", 6) == 0) {
        get_root_compiler()->string_shadowed = true;
    } else if (name.length == 5 && memcmp(name.start, "array", 5) == 0) {
        get_root_compiler()->array_shadowed = true;
    } else if (name.length == 4 && memcmp(name.start, "dict", 4) == 0) {
        get_root_compiler()->dict_shadowed = true;
    }
}

static bool resolve_global(Token *name) {
    Compiler *root = get_root_compiler();
    ObjString* str = copy_string(current->vm, name->start, name->length);
    for (int i = 0; i < root->global_count; i++) {
        if (str == root->globals[i]) return true;
    }
    return false;
}

static void register_builtins(void) {
    const char *builtins[] = {
        "print", "len", "push", "type", "tostring", "tonumber",
        "assert", "error", "input",
        "Err", "Error",
        "math", "bit", "string", "array", "dict", "io", "fs", "path",
        "os", "process", "task", "vm", "coroutine",
        "__builtin_print", "__builtin_len", "__builtin_push", "__builtin_type",
        "__builtin_tostring", "__builtin_tonumber", "__builtin_error",
        "__ffi_bind"
    };
    int count = sizeof(builtins) / sizeof(builtins[0]);
    for (int i = 0; i < count; i++) {
        ObjString* str = copy_string(current->vm, builtins[i], (int)strlen(builtins[i]));
        add_global_str(str);
    }
}

static void register_vm_globals(void) {
    Table *globals = &current->vm->globals;
    for (int i = 0; i < globals->capacity; i++) {
        ObjString *key = globals->entries[i].key;
        if (key != NULL && key != TOMBSTONE_KEY) {
            add_global_str(key);
        }
    }
}

static Local *resolve_local_entry(Compiler *compiler, Token *name) {
    for (int i = compiler->local_count - 1; i >= 0; i--) {
        if (i >= compiler->hidden_from && i < compiler->hidden_to) continue;
        if (identifiers_equal(name, &compiler->locals[i].name)) {
            return &compiler->locals[i];
        }
    }
    return NULL;
}

static int resolve_local(Compiler *compiler, Token *name) {
    Local *local = resolve_local_entry(compiler, name);
    return local ? local->reg : -1;
}

static bool is_push_name(Token *name) {
    return name->length == 4 && memcmp(name->start, "push", 4) == 0;
}

static bool is_tostring_name(Token *name) {
    return name->length == 8 && memcmp(name->start, "tostring", 8) == 0;
}

static bool is_len_name(Token *name) {
    return name->length == 3 && memcmp(name->start, "len", 3) == 0;
}

static bool is_string_name(Token *name) {
    return name->length == 6 && memcmp(name->start, "string", 6) == 0;
}

static bool is_array_name(Token *name) {
    return name->length == 5 && memcmp(name->start, "array", 5) == 0;
}

static bool is_dict_name(Token *name) {
    return name->length == 4 && memcmp(name->start, "dict", 4) == 0;
}

static int session_name_index(MgSession *session, Token *name);
static Local *session_local(MgSession *session, int index);

/* The local `name` refers to, searching outward from `compiler` and then in
   what earlier entries of the session declared, or NULL. */
static Local *find_local_in_chain(Compiler *compiler, Token *name) {
    for (Compiler *c = compiler; c != NULL; c = c->enclosing) {
        Local *local = resolve_local_entry(c, name);
        if (local) return local;
        if (c->session) return session_local(c->session, session_name_index(c->session, name));
    }
    return NULL;
}

static bool resolve_local_in_chain(Compiler *compiler, Token *name) {
    return find_local_in_chain(compiler, name) != NULL;
}

static int add_upvalue(Compiler *compiler, int index, bool is_local) {
    int count = compiler->function->upvalue_count;
    /* Check if already captured */
    for (int i = 0; i < count; i++) {
        if (compiler->upvalues[i].index == index &&
            compiler->upvalues[i].is_local == is_local) {
            return i;
        }
    }
    if (count >= MAX_UPVALUES) {
        char message[128];
        snprintf(message, sizeof(message),
                 "This function uses more than %d variables from outer functions.",
                 MAX_UPVALUES);
        error_here(message);
        mg_diag_hint("Pass some of them in as parameters, or group them in a dict.");
        return 0;
    }
    compiler->upvalues[count].index = index;
    compiler->upvalues[count].is_local = is_local;
    return compiler->function->upvalue_count++;
}

static int resolve_upvalue(Compiler *compiler, Token *name) {
    if (!compiler->enclosing) {
        /* The first upvalue of an entry is where it leaves its variables. */
        int index = compiler->session ? session_name_index(compiler->session, name) : -1;
        return index < 0 ? -1 : add_upvalue(compiler, index + 1, true);
    }

    /* Check enclosing locals */
    Local *local = resolve_local_entry(compiler->enclosing, name);
    if (local != NULL) {
        local->is_captured = true;
        compiler->enclosing->capture_count++;
        return add_upvalue(compiler, local->reg, true);
    }

    /* Check enclosing upvalues (recursive) */
    int upvalue = resolve_upvalue(compiler->enclosing, name);
    if (upvalue != -1) {
        return add_upvalue(compiler, upvalue, false);
    }

    return -1;
}

/* ========================================================================
 * Compiler Init
 * ======================================================================== */
/* The state for compiling one function, which becomes the current one. It is
   large, and functions and imports nest, so it lives on the heap. */
static Compiler *new_compiler(VM *vm, FunctionType type, Token *name) {
    Compiler *compiler = (Compiler *)mg_xmalloc(sizeof(Compiler));
    compiler->enclosing = current;
    compiler->vm = vm;
    compiler->type = type;
    compiler->function = new_function(vm);
    compiler->function_root = vm_root_value(vm, OBJ_VAL(compiler->function));
    if (!compiler->function_root) {
        mg_fatal("Out of memory rooting active compiler function.");
    }
    compiler->local_count = 0;
    compiler->scope_depth = 0;
    compiler->next_reg = 0;
    compiler->max_reg = 0;
    compiler->register_overflow_reported = false;
    compiler->constant_overflow_reported = false;
    compiler->constant_index = NULL;
    compiler->constant_index_capacity = 0;
    compiler->constant_index_count = 0;
    compiler->loop_start = -1;
    compiler->loop_scope_depth = -1;
    compiler->break_jumps = NULL;
    compiler->continue_forward = false;
    compiler->continue_jumps = NULL;
    compiler->continue_count = 0;
    compiler->continue_capacity = 0;
    compiler->break_count = 0;
    compiler->break_capacity = 0;
    compiler->handler = NULL;
    compiler->hidden_from = 0;
    compiler->hidden_to = 0;
    compiler->capture_count = 0;
    compiler->defers = NULL;
    compiler->defer_count = 0;
    compiler->defer_capacity = 0;
    compiler->defer_skip_from = 0;
    compiler->defer_skip_to = 0;
    compiler->had_error = false;
    compiler->globals = NULL;
    compiler->global_count = 0;
    compiler->global_capacity = 0;
    compiler->inline_candidates = NULL;
    compiler->inline_count = 0;
    compiler->inline_capacity = 0;
    compiler->owned_strings = NULL;
    compiler->owned_string_count = 0;
    compiler->owned_string_capacity = 0;
    compiler->self_call_safe = false;
    compiler->hoisted_count = 0;
    compiler->module_mode = false;
    compiler->module_exports_reg = -1;
    compiler->struct_decls = NULL;
    compiler->struct_decl_count = 0;
    compiler->session = NULL;
    compiler->push_shadowed = compiler->enclosing ? compiler->enclosing->push_shadowed : false;
    compiler->tostring_shadowed = compiler->enclosing ? compiler->enclosing->tostring_shadowed : false;
    compiler->len_shadowed = compiler->enclosing ? compiler->enclosing->len_shadowed : false;
    compiler->string_shadowed = compiler->enclosing ? compiler->enclosing->string_shadowed : false;
    compiler->array_shadowed = compiler->enclosing ? compiler->enclosing->array_shadowed : false;
    compiler->dict_shadowed = compiler->enclosing ? compiler->enclosing->dict_shadowed : false;

    if (name && name->length > 0) {
        compiler->function->name = copy_string(vm, name->start, name->length);
        gc_write_barrier(vm, (Obj *)compiler->function,
                         OBJ_VAL(compiler->function->name));
    }
    if (compiler->enclosing && compiler->enclosing->function->source_name) {
        compiler->function->source_name = compiler->enclosing->function->source_name;
        gc_write_barrier(vm, (Obj *)compiler->function,
                         OBJ_VAL(compiler->function->source_name));
    } else if (name && name->length > 0) {
        compiler->function->source_name = copy_string(vm, name->start, name->length);
        gc_write_barrier(vm, (Obj *)compiler->function,
                         OBJ_VAL(compiler->function->source_name));
    }

    current = compiler;

    /* Reserve register 0 for the function itself in non-script contexts */
    if (type != FUNC_SCRIPT) {
        Token self_token = {TOKEN_IDENTIFIER, "", 0, 0};
        add_local(self_token, alloc_reg(), false);
    }
    return compiler;
}

static void free_compiler_owned_strings(Compiler *compiler);

static void free_compiler(Compiler *compiler) {
    free(compiler->break_jumps);
    free(compiler->defers);
    free(compiler->inline_candidates);
    free(compiler->constant_index);
    free(compiler->struct_decls);
    free_compiler_owned_strings(compiler);
    free(compiler);
}

/* ========================================================================
 * Expression Compilation - each returns the register holding the result
 * ======================================================================== */
static int compile_node(ASTNode *node);
static void compile_stmt(ASTNode *node);
static void compile_block(ASTNode *node);

static int compile_number(ASTNode *node) {
    int reg = alloc_reg();
    int k = make_constant(NUMBER_VAL(node->as.number.value));
    emit(ENCODE_ABx(OP_LOADK, reg, k), node->line);
    return reg;
}

static int compile_string(ASTNode *node) {
    int reg = alloc_reg();
    int k = string_constant(current->vm, node->as.string.value, node->as.string.length);
    emit(ENCODE_ABx(OP_LOADK, reg, k), node->line);
    return reg;
}

static int compile_bool(ASTNode *node) {
    int reg = alloc_reg();
    emit(ENCODE_ABC(OP_LOADBOOL, reg, node->as.boolean.value ? 1 : 0, 0), node->line);
    return reg;
}

static int compile_null(ASTNode *node) {
    int reg = alloc_reg();
    emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
    return reg;
}

/* ========================================================================
 * Loop constants
 *
 * A constant that a loop body reads through a register, such as the false
 * in flags[j] = false or the 1000000 in while i < 1000000, is loaded once
 * before the loop into a hidden local instead of on every iteration. Only
 * operand positions use it (compile_operand): their instruction reads the
 * register and never writes it.
 * ======================================================================== */
static bool is_constant_node(ASTNode *node) {
    return node && (node->type == NODE_NUMBER || node->type == NODE_STRING ||
                    node->type == NODE_BOOL || node->type == NODE_NULL);
}

static bool same_constant(ASTNode *a, ASTNode *b) {
    if (a->type != b->type) return false;
    switch (a->type) {
        case NODE_NUMBER:
            return memcmp(&a->as.number.value, &b->as.number.value, sizeof(double)) == 0;
        case NODE_STRING:
            return a->as.string.length == b->as.string.length &&
                   memcmp(a->as.string.value, b->as.string.value,
                          (size_t)a->as.string.length) == 0;
        case NODE_BOOL:
            return a->as.boolean.value == b->as.boolean.value;
        default:
            return true;
    }
}

static int hoisted_constant_reg(ASTNode *node) {
    if (!is_constant_node(node)) return -1;
    for (int i = current->hoisted_count - 1; i >= 0; i--) {
        if (same_constant(current->hoisted_nodes[i], node)) return current->hoisted_regs[i];
    }
    return -1;
}

/* An operand: a hoisted constant's register, or the expression compiled. */
static int compile_operand(ASTNode *node) {
    int reg = hoisted_constant_reg(node);
    return reg >= 0 ? reg : compile_node(node);
}

typedef struct {
    ASTNode *nodes[MAX_HOISTED_CONSTANTS];
    int count;
} HoistList;

static void hoist_candidate(HoistList *list, ASTNode *node) {
    if (!is_constant_node(node) || list->count >= MAX_HOISTED_CONSTANTS) return;
    for (int i = 0; i < list->count; i++) {
        if (same_constant(list->nodes[i], node)) return;
    }
    list->nodes[list->count++] = node;
}

static bool is_comparison_op(MgTokenType op) {
    return op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL || op == TOKEN_LESS ||
           op == TOKEN_LESS_EQUAL || op == TOKEN_GREATER || op == TOKEN_GREATER_EQUAL;
}

static bool number_fits_i8(ASTNode *node, int *out);

/* Whether compile_binary loads this constant operand into a register: it
   folds two numbers, and gives small numbers and number right operands of
   arithmetic their own instructions. */
static bool binary_operand_needs_register(ASTNode *binary, ASTNode *operand) {
    ASTNode *left = binary->as.binary.left;
    ASTNode *right = binary->as.binary.right;
    MgTokenType op = binary->as.binary.op;
    int imm;
    if (left->type == NODE_NUMBER && right->type == NODE_NUMBER) return false;
    if (operand == left) {
        if (left->type == NODE_NUMBER && number_fits_i8(left, &imm) &&
            (op == TOKEN_PLUS || op == TOKEN_STAR)) {
            return false;
        }
        return true;
    }
    if (right->type != NODE_NUMBER) return true;
    if (number_fits_i8(right, &imm)) return false;
    return is_comparison_op(op);
}

static bool is_push_call(ASTNode *node);

/* Collects the constants a loop body (and its condition) reads in operand
   positions, without entering function bodies. */
static void hoist_scan(ASTNode *node, HoistList *list) {
    if (!node || list->count >= MAX_HOISTED_CONSTANTS) return;
    switch (node->type) {
        case NODE_BLOCK:
            for (int i = 0; i < node->as.block.stmts.count; i++) {
                hoist_scan(node->as.block.stmts.nodes[i], list);
            }
            break;
        case NODE_EXPRESSION_STMT:
            hoist_scan(node->as.expr_stmt.expr, list);
            break;
        case NODE_ASSIGN:
            if (node->as.assign.target->type == NODE_INDEX) {
                ASTNode *target = node->as.assign.target;
                hoist_scan(target->as.index_expr.object, list);
                if (target->as.index_expr.index->type != NODE_STRING) {
                    hoist_candidate(list, target->as.index_expr.index);
                }
                hoist_scan(target->as.index_expr.index, list);
                hoist_candidate(list, node->as.assign.value);
            }
            hoist_scan(node->as.assign.value, list);
            break;
        case NODE_FIELD_SET:
            hoist_scan(node->as.field_set.object, list);
            hoist_candidate(list, node->as.field_set.value);
            hoist_scan(node->as.field_set.value, list);
            break;
        case NODE_LET:
        case NODE_CONST:
            hoist_scan(node->as.var_decl.initializer, list);
            break;
        case NODE_IF:
            for (; node && node->type == NODE_IF; node = node->as.if_stmt.else_branch) {
                hoist_scan(node->as.if_stmt.condition, list);
                hoist_scan(node->as.if_stmt.then_branch, list);
            }
            hoist_scan(node, list);
            break;
        case NODE_LOOP:
            hoist_scan(node->as.loop_stmt.condition, list);
            hoist_scan(node->as.loop_stmt.body, list);
            break;
        case NODE_FOR_RANGE:
            hoist_scan(node->as.for_range.body, list);
            break;
        case NODE_FOR_IN:
            hoist_scan(node->as.for_in.body, list);
            break;
        case NODE_CALL:
            if (is_push_call(node)) hoist_candidate(list, node->as.call.args.nodes[1]);
            for (int i = 0; i < node->as.call.args.count; i++) {
                hoist_scan(node->as.call.args.nodes[i], list);
            }
            break;
        case NODE_BINARY:
            if (is_constant_node(node->as.binary.left) &&
                binary_operand_needs_register(node, node->as.binary.left)) {
                hoist_candidate(list, node->as.binary.left);
            }
            if (is_constant_node(node->as.binary.right) &&
                binary_operand_needs_register(node, node->as.binary.right)) {
                hoist_candidate(list, node->as.binary.right);
            }
            hoist_scan(node->as.binary.left, list);
            hoist_scan(node->as.binary.right, list);
            break;
        case NODE_UNARY:
            hoist_scan(node->as.unary.operand, list);
            break;
        case NODE_LOGICAL:
            hoist_scan(node->as.logical.left, list);
            hoist_scan(node->as.logical.right, list);
            break;
        case NODE_INDEX:
            hoist_scan(node->as.index_expr.object, list);
            if (node->as.index_expr.index->type == NODE_NUMBER) {
                hoist_candidate(list, node->as.index_expr.index);
            }
            hoist_scan(node->as.index_expr.index, list);
            break;
        default:
            break;
    }
}

/* Loads the constants a loop reads in operand positions into hidden locals
   before the loop starts. Returns the hoisted count to restore once the
   loop is compiled; the hidden locals belong to the current scope. */
static int hoist_loop_constants(ASTNode *condition, ASTNode *body, int line) {
    int saved = current->hoisted_count;
    HoistList list;
    list.count = 0;
    hoist_scan(condition, &list);
    hoist_scan(body, &list);
    static const Token hidden = {TOKEN_IDENTIFIER, "#constant", 9, 0};
    for (int i = 0; i < list.count; i++) {
        ASTNode *node = list.nodes[i];
        if (current->hoisted_count >= MAX_HOISTED_CONSTANTS ||
            current->next_reg >= MAX_REGISTERS - 32) {
            break;
        }
        if (hoisted_constant_reg(node) >= 0) continue;
        int reg = alloc_reg();
        if (node->type == NODE_NUMBER) {
            emit(ENCODE_ABx(OP_LOADK, reg, make_constant(NUMBER_VAL(node->as.number.value))), line);
        } else if (node->type == NODE_STRING) {
            int k = string_constant(current->vm, node->as.string.value, node->as.string.length);
            emit(ENCODE_ABx(OP_LOADK, reg, k), line);
        } else if (node->type == NODE_BOOL) {
            emit(ENCODE_ABC(OP_LOADBOOL, reg, node->as.boolean.value ? 1 : 0, 0), line);
        } else {
            emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), line);
        }
        add_local(hidden, reg, true);
        current->hoisted_nodes[current->hoisted_count] = node;
        current->hoisted_regs[current->hoisted_count] = reg;
        current->hoisted_count++;
    }
    return saved;
}

static bool token_is(Token *token, const char *text) {
    size_t length = strlen(text);
    return (size_t)token->length == length && memcmp(token->start, text, length) == 0;
}

/* Names from other languages and what Magnesium writes instead. */
static const char *other_language_hint(Token *name) {
    if (token_is(name, "function") || token_is(name, "def") || token_is(name, "func") ||
        token_is(name, "fun")) {
        return "Declare a function with 'fn', as in 'fn add(a, b) return a + b end'.";
    }
    if (token_is(name, "var") || token_is(name, "local")) {
        return "Declare a variable with 'let', as in 'let count = 0'.";
    }
    if (token_is(name, "nil") || token_is(name, "None") || token_is(name, "undefined") ||
        token_is(name, "NULL") || token_is(name, "nullptr")) {
        return "Magnesium writes it 'null'.";
    }
    if (token_is(name, "elif") || token_is(name, "elsif")) {
        return "Write 'elseif'.";
    }
    if (token_is(name, "this")) {
        return "Magnesium calls it 'self', and a method takes it as its first parameter: "
               "'fn Point.length(self)'.";
    }
    if (token_is(name, "self")) {
        return "A method takes 'self' as its first parameter: 'fn Point.length(self)'.";
    }
    if (token_is(name, "println") || token_is(name, "puts") || token_is(name, "console")) {
        return "Write 'print(...)'.";
    }
    return NULL;
}

/* The error for a name that is not a variable here, with the closest name
   that is. */
static void undefined_name_error(Token *name) {
    current->had_error = true;
    mg_diag_error(name->start, name->length, name->line, "Undefined variable '%.*s'.",
                  name->length, name->start);
    mg_diag_label("not found");

    const char *hint = other_language_hint(name);
    if (hint) {
        mg_diag_hint("%s", hint);
        return;
    }
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name->start, name->length);
    for (Compiler *compiler = current; compiler; compiler = compiler->enclosing) {
        for (int i = compiler->local_count - 1; i >= 0; i--) {
            Token *local = &compiler->locals[i].name;
            mg_suggest_offer(&suggestion, local->start, local->length);
        }
    }
    Compiler *root = get_root_compiler();
    Local *earlier;
    for (int i = 0; root->session && (earlier = session_local(root->session, i)) != NULL; i++) {
        mg_suggest_offer(&suggestion, earlier->name.start, earlier->name.length);
    }
    for (int i = 0; i < root->global_count; i++) {
        mg_suggest_offer(&suggestion, root->globals[i]->chars, root->globals[i]->length);
    }
    static const char *const literals[] = {"true", "false", "null"};
    for (int i = 0; i < 3; i++) {
        mg_suggest_offer(&suggestion, literals[i], (int)strlen(literals[i]));
    }
    if (suggestion.best) {
        mg_diag_hint("The closest name is '%.*s'.", suggestion.best_length, suggestion.best);
        mg_diag_replacement(suggestion.best, suggestion.best_length, name->length);
    } else {
        mg_diag_hint("Declare it first with 'let %.*s = ...', or check the spelling.",
                     name->length, name->start);
    }
}

static int compile_identifier(ASTNode *node) {
    Token *name = &node->as.identifier.name;

    if (node->as.identifier.is_global) {
        int reg = alloc_reg();
        int k = identifier_constant(current->vm, name);
        emit(ENCODE_ABx(OP_GETGLOBAL, reg, k), node->line);
        return reg;
    }

    /* Try local */
    int local = resolve_local(current, name);
    if (local != -1) return local;

    /* Try upvalue */
    int upval = resolve_upvalue(current, name);
    if (upval != -1) {
        int reg = alloc_reg();
        emit(ENCODE_ABC(OP_GETUPVAL, reg, upval, 0), node->line);
        return reg;
    }

    /* Check if it's a known global */
    if (resolve_global(name)) {
        int reg = alloc_reg();
        int k = identifier_constant(current->vm, name);
        emit(ENCODE_ABx(OP_GETGLOBAL, reg, k), node->line);
        return reg;
    }

    /* Not a local, upvalue or known global: a compile error */
    undefined_name_error(name);
    int reg = alloc_reg();
    int k = identifier_constant(current->vm, name);
    emit(ENCODE_ABx(OP_GETGLOBAL, reg, k), node->line);
    return reg;
}

static bool compile_identifier_into(ASTNode *node, int dest) {
    Token *name = &node->as.identifier.name;

    if (node->as.identifier.is_global) {
        int k = identifier_constant(current->vm, name);
        emit(ENCODE_ABx(OP_GETGLOBAL, dest, k), node->line);
        return true;
    }

    int local = resolve_local(current, name);
    if (local != -1) {
        if (local != dest) {
            emit(ENCODE_ABC(OP_MOVE, dest, local, 0), node->line);
        }
        return true;
    }

    int upval = resolve_upvalue(current, name);
    if (upval != -1) {
        emit(ENCODE_ABC(OP_GETUPVAL, dest, upval, 0), node->line);
        return true;
    }

    if (resolve_global(name)) {
        int k = identifier_constant(current->vm, name);
        emit(ENCODE_ABx(OP_GETGLOBAL, dest, k), node->line);
        return true;
    }

    undefined_name_error(name);
    int k = identifier_constant(current->vm, name);
    emit(ENCODE_ABx(OP_GETGLOBAL, dest, k), node->line);
    return true;
}

static bool compile_simple_into(ASTNode *node, int dest) {
    switch (node->type) {
        case NODE_NUMBER: {
            int k = make_constant(NUMBER_VAL(node->as.number.value));
            emit(ENCODE_ABx(OP_LOADK, dest, k), node->line);
            return true;
        }
        case NODE_STRING: {
            int k = string_constant(current->vm, node->as.string.value, node->as.string.length);
            emit(ENCODE_ABx(OP_LOADK, dest, k), node->line);
            return true;
        }
        case NODE_BOOL:
            emit(ENCODE_ABC(OP_LOADBOOL, dest, node->as.boolean.value ? 1 : 0, 0), node->line);
            return true;
        case NODE_NULL:
            emit(ENCODE_ABC(OP_LOADNIL, dest, 0, 0), node->line);
            return true;
        case NODE_IDENTIFIER:
            return compile_identifier_into(node, dest);
        default:
            return false;
    }
}

static bool number_fits_i8(ASTNode *node, int *out) {
    if (node->type != NODE_NUMBER) return false;
    double value = node->as.number.value;
    /* An integer immediate cannot carry the sign of -0.0. */
    if (value == 0.0 && signbit(value)) return false;
    if (!(value >= -128 && value <= 127)) return false;
    int int_value = (int)value;
    if ((double)int_value != value) return false;
    *out = int_value;
    return true;
}

/* Folded results are tagged as integers when they can be, except -0.0,
   which must keep its sign to match the unfolded computation. */
static Value folded_number(double value) {
    if (value == 0.0 && signbit(value)) return NUMBER_VAL(value);
    return NUMBER_AUTO_VAL(value);
}

static int compile_unary(ASTNode *node) {
    int operand = compile_node(node->as.unary.operand);
    int dest = alloc_reg();

    switch (node->as.unary.op) {
        case TOKEN_MINUS:
            emit(ENCODE_ABC(OP_NEG, dest, operand, 0), node->line);
            break;
        case TOKEN_BANG:
            emit(ENCODE_ABC(OP_NOT, dest, operand, 0), node->line);
            break;
        default:
            break;
    }
    free_temp(operand);
    return dest;
}

static int compile_binary(ASTNode *node) {
    if (node->as.binary.left->type == NODE_NUMBER &&
        node->as.binary.right->type == NODE_NUMBER) {
        double a = node->as.binary.left->as.number.value;
        double b = node->as.binary.right->as.number.value;
        double result;
        switch (node->as.binary.op) {
            case TOKEN_PLUS:    result = a + b; break;
            case TOKEN_MINUS:   result = a - b; break;
            case TOKEN_STAR:    result = a * b; break;
            case TOKEN_SLASH:
                if (b == 0.0) goto no_fold;
                result = a / b;
                break;
            case TOKEN_PERCENT:
                if (b == 0.0) goto no_fold;
                result = fmod(a, b);
                break;
            default: goto no_fold;
        }
        int reg = alloc_reg();
        int k = make_constant(folded_number(result));
        emit(ENCODE_ABx(OP_LOADK, reg, k), node->line);
        return reg;
    }
no_fold:;
    int imm_left;
    if (number_fits_i8(node->as.binary.left, &imm_left) &&
        (node->as.binary.op == TOKEN_PLUS || node->as.binary.op == TOKEN_STAR)) {
        int right = compile_node(node->as.binary.right);
        int dest = alloc_reg();
        int encoded = imm_left & 0xff;
        emit(ENCODE_ABC(node->as.binary.op == TOKEN_PLUS ? OP_ADDI : OP_MULI,
                        dest, right, encoded), node->line);
        free_temp(right);
        return dest;
    }

    int left = compile_operand(node->as.binary.left);
    int dest = alloc_reg();

    if (node->as.binary.right->type == NODE_NUMBER) {
        int imm;
        if (number_fits_i8(node->as.binary.right, &imm)) {
            int encoded = imm & 0xff;
            switch (node->as.binary.op) {
                case TOKEN_PLUS:        emit(ENCODE_ABC(OP_ADDI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_MINUS:       emit(ENCODE_ABC(OP_SUBI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_STAR:        emit(ENCODE_ABC(OP_MULI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_SLASH:
                    if (imm == 2 || imm == -2) {
                        int k = make_constant(NUMBER_VAL(1.0 / (double)imm));
                        if (k <= 255) {
                            emit(ENCODE_ABC(OP_MULK, dest, left, k), node->line);
                            free_temp(left);
                            return dest;
                        }
                    }
                    emit(ENCODE_ABC(OP_DIVI, dest, left, encoded), node->line);
                    free_temp(left);
                    return dest;
                case TOKEN_PERCENT:     emit(ENCODE_ABC(OP_MODI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_EQUAL_EQUAL: emit(ENCODE_ABC(OP_EQI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_BANG_EQUAL:  emit(ENCODE_ABC(OP_NEQI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_LESS:        emit(ENCODE_ABC(OP_LTI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_LESS_EQUAL:  emit(ENCODE_ABC(OP_LEI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_GREATER:     emit(ENCODE_ABC(OP_GTI, dest, left, encoded), node->line); free_temp(left); return dest;
                case TOKEN_GREATER_EQUAL: emit(ENCODE_ABC(OP_GEI, dest, left, encoded), node->line); free_temp(left); return dest;
                default: break;
            }
        }
        int k = make_constant(NUMBER_VAL(node->as.binary.right->as.number.value));
        if (k > 255) {
            goto compile_right_register;
        }
        switch (node->as.binary.op) {
            case TOKEN_PLUS:    emit(ENCODE_ABC(OP_ADDK, dest, left, k), node->line); free_temp(left); return dest;
            case TOKEN_MINUS:   emit(ENCODE_ABC(OP_SUBK, dest, left, k), node->line); free_temp(left); return dest;
            case TOKEN_STAR:    emit(ENCODE_ABC(OP_MULK, dest, left, k), node->line); free_temp(left); return dest;
            case TOKEN_SLASH:   emit(ENCODE_ABC(OP_DIVK, dest, left, k), node->line); free_temp(left); return dest;
            case TOKEN_PERCENT: emit(ENCODE_ABC(OP_MODK, dest, left, k), node->line); free_temp(left); return dest;
            default: break;
        }
    }

compile_right_register: ;
    int right = compile_operand(node->as.binary.right);
    switch (node->as.binary.op) {
        case TOKEN_PLUS:
            emit(ENCODE_ABC(OP_ADD, dest, left, right), node->line);
            break;
        case TOKEN_MINUS:
            emit(ENCODE_ABC(OP_SUB, dest, left, right), node->line);
            break;
        case TOKEN_STAR:
            emit(ENCODE_ABC(OP_MUL, dest, left, right), node->line);
            break;
        case TOKEN_SLASH:
            emit(ENCODE_ABC(OP_DIV, dest, left, right), node->line);
            break;
        case TOKEN_PERCENT:
            emit(ENCODE_ABC(OP_MOD, dest, left, right), node->line);
            break;
        case TOKEN_EQUAL_EQUAL:
            emit(ENCODE_ABC(OP_EQ, dest, left, right), node->line);
            break;
        case TOKEN_BANG_EQUAL:
            emit(ENCODE_ABC(OP_NEQ, dest, left, right), node->line);
            break;
        case TOKEN_LESS:
            emit(ENCODE_ABC(OP_LT, dest, left, right), node->line);
            break;
        case TOKEN_LESS_EQUAL:
            emit(ENCODE_ABC(OP_LE, dest, left, right), node->line);
            break;
        case TOKEN_GREATER:
            emit(ENCODE_ABC(OP_LT, dest, right, left), node->line);
            break;
        case TOKEN_GREATER_EQUAL:
            emit(ENCODE_ABC(OP_LE, dest, right, left), node->line);
            break;
        case TOKEN_DOT_DOT:
        case TOKEN_DOT_DOT_EQUAL: {
            /* The parser turns `for x in a..b` into a range loop; a range
               anywhere else has no value. */
            error_node(node, "A range can only be used in a for loop.");
            mg_diag_hint("To make an array of numbers, push them in a loop: "
                         "'for i in 0..10 push(list, i) end'.");
            break;
        }
        default:
            break;
    }
    free_temp(right);
    free_temp(left);
    return dest;
}

static bool compile_binary_into_body(ASTNode *node, int dest);

static bool compile_binary_into(ASTNode *node, int dest) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    bool done = compile_binary_into_body(node, dest);
    focus_node = saved_focus;
    return done;
}

static bool compile_binary_into_body(ASTNode *node, int dest) {
    int imm_left;
    if (number_fits_i8(node->as.binary.left, &imm_left) &&
        (node->as.binary.op == TOKEN_PLUS || node->as.binary.op == TOKEN_STAR)) {
        int right = compile_node(node->as.binary.right);
        emit(ENCODE_ABC(node->as.binary.op == TOKEN_PLUS ? OP_ADDI : OP_MULI,
                        dest, right, imm_left & 0xff), node->line);
        free_temp(right);
        return true;
    }

    /* Fuse (a - b) + c into SUBADD or (a + b) - c into ADDSUB */
    if (!current->handler &&
        node->as.binary.op == TOKEN_PLUS &&
        node->as.binary.left->type == NODE_BINARY &&
        node->as.binary.left->as.binary.op == TOKEN_MINUS) {
        int a_reg = compile_node(node->as.binary.left->as.binary.left);
        int b_reg = compile_node(node->as.binary.left->as.binary.right);
        int c_reg = compile_node(node->as.binary.right);
        emit(ENCODE_ABC(OP_SUBADD, dest, a_reg, b_reg), node->line);
        emit(ENCODE_ABx(OP_AUX, 0, c_reg), node->line);
        free_temp(c_reg);
        free_temp(b_reg);
        free_temp(a_reg);
        return true;
    }
    if (!current->handler &&
        node->as.binary.op == TOKEN_MINUS &&
        node->as.binary.left->type == NODE_BINARY &&
        node->as.binary.left->as.binary.op == TOKEN_PLUS) {
        int a_reg = compile_node(node->as.binary.left->as.binary.left);
        int b_reg = compile_node(node->as.binary.left->as.binary.right);
        int c_reg = compile_node(node->as.binary.right);
        emit(ENCODE_ABC(OP_ADDSUB, dest, a_reg, b_reg), node->line);
        emit(ENCODE_ABx(OP_AUX, 0, c_reg), node->line);
        free_temp(c_reg);
        free_temp(b_reg);
        free_temp(a_reg);
        return true;
    }

    /* Fuse (a * b) + c into MULADD or (a * b) - c into MULSUB */
    if (!current->handler &&
        (node->as.binary.op == TOKEN_PLUS || node->as.binary.op == TOKEN_MINUS) &&
        node->as.binary.left->type == NODE_BINARY &&
        node->as.binary.left->as.binary.op == TOKEN_STAR) {
        int a_reg = compile_node(node->as.binary.left->as.binary.left);
        int b_reg = compile_node(node->as.binary.left->as.binary.right);
        int c_reg = compile_node(node->as.binary.right);
        emit(ENCODE_ABC(node->as.binary.op == TOKEN_PLUS ? OP_MULADD : OP_MULSUB,
                        dest, a_reg, b_reg), node->line);
        emit(ENCODE_ABx(OP_AUX, 0, c_reg), node->line);
        free_temp(c_reg);
        free_temp(b_reg);
        free_temp(a_reg);
        return true;
    }

    int left = compile_operand(node->as.binary.left);

    if (node->as.binary.right->type == NODE_NUMBER) {
        int imm;
        if (number_fits_i8(node->as.binary.right, &imm)) {
            int encoded = imm & 0xff;
            switch (node->as.binary.op) {
                case TOKEN_PLUS:        emit(ENCODE_ABC(OP_ADDI, dest, left, encoded), node->line); free_temp(left); return true;
                case TOKEN_MINUS:       emit(ENCODE_ABC(OP_SUBI, dest, left, encoded), node->line); free_temp(left); return true;
                case TOKEN_STAR:        emit(ENCODE_ABC(OP_MULI, dest, left, encoded), node->line); free_temp(left); return true;
                case TOKEN_SLASH:
                    if (imm == 2 || imm == -2) {
                        int k = make_constant(NUMBER_VAL(1.0 / (double)imm));
                        if (k <= 255) {
                            emit(ENCODE_ABC(OP_MULK, dest, left, k), node->line);
                            free_temp(left);
                            return true;
                        }
                    }
                    emit(ENCODE_ABC(OP_DIVI, dest, left, encoded), node->line);
                    free_temp(left);
                    return true;
                case TOKEN_PERCENT:     emit(ENCODE_ABC(OP_MODI, dest, left, encoded), node->line); free_temp(left); return true;
                default: break;
            }
        }

        int k = make_constant(NUMBER_VAL(node->as.binary.right->as.number.value));
        if (k <= 255) {
            switch (node->as.binary.op) {
                case TOKEN_PLUS:    emit(ENCODE_ABC(OP_ADDK, dest, left, k), node->line); free_temp(left); return true;
                case TOKEN_MINUS:   emit(ENCODE_ABC(OP_SUBK, dest, left, k), node->line); free_temp(left); return true;
                case TOKEN_STAR:    emit(ENCODE_ABC(OP_MULK, dest, left, k), node->line); free_temp(left); return true;
                case TOKEN_SLASH:   emit(ENCODE_ABC(OP_DIVK, dest, left, k), node->line); free_temp(left); return true;
                case TOKEN_PERCENT: emit(ENCODE_ABC(OP_MODK, dest, left, k), node->line); free_temp(left); return true;
                default: break;
            }
        }
    }

    int right = compile_operand(node->as.binary.right);

    switch (node->as.binary.op) {
        case TOKEN_PLUS:          emit(ENCODE_ABC(OP_ADD, dest, left, right), node->line); break;
        case TOKEN_MINUS:         emit(ENCODE_ABC(OP_SUB, dest, left, right), node->line); break;
        case TOKEN_STAR:          emit(ENCODE_ABC(OP_MUL, dest, left, right), node->line); break;
        case TOKEN_SLASH:         emit(ENCODE_ABC(OP_DIV, dest, left, right), node->line); break;
        case TOKEN_PERCENT:       emit(ENCODE_ABC(OP_MOD, dest, left, right), node->line); break;
        case TOKEN_EQUAL_EQUAL:   emit(ENCODE_ABC(OP_EQ, dest, left, right), node->line); break;
        case TOKEN_BANG_EQUAL:    emit(ENCODE_ABC(OP_NEQ, dest, left, right), node->line); break;
        case TOKEN_LESS:          emit(ENCODE_ABC(OP_LT, dest, left, right), node->line); break;
        case TOKEN_LESS_EQUAL:    emit(ENCODE_ABC(OP_LE, dest, left, right), node->line); break;
        case TOKEN_GREATER:       emit(ENCODE_ABC(OP_LT, dest, right, left), node->line); break;
        case TOKEN_GREATER_EQUAL: emit(ENCODE_ABC(OP_LE, dest, right, left), node->line); break;
        default:
            free_temp(right);
            free_temp(left);
            return false;
    }
    free_temp(right);
    free_temp(left);
    return true;
}

static bool compile_node_into_reg_body(ASTNode *node, int dest);

static bool compile_node_into_reg(ASTNode *node, int dest) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    bool done = compile_node_into_reg_body(node, dest);
    focus_node = saved_focus;
    return done;
}

static bool compile_node_into_reg_body(ASTNode *node, int dest) {
    switch (node->type) {
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_BOOL:
        case NODE_NULL:
        case NODE_IDENTIFIER:
            return compile_simple_into(node, dest);
        case NODE_UNARY: {
            int operand = compile_node(node->as.unary.operand);
            switch (node->as.unary.op) {
                case TOKEN_MINUS:
                    emit(ENCODE_ABC(OP_NEG, dest, operand, 0), node->line);
                    break;
                case TOKEN_BANG:
                    emit(ENCODE_ABC(OP_NOT, dest, operand, 0), node->line);
                    break;
                default:
                    free_temp(operand);
                    return false;
            }
            free_temp(operand);
            return true;
        }
        case NODE_BINARY:
            return compile_binary_into(node, dest);
        default:
            return false;
    }
}

static int compile_logical(ASTNode *node) {
    int left = compile_node(node->as.logical.left);
    int dest = alloc_reg();

    /* OP_TESTSET: when the test passes it copies left to dest and takes the
       JMP past the right operand; otherwise the right operand runs. */
    if (node->as.logical.op == TOKEN_OR) {
        /* OR: if left is truthy, result = left (skip right) */
        emit(ENCODE_ABC(OP_TESTSET, dest, left, 1), node->line);
    } else {
        /* AND: if left is falsey, result = left (skip right) */
        emit(ENCODE_ABC(OP_TESTSET, dest, left, 0), node->line);
    }
    int jump = emit_jump(OP_JMP, node->line);

    int right = compile_node(node->as.logical.right);
    emit(ENCODE_ABC(OP_MOVE, dest, right, 0), node->line);

    patch_jump(jump);
    return dest;
}

static void add_jump(JumpList *list, int offset, bool is_plain_jump) {
    if (list->count == list->capacity) {
        list->capacity = list->capacity < 4 ? 4 : list->capacity * 2;
        list->items = mg_xrealloc(list->items, sizeof(JumpPatch) * (size_t)list->capacity);
    }
    list->items[list->count++] = (JumpPatch){offset, is_plain_jump};
}

/* Makes the jumps of a list go to the next instruction. */
static void patch_jumps(JumpList *list) {
    for (int i = 0; i < list->count; i++) {
        if (list->items[i].is_plain_jump) patch_jump(list->items[i].offset);
        else patch_test_jump(list->items[i].offset);
    }
    free(list->items);
    *list = (JumpList){0};
}

/* A test instruction and its jump. A test takes its jump when it is false;
   to jump when it is true, that jump goes past a second one. */
static void emit_test_branch(Instruction test, bool jump_if, JumpList *jumps, int line) {
    emit(test, line);
    int when_false = emit_jump(OP_JMP, line);
    if (!jump_if) {
        add_jump(jumps, when_false, true);
        return;
    }
    int when_true = emit_jump(OP_JMP, line);
    patch_jump(when_false);
    add_jump(jumps, when_true, true);
}

/* The test that compares a register with a small number. OP_COUNT when the
   operator is not a comparison. */
static OpCode immediate_test(MgTokenType op, bool *jump_if) {
    switch (op) {
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL: {
            /* Either of the two can stand for the other, the jump reversed. */
            bool equal = (op == TOKEN_EQUAL_EQUAL) != *jump_if;
            *jump_if = false;
            return equal ? OP_EQI_TEST : OP_NEQI_TEST;
        }
        case TOKEN_LESS:          return OP_LTI_TEST;
        case TOKEN_LESS_EQUAL:    return OP_LEI_TEST;
        case TOKEN_GREATER:       return OP_GTI_TEST;
        case TOKEN_GREATER_EQUAL: return OP_GEI_TEST;
        default:                  return OP_COUNT;
    }
}

/* Compiles a comparison as a test and a jump. Returns false, with nothing
   compiled, when the expression is not one. */
static bool compile_comparison_branch(ASTNode *node, bool jump_if, JumpList *jumps, int line) {
    if (node->type != NODE_BINARY) return false;
    MgTokenType op = node->as.binary.op;
    ASTNode *left = node->as.binary.left;
    ASTNode *right = node->as.binary.right;
    int imm;
    if (number_fits_i8(right, &imm)) {
        bool equality = op == TOKEN_EQUAL_EQUAL || op == TOKEN_BANG_EQUAL;
        int divisor;
        /* x % n == m */
        if (equality && left->type == NODE_BINARY && left->as.binary.op == TOKEN_PERCENT &&
            number_fits_i8(left->as.binary.right, &divisor)) {
            int value = compile_node(left->as.binary.left);
            bool equal = (op == TOKEN_EQUAL_EQUAL) != jump_if;
            emit_test_branch(ENCODE_ABC(equal ? OP_MODI_EQI_TEST : OP_MODI_NEQI_TEST, value,
                                        divisor & 0xff, imm & 0xff), false, jumps, line);
            return true;
        }
        /* a + b > n and a - b > n */
        if ((op == TOKEN_GREATER || op == TOKEN_GREATER_EQUAL) && !current->handler &&
            left->type == NODE_BINARY &&
            (left->as.binary.op == TOKEN_PLUS || left->as.binary.op == TOKEN_MINUS)) {
            bool adds = left->as.binary.op == TOKEN_PLUS;
            OpCode test = op == TOKEN_GREATER ? (adds ? OP_ADD_GT_TEST : OP_SUB_GT_TEST)
                                              : (adds ? OP_ADD_GE_TEST : OP_SUB_GE_TEST);
            int a = compile_node(left->as.binary.left);
            int b = compile_node(left->as.binary.right);
            emit_test_branch(ENCODE_ABC(test, a, b, imm & 0xff), jump_if, jumps, line);
            return true;
        }
        OpCode test = immediate_test(op, &jump_if);
        if (test == OP_COUNT) return false;
        int value = compile_node(left);
        emit_test_branch(ENCODE_ABC(test, value, imm & 0xff, 0), jump_if, jumps, line);
        return true;
    }

    OpCode test;
    bool swap = false;
    switch (op) {
        case TOKEN_EQUAL_EQUAL:
        case TOKEN_BANG_EQUAL:
            test = (op == TOKEN_EQUAL_EQUAL) != jump_if ? OP_EQ_TEST : OP_NEQ_TEST;
            jump_if = false;
            break;
        case TOKEN_LESS:          test = OP_LT_TEST; break;
        case TOKEN_LESS_EQUAL:    test = OP_LE_TEST; break;
        case TOKEN_GREATER:       test = OP_LT_TEST; swap = true; break;
        case TOKEN_GREATER_EQUAL: test = OP_LE_TEST; swap = true; break;
        default: return false;
    }
    int a = compile_operand(left);
    int b = compile_operand(right);
    emit_test_branch(ENCODE_ABC(test, swap ? b : a, swap ? a : b, 0), jump_if, jumps, line);
    return true;
}

/*
 * Compiles a condition as jumps: when its truth equals `jump_if`, the code
 * jumps, and the jump is added to `jumps`; otherwise it goes on with the next
 * instruction. `and`, `or` and `not` need no value of their own this way, and
 * each part jumps as soon as it settles the condition.
 */
static void compile_branch(ASTNode *node, bool jump_if, JumpList *jumps, int line) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    int next_reg = current->next_reg;

    if (node->type == NODE_UNARY && node->as.unary.op == TOKEN_BANG) {
        compile_branch(node->as.unary.operand, !jump_if, jumps, line);
    } else if (node->type == NODE_LOGICAL) {
        /* The value of the left side that settles the whole condition. */
        bool settles = node->as.logical.op == TOKEN_OR;
        if (settles == jump_if) {
            compile_branch(node->as.logical.left, jump_if, jumps, line);
            compile_branch(node->as.logical.right, jump_if, jumps, line);
        } else {
            JumpList settled = {0};
            compile_branch(node->as.logical.left, settles, &settled, line);
            compile_branch(node->as.logical.right, jump_if, jumps, line);
            patch_jumps(&settled);
        }
    } else if (node->type == NODE_BOOL || node->type == NODE_NULL) {
        bool truth = node->type == NODE_BOOL && node->as.boolean.value;
        if (truth == jump_if) add_jump(jumps, emit_jump(OP_JMP, line), true);
    } else if (!compile_comparison_branch(node, jump_if, jumps, line)) {
        int value = compile_node(node);
        add_jump(jumps, emit_asbx_jump(jump_if ? OP_TRUEJMP : OP_TESTJMP, value, line), false);
    }

    current->next_reg = next_reg;
    focus_node = saved_focus;
}


static bool inline_name_is_param(ASTNode *fn_decl, Token *name) {
    for (int i = 0; i < fn_decl->as.fn_decl.param_count; i++) {
        if (identifiers_equal(name, &fn_decl->as.fn_decl.params[i].name)) {
            return true;
        }
    }
    return false;
}

static bool inline_expr_is_safe(ASTNode *fn_decl, ASTNode *expr) {
    if (!expr) return false;
    switch (expr->type) {
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_BOOL:
        case NODE_NULL:
            return true;
        case NODE_IDENTIFIER:
            return inline_name_is_param(fn_decl, &expr->as.identifier.name);
        case NODE_UNARY:
            return inline_expr_is_safe(fn_decl, expr->as.unary.operand);
        case NODE_BINARY:
            return inline_expr_is_safe(fn_decl, expr->as.binary.left) &&
                   inline_expr_is_safe(fn_decl, expr->as.binary.right);
        case NODE_LOGICAL:
            return inline_expr_is_safe(fn_decl, expr->as.logical.left) &&
                   inline_expr_is_safe(fn_decl, expr->as.logical.right);
        default:
            return false;
    }
}

static ASTNode *inline_return_expr(ASTNode *fn_decl) {
    if (!fn_decl || fn_decl->type != NODE_FN_DECL || fn_decl->as.fn_decl.is_method) return NULL;
    if (fn_decl->as.fn_decl.param_count < 0 || fn_decl->as.fn_decl.param_count > 8) return NULL;

    ASTNode *body = fn_decl->as.fn_decl.body;
    if (!body || body->type != NODE_BLOCK || body->as.block.stmts.count != 1) return NULL;

    ASTNode *stmt = body->as.block.stmts.nodes[0];
    if (!stmt || stmt->type != NODE_RETURN || stmt->as.return_stmt.values.count != 1) return NULL;

    ASTNode *expr = stmt->as.return_stmt.values.nodes[0];
    return inline_expr_is_safe(fn_decl, expr) ? expr : NULL;
}

static void register_inline_candidate(ASTNode *fn_decl, int binding_reg) {
    if (current != get_root_compiler() || current->scope_depth != 0) return;
    if (binding_reg < 0 || !inline_return_expr(fn_decl)) return;

    Compiler *root = get_root_compiler();
    if (root->inline_count >= root->inline_capacity) {
        root->inline_capacity = root->inline_capacity < 8 ? 8 : root->inline_capacity * 2;
        root->inline_candidates = mg_xrealloc(root->inline_candidates,
            sizeof(InlineCandidate) * root->inline_capacity);
    }

    root->inline_candidates[root->inline_count++] = (InlineCandidate){
        fn_decl->as.fn_decl.name,
        fn_decl,
        binding_reg
    };
}

static InlineCandidate *find_inline_candidate(Token *name) {
    Compiler *root = get_root_compiler();
    if (current != root) return NULL;

    int resolved = resolve_local(current, name);
    for (int i = root->inline_count - 1; i >= 0; i--) {
        InlineCandidate *candidate = &root->inline_candidates[i];
        if (resolved == candidate->binding_reg &&
            identifiers_equal(name, &candidate->name)) {
            return candidate;
        }
    }
    return NULL;
}

static bool compiler_own_string(char *value) {
    if (!value) return false;
    if (current->owned_string_count >= current->owned_string_capacity) {
        int old_capacity = current->owned_string_capacity;
        int new_capacity = old_capacity < 4 ? 4 : old_capacity * 2;
        char **items = (char **)realloc(current->owned_strings, sizeof(char *) * (size_t)new_capacity);
        if (!items) return false;
        current->owned_strings = items;
        current->owned_string_capacity = new_capacity;
    }
    current->owned_strings[current->owned_string_count++] = value;
    return true;
}

static void free_compiler_owned_strings(Compiler *compiler) {
    for (int i = 0; i < compiler->owned_string_count; i++) {
        free(compiler->owned_strings[i]);
    }
    free(compiler->owned_strings);
}

static bool call_args_are_safe(NodeList *args);
static void compile_node_to(ASTNode *node, int dest);

static int compile_inline_call(ASTNode *node, InlineCandidate *candidate) {
    ASTNode *fn_decl = candidate->fn_decl;
    int arg_count = node->as.call.args.count;
    if (arg_count != fn_decl->as.fn_decl.param_count) return -1;

    /* A parameter can stand for the variable passed to it, unless a later
       argument could run code that changes that variable: then each
       argument is copied when it is evaluated, as in a real call. */
    bool copy_args = !call_args_are_safe(&node->as.call.args);
    int arg_regs[8];
    for (int i = 0; i < arg_count; i++) {
        if (copy_args) {
            arg_regs[i] = alloc_reg();
            compile_node_to(node->as.call.args.nodes[i], arg_regs[i]);
        } else {
            arg_regs[i] = compile_node(node->as.call.args.nodes[i]);
        }
    }

    int saved_local_count = current->local_count;
    for (int i = 0; i < arg_count; i++) {
        add_local(fn_decl->as.fn_decl.params[i].name, arg_regs[i], true);
    }

    int result = compile_node(inline_return_expr(fn_decl));
    current->local_count = saved_local_count;
    return result;
}

static bool token_matches_string(Token *token, ObjString *string) {
    return string &&
           token->length == string->length &&
           memcmp(token->start, string->chars, token->length) == 0;
}

static bool call_arg_is_safe(ASTNode *expr) {
    if (!expr) return false;
    switch (expr->type) {
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_BOOL:
        case NODE_NULL:
        case NODE_IDENTIFIER:
            return true;
        case NODE_UNARY:
            return call_arg_is_safe(expr->as.unary.operand);
        case NODE_BINARY:
            return call_arg_is_safe(expr->as.binary.left) &&
                   call_arg_is_safe(expr->as.binary.right);
        case NODE_LOGICAL:
            return call_arg_is_safe(expr->as.logical.left) &&
                   call_arg_is_safe(expr->as.logical.right);
        case NODE_INDEX:
            return call_arg_is_safe(expr->as.index_expr.object) &&
                   call_arg_is_safe(expr->as.index_expr.index);
        case NODE_TRY:
            return false;
        case NODE_TRY_BLOCK:
            return false;
        case NODE_FIELD_GET:
            return call_arg_is_safe(expr->as.field_get.object);
        case NODE_CALL:
            return false;
        default:
            return false;
    }
}

static bool call_args_are_safe(NodeList *args) {
    for (int i = 0; i < args->count; i++) {
        if (!call_arg_is_safe(args->nodes[i])) return false;
    }
    return true;
}

static bool expr_references_name(ASTNode *expr, Token *name) {
    if (!expr) return false;
    switch (expr->type) {
        case NODE_IDENTIFIER:
            return !expr->as.identifier.is_global &&
                   identifiers_equal(&expr->as.identifier.name, name);
        case NODE_UNARY:
            return expr_references_name(expr->as.unary.operand, name);
        case NODE_BINARY:
            return expr_references_name(expr->as.binary.left, name) ||
                   expr_references_name(expr->as.binary.right, name);
        case NODE_LOGICAL:
            return expr_references_name(expr->as.logical.left, name) ||
                   expr_references_name(expr->as.logical.right, name);
        case NODE_INDEX:
            return expr_references_name(expr->as.index_expr.object, name) ||
                   expr_references_name(expr->as.index_expr.index, name);
        case NODE_TRY:
            return expr_references_name(expr->as.try_expr.expr, name);
        case NODE_TRY_BLOCK:
            return expr_references_name(expr->as.try_block.body, name);
        case NODE_TRY_CATCH:
            return expr_references_name(expr->as.try_catch.body, name) ||
                   expr_references_name(expr->as.try_catch.catch_body, name);
        case NODE_FIELD_GET:
            return expr_references_name(expr->as.field_get.object, name);
        default:
            return false;
    }
}

static bool compile_local_update_fused_term(ASTNode *expr, MgTokenType update_op,
                                            int target_reg) {
    if (expr && expr->type == NODE_CALL && !current->handler &&
        (update_op == TOKEN_PLUS || update_op == TOKEN_MINUS) &&
        expr->as.call.args.count == 1 &&
        expr->as.call.callee->type == NODE_IDENTIFIER &&
        is_len_name(&expr->as.call.callee->as.identifier.name) &&
        !get_root_compiler()->len_shadowed &&
        !resolve_local_in_chain(current, &expr->as.call.callee->as.identifier.name)) {
        int value_reg = compile_node(expr->as.call.args.nodes[0]);
        emit(ENCODE_ABC(update_op == TOKEN_PLUS ? OP_ADDLOCAL_LEN : OP_SUBLOCAL_LEN,
                        target_reg, value_reg, 0), expr->line);
        free_temp(value_reg);
        return true;
    }

    if (expr && expr->type == NODE_TRY &&
        (update_op == TOKEN_PLUS || update_op == TOKEN_MINUS) &&
        error_path_is_plain()) {
        ASTNode *inner = expr->as.try_expr.expr;
        if (inner->type == NODE_INDEX &&
            inner->as.index_expr.index->type == NODE_STRING) {
            ASTNode *key = inner->as.index_expr.index;
            int field_k = string_constant(current->vm, key->as.string.value, key->as.string.length);
            if (field_k > UINT8_MAX) {
                return false;
            }
            int obj = compile_node(inner->as.index_expr.object);
            int err_reg = alloc_reg();
            /* The update handles the TESTERRJMP that follows (see the VM),
               which gets the error in a register of its own. Its errors
               point at the '?'. */
            ASTNode *saved_focus = focus_node;
            if (expr->start) focus_node = expr;
            emit(ENCODE_ABC(update_op == TOKEN_PLUS ? OP_ADDLOCAL_FIELD_PROP
                                                    : OP_SUBLOCAL_FIELD_PROP,
                            target_reg, obj, field_k), expr->line);
            compile_fused_error_path(err_reg, expr->line);
            focus_node = saved_focus;
            free_temp(err_reg);
            free_temp(obj);
            return true;
        }
    }

    if (!expr || expr->type != NODE_BINARY || expr->as.binary.right->type != NODE_NUMBER) {
        if (expr && expr->type == NODE_NUMBER &&
            (update_op == TOKEN_PLUS || update_op == TOKEN_MINUS)) {
            int imm;
            if (number_fits_i8(expr, &imm)) {
                emit(ENCODE_ABC(update_op == TOKEN_PLUS ? OP_ADDI : OP_SUBI,
                                target_reg, target_reg, imm & 0xff), expr->line);
                return true;
            }
            int k = make_constant(NUMBER_VAL(expr->as.number.value));
            if (k <= 255) {
                emit(ENCODE_ABC(update_op == TOKEN_PLUS ? OP_ADDK : OP_SUBK,
                                target_reg, target_reg, k), expr->line);
                return true;
            }
        }
        return false;
    }

    OpCode op = OP_COUNT;
    int c = 0;
    int imm;
    MgTokenType term_op = expr->as.binary.op;

    if (number_fits_i8(expr->as.binary.right, &imm)) {
        int encoded = imm & 0xff;
        if (term_op == TOKEN_STAR) {
            op = update_op == TOKEN_PLUS ? OP_ADDLOCAL_MULI : OP_SUBLOCAL_MULI;
            c = encoded;
        } else if (term_op == TOKEN_PERCENT) {
            op = update_op == TOKEN_PLUS ? OP_ADDLOCAL_MODI : OP_SUBLOCAL_MODI;
            c = encoded;
        } else if (term_op == TOKEN_SLASH) {
            if (imm == 2 || imm == -2) {
                int k = make_constant(NUMBER_VAL(1.0 / (double)imm));
                if (k > 255) return false;
                op = update_op == TOKEN_PLUS ? OP_ADDLOCAL_MULK : OP_SUBLOCAL_MULK;
                c = k;
            } else {
                op = update_op == TOKEN_PLUS ? OP_ADDLOCAL_DIVI : OP_SUBLOCAL_DIVI;
                c = encoded;
            }
        }
    } else if (term_op == TOKEN_STAR) {
        int k = make_constant(NUMBER_VAL(expr->as.binary.right->as.number.value));
        if (k > 255) return false;
        op = update_op == TOKEN_PLUS ? OP_ADDLOCAL_MULK : OP_SUBLOCAL_MULK;
        c = k;
    }

    if (op == OP_COUNT) return false;

    int source = compile_node(expr->as.binary.left);
    emit(ENCODE_ABC(op, target_reg, source, c), expr->line);
    free_temp(source);
    return true;
}

/* first_term: no earlier term of the update has changed the variable yet. */
static bool local_update_rhs_is_safe(ASTNode *expr, Token *target, bool first_term) {
    if (!expr_references_name(expr, target) && call_arg_is_safe(expr)) {
        return true;
    }
    if (expr && expr->type == NODE_CALL &&
        expr->as.call.args.count == 1 &&
        expr->as.call.callee->type == NODE_IDENTIFIER &&
        is_len_name(&expr->as.call.callee->as.identifier.name) &&
        !get_root_compiler()->len_shadowed &&
        !resolve_local_in_chain(current, &expr->as.call.callee->as.identifier.name) &&
        !expr_references_name(expr->as.call.args.nodes[0], target) &&
        call_arg_is_safe(expr->as.call.args.nodes[0])) {
        return true;
    }
    /* The update changes the variable term by term, so inside try a failing
       `?` in a later term would let catch see a half-done update. As the
       first term it is fine: the fused instruction writes only on success. */
    if (!expr || expr->type != NODE_TRY ||
        (current->handler && !first_term)) {
        return false;
    }
    ASTNode *inner = expr->as.try_expr.expr;
    return inner->type == NODE_INDEX &&
           inner->as.index_expr.index->type == NODE_STRING &&
           !expr_references_name(inner, target) &&
           call_arg_is_safe(inner->as.index_expr.object);
}

static bool compile_local_update_chain(ASTNode *expr, Token *target, int target_reg, bool dry_run) {
    if (!expr) return false;
    if (expr->type == NODE_IDENTIFIER &&
        !expr->as.identifier.is_global &&
        identifiers_equal(&expr->as.identifier.name, target)) {
        return true;
    }

    if (expr->type != NODE_BINARY ||
        (expr->as.binary.op != TOKEN_PLUS && expr->as.binary.op != TOKEN_MINUS)) {
        return false;
    }

    if (!compile_local_update_chain(expr->as.binary.left, target, target_reg, dry_run)) {
        return false;
    }
    ASTNode *left = expr->as.binary.left;
    bool first_term = left->type == NODE_IDENTIFIER && !left->as.identifier.is_global &&
                      identifiers_equal(&left->as.identifier.name, target);
    if (!local_update_rhs_is_safe(expr->as.binary.right, target, first_term)) {
        return false;
    }

    if (!dry_run) {
        if (!compile_local_update_fused_term(expr->as.binary.right,
                                             expr->as.binary.op,
                                             target_reg)) {
            int rhs = compile_node(expr->as.binary.right);
            emit(ENCODE_ABC(expr->as.binary.op == TOKEN_PLUS ? OP_ADDLOCAL : OP_SUBLOCAL,
                            target_reg, rhs, 0), expr->line);
            free_temp(rhs);
        }
    }
    return true;
}

static bool local_update_term_can_fuse(ASTNode *expr) {
    if (!expr || expr->type != NODE_BINARY || expr->as.binary.right->type != NODE_NUMBER) {
        return false;
    }

    int imm;
    switch (expr->as.binary.op) {
        case TOKEN_STAR:
            return true;
        case TOKEN_SLASH:
        case TOKEN_PERCENT:
            return number_fits_i8(expr->as.binary.right, &imm);
        default:
            return false;
    }
}

static bool local_update_chain_has_fused_term(ASTNode *expr, Token *target) {
    if (!expr) return false;
    if (expr->type == NODE_IDENTIFIER &&
        !expr->as.identifier.is_global &&
        identifiers_equal(&expr->as.identifier.name, target)) {
        return false;
    }
    if (expr->type != NODE_BINARY ||
        (expr->as.binary.op != TOKEN_PLUS && expr->as.binary.op != TOKEN_MINUS)) {
        return false;
    }
    return local_update_chain_has_fused_term(expr->as.binary.left, target) ||
           local_update_term_can_fuse(expr->as.binary.right);
}

/* True for instructions that write R[A] and read nothing they write. */
static bool writes_only_a(OpCode op) {
    switch (op) {
        case OP_LOADK: case OP_LOADNIL:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_NEG:
        case OP_ADDK: case OP_SUBK: case OP_MULK: case OP_DIVK: case OP_MODK:
        case OP_ADDI: case OP_SUBI: case OP_MULI: case OP_DIVI: case OP_MODI:
        case OP_EQ: case OP_NEQ: case OP_LT: case OP_LE:
        case OP_EQI: case OP_NEQI: case OP_LTI: case OP_LEI: case OP_GTI: case OP_GEI:
        case OP_NOT: case OP_NEWARRAY: case OP_NEWDICT:
        case OP_GETINDEX: case OP_GETFIELD:
            return true;
        default:
            return false;
    }
}

/* Compiles node into dest, such as a call's argument slot, at this point in
   the evaluation order. An arithmetic, comparison or `not` expression, the
   read of an item or a field, or an empty array or dict literal, ends with the
   one instruction that writes its result, and nothing jumps past it, so that
   instruction writes dest directly instead of a temporary that is then
   copied. */
static void compile_node_to(ASTNode *node, int dest) {
    if (compile_simple_into(node, dest)) return;
    int reg = compile_node(node);
    if (reg == dest) return;
    Chunk *chunk = current_chunk();
    if ((node->type == NODE_BINARY || node->type == NODE_UNARY ||
         node->type == NODE_INDEX || node->type == NODE_FIELD_GET ||
         node->type == NODE_ARRAY_LITERAL || node->type == NODE_DICT_LITERAL) &&
        reg == current->next_reg - 1 && is_temp_reg(reg) && chunk->count > 0) {
        Instruction last = chunk->code[chunk->count - 1];
        if (GET_A(last) == (Instruction)reg && writes_only_a((OpCode)GET_OPCODE(last))) {
            chunk->code[chunk->count - 1] =
                (last & ~((Instruction)0xFF << 8)) | ((Instruction)dest << 8);
            free_temp(reg);
            return;
        }
    }
    emit(ENCODE_ABC(OP_MOVE, dest, reg, 0), node->line);
    free_temp(reg);
}

/* push(array, value) with the built-in push. */
static bool is_push_call(ASTNode *node) {
    return node->as.call.args.count == 2 &&
           node->as.call.callee->type == NODE_IDENTIFIER &&
           is_push_name(&node->as.call.callee->as.identifier.name) &&
           !get_root_compiler()->push_shadowed &&
           !resolve_local_in_chain(current, &node->as.call.callee->as.identifier.name);
}

/* What OP_LEN may measure for a call: any of the MG_LEN types for the
   built-in len(x), and one of them for string.len(x), array.len(x) and
   dict.len(x). 0 for every other call. */
static int len_call_types(ASTNode *node) {
    ASTNode *callee = node->as.call.callee;
    if (node->as.call.args.count != 1) return 0;
    if (callee->type == NODE_IDENTIFIER) {
        Token *name = &callee->as.identifier.name;
        return is_len_name(name) && !get_root_compiler()->len_shadowed &&
               !resolve_local_in_chain(current, name) ? MG_LEN_ANY : 0;
    }
    if (callee->type != NODE_FIELD_GET || !is_len_name(&callee->as.field_get.name) ||
        callee->as.field_get.object->type != NODE_IDENTIFIER) return 0;
    Token *module = &callee->as.field_get.object->as.identifier.name;
    Compiler *root = get_root_compiler();
    int types = 0;
    if (is_string_name(module) && !root->string_shadowed) types = MG_LEN_STRING;
    else if (is_array_name(module) && !root->array_shadowed) types = MG_LEN_ARRAY;
    else if (is_dict_name(module) && !root->dict_shadowed) types = MG_LEN_DICT;
    return types != 0 && !resolve_local_in_chain(current, module) ? types : 0;
}

static int compile_call(ASTNode *node) {
    int arg_count = node->as.call.args.count;
    bool is_method_call = (node->as.call.callee->type == NODE_FIELD_GET);
    int max_args = is_method_call ? UINT8_MAX - 1 : UINT8_MAX;
    if (arg_count > max_args) {
        error_node(node, is_method_call
                             ? "A method call takes at most 254 arguments."
                             : "A function call takes at most 255 arguments.");
        mg_diag_hint("Pass the values in an array or dict instead.");
        arg_count = max_args;
    }

    int length_types = len_call_types(node);
    if (length_types != 0) {
        int value_reg = compile_node(node->as.call.args.nodes[0]);
        int dest = alloc_reg();
        emit(ENCODE_ABC(OP_LEN, dest, value_reg, length_types), node->line);
        free_temp(value_reg);
        return dest;
    }

    if (!is_method_call &&
        arg_count == 1 &&
        node->as.call.callee->type == NODE_IDENTIFIER &&
        is_tostring_name(&node->as.call.callee->as.identifier.name) &&
        !get_root_compiler()->tostring_shadowed &&
        !resolve_local_in_chain(current, &node->as.call.callee->as.identifier.name)) {
        int value_reg = compile_node(node->as.call.args.nodes[0]);
        int dest = alloc_reg();
        emit(ENCODE_ABC(OP_TOSTRING, dest, value_reg, 0), node->line);
        free_temp(value_reg);
        return dest;
    }

    if (!is_method_call &&
        arg_count == 2 &&
        node->as.call.callee->type == NODE_IDENTIFIER &&
        is_push_name(&node->as.call.callee->as.identifier.name) &&
        !get_root_compiler()->push_shadowed &&
        !resolve_local_in_chain(current, &node->as.call.callee->as.identifier.name)) {
        int array_reg = compile_node(node->as.call.args.nodes[0]);
        int value_reg = compile_operand(node->as.call.args.nodes[1]);
        emit(ENCODE_ABC(OP_ARRAY_PUSH, array_reg, value_reg, 0), node->line);
        free_temp(value_reg);
        free_temp(array_reg);
        int dest = alloc_reg();
        emit(ENCODE_ABC(OP_LOADNIL, dest, 0, 0), node->line);
        return dest;
    }

    if (!is_method_call &&
        node->as.call.callee->type == NODE_IDENTIFIER) {
        InlineCandidate *candidate = find_inline_candidate(&node->as.call.callee->as.identifier.name);
        if (candidate) {
            int result = compile_inline_call(node, candidate);
            if (result != -1) return result;
        }
    }

    int total_args = arg_count + (is_method_call ? 1 : 0);
    int global_call_k = -1;
    bool direct_self_call = false;
    int direct_local_callee = -1;
    bool use_mcallfield = false;
    int mcallfield_k = -1;

    if (!is_method_call &&
        node->as.call.callee->type == NODE_IDENTIFIER) {
        Token *callee_name = &node->as.call.callee->as.identifier.name;
        if (current->self_call_safe &&
            token_matches_string(callee_name, current->function->name) &&
            resolve_local(current, callee_name) == -1) {
            direct_self_call = true;
        } else if (call_args_are_safe(&node->as.call.args)) {
            direct_local_callee = resolve_local(current, callee_name);
        }
    }

    if (!is_method_call &&
        node->as.call.callee->type == NODE_IDENTIFIER &&
        !direct_self_call &&
        direct_local_callee == -1 &&
        !resolve_local_in_chain(current, &node->as.call.callee->as.identifier.name) &&
        resolve_global(&node->as.call.callee->as.identifier.name)) {
        int k = identifier_constant(current->vm, &node->as.call.callee->as.identifier.name);
        if (k <= 255) {
            global_call_k = k;
        }
    }

    int base = alloc_reg();
    for (int i = 0; i < total_args; i++) {
        alloc_reg();
    }
    int saved_next_reg = current->next_reg;
    current->next_reg = base + total_args + 1;

    /* The callee, the receiver and the arguments go into their slots in
       source order, so a later argument that changes a variable cannot
       change an earlier one. CALLSELF, CALLR and CALLG name their callee. */
    if (is_method_call) {
        ASTNode *fg = node->as.call.callee;
        mcallfield_k = identifier_constant(current->vm, &fg->as.field_get.name);
        use_mcallfield = (mcallfield_k <= 255);
        compile_node_to(fg->as.field_get.object, base + 1);
        if (!use_mcallfield) {
            emit_getfield_k(base, base + 1, mcallfield_k, node->line);
        }
    } else if (!direct_self_call && direct_local_callee == -1 && global_call_k == -1) {
        compile_node_to(node->as.call.callee, base);
    }

    for (int i = 0; i < arg_count; i++) {
        compile_node_to(node->as.call.args.nodes[i],
                        base + 1 + i + (is_method_call ? 1 : 0));
    }

    current->next_reg = saved_next_reg;

    if (direct_self_call) {
        emit(ENCODE_ABC(OP_CALLSELF, base, total_args, 2), node->line);
    } else if (direct_local_callee != -1) {
        emit(ENCODE_ABC(OP_CALLR, base, direct_local_callee, total_args), node->line);
    } else if (global_call_k != -1) {
        emit(ENCODE_ABC(OP_CALLG, base, total_args, global_call_k), node->line);
    } else if (use_mcallfield) {
        emit(ENCODE_ABC(OP_MCALLFIELD, base, total_args, mcallfield_k), node->line);
    } else {
        emit(ENCODE_ABC(is_method_call ? OP_MCALL : OP_CALL, base, total_args, 2), node->line);
    }
    return base;
}

static int compile_call_with_expected_body(ASTNode *node, int expected_returns);

static int compile_call_with_expected(ASTNode *node, int expected_returns) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    int base = compile_call_with_expected_body(node, expected_returns);
    focus_node = saved_focus;
    return base;
}

static int compile_call_with_expected_body(ASTNode *node, int expected_returns) {
    bool is_method_call = (node->as.call.callee->type == NODE_FIELD_GET);
    int arg_count = node->as.call.args.count;
    int max_args = is_method_call ? UINT8_MAX - 1 : UINT8_MAX;
    if (arg_count > max_args) {
        error_node(node, is_method_call
                             ? "A method call takes at most 254 arguments."
                             : "A function call takes at most 255 arguments.");
        mg_diag_hint("Pass the values in an array or dict instead.");
        arg_count = max_args;
    }
    if (expected_returns < 0 || expected_returns > UINT8_MAX - 1) {
        error_node(node, "A call can assign at most 254 values.");
        expected_returns = expected_returns < 0 ? 0 : UINT8_MAX - 1;
    }
    int mcallfield_k = -1;
    bool use_mcallfield0 = false;

    if (!is_method_call &&
        arg_count == 2 &&
        node->as.call.callee->type == NODE_IDENTIFIER &&
        is_push_name(&node->as.call.callee->as.identifier.name) &&
        !get_root_compiler()->push_shadowed &&
        !resolve_local_in_chain(current, &node->as.call.callee->as.identifier.name)) {
        int array_reg = compile_node(node->as.call.args.nodes[0]);
        int value_reg = compile_operand(node->as.call.args.nodes[1]);
        emit(ENCODE_ABC(OP_ARRAY_PUSH, array_reg, value_reg, 0), node->line);
        free_temp(value_reg);
        free_temp(array_reg);
        if (expected_returns <= 0) return -1;
        int dest = alloc_reg();
        for (int i = 0; i < expected_returns; i++) {
            emit(ENCODE_ABC(OP_LOADNIL, dest + i, 0, 0), node->line);
            if (i > 0) alloc_reg();
        }
        return dest;
    }

    int total_args = arg_count + (is_method_call ? 1 : 0);
    int base = alloc_reg();
    int slots_after_base = total_args > expected_returns - 1 ? total_args : expected_returns - 1;
    for (int i = 0; i < slots_after_base; i++) alloc_reg();
    int saved_next_reg = current->next_reg;

    /* As in compile_call, everything goes into its slot in source order. */
    if (is_method_call) {
        ASTNode *fg = node->as.call.callee;
        compile_node_to(fg->as.field_get.object, base + 1);
        int k = identifier_constant(current->vm, &fg->as.field_get.name);
        if (expected_returns == 0 && k <= 255) {
            use_mcallfield0 = true;
            mcallfield_k = k;
        } else {
            emit_getfield_k(base, base + 1, k, node->line);
        }
    } else {
        compile_node_to(node->as.call.callee, base);
    }

    for (int i = 0; i < arg_count; i++) {
        compile_node_to(node->as.call.args.nodes[i],
                        base + 1 + i + (is_method_call ? 1 : 0));
    }

    current->next_reg = saved_next_reg;

    if (use_mcallfield0) {
        emit(ENCODE_ABC(OP_MCALLFIELD0, base, total_args, mcallfield_k), node->line);
    } else {
        emit(ENCODE_ABC(is_method_call ? OP_MCALL : OP_CALL,
                        base, total_args, expected_returns + 1), node->line);
    }
    return base;
}

static int compile_index_op(ASTNode *node, OpCode op) {
    int obj = compile_node(node->as.index_expr.object);
    if (node->as.index_expr.index->type == NODE_STRING &&
        (op == OP_GETINDEX || op == OP_GETINDEX_TRY)) {
        int dest = alloc_reg();
        if (op == OP_GETINDEX_TRY) {
            alloc_reg();
        }
        ASTNode *key = node->as.index_expr.index;
        int field_k = string_constant(current->vm, key->as.string.value, key->as.string.length);
        if (field_k <= UINT8_MAX) {
            emit(ENCODE_ABC(op == OP_GETINDEX_TRY ? OP_GETFIELD_TRY : OP_GETFIELD,
                            dest, obj, field_k), node->line);
        } else {
            int key_reg = alloc_reg();
            emit(ENCODE_ABx(OP_LOADK, key_reg, field_k), key->line);
            emit(ENCODE_ABC(op, dest, obj, key_reg), node->line);
            free_temp(key_reg);
        }
        free_temp(obj);
        return dest;
    }
    int idx = compile_operand(node->as.index_expr.index);
    int dest = alloc_reg();
    if (op == OP_GETINDEX_TRY) {
        alloc_reg();
    }
    emit(ENCODE_ABC(op, dest, obj, idx), node->line);
    free_temp(idx);
    free_temp(obj);
    return dest;
}

static int compile_index(ASTNode *node) {
    return compile_index_op(node, OP_GETINDEX);
}

static int compile_propagating_field_lookup(ASTNode *node) {
    int obj = compile_node(node->as.index_expr.object);
    int dest = alloc_reg();
    int err_reg = alloc_reg();
    ASTNode *key = node->as.index_expr.index;
    int field_k = string_constant(current->vm, key->as.string.value, key->as.string.length);

    if (field_k <= UINT8_MAX && error_path_is_plain()) {
        /* GETFIELD_PROP handles the TESTERRJMP that follows (see the VM). */
        emit(ENCODE_ABC(OP_GETFIELD_PROP, dest, obj, field_k), node->line);
        compile_fused_error_path(err_reg, node->line);
    } else if (field_k <= UINT8_MAX) {
        /* GETFIELD_TRY writes the error to dest + 1, which is err_reg. */
        emit(ENCODE_ABC(OP_GETFIELD_TRY, dest, obj, field_k), node->line);
        compile_propagate_error(err_reg, node->line);
    } else {
        int key_reg = alloc_reg();
        emit(ENCODE_ABx(OP_LOADK, key_reg, field_k), key->line);
        emit(ENCODE_ABC(OP_GETINDEX_TRY, dest, obj, key_reg), node->line);
        compile_propagate_error(err_reg, node->line);
        free_temp(key_reg);
    }
    free_temp(err_reg);
    free_temp(obj);
    return dest;
}

/* The last pending defer before index `i`, or -1. */
static int pending_defer_before(int i) {
    i--;
    if (i >= current->defer_skip_from && i < current->defer_skip_to) {
        i = current->defer_skip_from - 1;
    }
    return i;
}

/* Whether a `?` here leaves without cleanup: no captured local to close and
   no defer to run on the way to where the error goes (the same walk as
   leave_scopes). Then the error path fits the fused `?` instructions (see
   compile_fused_error_path). */
static bool error_path_is_plain(void) {
    if (!current->handler && current->type == FUNC_SCRIPT) return true;
    int target_depth = current->handler ? current->handler->depth : -1;
    for (int i = current->local_count - 1; i >= 0; i--) {
        Local *local = &current->locals[i];
        if (local->depth <= target_depth) break;
        if (local->is_captured) return false;
    }
    int defer = pending_defer_before(current->defer_count);
    return defer < 0 || current->defers[defer].depth <= target_depth;
}

static void compile_error_path(int err_reg, int line, bool fused);

static void compile_propagate_error(int err_reg, int line) {
    compile_error_path(err_reg, line, false);
}

/* The TESTERRJMP and error path after GETFIELD_PROP or a *LOCAL_FIELD_PROP
   update, which skip them without reading the jump, so the path must be
   exactly MG_FUSED_ERROR_PATH_WORDS instructions. Only used where
   error_path_is_plain(): the top-level report and a plain return are three
   instructions, and the jump to a catch is padded. */
static void compile_fused_error_path(int err_reg, int line) {
    compile_error_path(err_reg, line, true);
}

static void add_error_jump(ErrorHandler *handler, int offset) {
    if (handler->jump_count >= handler->jump_capacity) {
        handler->jump_capacity = handler->jump_capacity < 4 ? 4 : handler->jump_capacity * 2;
        handler->jumps = mg_xrealloc(handler->jumps,
                                     sizeof(int) * (size_t)handler->jump_capacity);
    }
    handler->jumps[handler->jump_count++] = offset;
}

/* Starts a part of the code whose failing `?`s put their error in `reg` and
   jump to the place of the matching end_error_handler(). */
static void begin_error_handler(ErrorHandler *handler, int reg) {
    handler->outer = current->handler;
    handler->reg = reg;
    handler->depth = current->scope_depth;
    handler->first_reg = current->next_reg;
    handler->capture_count = current->capture_count;
    handler->jumps = NULL;
    handler->jump_count = 0;
    handler->jump_capacity = 0;
    current->handler = handler;
}

static void end_error_handler(ErrorHandler *handler, int line) {
    for (int i = 0; i < handler->jump_count; i++) {
        patch_jump(handler->jumps[i]);
    }
    /* A `?` in a loop can run after a closure further down captured a local
       of the try, which was not known where the `?` was compiled. */
    if (handler->jump_count > 0 && current->capture_count != handler->capture_count) {
        emit(ENCODE_ABx(OP_CLOSE_UPVAL, handler->first_reg, 0), line);
    }
    free(handler->jumps);
    current->handler = handler->outer;
}

/* Compiles pending deferred call `index`, with the names that were declared
   when it was deferred. A `?` in it that fails puts its error in error_reg,
   unless an earlier error is there, and goes on after the call. With an
   error_reg of -1 it stops the script, as any `?` at the top level does. */
static void compile_deferred_call(int index, int error_reg, int line) {
    DeferEntry entry = current->defers[index];
    int hidden_from = current->hidden_from;
    int hidden_to = current->hidden_to;
    int skip_from = current->defer_skip_from;
    int skip_to = current->defer_skip_to;
    int next_reg = current->next_reg;
    current->hidden_from = entry.local_count;
    current->hidden_to = current->local_count;
    current->defer_skip_from = index;
    current->defer_skip_to = current->defer_count;

    if (entry.can_fail && error_reg >= 0) {
        int failure_reg = alloc_reg();
        ErrorHandler handler;
        begin_error_handler(&handler, failure_reg);
        compile_node(entry.expr);
        int done_jump = emit_jump(OP_JMP, line);
        end_error_handler(&handler, line);
        int first_error = emit_error_test_jump(error_reg, line);
        int keep_jump = emit_jump(OP_JMP, line);
        patch_test_jump(first_error);
        emit(ENCODE_ABC(OP_MOVE, error_reg, failure_reg, 0), line);
        patch_jump(keep_jump);
        patch_jump(done_jump);
    } else {
        compile_node(entry.expr);
    }

    current->next_reg = next_reg;
    current->hidden_from = hidden_from;
    current->hidden_to = hidden_to;
    current->defer_skip_from = skip_from;
    current->defer_skip_to = skip_to;
}

/*
 * Emits what leaving every scope deeper than target_depth takes: running
 * the pending deferred calls, the last one first, and closing the captured
 * locals. The compiler's own state does not change, since the code after a
 * return, break or continue still belongs to those scopes.
 *
 * A `?` that fails in a deferred call acts where its `defer` was written:
 * the other deferred calls up to there run, and then the error goes to the
 * try around the defer, or the function returns it. When the scopes are
 * left because of an error already (`failing`), that first error wins.
 */
static void leave_scopes(int target_depth, int line, bool failing) {
    ErrorHandler *innermost = current->handler;
    int skip_from = current->defer_skip_from;
    int skip_to = current->defer_skip_to;
    int next_reg = current->next_reg;

    int defer = pending_defer_before(current->defer_count);
    for (ErrorHandler *handler = innermost;
         defer >= 0 && current->defers[defer].depth > target_depth;
         handler = handler->outer) {
        /* The defers inside this handler's try, or all that are left. */
        int floor = handler && handler->depth > target_depth ? handler->depth : target_depth;
        current->handler = handler;

        int error_reg = -1;
        if (handler || current->type != FUNC_SCRIPT) {
            for (int i = defer; i >= 0 && current->defers[i].depth > floor;
                 i = pending_defer_before(i)) {
                if (current->defers[i].can_fail && error_reg < 0) {
                    error_reg = alloc_reg();
                    emit(ENCODE_ABC(OP_LOADNIL, error_reg, 0, 0), line);
                }
            }
        }
        while (defer >= 0 && current->defers[defer].depth > floor) {
            compile_deferred_call(defer, error_reg, line);
            defer = pending_defer_before(defer);
        }
        current->defer_skip_from = defer + 1;
        current->defer_skip_to = current->defer_count;
        if (error_reg >= 0 && !failing) compile_propagate_error(error_reg, line);
        if (floor == target_depth) break;
    }

    current->handler = innermost;
    current->defer_skip_from = skip_from;
    current->defer_skip_to = skip_to;
    current->next_reg = next_reg;

    for (int i = current->local_count - 1; i >= 0; i--) {
        Local *local = &current->locals[i];
        if (local->depth <= target_depth) break;
        if (local->is_captured) {
            emit(ENCODE_ABx(OP_CLOSE_UPVAL, local->reg, 0), line);
        }
    }
}

static void compile_error_path(int err_reg, int line, bool fused) {
    int saved_next = current->next_reg;
    int no_err_jump = emit_error_test_jump(err_reg, line);

    if (current->handler) {
        leave_scopes(current->handler->depth, line, true);
        emit(ENCODE_ABC(OP_MOVE, current->handler->reg, err_reg, 0), line);
        add_error_jump(current->handler, emit_jump(OP_JMP, line));
    } else if (current->type == FUNC_SCRIPT) {
        /* Top-level code has no caller to hand the error to, so the error
           stops the script like an uncaught runtime error, printing its
           report. */
        int callee_reg = alloc_reg();
        int arg_reg = alloc_reg();
        int error_k = string_constant(current->vm, "__builtin_error", 15);
        emit(ENCODE_ABx(OP_GETGLOBAL, callee_reg, error_k), line);
        emit(ENCODE_ABC(OP_MOVE, arg_reg, err_reg, 0), line);
        emit(ENCODE_ABC(OP_CALL, callee_reg, 1, 1), line);
    } else {
        int nil_reg = alloc_reg();
        int out_err_reg = alloc_reg();
        emit(ENCODE_ABC(OP_LOADNIL, nil_reg, 0, 0), line);
        emit(ENCODE_ABC(OP_MOVE, out_err_reg, err_reg, 0), line);
        leave_scopes(-1, line, true);
        emit(ENCODE_ABC(OP_RETURN, nil_reg, 2, 0), line);
    }

    if (fused) {
        /* Never runs: the path above always leaves. */
        while (current_chunk()->count - no_err_jump - 1 < MG_FUSED_ERROR_PATH_WORDS) {
            emit(ENCODE_ABC(OP_MOVE, err_reg, err_reg, 0), line);
        }
        if (current_chunk()->count - no_err_jump - 1 != MG_FUSED_ERROR_PATH_WORDS) {
            /* An internal error: error_path_is_plain() let a longer path through. */
            current->had_error = true;
            mg_diag_error(NULL, 0, line, "Internal compiler error: the error path of a fused "
                          "'?' is not %d instructions.", MG_FUSED_ERROR_PATH_WORDS);
        }
    }

    if (current->next_reg > current->max_reg) {
        current->max_reg = current->next_reg;
    }
    current->next_reg = saved_next;
    patch_test_jump(no_err_jump);
}

static int compile_try(ASTNode *node) {
    ASTNode *expr = node->as.try_expr.expr;
    if (expr->type == NODE_INDEX) {
        if (expr->as.index_expr.index->type == NODE_STRING) {
            return compile_propagating_field_lookup(expr);
        }
        int value_reg = compile_index_op(expr, OP_GETINDEX_TRY);
        compile_propagate_error(value_reg + 1, node->line);
        free_temp(value_reg + 1);
        return value_reg;
    }
    if (expr->type == NODE_CALL) {
        int value_reg = compile_call_with_expected(expr, 2);
        compile_propagate_error(value_reg + 1, node->line);
        free_temp(value_reg + 1);
        return value_reg;
    }

    error_node(node, "'?' only works after a call or a lookup.");
    mg_diag_hint("It passes on the error from a call or lookup, as in 'f()?' or 'd[key]?'.");
    return compile_node(expr);
}

/* The declaration of top-level struct `name`, or NULL when the file declares
   none or more than one. */
static ASTNode *find_struct_decl(Token *name) {
    Compiler *root = get_root_compiler();
    ASTNode *found = NULL;
    for (int i = 0; i < root->struct_decl_count; i++) {
        if (identifiers_equal(&root->struct_decls[i]->as.struct_decl.name, name)) {
            if (found) return NULL;
            found = root->struct_decls[i];
        }
    }
    return found;
}

/* The struct an expression most likely builds: a struct literal, or a call
   of a name that is a struct. The VM checks the guess at every access. */
static ASTNode *likely_struct(ASTNode *expr) {
    if (!expr) return NULL;
    if (expr->type == NODE_STRUCT_LITERAL) {
        return find_struct_decl(&expr->as.struct_literal.name);
    }
    if (expr->type == NODE_CALL && expr->as.call.callee->type == NODE_IDENTIFIER) {
        return find_struct_decl(&expr->as.call.callee->as.identifier.name);
    }
    return NULL;
}

static int struct_field_slot(ASTNode *decl, const char *name, int length) {
    int count = decl->as.struct_decl.field_count;
    for (int i = 0; i < count && i <= UINT8_MAX; i++) {
        Token *field = &decl->as.struct_decl.fields[i].name;
        if (field->length == length && memcmp(field->start, name, (size_t)length) == 0) {
            return i;
        }
    }
    return -1;
}

/* The slot of `field` when `object` is a local that most likely holds an
   instance of a known struct, or -1. */
static int typed_field_slot(ASTNode *object, Token *field) {
    if (object->type != NODE_IDENTIFIER) return -1;
    Local *local = resolve_local_entry(current, &object->as.identifier.name);
    if (!local || !local->struct_decl) return -1;
    return struct_field_slot(local->struct_decl, field->start, field->length);
}

/* R[dest] = R[obj].name, by slot when `object` has a known struct. */
static void emit_field_get(ASTNode *object, int dest, int obj, Token *name,
                           int line) {
    int k = identifier_constant(current->vm, name);
    int slot = typed_field_slot(object, name);
    if (slot >= 0) {
        emit(ENCODE_ABC(OP_GETFIELD_IDX, dest, obj, slot), line);
        emit(ENCODE_ABx(OP_AUX, 0, k), line);
        return;
    }
    emit_getfield_k(dest, obj, k, line);
}

/* R[obj].name = R[val], by slot when `object` has a known struct. */
static void emit_field_set(ASTNode *object, int obj, Token *name, int val,
                           int line) {
    int k = identifier_constant(current->vm, name);
    int slot = typed_field_slot(object, name);
    if (slot >= 0) {
        emit(ENCODE_ABC(OP_SETFIELD_IDX, obj, val, slot), line);
        emit(ENCODE_ABx(OP_AUX, 0, k), line);
        return;
    }
    emit_setfield_k(obj, k, val, line);
}

static int compile_field_get(ASTNode *node) {
    int obj = compile_node(node->as.field_get.object);
    int dest = alloc_reg();
    emit_field_get(node->as.field_get.object, dest, obj, &node->as.field_get.name,
                   node->line);
    return dest;
}

#define ARRAY_LITERAL_REGISTERS 16

static int compile_array_literal(ASTNode *node) {
    int count = node->as.array_literal.items.count;
    ASTNode **items = node->as.array_literal.items.nodes;
    int dest = alloc_reg();
    int first = current->next_reg;

    /* The first items go side by side into registers, and the array takes them
       all at once. A long literal pushes the others one by one. */
    int together = count < ARRAY_LITERAL_REGISTERS ? count : ARRAY_LITERAL_REGISTERS;
    if (together > MAX_REGISTERS - 32 - first) together = 0;
    for (int i = 0; i < together; i++) {
        int reg = alloc_reg();
        compile_node_to(items[i], reg);
        current->next_reg = reg + 1;
    }
    if (together > 0) {
        emit(ENCODE_ABC(OP_NEWARRAY, dest, first, together), node->line);
    } else {
        emit(ENCODE_ABC(OP_NEWARRAY, dest, count > UINT8_MAX ? UINT8_MAX : count, 0), node->line);
    }
    current->next_reg = first;

    for (int i = together; i < count; i++) {
        int val = compile_node(items[i]);
        emit(ENCODE_ABC(OP_ARRAY_PUSH, dest, val, 0), node->line);
        free_temp(val);
    }
    return dest;
}

static int compile_dict_literal(ASTNode *node) {
    int dest = alloc_reg();
    int count = node->as.dict_literal.entries.count;
    emit(ENCODE_ABC(OP_NEWDICT, dest, count < 255 ? count : 255, 0), node->line);

    for (int i = 0; i < count; i++) {
        int key = compile_node(node->as.dict_literal.entries.pairs[i].key);
        int val = compile_node(node->as.dict_literal.entries.pairs[i].value);
        emit(ENCODE_ABC(OP_SETINDEX, dest, key, val), node->line);
        free_temp(val);
        free_temp(key);
    }
    return dest;
}

static int compile_struct_literal(ASTNode *node) {
    /* Look up the struct by name. Module-private structs are locals. */
    int struct_k = identifier_constant(current->vm, &node->as.struct_literal.name);
    int struct_reg = alloc_reg();
    int local = resolve_local(current, &node->as.struct_literal.name);
    if (local != -1) {
        emit(ENCODE_ABC(OP_MOVE, struct_reg, local, 0), node->line);
    } else {
        int upval = resolve_upvalue(current, &node->as.struct_literal.name);
        if (upval != -1) {
            emit(ENCODE_ABC(OP_GETUPVAL, struct_reg, upval, 0), node->line);
        } else {
            emit(ENCODE_ABx(OP_GETGLOBAL, struct_reg, struct_k), node->line);
        }
    }

    /* Call the struct to create an instance (OP_CALL on a struct = instantiate) */
    int base = alloc_reg();
    emit(ENCODE_ABC(OP_MOVE, base, struct_reg, 0), node->line);
    emit(ENCODE_ABC(OP_CALL, base, 0, 2), node->line);

    /* Base holds the instance. Set fields by slot when the struct is known. */
    ASTNode *decl = find_struct_decl(&node->as.struct_literal.name);
    for (int i = 0; i < node->as.struct_literal.fields.count; i++) {
        ASTNode *key_node = node->as.struct_literal.fields.pairs[i].key;
        int field_k = string_constant(current->vm,
            key_node->as.string.value, key_node->as.string.length);
        int val = compile_node(node->as.struct_literal.fields.pairs[i].value);
        int slot = decl ? struct_field_slot(decl, key_node->as.string.value,
                                            key_node->as.string.length) : -1;
        if (slot >= 0) {
            emit(ENCODE_ABC(OP_SETFIELD_IDX, base, val, slot), node->line);
            emit(ENCODE_ABx(OP_AUX, 0, field_k), node->line);
        } else {
            emit_setfield_k(base, field_k, val, node->line);
        }
        free_temp(val);
    }

    return base;
}

static int compile_interp_string(ASTNode *node) {
    error_node(node, "Internal compiler error: an interpolated string reached the compiler "
                     "without being taken apart by the parser.");
    int reg = alloc_reg();
    emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
    return reg;
}

/* Compile function body into a new ObjFunction */
static int compile_function(ASTNode *node, FunctionType type) {
    bool self_call_safe = current &&
                          current->type == FUNC_SCRIPT &&
                          current->scope_depth == 0 &&
                          type == FUNC_FUNCTION &&
                          !node->as.fn_decl.is_method &&
                          node->as.fn_decl.name.length > 0;
    Compiler *compiler = new_compiler(current->vm, type, &node->as.fn_decl.name);
    compiler->self_call_safe = self_call_safe;

    begin_scope();

    /* A method lists self as its first parameter; the call site passes the
       receiver (see compile_call). */

    /* Compile parameters */
    for (int i = 0; i < node->as.fn_decl.param_count; i++) {
        int r = alloc_reg();
        Local *param = add_local(node->as.fn_decl.params[i].name, r, false);
        if (param && i == 0 && node->as.fn_decl.is_method) {
            param->struct_decl = find_struct_decl(&node->as.fn_decl.method_struct);
        }
        compiler->function->arity++;
    }

    /* Compile body */
    compile_block(node->as.fn_decl.body);
    if (compiler->defer_count > 0) leave_scopes(-1, node->line, false);

    /* Implicit return null: RETURN with no values writes null to its own
       register. */
    int nil_reg = alloc_reg();
    emit(ENCODE_ABC(OP_RETURN, nil_reg, 0, 0), node->line);

    ObjFunction *fn = compiler->function;
    fn->reg_count = compiler->max_reg;  /* actual register count for stack sizing */

    /* Emit closure instruction in the enclosing scope */
    current = compiler->enclosing;
    if (compiler->had_error) current->had_error = true;
    release_compiler_globals(compiler);
    int dest = alloc_reg();
    int k = make_constant(OBJ_VAL(fn));
    vm_unroot_value(compiler->vm, compiler->function_root);
    emit(ENCODE_ABx(OP_CLOSURE, dest, k), node->line);

    /* Emit upvalue capture info: one pseudo-instruction per upvalue */
    for (int i = 0; i < fn->upvalue_count; i++) {
        UpvalueInfo *upvalue = &compiler->upvalues[i];
        emit(ENCODE_ABC(upvalue->is_local ? 1 : 0, upvalue->index, 0, 0), node->line);
    }
    free_compiler(compiler);

    return dest;
}

/* ========================================================================
 * compile_node: dispatch an expression node, return result register
 * ======================================================================== */
static int compile_node_body(ASTNode *node);

static int compile_node(ASTNode *node) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    int reg = compile_node_body(node);
    focus_node = saved_focus;
    return reg;
}

static int compile_node_body(ASTNode *node) {
    switch (node->type) {
        case NODE_NUMBER:        return compile_number(node);
        case NODE_STRING:        return compile_string(node);
        case NODE_INTERP_STRING: return compile_interp_string(node);
        case NODE_BOOL:          return compile_bool(node);
        case NODE_NULL:          return compile_null(node);
        case NODE_IDENTIFIER:    return compile_identifier(node);
        case NODE_UNARY:         return compile_unary(node);
        case NODE_BINARY:        return compile_binary(node);
        case NODE_LOGICAL:       return compile_logical(node);
        case NODE_CALL:          return compile_call(node);
        case NODE_INDEX:         return compile_index(node);
        case NODE_TRY:           return compile_try(node);
        case NODE_TRY_BLOCK:     return compile_try_block(node);
        case NODE_FIELD_GET:     return compile_field_get(node);
        case NODE_ARRAY_LITERAL: return compile_array_literal(node);
        case NODE_DICT_LITERAL:    return compile_dict_literal(node);
        case NODE_STRUCT_LITERAL:  return compile_struct_literal(node);
        case NODE_FN_DECL:         return compile_function(node, FUNC_FUNCTION);
        case NODE_REGISTER:        return node->as.reg_ref.reg;
        default:
            /* An internal error: fail the compile rather than drop the code. */
            current->had_error = true;
            mg_diag_error(node->start, node->length, node->line,
                          "Internal compiler error: cannot compile node type %d as an "
                          "expression.", node->type);
            return alloc_reg();
    }
}

/* ========================================================================
 * Statement Compilation
 * ======================================================================== */
/* Whether `name` refers to a constant. The nearest declaration decides, so
   a variable inside a function may reuse the name of an outer constant. */
static bool is_const_in_chain(Compiler *compiler, Token *name) {
    Local *local = find_local_in_chain(compiler, name);
    return local && local->is_const;
}

static void const_assign_error(Token *name) {
    current->had_error = true;
    Local *local = find_local_in_chain(current, name);
    if (local && local->enum_decl) {
        mg_diag_error(name->start, name->length, name->line,
                      "Cannot assign to '%.*s': it is an enum.", name->length, name->start);
        return;
    }
    const char *what = local && local->declared_as ? local->declared_as : "a constant";
    mg_diag_error(name->start, name->length, name->line,
                  "Cannot assign to '%.*s': it is %s.", name->length, name->start, what);
    mg_diag_label("assigned here");
    /* A declaration in an earlier entry of a session has no place here. */
    if (local && local->name.start && mg_diag_column(local->name.start) > 0) {
        mg_diag_related(local->name.start, local->name.length, local->name.line,
                        "declared as %s here", what);
    }
    if (!local || !local->declared_as) {
        mg_diag_hint("Declare it with 'let' instead of 'const' if it needs to change.");
    } else if (strcmp(local->declared_as, "a function") == 0) {
        mg_diag_hint("For a function that can change, write 'let %.*s = fn(...) ... end'.",
                     name->length, name->start);
    } else {
        mg_diag_hint("Copy it into a new variable with 'let' and change that.");
    }
}

static bool emit_compound_binary(MgTokenType op, int dest, int left, int right,
                                 int line) {
    switch (op) {
        case TOKEN_PLUS:    emit(ENCODE_ABC(OP_ADD, dest, left, right), line); return true;
        case TOKEN_MINUS:   emit(ENCODE_ABC(OP_SUB, dest, left, right), line); return true;
        case TOKEN_STAR:    emit(ENCODE_ABC(OP_MUL, dest, left, right), line); return true;
        case TOKEN_SLASH:   emit(ENCODE_ABC(OP_DIV, dest, left, right), line); return true;
        case TOKEN_PERCENT: emit(ENCODE_ABC(OP_MOD, dest, left, right), line); return true;
        default: return false;
    }
}

static bool compile_compound_index_assign(ASTNode *node) {
    ASTNode *target = node->as.assign.target;
    ASTNode *value = node->as.assign.value;
    if (!target || target->type != NODE_INDEX ||
        !value || value->type != NODE_BINARY ||
        !value->as.binary.left || value->as.binary.left->type != NODE_INDEX) {
        return false;
    }

    ASTNode *read = value->as.binary.left;
    if (target->as.index_expr.object != read->as.index_expr.object ||
        target->as.index_expr.index != read->as.index_expr.index) {
        return false;
    }

    int obj = compile_node(target->as.index_expr.object);
    int idx = compile_node(target->as.index_expr.index);
    int previous = alloc_reg();
    emit(ENCODE_ABC(OP_GETINDEX, previous, obj, idx), node->line);
    int right = compile_node(value->as.binary.right);
    int result = alloc_reg();
    if (!emit_compound_binary(value->as.binary.op, result, previous, right, node->line)) {
        return false;
    }
    emit(ENCODE_ABC(OP_SETINDEX, obj, idx, result), node->line);
    return true;
}

static void compile_assign(ASTNode *node) {
    ASTNode *target = node->as.assign.target;

    if (compile_compound_index_assign(node)) return;

    /* Once a script assigns to a built-in's name, calls of that name are no
       longer compiled to the built-in's own instruction. */
    if (target->type == NODE_IDENTIFIER && is_push_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->push_shadowed = true;
    }
    if (target->type == NODE_IDENTIFIER && is_tostring_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->tostring_shadowed = true;
    }
    if (target->type == NODE_IDENTIFIER && is_len_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->len_shadowed = true;
    }
    if (target->type == NODE_IDENTIFIER && is_string_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->string_shadowed = true;
    }
    if (target->type == NODE_IDENTIFIER && is_array_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->array_shadowed = true;
    }
    if (target->type == NODE_IDENTIFIER && is_dict_name(&target->as.identifier.name) &&
        (target->as.identifier.is_global ||
         (current->scope_depth == 0 && !resolve_local_in_chain(current, &target->as.identifier.name)))) {
        get_root_compiler()->dict_shadowed = true;
    }

    /* A write to a constant is an error before the value is compiled. */
    if (target->type == NODE_IDENTIFIER && !target->as.identifier.is_global) {
        Token *name = &target->as.identifier.name;
        if (is_const_in_chain(current, name)) {
            const_assign_error(name);
            return;
        }
        Local *local = resolve_local_entry(current, name);
        if (local) local->struct_decl = likely_struct(node->as.assign.value);
    }

    if (target->type == NODE_IDENTIFIER && !target->as.identifier.is_global) {
        Token *name = &target->as.identifier.name;
        int local = resolve_local(current, name);
        if (local != -1 &&
            compile_local_update_chain(node->as.assign.value, name, local, true)) {
            compile_local_update_chain(node->as.assign.value, name, local, false);
            return;
        }
    }

    if (target->type == NODE_IDENTIFIER && !target->as.identifier.is_global) {
        Token *name = &target->as.identifier.name;
        int local = resolve_local(current, name);
        if (local != -1 && compile_node_into_reg(node->as.assign.value, local)) {
            return;
        }
    }

    if (target->type == NODE_IDENTIFIER) {
        Token *name = &target->as.identifier.name;
        if ((target->as.identifier.is_global || resolve_global(name)) &&
            compile_local_update_chain(node->as.assign.value, name, 0, true) &&
            local_update_chain_has_fused_term(node->as.assign.value, name)) {
            int acc = alloc_reg();
            int k = identifier_constant(current->vm, name);
            emit(ENCODE_ABx(OP_GETGLOBAL, acc, k), node->line);
            compile_local_update_chain(node->as.assign.value, name, acc, false);
            emit(ENCODE_ABx(OP_SETGLOBAL, acc, k), node->line);
            free_temp(acc);
            return;
        }
    }

    if (target->type == NODE_IDENTIFIER && !target->as.identifier.is_global &&
        node->as.assign.value &&
        node->as.assign.value->type == NODE_BINARY &&
        node->as.assign.value->as.binary.op == TOKEN_PLUS &&
        node->as.assign.value->as.binary.left->type == NODE_IDENTIFIER &&
        !node->as.assign.value->as.binary.left->as.identifier.is_global &&
        identifiers_equal(&target->as.identifier.name,
                          &node->as.assign.value->as.binary.left->as.identifier.name) &&
        call_arg_is_safe(node->as.assign.value->as.binary.right) &&
        resolve_local(current, &target->as.identifier.name) == -1) {
        int upval = resolve_upvalue(current, &target->as.identifier.name);
        if (upval != -1) {
            int rhs = compile_node(node->as.assign.value->as.binary.right);
            emit(ENCODE_ABC(OP_ADDUP, upval, rhs, 0), node->line);
            free_temp(rhs);
            return;
        }
    }

    int val = compile_operand(node->as.assign.value);

    if (target->type == NODE_IDENTIFIER) {
        Token *name = &target->as.identifier.name;
        if (target->as.identifier.is_global) {
            int k = identifier_constant(current->vm, name);
            emit(ENCODE_ABx(OP_SETGLOBAL, val, k), node->line);
            return;
        }
        int local = resolve_local(current, name);
        if (local != -1) {
            emit(ENCODE_ABC(OP_MOVE, local, val, 0), node->line);
            return;
        }
        int upval = resolve_upvalue(current, name);
        if (upval != -1) {
            emit(ENCODE_ABC(OP_SETUPVAL, val, upval, 0), node->line);
            return;
        }

        /* Check if it's a known global */
        if (resolve_global(name)) {
            int k = identifier_constant(current->vm, name);
            emit(ENCODE_ABx(OP_SETGLOBAL, val, k), node->line);
            return;
        }
        
        /* Error: assigning to undeclared local */
        undefined_name_error(name);
    } else if (target->type == NODE_INDEX) {
        int obj = compile_node(target->as.index_expr.object);
        int idx = compile_operand(target->as.index_expr.index);
        emit(ENCODE_ABC(OP_SETINDEX, obj, idx, val), node->line);
    }
}

/* Whether evaluating an expression does nothing but give its value, so that
   no one can tell whether it ran before or after reading a field. */
static bool only_reads(ASTNode *node) {
    if (!node) return false;
    switch (node->type) {
        case NODE_NUMBER:
        case NODE_STRING:
        case NODE_BOOL:
        case NODE_NULL:
        case NODE_IDENTIFIER:
        case NODE_REGISTER:
            return true;
        case NODE_UNARY:
            return only_reads(node->as.unary.operand);
        case NODE_BINARY:
            return only_reads(node->as.binary.left) && only_reads(node->as.binary.right);
        case NODE_FIELD_GET:
            return only_reads(node->as.field_get.object);
        case NODE_INDEX:
            return only_reads(node->as.index_expr.object) &&
                   only_reads(node->as.index_expr.index);
        default:
            return false;
    }
}

/* Whether two expressions are the same local variable. */
static bool same_local(ASTNode *a, ASTNode *b) {
    if (a->type != NODE_IDENTIFIER || b->type != NODE_IDENTIFIER ||
        a->as.identifier.is_global || b->as.identifier.is_global) {
        return false;
    }
    int reg = resolve_local(current, &a->as.identifier.name);
    return reg >= 0 && reg == resolve_local(current, &b->as.identifier.name);
}

/* obj.field = obj.field + value, or with a minus, written out or as += and
   -=. The value is read first, so that the read of the field, the sum and the
   write follow each other and UPDATEFIELD can do all three. Returns false,
   with nothing compiled, for any other assignment. */
static bool compile_field_update(ASTNode *node) {
    ASTNode *object = node->as.field_set.object;
    Token *name = &node->as.field_set.name;
    ASTNode *value = node->as.field_set.value;
    if (!value || value->type != NODE_BINARY ||
        (value->as.binary.op != TOKEN_PLUS && value->as.binary.op != TOKEN_MINUS)) {
        return false;
    }
    ASTNode *read = value->as.binary.left;
    ASTNode *amount = value->as.binary.right;
    if (read->type != NODE_FIELD_GET || !identifiers_equal(&read->as.field_get.name, name) ||
        (read->as.field_get.object != object && !same_local(read->as.field_get.object, object)) ||
        !only_reads(amount)) {
        return false;
    }
    int k = identifier_constant(current->vm, name);
    int slot = typed_field_slot(object, name);
    if (slot < 0 && k > UINT8_MAX) return false;

    bool adds = value->as.binary.op == TOKEN_PLUS;
    int obj = compile_node(object);
    int imm = 0;
    bool immediate = number_fits_i8(amount, &imm);
    int operand = immediate ? 0 : compile_operand(amount);
    int sum = alloc_reg();

    ASTNode *saved_focus = focus_node;
    if (read->start) focus_node = read;
    if (slot >= 0) {
        emit(ENCODE_ABC(OP_UPDATEFIELD_IDX, sum, obj, slot), node->line);
        emit(ENCODE_ABx(OP_AUX, 0, k), node->line);
    } else {
        emit(ENCODE_ABC(OP_UPDATEFIELD, sum, obj, k), node->line);
    }
    if (value->start) focus_node = value;
    if (immediate) {
        emit(ENCODE_ABC(adds ? OP_ADDI : OP_SUBI, sum, sum, imm & 0xff), value->line);
    } else {
        emit(ENCODE_ABC(adds ? OP_ADD : OP_SUB, sum, sum, operand), value->line);
    }
    focus_node = saved_focus;
    if (slot >= 0) {
        emit(ENCODE_ABC(OP_SETFIELD_IDX, obj, sum, slot), node->line);
        emit(ENCODE_ABx(OP_AUX, 0, k), node->line);
    } else {
        emit(ENCODE_ABC(OP_SETFIELD, obj, k, sum), node->line);
    }
    return true;
}

static void compile_field_set(ASTNode *node) {
    if (compile_field_update(node)) return;
    ASTNode *value = node->as.field_set.value;
    if (value && value->type == NODE_BINARY &&
        value->as.binary.left &&
        value->as.binary.left->type == NODE_FIELD_GET &&
        value->as.binary.left->as.field_get.object == node->as.field_set.object) {
        int obj = compile_node(node->as.field_set.object);
        int previous = alloc_reg();
        emit_field_get(node->as.field_set.object, previous, obj, &node->as.field_set.name,
                       node->line);
        int right = compile_node(value->as.binary.right);
        int result = alloc_reg();
        if (emit_compound_binary(value->as.binary.op, result, previous, right, node->line)) {
            emit_field_set(node->as.field_set.object, obj, &node->as.field_set.name, result,
                           node->line);
            return;
        }
    }

    int obj = compile_node(node->as.field_set.object);
    int val = compile_operand(node->as.field_set.value);
    emit_field_set(node->as.field_set.object, obj, &node->as.field_set.name, val,
                   node->line);
}

/* Puts count values in consecutive registers and returns the first: one
   per expression of a NODE_VALUE_LIST, or all the results of one call or try
   block, or one expression's value followed by nulls. */
static int compile_values(ASTNode *values, int count, int line) {
    if (values->type == NODE_CALL) {
        return compile_call_with_expected(values, count);
    }
    if (values->type == NODE_TRY_BLOCK) {
        int base = compile_try_block(values);
        for (int i = 2; i < count; i++) {
            while (current->next_reg <= base + i) alloc_reg();
            emit(ENCODE_ABC(OP_LOADNIL, base + i, 0, 0), line);
        }
        return base;
    }
    int base = current->next_reg;
    for (int i = 0; i < count; i++) alloc_reg();
    if (values->type == NODE_VALUE_LIST) {
        for (int i = 0; i < count && i < values->as.value_list.items.count; i++) {
            compile_node_to(values->as.value_list.items.nodes[i], base + i);
        }
        return base;
    }
    compile_node_to(values, base);
    for (int i = 1; i < count; i++) {
        emit(ENCODE_ABC(OP_LOADNIL, base + i, 0, 0), line);
    }
    return base;
}

/* a, b = <values>: computes every value, then assigns the targets from left
   to right, each through the single-target assignment. */
static void compile_multi_assign(ASTNode *node) {
    int count = node->as.multi_assign.targets.count;
    if (count > UINT8_MAX - 1) {
        error_node(node, "An assignment can set at most 254 variables.");
        return;
    }
    int base = compile_values(node->as.multi_assign.values, count, node->line);
    for (int i = 0; i < count; i++) {
        ASTNode *target = node->as.multi_assign.targets.nodes[i];
        ASTNode value;
        memset(&value, 0, sizeof(value));
        value.type = NODE_REGISTER;
        value.line = node->line;
        value.as.reg_ref.reg = base + i;
        ASTNode assign;
        memset(&assign, 0, sizeof(assign));
        assign.line = node->line;
        if (target->type == NODE_FIELD_GET) {
            assign.type = NODE_FIELD_SET;
            assign.as.field_set.object = target->as.field_get.object;
            assign.as.field_set.name = target->as.field_get.name;
            assign.as.field_set.value = &value;
            compile_field_set(&assign);
        } else {
            assign.type = NODE_ASSIGN;
            assign.as.assign.target = target;
            assign.as.assign.value = &value;
            compile_assign(&assign);
        }
    }
}

static void compile_var_decl(ASTNode *node) {
    Token *name = &node->as.var_decl.name;
    bool is_global = node->as.var_decl.is_global;
    bool is_const = node->as.var_decl.is_const;
    int nnames = node->as.var_decl.name_count;

    if (is_global) {
        add_global(*name);
        for (int i = 0; i < nnames - 1; i++) {
            add_global(node->as.var_decl.extra_names[i]);
        }
    }

    /* Multi-return: let a, b = func() */
    if (nnames > 1 && node->as.var_decl.initializer) {
        if (nnames > UINT8_MAX - 1) {
            error_at(name, "A call can assign at most 254 values.");
            return;
        }
        /* A call or a try block fills every name. Any other initializer
           fills the first name, and the rest get null. */
        ASTNode *init = node->as.var_decl.initializer;

        if (init->type == NODE_VALUE_LIST) {
            int base = compile_values(init, nnames, node->line);
            if (is_global) {
                int k0 = identifier_constant(current->vm, name);
                emit(ENCODE_ABx(OP_SETGLOBAL, base, k0), node->line);
                for (int i = 1; i < nnames; i++) {
                    int ki = identifier_constant(current->vm, &node->as.var_decl.extra_names[i - 1]);
                    emit(ENCODE_ABx(OP_SETGLOBAL, base + i, ki), node->line);
                }
            } else {
                add_local(*name, base, is_const);
                for (int i = 1; i < nnames; i++) {
                    add_local(node->as.var_decl.extra_names[i - 1], base + i, is_const);
                }
            }
        } else if (init->type == NODE_TRY_BLOCK) {
            int base = compile_try_block(init);
            /*
             * A try block produces (value, error).  Keep general multi-binding
             * behavior consistent with calls by filling any additional names
             * with null, and reserve those registers in the frame.
             */
            for (int i = 2; i < nnames; i++) {
                int reg = base + i;
                while (current->next_reg <= reg) alloc_reg();
                emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
            }
            if (is_global) {
                int k0 = identifier_constant(current->vm, name);
                emit(ENCODE_ABx(OP_SETGLOBAL, base, k0), node->line);
                for (int i = 1; i < nnames; i++) {
                    int ki = identifier_constant(current->vm, &node->as.var_decl.extra_names[i - 1]);
                    emit(ENCODE_ABx(OP_SETGLOBAL, base + i, ki), node->line);
                }
            } else {
                add_local(*name, base, is_const);
                for (int i = 1; i < nnames; i++) {
                    int r = base + i;
                    if (current->next_reg <= r) current->next_reg = r + 1;
                    add_local(node->as.var_decl.extra_names[i - 1], r, is_const);
                }
            }
        } else if (init->type == NODE_CALL) {
            /*
             * Reserve the larger of the argument and result spans.  The shared
             * call compiler updates both next_reg and max_reg, so a call with
             * few arguments and many results cannot write beyond the frame.
             */
            int base = compile_call_with_expected(init, nnames);
            /* Results are in base, base+1, ..., base+nnames-1 */
            /* Bind each to a local (or global) */
            if (is_global) {
                int k0 = identifier_constant(current->vm, name);
                emit(ENCODE_ABx(OP_SETGLOBAL, base, k0), node->line);
                for (int i = 1; i < nnames; i++) {
                    int ki = identifier_constant(current->vm, &node->as.var_decl.extra_names[i - 1]);
                    emit(ENCODE_ABx(OP_SETGLOBAL, base + i, ki), node->line);
                }
            } else {
                add_local(*name, base, is_const);
                for (int i = 1; i < nnames; i++) {
                    int r = base + i;
                    add_local(node->as.var_decl.extra_names[i - 1], r, is_const);
                }
            }
        } else {
            /* Non-call initializer with multiple names: only first gets the value */
            int val = compile_node(init);
            if (is_global) {
                int first_k = identifier_constant(current->vm, name);
                emit(ENCODE_ABx(OP_SETGLOBAL, val, first_k), node->line);
                int nil_reg = alloc_reg();
                emit(ENCODE_ABC(OP_LOADNIL, nil_reg, 0, 0), node->line);
                for (int i = 1; i < nnames; i++) {
                    int k = identifier_constant(current->vm,
                                                &node->as.var_decl.extra_names[i - 1]);
                    emit(ENCODE_ABx(OP_SETGLOBAL, nil_reg, k), node->line);
                }
            } else {
                int reg = alloc_reg();
                if (val != reg) emit(ENCODE_ABC(OP_MOVE, reg, val, 0), node->line);
                add_local(*name, reg, is_const);
                for (int i = 1; i < nnames; i++) {
                    int r = alloc_reg();
                    emit(ENCODE_ABC(OP_LOADNIL, r, 0, 0), node->line);
                    add_local(node->as.var_decl.extra_names[i - 1], r, is_const);
                }
            }
        }
        return;
    }

    if (nnames > 1) {
        if (is_global) {
            int nil_reg = alloc_reg();
            emit(ENCODE_ABC(OP_LOADNIL, nil_reg, 0, 0), node->line);
            int first_k = identifier_constant(current->vm, name);
            emit(ENCODE_ABx(OP_SETGLOBAL, nil_reg, first_k), node->line);
            for (int i = 1; i < nnames; i++) {
                int k = identifier_constant(current->vm,
                                            &node->as.var_decl.extra_names[i - 1]);
                emit(ENCODE_ABx(OP_SETGLOBAL, nil_reg, k), node->line);
            }
        } else {
            int first_reg = alloc_reg();
            emit(ENCODE_ABC(OP_LOADNIL, first_reg, 0, 0), node->line);
            add_local(*name, first_reg, is_const);
            for (int i = 1; i < nnames; i++) {
                int reg = alloc_reg();
                emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
                add_local(node->as.var_decl.extra_names[i - 1], reg, is_const);
            }
        }
        return;
    }

    /* A single variable */
    if (is_global) {
        int k = identifier_constant(current->vm, name);
        if (node->as.var_decl.initializer) {
            int val = compile_node(node->as.var_decl.initializer);
            emit(ENCODE_ABx(OP_SETGLOBAL, val, k), node->line);
        } else {
            int reg = alloc_reg();
            emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
            emit(ENCODE_ABx(OP_SETGLOBAL, reg, k), node->line);
        }
        /* Track const flag even for globals so reassignment is caught */
        if (is_const) {
            add_local(*name, -1, true);
        }
    } else {
        int reg = alloc_reg();
        if (node->as.var_decl.initializer) {
            if (!current->handler &&
                compile_node_into_reg(node->as.var_decl.initializer, reg)) {
                Local *local = add_local(*name, reg, is_const);
                if (local) local->struct_decl = likely_struct(node->as.var_decl.initializer);
                return;
            }
            if (!current->handler) {
                compile_node_to(node->as.var_decl.initializer, reg);
            } else {
                int val = compile_node(node->as.var_decl.initializer);
                if (val != reg) {
                    emit(ENCODE_ABC(OP_MOVE, reg, val, 0), node->line);
                }
            }
            current->next_reg = reg + 1;
        } else {
            emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), node->line);
        }
        Local *local = add_local(*name, reg, is_const);
        if (local) local->struct_decl = likely_struct(node->as.var_decl.initializer);
    }
}

static void compile_if(ASTNode *node) {
    int next_reg = current->next_reg;
    int *end_jumps = NULL;
    int end_count = 0;
    int end_capacity = 0;
    for (;;) {
        JumpList otherwise = {0};
        compile_branch(node->as.if_stmt.condition, false, &otherwise, node->line);
        current->next_reg = next_reg;

        begin_scope();
        compile_block(node->as.if_stmt.then_branch);
        end_scope(node->line);

        ASTNode *rest = node->as.if_stmt.else_branch;
        if (!rest) {
            patch_jumps(&otherwise);
            break;
        }
        if (end_count == end_capacity) {
            end_capacity = end_capacity < 8 ? 8 : end_capacity * 2;
            end_jumps = mg_xrealloc(end_jumps, sizeof(int) * (size_t)end_capacity);
        }
        end_jumps[end_count++] = emit_jump(OP_JMP, node->line);
        patch_jumps(&otherwise);
        if (rest->type != NODE_IF) {
            begin_scope();
            compile_block(rest);
            end_scope(node->line);
            break;
        }
        node = rest;
    }
    for (int i = 0; i < end_count; i++) {
        patch_jump(end_jumps[i]);
    }
    free(end_jumps);
}

static void add_break_jump(int offset) {
    if (current->break_count >= current->break_capacity) {
        current->break_capacity = current->break_capacity < 8 ? 8 : current->break_capacity * 2;
        current->break_jumps = mg_xrealloc(current->break_jumps,
                                       sizeof(int) * current->break_capacity);
    }
    current->break_jumps[current->break_count++] = offset;
}

static void add_continue_jump(int offset) {
    if (current->continue_count >= current->continue_capacity) {
        current->continue_capacity = current->continue_capacity < 8 ? 8 : current->continue_capacity * 2;
        current->continue_jumps = mg_xrealloc(current->continue_jumps,
                                              sizeof(int) * current->continue_capacity);
    }
    current->continue_jumps[current->continue_count++] = offset;
}

/* Instructions that take or skip the JMP word after them themselves. That
   jump does not check for interrupts, so it must never point backward: a
   loop it closed would miss deadlines, cancellation and hooks. */
static bool takes_inline_jump(OpCode op) {
    switch (op) {
        case OP_EQI_TEST: case OP_NEQI_TEST: case OP_LTI_TEST: case OP_LEI_TEST:
        case OP_GTI_TEST: case OP_GEI_TEST: case OP_MODI_EQI_TEST: case OP_MODI_NEQI_TEST:
        case OP_ADD_GT_TEST: case OP_ADD_GE_TEST: case OP_SUB_GT_TEST: case OP_SUB_GE_TEST:
        case OP_EQ_TEST: case OP_NEQ_TEST: case OP_LT_TEST: case OP_LE_TEST:
        case OP_TESTSET:
            return true;
        default:
            return false;
    }
}

/* True when an instruction in [start, end) other than a plain JMP can go on
   at end: a conditional jump to it, a fused test's own JMP to it, or a
   LOADBOOL that skips the instruction just before it. Fusing that instruction with the back edge would leave end
   outside the loop, so such a loop keeps its separate LOOP. */
static bool branch_reaches(Chunk *chunk, int start, int end) {
    for (int i = start; i < end; i++) {
        Instruction inst = chunk->code[i];
        switch (GET_OPCODE(inst)) {
            case OP_TESTJMP:
            case OP_TRUEJMP:
            case OP_TESTERRJMP:
                if (i + 1 + GET_AsBx_sBx(inst) == end) return true;
                break;
            case OP_LOADBOOL:
                if (GET_C(inst) && i + 2 == end) return true;
                break;
            default:
                if (takes_inline_jump((OpCode)GET_OPCODE(inst)) && i + 1 < end &&
                    i + 2 + GET_sBx(chunk->code[i + 1]) == end) {
                    return true;
                }
                break;
        }
    }
    return false;
}

/* Where a jump to `target` ends up after the plain forward jumps there. */
static int final_target(int target) {
    Chunk *chunk = current_chunk();
    while (target < chunk->count && GET_OPCODE(chunk->code[target]) == OP_JMP &&
           GET_sBx(chunk->code[target]) >= 0) {
        target += 1 + GET_sBx(chunk->code[target]);
    }
    return target;
}

/* Shortens the jumps of a loop body that starts at `start` and is complete. A
   jump to another jump goes where that one leads. A plain JMP to the end of the
   body becomes `op` to `to`, which saves the step through the end. A fused
   test's own JMP does not check for interrupts, so it still goes to the end. */
static void shorten_jumps(int start, OpCode op, int to) {
    Chunk *chunk = current_chunk();
    int end = chunk->count;
    for (int i = start; i < end; i += instruction_width(chunk, i)) {
        OpCode at = (OpCode)GET_OPCODE(chunk->code[i]);
        int jump = takes_inline_jump(at) ? i + 1 : i;
        if (GET_OPCODE(chunk->code[jump]) != OP_JMP || GET_sBx(chunk->code[jump]) < 0) continue;
        int target = final_target(jump + 1 + GET_sBx(chunk->code[jump]));
        bool to_end = target == end && jump == i;
        chunk->code[jump] = to_end ? ENCODE_sBx(op, to - (jump + 1))
                                   : ENCODE_sBx(OP_JMP, target - (jump + 1));
    }
}

/* Ends a loop body with the jump back to loop_start. A body whose last
   statement is `n += <small number>` ends with that update and the jump as
   one ADDI_LOOP. */
static void emit_loop_back(int loop_start, int line) {
    int body_end = current_chunk()->count;
    int loop_offset = body_end - loop_start + 1;

    bool fused = false;
    if (body_end > loop_start) {
        Instruction last = current_chunk()->code[body_end - 1];
        if (GET_OPCODE(last) == OP_ADDI && GET_A(last) == GET_B(last) && loop_offset <= 255 &&
            !branch_reaches(current_chunk(), loop_start, body_end)) {
            shorten_jumps(loop_start, OP_JMP, loop_start);
            current_chunk()->code[body_end - 1] = ENCODE_ABC(OP_ADDI_LOOP, GET_A(last), GET_C(last) & 0xFF, loop_offset - 1);
            fused = true;
        }
    }

    if (!fused) {
        shorten_jumps(loop_start, OP_JMP, loop_start);
        emit(ENCODE_sBx(OP_LOOP, loop_offset), line);
    }
}

static void compile_loop(ASTNode *node) {
    /* Save outer loop state */
    bool outer_continue_forward = current->continue_forward;
    current->continue_forward = false;
    int outer_start = current->loop_start;
    int outer_scope_depth = current->loop_scope_depth;
    int *outer_breaks = current->break_jumps;
    int outer_break_count = current->break_count;
    int outer_break_cap = current->break_capacity;

    /* Constants the loop reads are loaded once, before it starts. */
    begin_scope();
    int saved_hoisted = hoist_loop_constants(node->as.loop_stmt.condition,
                                             node->as.loop_stmt.body, node->line);

    current->loop_start = current_chunk()->count;
    current->loop_scope_depth = current->scope_depth;
    current->break_jumps = NULL;
    current->break_count = 0;
    current->break_capacity = 0;

    /* A while loop leaves when its condition is false. */
    JumpList exits = {0};
    if (node->as.loop_stmt.condition) {
        compile_branch(node->as.loop_stmt.condition, false, &exits, node->line);
    }

    begin_scope();
    compile_block(node->as.loop_stmt.body);
    end_scope(node->line);

    emit_loop_back(current->loop_start, node->line);

    patch_jumps(&exits);

    /* Patch breaks */
    for (int i = 0; i < current->break_count; i++) {
        patch_jump(current->break_jumps[i]);
    }
    free(current->break_jumps);

    /* Restore outer loop state */
    current->loop_start = outer_start;
    current->loop_scope_depth = outer_scope_depth;
    current->break_jumps = outer_breaks;
    current->break_count = outer_break_count;
    current->break_capacity = outer_break_cap;
    current->continue_forward = outer_continue_forward;

    end_scope(node->line);
    current->hoisted_count = saved_hoisted;
}

static void compile_for_range(ASTNode *node) {
    int outer_start = current->loop_start;
    int outer_scope_depth = current->loop_scope_depth;
    int *outer_breaks = current->break_jumps;
    int outer_break_count = current->break_count;
    int outer_break_cap = current->break_capacity;
    bool outer_continue_forward = current->continue_forward;
    int *outer_continues = current->continue_jumps;
    int outer_continue_count = current->continue_count;
    int outer_continue_cap = current->continue_capacity;
    current->break_jumps = NULL;
    current->break_count = 0;
    current->break_capacity = 0;
    current->continue_forward = true;
    current->continue_jumps = NULL;
    current->continue_count = 0;
    current->continue_capacity = 0;
    current->loop_scope_depth = current->scope_depth;

    begin_scope();

    int iter_reg = alloc_reg();
    int end_reg = alloc_reg();

    if (!compile_simple_into(node->as.for_range.start, iter_reg)) {
        int start_val = compile_node(node->as.for_range.start);
        emit(ENCODE_ABC(OP_MOVE, iter_reg, start_val, 0), node->line);
        current->next_reg = end_reg + 1;
    }
    add_local(node->as.for_range.var, iter_reg, false);

    if (!compile_simple_into(node->as.for_range.end, end_reg)) {
        int end_val = compile_node(node->as.for_range.end);
        emit(ENCODE_ABC(OP_MOVE, end_reg, end_val, 0), node->line);
        current->next_reg = end_reg + 1;
    }

    ASTNode *step = node->as.for_range.step;
    if (step) {
        /* R[A+2] is the step and R[A+3] says whether the range is
           inclusive; FORPREP_STEP also uses R[A+3] and R[A+4] to count a
           fractional step. */
        int step_reg = alloc_reg();
        int flag_reg = alloc_reg();
        int count_reg = alloc_reg();
        if (!compile_simple_into(step, step_reg)) {
            int step_val = compile_node(step);
            emit(ENCODE_ABC(OP_MOVE, step_reg, step_val, 0), node->line);
            current->next_reg = count_reg + 1;
        }
        emit(ENCODE_ABC(OP_LOADBOOL, flag_reg, node->as.for_range.inclusive ? 1 : 0, 0),
             node->line);
    }

    int saved_hoisted = hoist_loop_constants(NULL, node->as.for_range.body, node->line);

    /*
     * The loop's FORLOOP is at the bottom: it counts and jumps back to the
     * body while the range lasts, so each iteration runs one instruction for
     * the loop itself. FORPREP is followed by a jump to that FORLOOP, which
     * makes the first test. A step loop's FORPREP_STEP makes the first test
     * itself and skips the loop when the range is empty.
     */
    OpCode for_op;
    int entry_jump = -1;
    int empty_jump = -1;
    if (step) {
        empty_jump = emit_asbx_jump(OP_FORPREP_STEP, iter_reg, node->line);
        for_op = OP_FORLOOP_STEP;
    } else {
        emit(ENCODE_ABC(OP_FORPREP, iter_reg, 0, 0), node->line);
        entry_jump = emit_jump(OP_JMP, node->line);
        for_op = node->as.for_range.inclusive ? OP_FORLOOP_INC : OP_FORLOOP;
    }
    int body_start = current_chunk()->count;
    current->loop_start = body_start;

    compile_block(node->as.for_range.body);
    /*
     * The loop body's lexical scope exits on every completed iteration.
     * Emit its defers/closed-upvalue work before the FORLOOP so zero-trip
     * loops skip it and break/continue paths do not run it twice.
     */
    end_scope(node->line);

    /* The first entry and every continue go to the FORLOOP. */
    if (entry_jump >= 0) patch_jump(entry_jump);
    for (int i = 0; i < current->continue_count; i++) {
        patch_jump(current->continue_jumps[i]);
    }
    free(current->continue_jumps);

    int forloop_at = current_chunk()->count;
    if (!step) shorten_jumps(body_start, OP_JMP_FORLOOP, forloop_at);
    emit(ENCODE_AsBx(for_op, iter_reg, 0), node->line);
    int back = body_start - (forloop_at + 1);
    if (asbx_jump_fits(back, forloop_at)) {
        current_chunk()->code[forloop_at] = ENCODE_AsBx(for_op, iter_reg, back);
    }
    if (empty_jump >= 0) patch_asbx_jump(empty_jump);

    for (int i = 0; i < current->break_count; i++) {
        patch_jump(current->break_jumps[i]);
    }
    free(current->break_jumps);

    current->loop_start = outer_start;
    current->loop_scope_depth = outer_scope_depth;
    current->break_jumps = outer_breaks;
    current->break_count = outer_break_count;
    current->break_capacity = outer_break_cap;
    current->continue_forward = outer_continue_forward;
    current->continue_jumps = outer_continues;
    current->continue_count = outer_continue_count;
    current->continue_capacity = outer_continue_cap;
    current->hoisted_count = saved_hoisted;
}

static void compile_for_in(ASTNode *node) {
    bool outer_continue_forward = current->continue_forward;
    current->continue_forward = false;
    int outer_start = current->loop_start;
    int outer_scope_depth = current->loop_scope_depth;
    int *outer_breaks = current->break_jumps;
    int outer_break_count = current->break_count;
    int outer_break_cap = current->break_capacity;
    current->break_jumps = NULL;
    current->break_count = 0;
    current->break_capacity = 0;
    current->loop_scope_depth = current->scope_depth;

    begin_scope();

    int iterable_src = compile_node(node->as.for_in.iterable);
    /* Three registers side by side: the dict's count of added keys, the
       iterable and the position in it. */
    alloc_reg();
    int iterable_reg = alloc_reg();
    int iter_state = alloc_reg();
    /* Copy iterable into the slot just before iter_state */
    if (iterable_src != iterable_reg) {
        emit(ENCODE_ABC(OP_MOVE, iterable_reg, iterable_src, 0), node->line);
    }
    emit(ENCODE_ABC(OP_ITER_PREP, iter_state, iterable_reg, 0), node->line);

    int var_reg = alloc_reg();
    add_local(node->as.for_in.var, var_reg, false);

    /* ITER_NEXT stores a dict's value in the register after the loop
       variable even when the loop names only the key, so that register
       belongs to the loop either way. */
    int var2_reg = alloc_reg();
    if (node->as.for_in.has_var2) {
        add_local(node->as.for_in.var2, var2_reg, false);
    }

    current->loop_start = current_chunk()->count;

    /* ITER_NEXT takes the JMP after it when the iteration is over. C = 1
       when the loop names two variables, which over an array get the index
       and the item. */
    emit(ENCODE_ABC(OP_ITER_NEXT, var_reg, iter_state, node->as.for_in.has_var2 ? 1 : 0),
         node->line);
    int exit_jump = emit_jump(OP_JMP, node->line);

    compile_block(node->as.for_in.body);
    /* See compile_for_range(): body-scope cleanup belongs inside the loop. */
    end_scope(node->line);

    shorten_jumps(current->loop_start, OP_JMP, current->loop_start);
    int loop_offset = current_chunk()->count - current->loop_start + 1;
    emit(ENCODE_sBx(OP_LOOP, loop_offset), node->line);
    patch_jump(exit_jump);

    for (int i = 0; i < current->break_count; i++) {
        patch_jump(current->break_jumps[i]);
    }
    free(current->break_jumps);

    current->loop_start = outer_start;
    current->loop_scope_depth = outer_scope_depth;
    current->break_jumps = outer_breaks;
    current->break_count = outer_break_count;
    current->break_capacity = outer_break_cap;
    current->continue_forward = outer_continue_forward;
}

static void compile_return(ASTNode *node) {
    int count = node->as.return_stmt.values.count;
    if (count > UINT8_MAX) {
        error_node(node, "A function can return at most 255 values.");
        mg_diag_hint("Return an array or dict that holds the values instead.");
        return;
    }
    ASTNode **values = node->as.return_stmt.values.nodes;
    int first;
    if (count == 0) {
        first = alloc_reg();
    } else if (count == 1 && pending_defer_before(current->defer_count) < 0) {
        first = compile_node(values[0]);
    } else {
        /* The values go side by side into registers of their own. They are
           copies, so a deferred call that runs before the function returns
           cannot change them. */
        first = current->next_reg;
        for (int i = 0; i < count; i++) alloc_reg();
        if (first + count > MAX_REGISTERS) return;
        for (int i = 0; i < count; i++) {
            compile_node_to(values[i], first + i);
            current->next_reg = first + count;
        }
    }
    leave_scopes(-1, node->line, false);
    emit(ENCODE_ABC(OP_RETURN, first, count, 0), node->line);
}

/* ========================================================================
 * Enum members
 *
 * An enum's members are fixed where it is declared. A static access to one
 * (Color.Red, Color<"Red"> or Color["Red"], with or without ?) compiles to
 * the member's number, an unknown member is a compile error, and so is a
 * write to the enum. OP_SEALDICT makes the enum's dict read-only, so it
 * always agrees with the compiled numbers.
 * ======================================================================== */

/* The enum declaration that object names here, or NULL: an enum declaration
   created the innermost local or captured variable with that name. Enum
   bindings are constants, so they always hold their enum. */
static ASTNode *enum_named_by(ASTNode *object) {
    if (!object || object->type != NODE_IDENTIFIER || object->as.identifier.is_global) {
        return NULL;
    }
    Local *local = find_local_in_chain(current, &object->as.identifier.name);
    return local ? local->enum_decl : NULL;
}

/* The member's number, or -1. A repeated member keeps its last number, as
   it does in the dict. */
static int enum_member_number(ASTNode *decl, const char *name, int length) {
    for (int i = decl->as.enum_decl.variant_count - 1; i >= 0; i--) {
        Token *member = &decl->as.enum_decl.variants[i];
        if (member->length == length && memcmp(member->start, name, (size_t)length) == 0) {
            return i;
        }
    }
    return -1;
}

/* `at` and `length` mark the member in the source: its name, or the
   quoted key of Color["Name"]. */
static void report_unknown_enum_member(ASTNode *decl, Token *member, const char *at,
                                       int length) {
    Token *name = &decl->as.enum_decl.name;
    current->had_error = true;
    mg_diag_error(at, length, member->line,
                  "Enum '%.*s' has no member '%.*s'.", name->length, name->start,
                  member->length, member->start);
    mg_diag_label("not a member of %.*s", name->length, name->start);
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, member->start, member->length);
    for (int i = 0; i < decl->as.enum_decl.variant_count; i++) {
        Token *variant = &decl->as.enum_decl.variants[i];
        mg_suggest_offer(&suggestion, variant->start, variant->length);
    }
    if (suggestion.best) {
        mg_diag_hint("The closest member is '%.*s'.", suggestion.best_length, suggestion.best);
        mg_diag_replacement(suggestion.best, suggestion.best_length, member->length);
    } else {
        MgNameList names;
        mg_names_begin(&names);
        for (int i = 0; i < decl->as.enum_decl.variant_count; i++) {
            Token *variant = &decl->as.enum_decl.variants[i];
            mg_names_add(&names, variant->start, variant->length);
        }
        char hint[192];
        if (mg_names_hint(&names, "member", "members", hint, sizeof(hint))) {
            mg_diag_hint("%s", hint);
        }
    }
    mg_diag_related(name->start, name->length, name->line, "the enum is declared here");
}

static void report_enum_write(ASTNode *decl, Token *where) {
    Token *name = &decl->as.enum_decl.name;
    current->had_error = true;
    mg_diag_error(where->start, where->length, where->line,
                  "The members of enum '%.*s' cannot change.", name->length, name->start);
    mg_diag_hint("For values that change, use a dict, as in 'let colors = &< Red = 0 >'.");
}

/* If node is a static access to a member of a declared enum, replaces it by
   the member's number (or reports an unknown member) and returns true. */
static bool fold_enum_member(ASTNode *node) {
    ASTNode *access = node->type == NODE_TRY ? node->as.try_expr.expr : node;
    ASTNode *object;
    Token member;
    const char *at;
    int length;
    if (access->type == NODE_FIELD_GET) {
        object = access->as.field_get.object;
        member = access->as.field_get.name;
        at = member.start;
        length = member.length;
    } else if (access->type == NODE_INDEX && access->as.index_expr.index->type == NODE_STRING) {
        ASTNode *key = access->as.index_expr.index;
        object = access->as.index_expr.object;
        member = (Token){TOKEN_STRING, key->as.string.value, key->as.string.length, key->line};
        at = key->start;
        length = key->length;
    } else {
        return false;
    }
    ASTNode *decl = enum_named_by(object);
    if (!decl) return false;

    int number = enum_member_number(decl, member.start, member.length);
    if (number < 0) report_unknown_enum_member(decl, &member, at, length);
    if (node->type == NODE_TRY) {
        ast_free(access);
    } else if (access->type == NODE_FIELD_GET) {
        ast_free(object);
    } else {
        ast_free(object);
        ast_free(access->as.index_expr.index);
    }
    /* After an error the access becomes null, so it is reported once. */
    if (number < 0) {
        node->type = NODE_NULL;
    } else {
        node->type = NODE_NUMBER;
        node->as.number.value = (double)number;
    }
    return true;
}

/* Folds the static enum accesses in a statement's own expressions and
   reports writes to enums. It does not enter blocks or function bodies:
   their statements are resolved when they are compiled, with their own
   names in scope. */
static void resolve_enum_members(ASTNode *node) {
    if (!node) return;
    switch (node->type) {
        case NODE_FIELD_GET:
        case NODE_INDEX:
        case NODE_TRY:
            if (fold_enum_member(node)) break;
            if (node->type == NODE_FIELD_GET) {
                resolve_enum_members(node->as.field_get.object);
            } else if (node->type == NODE_INDEX) {
                resolve_enum_members(node->as.index_expr.object);
                resolve_enum_members(node->as.index_expr.index);
            } else {
                resolve_enum_members(node->as.try_expr.expr);
            }
            break;
        /* A compound assignment (x.f += v, x[k] += v) shares the target's
           receiver and index with the read on its right (see the parser), so
           that read is resolved only through the target. */
        case NODE_FIELD_SET: {
            ASTNode *decl = enum_named_by(node->as.field_set.object);
            if (decl) report_enum_write(decl, &node->as.field_set.name);
            resolve_enum_members(node->as.field_set.object);
            ASTNode *value = node->as.field_set.value;
            if (value && value->type == NODE_BINARY &&
                value->as.binary.left->type == NODE_FIELD_GET &&
                value->as.binary.left->as.field_get.object == node->as.field_set.object) {
                resolve_enum_members(value->as.binary.right);
            } else {
                resolve_enum_members(value);
            }
            break;
        }
        case NODE_ASSIGN: {
            ASTNode *target = node->as.assign.target;
            ASTNode *value = node->as.assign.value;
            if (target->type != NODE_INDEX) {
                resolve_enum_members(value);
                break;
            }
            ASTNode *decl = enum_named_by(target->as.index_expr.object);
            if (decl) report_enum_write(decl, &target->as.index_expr.object->as.identifier.name);
            resolve_enum_members(target->as.index_expr.object);
            resolve_enum_members(target->as.index_expr.index);
            if (value && value->type == NODE_BINARY &&
                value->as.binary.left->type == NODE_INDEX &&
                value->as.binary.left->as.index_expr.object == target->as.index_expr.object &&
                value->as.binary.left->as.index_expr.index == target->as.index_expr.index) {
                resolve_enum_members(value->as.binary.right);
            } else {
                resolve_enum_members(value);
            }
            break;
        }
        case NODE_UNARY:
            resolve_enum_members(node->as.unary.operand);
            break;
        case NODE_BINARY:
            resolve_enum_members(node->as.binary.left);
            resolve_enum_members(node->as.binary.right);
            break;
        case NODE_LOGICAL:
            resolve_enum_members(node->as.logical.left);
            resolve_enum_members(node->as.logical.right);
            break;
        case NODE_CALL:
            resolve_enum_members(node->as.call.callee);
            for (int i = 0; i < node->as.call.args.count; i++) {
                resolve_enum_members(node->as.call.args.nodes[i]);
            }
            break;
        case NODE_ARRAY_LITERAL:
            for (int i = 0; i < node->as.array_literal.items.count; i++) {
                resolve_enum_members(node->as.array_literal.items.nodes[i]);
            }
            break;
        case NODE_DICT_LITERAL:
            for (int i = 0; i < node->as.dict_literal.entries.count; i++) {
                resolve_enum_members(node->as.dict_literal.entries.pairs[i].key);
                resolve_enum_members(node->as.dict_literal.entries.pairs[i].value);
            }
            break;
        case NODE_STRUCT_LITERAL:
            for (int i = 0; i < node->as.struct_literal.fields.count; i++) {
                resolve_enum_members(node->as.struct_literal.fields.pairs[i].value);
            }
            break;
        case NODE_EXPRESSION_STMT:
            resolve_enum_members(node->as.expr_stmt.expr);
            break;
        case NODE_LET:
        case NODE_CONST:
            resolve_enum_members(node->as.var_decl.initializer);
            break;
        case NODE_VALUE_LIST:
            for (int i = 0; i < node->as.value_list.items.count; i++) {
                resolve_enum_members(node->as.value_list.items.nodes[i]);
            }
            break;
        case NODE_MULTI_ASSIGN:
            for (int i = 0; i < node->as.multi_assign.targets.count; i++) {
                ASTNode *target = node->as.multi_assign.targets.nodes[i];
                if (target->type == NODE_FIELD_GET) {
                    ASTNode *decl = enum_named_by(target->as.field_get.object);
                    if (decl) report_enum_write(decl, &target->as.field_get.name);
                    resolve_enum_members(target->as.field_get.object);
                } else if (target->type == NODE_INDEX) {
                    ASTNode *decl = enum_named_by(target->as.index_expr.object);
                    if (decl) {
                        report_enum_write(decl, &target->as.index_expr.object->as.identifier.name);
                    }
                    resolve_enum_members(target->as.index_expr.object);
                    resolve_enum_members(target->as.index_expr.index);
                }
            }
            resolve_enum_members(node->as.multi_assign.values);
            break;
        case NODE_IF:
            /* An elseif's condition is compiled with this statement. */
            for (; node && node->type == NODE_IF; node = node->as.if_stmt.else_branch) {
                resolve_enum_members(node->as.if_stmt.condition);
            }
            break;
        case NODE_LOOP:
            resolve_enum_members(node->as.loop_stmt.condition);
            break;
        case NODE_FOR_RANGE:
            resolve_enum_members(node->as.for_range.start);
            resolve_enum_members(node->as.for_range.end);
            resolve_enum_members(node->as.for_range.step);
            break;
        case NODE_FOR_IN:
            resolve_enum_members(node->as.for_in.iterable);
            break;
        case NODE_RETURN:
            for (int i = 0; i < node->as.return_stmt.values.count; i++) {
                resolve_enum_members(node->as.return_stmt.values.nodes[i]);
            }
            break;
        case NODE_DEFER:
            resolve_enum_members(node->as.defer_stmt.call);
            break;
        default:
            break;
    }
}

static void compile_block_to_value(ASTNode *block, int result_reg, int line) {
    if (!block || block->type != NODE_BLOCK || block->as.block.stmts.count == 0) {
        emit(ENCODE_ABC(OP_LOADNIL, result_reg, 0, 0), line);
        return;
    }

    int count = block->as.block.stmts.count;
    for (int i = 0; i < count - 1; i++) {
        compile_stmt(block->as.block.stmts.nodes[i]);
    }

    ASTNode *last = block->as.block.stmts.nodes[count - 1];
    ASTNode *expr = last->type == NODE_EXPRESSION_STMT ? last->as.expr_stmt.expr : NULL;
    /* An assignment is a statement: it runs, and the block's value is null. */
    if (expr && expr->type != NODE_ASSIGN && expr->type != NODE_FIELD_SET &&
        expr->type != NODE_MULTI_ASSIGN) {
        resolve_enum_members(expr);
        int value = compile_node(expr);
        if (value != result_reg) {
            emit(ENCODE_ABC(OP_MOVE, result_reg, value, 0), last->line);
        }
    } else {
        compile_stmt(last);
        emit(ENCODE_ABC(OP_LOADNIL, result_reg, 0, 0), line);
    }
}

static int compile_try_block(ASTNode *node) {
    int result_reg = alloc_reg();
    int err_reg = alloc_reg();
    emit(ENCODE_ABC(OP_LOADNIL, result_reg, 0, 0), node->line);
    emit(ENCODE_ABC(OP_LOADNIL, err_reg, 0, 0), node->line);

    ErrorHandler handler;
    begin_error_handler(&handler, err_reg);

    begin_scope();
    compile_block_to_value(node->as.try_block.body, result_reg, node->line);
    end_scope(node->line);

    emit(ENCODE_ABC(OP_LOADNIL, err_reg, 0, 0), node->line);
    int done_jump = emit_jump(OP_JMP, node->line);

    end_error_handler(&handler, node->line);
    emit(ENCODE_ABC(OP_LOADNIL, result_reg, 0, 0), node->line);

    patch_jump(done_jump);
    return result_reg;
}

static void compile_try_catch(ASTNode *node) {
    int err_reg = alloc_reg();

    ErrorHandler handler;
    begin_error_handler(&handler, err_reg);

    begin_scope();
    compile_block(node->as.try_catch.body);
    end_scope(node->line);

    int done_jump = emit_jump(OP_JMP, node->line);

    end_error_handler(&handler, node->line);

    begin_scope();
    Local *caught = add_local(node->as.try_catch.err_name, err_reg, true);
    if (caught) caught->declared_as = "the caught error";
    compile_block(node->as.try_catch.catch_body);
    end_scope(node->line);

    patch_jump(done_jump);
}

/* Whether a `?` in an expression can send its error out of it. One inside a
   function or a try of its own does not. */
static bool has_failing_try(ASTNode *node) {
    if (!node) return false;
    switch (node->type) {
        case NODE_TRY:
            return true;
        case NODE_UNARY:
            return has_failing_try(node->as.unary.operand);
        case NODE_BINARY:
            return has_failing_try(node->as.binary.left) ||
                   has_failing_try(node->as.binary.right);
        case NODE_LOGICAL:
            return has_failing_try(node->as.logical.left) ||
                   has_failing_try(node->as.logical.right);
        case NODE_CALL:
            for (int i = 0; i < node->as.call.args.count; i++) {
                if (has_failing_try(node->as.call.args.nodes[i])) return true;
            }
            return has_failing_try(node->as.call.callee);
        case NODE_INDEX:
            return has_failing_try(node->as.index_expr.object) ||
                   has_failing_try(node->as.index_expr.index);
        case NODE_FIELD_GET:
            return has_failing_try(node->as.field_get.object);
        case NODE_ARRAY_LITERAL:
            for (int i = 0; i < node->as.array_literal.items.count; i++) {
                if (has_failing_try(node->as.array_literal.items.nodes[i])) return true;
            }
            return false;
        case NODE_DICT_LITERAL:
            for (int i = 0; i < node->as.dict_literal.entries.count; i++) {
                if (has_failing_try(node->as.dict_literal.entries.pairs[i].value)) return true;
            }
            return false;
        case NODE_STRUCT_LITERAL:
            for (int i = 0; i < node->as.struct_literal.fields.count; i++) {
                if (has_failing_try(node->as.struct_literal.fields.pairs[i].value)) return true;
            }
            return false;
        default:
            return false;
    }
}

static void compile_defer(ASTNode *node) {
    /* Store the deferred call expression for emission at scope exit */
    if (current->defer_count >= current->defer_capacity) {
        current->defer_capacity = current->defer_capacity < 8 ? 8 : current->defer_capacity * 2;
        current->defers = mg_xrealloc(current->defers,
            sizeof(DeferEntry) * current->defer_capacity);
    }
    current->defers[current->defer_count++] = (DeferEntry){
        node->as.defer_stmt.call,
        current->scope_depth,
        current->local_count,
        has_failing_try(node->as.defer_stmt.call)
    };
}

static void compile_fn_decl(ASTNode *node) {
    int fn_binding_reg = -1;

    if (!node->as.fn_decl.is_method && node->as.fn_decl.name.length > 0) {
        /* Bind the name before the body so the function can call itself.
           Top-level functions are constants. */
        fn_binding_reg = alloc_reg();
        Local *binding = add_local(node->as.fn_decl.name, fn_binding_reg,
                                   current->scope_depth == 0);
        if (binding) binding->declared_as = "a function";
        emit(ENCODE_ABC(OP_LOADNIL, fn_binding_reg, 0, 0), node->line);
    }

    int fn_reg = compile_function(node, node->as.fn_decl.is_method ? FUNC_METHOD : FUNC_FUNCTION);

    if (node->as.fn_decl.is_method) {
        /* Method: store in the struct's method table. */
        int struct_k = identifier_constant(current->vm, &node->as.fn_decl.method_struct);
        int struct_reg = alloc_reg();
        int local = resolve_local(current, &node->as.fn_decl.method_struct);
        if (local != -1) {
            emit(ENCODE_ABC(OP_MOVE, struct_reg, local, 0), node->line);
        } else {
            int upval = resolve_upvalue(current, &node->as.fn_decl.method_struct);
            if (upval != -1) {
                emit(ENCODE_ABC(OP_GETUPVAL, struct_reg, upval, 0), node->line);
            } else {
                emit(ENCODE_ABx(OP_GETGLOBAL, struct_reg, struct_k), node->line);
            }
        }

        int method_k = identifier_constant(current->vm, &node->as.fn_decl.name);
        emit_setfield_k(struct_reg, method_k, fn_reg, node->line);
        free_temp(struct_reg);
        free_temp(fn_reg);
    } else if (node->as.fn_decl.name.length > 0) {
        if (fn_reg != fn_binding_reg) {
            emit(ENCODE_ABC(OP_MOVE, fn_binding_reg, fn_reg, 0), node->line);
        }
        current->next_reg = fn_binding_reg + 1;
    }

    if (!node->as.fn_decl.is_method && node->as.fn_decl.name.length > 0 &&
        current->scope_depth == 0) {
        register_inline_candidate(node, fn_binding_reg);
    }
}

static void compile_struct_decl(ASTNode *node) {
    int name_k = identifier_constant(current->vm, &node->as.struct_decl.name);
    int dest = alloc_reg();
    Local *binding = add_local(node->as.struct_decl.name, dest, true);
    if (binding) binding->declared_as = "a struct";

    /* OP_NEWSTRUCT A Bx: R[A] = new struct named K[Bx] */
    emit(ENCODE_ABx(OP_NEWSTRUCT, dest, name_k), node->line);

    /* Data words: the field count in the opcode byte, then each field
       name's constant index in Bx, so any constant index fits. */
    int field_count = node->as.struct_decl.field_count;
    if (field_count > UINT8_MAX) {
        error_at(&node->as.struct_decl.name, "A struct can have at most 255 fields.");
        field_count = 0;
    }
    emit(ENCODE_ABC(field_count, 0, 0, 0), node->line);

    /* Emit field name constant indices */
    for (int i = 0; i < field_count; i++) {
        int field_k = identifier_constant(current->vm, &node->as.struct_decl.fields[i].name);
        emit(ENCODE_ABx(0, 0, field_k), node->line);
    }
}

static void compile_enum_decl(ASTNode *node) {
    /* An enum is a read-only dict of 0-based ordinals:
       Status = &< Ok = 0, Error = 1 >. Uses of its members compile to the
       numbers (see resolve_enum_members). */
    int dest = alloc_reg();
    Local *local = add_local(node->as.enum_decl.name, dest, true);
    if (local) local->enum_decl = node;
    int count = node->as.enum_decl.variant_count;
    emit(ENCODE_ABC(OP_NEWDICT, dest, count < 255 ? count : 255, 0), node->line);

    for (int i = 0; i < node->as.enum_decl.variant_count; i++) {
        /* Key: variant name as string in a register */
        int vk = string_constant(current->vm,
            node->as.enum_decl.variants[i].start,
            node->as.enum_decl.variants[i].length);
        int key_reg = alloc_reg();
        emit(ENCODE_ABx(OP_LOADK, key_reg, vk), node->line);

        /* Value: integer index */
        int val_reg = alloc_reg();
        int ik = make_constant(NUMBER_VAL((double)i));
        emit(ENCODE_ABx(OP_LOADK, val_reg, ik), node->line);

        emit(ENCODE_ABC(OP_SETINDEX, dest, key_reg, val_reg), node->line);
        free_temp(val_reg);
        free_temp(key_reg);
    }
    emit(ENCODE_ABC(OP_SEALDICT, dest, 0, 0), node->line);
}

/* What came of looking for a module: MODULE_FOUND, or what went wrong. */
typedef enum {
    MODULE_FOUND,
    MODULE_PATH_TOO_LONG,
    MODULE_IS_HEADER,       /* a C header in a sandbox */
    MODULE_NO_SOURCE,       /* from the host's resolver */
    MODULE_BAD_NAME,        /* from the host's resolver */
    MODULE_MISSING,
    MODULE_NOT_OPENED,
    MODULE_NOT_READ,
    MODULE_NO_MEMORY
} ModuleSearch;

/* A module the type checker read, kept for the import statement, so that the
   host's resolver is asked once for each import. */
typedef struct ReadModule {
    struct ReadModule *next;
    char *importer;
    char *path;              /* as the import writes it */
    char *name;
    char *source;
} ReadModule;

static MG_THREAD_LOCAL ReadModule *read_modules = NULL;

static char *copy_text(const char *text) {
    size_t size = strlen(text) + 1;
    char *copy = (char *)mg_xmalloc(size);
    memcpy(copy, text, size);
    return copy;
}

/* The import's path as text, without its quotes. */
static bool import_path_text(const Token *path, char *out, size_t size) {
    int length = path->length - 2;
    if (length < 0 || (size_t)length >= size) return false;
    memcpy(out, path->start + 1, (size_t)length);
    out[length] = '\0';
    return true;
}

/* Finds the module `path` names for the file `importer` and reads it. Sets
   *source, which the caller frees, and the module's name in `resolved`. */
static ModuleSearch find_module(VM *vm, const char *importer, const Token *path, char *resolved,
                                size_t resolved_size, char **source) {
    char text[1024];
    if (!import_path_text(path, text, sizeof(text))) return MODULE_PATH_TOO_LONG;
    size_t length = strlen(text);
    if (vm_is_sandboxed(vm) && length >= 2 && strcmp(text + length - 2, ".h") == 0) {
        return MODULE_IS_HEADER;
    }

    if (vm->module_resolver) {
        free(vm->provided_module_name);
        free(vm->provided_module_source);
        vm->provided_module_name = NULL;
        vm->provided_module_source = NULL;
        bool found = vm->module_resolver(vm, importer, text, vm->module_resolver_userdata);
        char *name = vm->provided_module_name;
        char *provided = vm->provided_module_source;
        vm->provided_module_name = NULL;
        vm->provided_module_source = NULL;
        ModuleSearch result = MODULE_FOUND;
        if (found && (!name || !provided)) {
            result = MODULE_NO_SOURCE;
        } else if (found && (name[0] == '\0' || strlen(name) >= resolved_size)) {
            result = MODULE_BAD_NAME;
        } else if (found) {
            memcpy(resolved, name, strlen(name) + 1);
            *source = provided;
            provided = NULL;
        }
        free(name);
        free(provided);
        if (found) return result;
    }

    /* Relative imports look next to the importing file first. */
    if (!vm_resolve_module_path(vm, importer, text, true, resolved, resolved_size)) {
        return MODULE_MISSING;
    }
    FILE *f = mg_fopen(resolved, "rb");
    if (!f) return MODULE_NOT_OPENED;
    long size = fseek(f, 0L, SEEK_END) == 0 ? ftell(f) : -1;
    if (size < 0) {
        fclose(f);
        return MODULE_NOT_READ;
    }
    rewind(f);
    char *read = (char *)malloc((size_t)size + 1);
    if (!read) {
        fclose(f);
        return MODULE_NO_MEMORY;
    }
    size_t count = fread(read, 1, (size_t)size, f);
    fclose(f);
    if (count != (size_t)size) {
        free(read);
        return MODULE_NOT_READ;
    }
    read[size] = '\0';
    *source = read;
    mg_full_path(resolved, resolved_size);
    return MODULE_FOUND;
}

char *mg_read_module(VM *vm, const char *importer, const Token *path, char *name,
                     size_t name_size) {
    char *source = NULL;
    if (find_module(vm, importer, path, name, name_size, &source) != MODULE_FOUND) return NULL;
    char text[1024];
    import_path_text(path, text, sizeof(text));
    ReadModule *module = (ReadModule *)mg_xmalloc(sizeof(ReadModule));
    *module = (ReadModule){read_modules, copy_text(importer), copy_text(text), copy_text(name),
                           copy_text(source)};
    read_modules = module;
    return source;
}

static void free_read_module(ReadModule *module) {
    free(module->importer);
    free(module->path);
    free(module->name);
    free(module->source);
    free(module);
}

/* Takes the module that the type checker read for this import. */
static bool take_read_module(const char *importer, const Token *path, char *resolved,
                             size_t resolved_size, char **source) {
    char text[1024];
    if (!read_modules || !import_path_text(path, text, sizeof(text))) return false;
    for (ReadModule **link = &read_modules; *link; link = &(*link)->next) {
        ReadModule *module = *link;
        if (strcmp(module->path, text) != 0 || strcmp(module->importer, importer) != 0 ||
            strlen(module->name) >= resolved_size) {
            continue;
        }
        *link = module->next;
        memcpy(resolved, module->name, strlen(module->name) + 1);
        *source = module->source;
        module->source = NULL;
        free_read_module(module);
        return true;
    }
    return false;
}

void mg_forget_read_modules(void) {
    while (read_modules) {
        ReadModule *module = read_modules;
        read_modules = module->next;
        free_read_module(module);
    }
}

static bool read_import_file(Token *path, char *resolved_path, int resolved_capacity,
                             char **source_out) {
    VM *vm = current->vm;
    ObjString *source_name = current->function->source_name;
    const char *importer = source_name ? source_name->chars : "";
    size_t size = (size_t)resolved_capacity;
    if (take_read_module(importer, path, resolved_path, size, source_out)) return true;
    switch (find_module(vm, importer, path, resolved_path, size, source_out)) {
        case MODULE_FOUND:
            return true;
        case MODULE_PATH_TOO_LONG:
            error_at(path, "This module path is longer than 1023 bytes.");
            break;
        case MODULE_IS_HEADER:
            error_at(path, "A sandboxed script cannot import C headers.");
            break;
        case MODULE_NO_SOURCE:
            error_at(path, "The host's module resolver found the module but gave no "
                           "source.");
            break;
        case MODULE_BAD_NAME:
            error_at(path, "The host's module resolver gave an empty or too long "
                           "name.");
            break;
        case MODULE_MISSING: {
            char message[1200];
            snprintf(message, sizeof(message), "Cannot find the module %.*s.", path->length,
                     path->start);
            error_at(path, message);
            mg_diag_label("not found");
            if (vm_is_sandboxed(vm)) {
                mg_diag_hint("In a sandbox, modules come only from the host's module paths, and a "
                             "path cannot be absolute or use '..'.");
            } else {
                mg_diag_hint("Modules are looked up next to this file, then in the module paths, "
                             "then in the working directory.");
            }
            break;
        }
        case MODULE_NOT_OPENED:
            error_at(path, "Cannot open the module file.");
            mg_diag_label("found at %s", resolved_path);
            break;
        case MODULE_NOT_READ:
            error_at(path, "Cannot read the module file.");
            break;
        case MODULE_NO_MEMORY:
            error_at(path, "Out of memory reading the module file.");
            break;
    }
    return false;
}

/* The error for an import whose module did not compile. The module's own
   errors are reported first; this one points at the import and links the
   first of them, so an editor showing only this file still says why. */
static void module_error(Token *path, int errors_before) {
    current->had_error = true;
    int errors = mg_diag_count() - errors_before;
    if (errors <= 0) {
        mg_diag_error(path->start, path->length, path->line,
                      "Cannot import %.*s: it does not compile.", path->length,
                      path->start);
        return;
    }
    mg_diag_error(path->start, path->length, path->line,
                  "Cannot import %.*s: it has %d error%s.", path->length, path->start,
                  errors, errors == 1 ? "" : "s");
    mg_diag_related_from(errors_before);
}

static int reserve_import_alias(Token *alias, bool *is_global) {
    *is_global = false;

    int reg = alloc_reg();
    emit(ENCODE_ABC(OP_LOADNIL, reg, 0, 0), alias->line);
    Local *binding = add_local(*alias, reg, true);
    if (binding) binding->declared_as = "an imported module";
    return reg;
}

static void bind_import_alias(Token *alias, bool is_global, int alias_reg,
                              int value_reg, int line) {
    if (is_global) {
        int alias_k = identifier_constant(current->vm, alias);
        emit(ENCODE_ABx(OP_SETGLOBAL, value_reg, alias_k), line);
    } else if (alias_reg != value_reg) {
        emit(ENCODE_ABC(OP_MOVE, alias_reg, value_reg, 0), line);
    }
}

/* An import without `as` is named after the file: "a/b.mg" is b. */
static MG_NOINLINE bool name_import_after_file(Token *path, Token *alias) {
    const char *start = path->start + 1;
    const char *end = path->start + path->length - 1;
    for (const char *p = start; p < end; p++) {
        if (*p == '/') start = p + 1;
    }
    const char *dot = end;
    for (const char *p = start; p < end; p++) {
        if (*p == '.') dot = p;
    }
    int length = (int)(dot - start);
    char *name = (char *)mg_xmalloc((size_t)length + 1);
    memcpy(name, start, (size_t)length);
    name[length] = '\0';
    if (!compiler_own_string(name)) {
        free(name);
        error_at(path, "Out of memory creating import alias.");
        return false;
    }
    *alias = (Token){TOKEN_IDENTIFIER, name, length, path->line};
    return true;
}

/* Whether two source names are the same file. An imported file has its full
   path; the main script has the name the host gave it. */
static bool same_source(const char *name, const char *resolved) {
    if (strcmp(name, resolved) == 0) return true;
    char full[4096];
    size_t length = strlen(name);
    if (length >= sizeof(full)) return false;
    memcpy(full, name, length + 1);
    mg_full_path(full, sizeof(full));
    return strcmp(full, resolved) == 0;
}

/* Importing a file that is still being compiled would never end, and each
   import inside an import takes C stack. Reports either and returns false. */
static MG_NOINLINE bool import_can_nest(Token *path, const char *resolved) {
    const char *chain[4];    /* the importing file, the one importing it, ... */
    int between = 0;
    int depth = 0;
    const MgDiagSource *first = NULL;
    for (const MgDiagSource *file = mg_diag_innermost(); file; file = file->outer) {
        if (!first) {
            if (between < 4) chain[between] = file->file;
            if (same_source(file->file, resolved)) first = file;
            else between++;
        }
        depth++;
    }
    if (first) {
        if (between == 0) {
            error_at(path, "This file imports itself.");
            mg_diag_hint("Remove the import. A file can use its own names directly.");
            return false;
        }
        error_at(path, "These imports go in a circle.");
        char text[1024];
        int used = snprintf(text, sizeof(text), "%s", mg_display_path(chain[between < 4 ? between : 3]));
        if (between < 4) {
            for (int i = between - 1; i >= -1 && used > 0 && used < (int)sizeof(text); i--) {
                used += snprintf(text + used, sizeof(text) - (size_t)used, "%simports %s",
                                 i == between - 1 ? " " : ", which ",
                                 mg_display_path(i >= 0 ? chain[i] : resolved));
            }
            for (char *p = text; *p; p++) {
                if (*p == '\\') *p = '/';
            }
            mg_diag_label("%s", text);
        } else {
            mg_diag_label("leads back here through %d files", between);
        }
        mg_diag_hint("Move what the files share into another file that they all import.");
        return false;
    }
    if (depth > MG_MAX_NESTING) {
        char message[96];
        snprintf(message, sizeof(message), "Imports are nested more than %d files deep.",
                 MG_MAX_NESTING);
        error_at(path, message);
        return false;
    }
    return true;
}

/* Finds and reads the file of an import. Returns its full path, which the
   compiler owns, or NULL after reporting an error. */
static MG_NOINLINE char *find_import(Token *path, char **source) {
    char resolved[4096];
    if (!read_import_file(path, resolved, (int)sizeof(resolved), source)) return NULL;
    if (!import_can_nest(path, resolved)) {
        free(*source);
        return NULL;
    }
    size_t length = strlen(resolved);
    char *copy = (char *)mg_xmalloc(length + 1);
    memcpy(copy, resolved, length + 1);
    if (!compiler_own_string(copy)) {
        free(copy);
        free(*source);
        error_at(path, "Out of memory importing a module.");
        return NULL;
    }
    return copy;
}

/* import "path" [as alias]
   Compiles the module now, and loads or caches the dict it returns at run
   time. */
static MG_NOINLINE void compile_import(ASTNode *node) {
    int saved_reg = current->next_reg;
    Token *path = &node->as.import_stmt.path;
    Token alias_token;
    if (node->as.import_stmt.has_alias) {
        alias_token = node->as.import_stmt.alias;
    } else if (!name_import_after_file(path, &alias_token)) {
        return;
    }
    Token *alias = &alias_token;
    bool alias_is_global = false;
    int alias_reg = reserve_import_alias(alias, &alias_is_global);

    char *source = NULL;
    char *resolved_path = find_import(path, &source);
    if (!resolved_path) return;

    int cache_k = string_constant(current->vm, "@modules", 8);
    int cache_reg = alloc_reg();
    emit(ENCODE_ABx(OP_GETGLOBAL, cache_reg, cache_k), node->line);

    int path_k = string_constant(current->vm, resolved_path, (int)strlen(resolved_path));
    int path_reg = alloc_reg();
    emit(ENCODE_ABx(OP_LOADK, path_reg, path_k), node->line);

    int result_reg = alloc_reg();
    emit(ENCODE_ABC(OP_GETINDEX, result_reg, cache_reg, path_reg), node->line);
    int cache_miss_jump = emit_test_jump(result_reg, node->line);
    int cache_hit_done_jump = emit_jump(OP_JMP, node->line);
    patch_test_jump(cache_miss_jump);

    int len = (int)strlen(resolved_path);
    bool is_header = (len > 2 && resolved_path[len - 2] == '.' && resolved_path[len - 1] == 'h');

    if (is_header) {
        emit(ENCODE_ABC(OP_NEWDICT, result_reg, 0, 0), node->line);

        char *p = source;
        while (*p) {
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
            if (!*p) break;
            if (strncmp(p, "double ", 7) == 0) {
                p += 7;
                while (*p == ' ') p++;
                char *name_start = p;
                while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') p++;
                int name_len = p - name_start;
                if (name_len > 0) {
                    while (*p == ' ') p++;
                    if (*p == '(') {
                        p++;
                        int arity = 0;
                        while (*p && *p != ')') {
                            if (strncmp(p, "double", 6) == 0) {
                                arity++;
                                p += 6;
                            } else {
                                p++;
                            }
                        }
                        /* Call __ffi_bind */
                        int bind_k = string_constant(current->vm, "__ffi_bind", 10);
                        int bind_reg = alloc_reg();
                        emit(ENCODE_ABx(OP_GETGLOBAL, bind_reg, bind_k), node->line);

                        int name_k = string_constant(current->vm, name_start, name_len);
                        int arg1_reg = alloc_reg();
                        emit(ENCODE_ABx(OP_LOADK, arg1_reg, name_k), node->line);

                        int arity_k = make_constant(NUMBER_VAL(arity));
                        int arg2_reg = alloc_reg();
                        emit(ENCODE_ABx(OP_LOADK, arg2_reg, arity_k), node->line);

                        /* __ffi_bind is native arity 2 */
                        emit(ENCODE_ABC(OP_CALL, bind_reg, 2, 2), node->line);

                        /* bind_reg now holds the OBJ_FFI. Add to the module export dict. */
                        int name_reg_dyn = alloc_reg();
                        emit(ENCODE_ABx(OP_LOADK, name_reg_dyn, name_k), node->line);
                        emit(ENCODE_ABC(OP_SETINDEX, result_reg, name_reg_dyn, bind_reg), node->line);
                    }
                }
            } else {
                while (*p && *p != '\n') p++;
            }
        }
        emit(ENCODE_ABC(OP_SETINDEX, cache_reg, path_reg, result_reg), node->line);
        patch_jump(cache_hit_done_jump);
        bind_import_alias(alias, alias_is_global, alias_reg, result_reg, node->line);
        current->next_reg = alias_is_global ? saved_reg : alias_reg + 1;
        free(source);
        return;
    }

    /* Parse and compile the module into an ObjFunction. Its errors
       point into its own source. */
    MgDiagSource module_source;
    int errors_before = mg_diag_count();
    mg_diag_begin(&module_source, source, resolved_path);
    bool mod_error = false;
    ASTNode *mod_ast = parse(source, &mod_error);
    ObjFunction *mod_fn = NULL;
    if (!mod_error && mg_typecheck_file(current->vm, mod_ast, resolved_path)) {
        optimize_ast(mod_ast);
        Compiler *saved_compiler = current;
        ASTNode *saved_focus = focus_node;
        current = NULL;
        focus_node = NULL;
        mod_fn = compile_with_options(saved_compiler->vm, mod_ast, true,
                                      resolved_path, (int)strlen(resolved_path));
        current = saved_compiler;
        focus_node = saved_focus;
    }
    mg_diag_end(&module_source);
    ast_free(mod_ast);
    free(source);
    if (!mod_fn) {
        module_error(path, errors_before);
        return;
    }

    /* Emit: create closure from the compiled module function */
    int mod_k = make_constant(OBJ_VAL(mod_fn));
    int closure_reg = alloc_reg();
    emit(ENCODE_ABx(OP_CLOSURE, closure_reg, mod_k), node->line);

    /* Emit: call the module closure (no args, 1 result) */
    emit(ENCODE_ABC(OP_MOVE, result_reg, closure_reg, 0), node->line);
    emit(ENCODE_ABC(OP_CALL, result_reg, 0, 2), node->line);
    emit(ENCODE_ABC(OP_SETINDEX, cache_reg, path_reg, result_reg), node->line);

    patch_jump(cache_hit_done_jump);
    bind_import_alias(alias, alias_is_global, alias_reg, result_reg, node->line);
    current->next_reg = alias_is_global ? saved_reg : alias_reg + 1;
}

/* ========================================================================
 * compile_stmt / compile_block / compile entry point
 * ======================================================================== */
static void compile_stmt_body(ASTNode *node);

/* The name number `i` that `export <declaration>` exports, or NULL. A method
   has none: it belongs to its struct. */
static Token *exported_name(ASTNode *declaration, int i) {
    switch (declaration->type) {
        case NODE_LET:
        case NODE_CONST:
            if (i >= declaration->as.var_decl.name_count) return NULL;
            return i == 0 ? &declaration->as.var_decl.name
                          : &declaration->as.var_decl.extra_names[i - 1];
        case NODE_FN_DECL:
            return i == 0 && !declaration->as.fn_decl.is_method ? &declaration->as.fn_decl.name
                                                                : NULL;
        case NODE_STRUCT_DECL:
            return i == 0 ? &declaration->as.struct_decl.name : NULL;
        case NODE_ENUM_DECL:
            return i == 0 ? &declaration->as.enum_decl.name : NULL;
        default:
            return NULL;
    }
}

static void compile_stmt(ASTNode *node) {
    ASTNode *saved_focus = focus_node;
    if (node->start) focus_node = node;
    compile_stmt_body(node);
    focus_node = saved_focus;
}

/* Whether a statement declares a name, which keeps its register. */
static bool is_declaration(ASTNode *node) {
    switch (node->type) {
        case NODE_LET:
        case NODE_CONST:
        case NODE_FN_DECL:
        case NODE_STRUCT_DECL:
        case NODE_ENUM_DECL:
        case NODE_IMPORT:
        case NODE_EXPORT:
            return true;
        default:
            return false;
    }
}

static void compile_stmt_body(ASTNode *node) {
    int saved_reg = current->next_reg;
    resolve_enum_members(node);

    switch (node->type) {
        case NODE_EXPRESSION_STMT:
            /* If the inner expression is an assignment or field_set, compile as statement */
            if (node->as.expr_stmt.expr->type == NODE_ASSIGN) {
                compile_assign(node->as.expr_stmt.expr);
            } else if (node->as.expr_stmt.expr->type == NODE_FIELD_SET) {
                compile_field_set(node->as.expr_stmt.expr);
            } else if (node->as.expr_stmt.expr->type == NODE_MULTI_ASSIGN) {
                compile_multi_assign(node->as.expr_stmt.expr);
            } else if (node->as.expr_stmt.expr->type == NODE_CALL) {
                compile_call_with_expected(node->as.expr_stmt.expr, 0);
            } else {
                compile_node(node->as.expr_stmt.expr);
            }
            break;
        case NODE_LET:
        case NODE_CONST:
            compile_var_decl(node);
            if (node->as.var_decl.is_global) {
                current->next_reg = saved_reg;
            }
            break;
        case NODE_ASSIGN:
            compile_assign(node);
            break;
        case NODE_FIELD_SET:
            compile_field_set(node);
            break;
        case NODE_IF:
            compile_if(node);
            break;
        case NODE_LOOP:
            compile_loop(node);
            break;
        case NODE_FOR_RANGE:
            compile_for_range(node);
            break;
        case NODE_FOR_IN:
            compile_for_in(node);
            break;
        case NODE_RETURN:
            compile_return(node);
            break;
        case NODE_TRY_CATCH:
            compile_try_catch(node);
            break;
        case NODE_DEFER:
            compile_defer(node);
            break;
        case NODE_FN_DECL:
            compile_fn_decl(node);
            break;
        case NODE_STRUCT_DECL:
            compile_struct_decl(node);
            break;
        case NODE_ENUM_DECL:
            compile_enum_decl(node);
            break;
        case NODE_BREAK:
            if (current->loop_start == -1) {
                error_node(node, "'break' only works inside a loop.");
                if (current->enclosing && current->enclosing->loop_start != -1) {
                    mg_diag_hint("'break' cannot leave a function. Return from it, and break "
                                 "after the call.");
                }
            } else {
                leave_scopes(current->loop_scope_depth, node->line, false);
                int jump = emit_jump(OP_JMP, node->line);
                add_break_jump(jump);
            }
            break;
        case NODE_CONTINUE:
            if (current->loop_start == -1) {
                error_node(node, "'continue' only works inside a loop.");
                if (current->enclosing && current->enclosing->loop_start != -1) {
                    mg_diag_hint("'continue' cannot leave a function. Return from it "
                                 "instead.");
                }
            } else if (current->continue_forward) {
                leave_scopes(current->loop_scope_depth, node->line, false);
                add_continue_jump(emit_jump(OP_JMP, node->line));
            } else {
                leave_scopes(current->loop_scope_depth, node->line, false);
                int loop_offset = current_chunk()->count - current->loop_start + 1;
                emit(ENCODE_sBx(OP_LOOP, loop_offset), node->line);
            }
            break;
        case NODE_BLOCK:
            begin_scope();
            compile_block(node);
            end_scope(node->line);
            break;
        case NODE_IMPORT:
            compile_import(node);
            break;
        case NODE_EXPORT: {
            /* export <declaration>
               Module chunks keep exports in a hidden register and return it. */
            if (current->module_exports_reg < 0) {
                error_node(node, "'export' only works in a file that another file imports.");
                mg_diag_hint("Remove it. Nothing imports the main script.");
                break;
            }

            ASTNode *decl = node->as.export_stmt.declaration;
            compile_stmt(decl);
            int declared_next = current->next_reg;

            for (int i = 0;; i++) {
                Token *name = exported_name(decl, i);
                if (!name) break;
                int val_reg = resolve_local(current, name);
                int val_k = identifier_constant(current->vm, name);
                if (val_reg == -1) {
                    int upval = resolve_upvalue(current, name);
                    val_reg = alloc_reg();
                    if (upval != -1) {
                        emit(ENCODE_ABC(OP_GETUPVAL, val_reg, upval, 0), node->line);
                    } else {
                        emit(ENCODE_ABx(OP_GETGLOBAL, val_reg, val_k), node->line);
                    }
                }
                int name_reg = alloc_reg();
                emit(ENCODE_ABx(OP_LOADK, name_reg, val_k), node->line);
                emit(ENCODE_ABC(OP_SETINDEX, current->module_exports_reg, name_reg, val_reg), node->line);
                current->next_reg = declared_next;
            }
            current->next_reg = declared_next;
            break;
        }
        case NODE_EXTERN_DECL:
            add_global(node->as.extern_decl.name);
            break;
        case NODE_DIRECTIVE:
        case NODE_TYPE_ALIAS:
            /* Static/tooling-only nodes do not emit bytecode. */
            break;
        default:
            /* Try as expression */
            compile_node(node);
            break;
    }

    /* A statement's temporaries are free again when it ends. */
    if (!is_declaration(node)) current->next_reg = saved_reg;
}

static void compile_block(ASTNode *node) {
    for (int i = 0; i < node->as.block.stmts.count; i++) {
        ASTNode *stmt = node->as.block.stmts.nodes[i];
        compile_stmt(stmt);
        /* Statements after return, break or continue can never run */
        if (stmt->type == NODE_RETURN || stmt->type == NODE_BREAK || stmt->type == NODE_CONTINUE) {
            break;
        }
    }
}

/* Starts compiling the top-level code of a file. */
static Compiler *begin_script(VM *vm, ASTNode *ast, const char *name, int name_len) {
    Token script_name;
    if (name && name_len > 0) {
        script_name = (Token){TOKEN_IDENTIFIER, name, name_len, 0};
    } else {
        script_name = (Token){TOKEN_IDENTIFIER, "<script>", 8, 0};
    }
    Compiler *compiler = new_compiler(vm, FUNC_SCRIPT, &script_name);

    /* Known globals: the built-ins and whatever the VM already defines, such
       as host natives */
    register_builtins();
    register_vm_globals();

    /* Collect the file's struct declarations for typed field access. */
    if (ast && ast->type == NODE_BLOCK && ast->as.block.stmts.count > 0) {
        compiler->struct_decls = (ASTNode **)mg_xmalloc(sizeof(ASTNode *) *
                                                        (size_t)ast->as.block.stmts.count);
        for (int i = 0; i < ast->as.block.stmts.count; i++) {
            ASTNode *stmt = ast->as.block.stmts.nodes[i];
            if (stmt->type == NODE_EXPORT) stmt = stmt->as.export_stmt.declaration;
            if (stmt && stmt->type == NODE_STRUCT_DECL) {
                compiler->struct_decls[compiler->struct_decl_count++] = stmt;
            }
        }
    }
    return compiler;
}

/* Ends it. Returns the finished function, or NULL after an error. */
static ObjFunction *end_script(Compiler *compiler) {
    ObjFunction *fn = compiler->function;
    fn->reg_count = compiler->max_reg;  /* actual register count for stack sizing */
    current = compiler->enclosing;
    release_compiler_globals(compiler);
    vm_unroot_value(compiler->vm, compiler->function_root);
    bool had_error = compiler->had_error;
    free_compiler(compiler);
    return had_error ? NULL : fn;
}

static ObjFunction *compile_with_options(VM *vm, ASTNode *ast,
                                         bool module_mode,
                                         const char *name,
                                         int name_len) {
    Compiler *compiler = begin_script(vm, ast, name, name_len);
    compiler->module_mode = module_mode;

    if (module_mode) {
        Token exports_token = {TOKEN_IDENTIFIER, "", 0, 0};
        compiler->module_exports_reg = alloc_reg();
        add_local(exports_token, compiler->module_exports_reg, true);
        emit(ENCODE_ABC(OP_NEWDICT, compiler->module_exports_reg, 0, 0), 0);
    }

    /* Compile top-level block */
    compile_block(ast);
    if (compiler->defer_count > 0) leave_scopes(-1, 0, false);

    if (module_mode) {
        emit(ENCODE_ABC(OP_RETURN, compiler->module_exports_reg, 1, 0), 0);
    } else {
        /* Implicit return null at the end of the script */
        int nil_reg = alloc_reg();
        emit(ENCODE_ABC(OP_RETURN, nil_reg, 0, 0), 0);
    }
    return end_script(compiler);
}

ObjFunction *compile(VM *vm, ASTNode *ast) {
    return compile_with_options(vm, ast, false, "<script>", 8);
}

ObjFunction *compile_named(VM *vm, ASTNode *ast, const char *name, int name_len) {
    return compile_with_options(vm, ast, false, name, name_len);
}

ObjFunction *mg_compile_module(VM *vm, ASTNode *ast, const char *name, int name_len) {
    return compile_with_options(vm, ast, true, name, name_len);
}

/* ========================================================================
 * Interactive Sessions
 *
 * Each entry of a session is compiled like a script of its own. The
 * top-level variables of earlier entries are its upvalues, as those of an
 * outer function would be, so its code and their closures share them. Once
 * its declarations have run, an entry captures its own variables with one
 * more closure and leaves that in its first upvalue. mg_session_keep_names
 * takes them from there.
 * ======================================================================== */
typedef struct {
    Local local;         /* its name is a copy that the session frees */
    VMRoot *variable;    /* the ObjUpvalue that holds its value */
} SessionName;

/* What the declarations of enums and errors point into. */
typedef struct {
    char *source;
    ASTNode *ast;
} SessionEntry;

struct MgSession {
    VM *vm;
    SessionName *names;
    int name_count;
    int name_capacity;
    SessionEntry *entries;
    int entry_count;
    int entry_capacity;

    /* The entry that was compiled last: the variables it uses, as indexes of
       names plus 1, the ones it declares, and where it leaves those. */
    int used[MAX_UPVALUES];
    int used_count;
    Local declared[MAX_LOCALS];
    int declared_count;
    VMRoot *left;
};

/* How many values of a call at the end of an entry are its results. */
#define SESSION_CALL_RESULTS 8

MgSession *mg_session_new(VM *vm) {
    MgSession *session = (MgSession *)mg_xcalloc(1, sizeof(MgSession));
    session->vm = vm;
    session->left = vm_root_value(vm, NULL_VAL);
    if (!session->left) mg_fatal("Out of memory starting the session.");
    return session;
}

/* Drops the names that the last entry declared and that were not kept. */
static void forget_declared_names(MgSession *session) {
    for (int i = 0; i < session->declared_count; i++) {
        free((char *)session->declared[i].name.start);
    }
    session->declared_count = 0;
}

void mg_session_free(MgSession *session) {
    if (!session) return;
    forget_declared_names(session);
    for (int i = 0; i < session->name_count; i++) {
        vm_unroot_value(session->vm, session->names[i].variable);
        free((char *)session->names[i].local.name.start);
    }
    for (int i = 0; i < session->entry_count; i++) {
        if (session->entries[i].ast) ast_free(session->entries[i].ast);
        free(session->entries[i].source);
    }
    vm_unroot_value(session->vm, session->left);
    free(session->names);
    free(session->entries);
    free(session);
}

VM *mg_session_vm(MgSession *session) {
    return session->vm;
}

static int session_name_index(MgSession *session, Token *name) {
    for (int i = 0; i < session->name_count; i++) {
        if (identifiers_equal(&session->names[i].local.name, name)) return i;
    }
    return -1;
}

static Local *session_local(MgSession *session, int index) {
    return index >= 0 && index < session->name_count ? &session->names[index].local : NULL;
}

/* Captures the entry's top-level variables and leaves them for the session. */
static void compile_session_names(MgSession *session, int line) {
    int registers[MAX_LOCALS];
    for (int i = 0; i < current->local_count; i++) {
        Local *local = &current->locals[i];
        if (local->name.length == 0) continue;
        int at = 0;
        while (at < session->declared_count &&
               !identifiers_equal(&session->declared[at].name, &local->name)) at++;
        if (at == session->declared_count) {
            session->declared_count++;
        } else {
            free((char *)session->declared[at].name.start);
        }
        session->declared[at] = *local;
        /* The compiler makes the names of some imports, and frees them. */
        char *name = (char *)mg_xmalloc((size_t)local->name.length);
        memcpy(name, local->name.start, (size_t)local->name.length);
        session->declared[at].name.start = name;
        registers[at] = local->reg;
        local->is_captured = true;
        current->capture_count++;
    }
    int count = session->declared_count;
    if (count == 0) return;

    ObjFunction *holder = new_function(current->vm);
    int constant = make_constant(OBJ_VAL(holder));
    chunk_write(&holder->chunk, ENCODE_ABC(OP_RETURN, 0, 0, 0), line);
    holder->reg_count = 1;
    holder->upvalue_count = count;
    int reg = alloc_reg();
    emit(ENCODE_ABx(OP_CLOSURE, reg, constant), line);
    for (int i = 0; i < count; i++) emit(ENCODE_ABC(1, registers[i], 0, 0), line);
    emit(ENCODE_ABC(OP_SETUPVAL, reg, 0, 0), line);
    free_temp(reg);
}

/* The last statement of an entry when it is an expression with a value. */
static ASTNode *session_result(ASTNode *ast) {
    int count = ast->as.block.stmts.count;
    ASTNode *last = count > 0 ? ast->as.block.stmts.nodes[count - 1] : NULL;
    if (!last || last->type != NODE_EXPRESSION_STMT) return NULL;
    NodeType type = last->as.expr_stmt.expr->type;
    return type == NODE_ASSIGN || type == NODE_FIELD_SET || type == NODE_MULTI_ASSIGN ? NULL
                                                                                    : last;
}

int mg_session_keep_source(MgSession *session, const char *source) {
    if (session->entry_count == session->entry_capacity) {
        session->entry_capacity = session->entry_capacity < 8 ? 8 : session->entry_capacity * 2;
        session->entries = mg_xrealloc(session->entries, sizeof(SessionEntry) *
                                                             (size_t)session->entry_capacity);
    }
    size_t size = strlen(source) + 1;
    char *copy = (char *)mg_xmalloc(size);
    memcpy(copy, source, size);
    session->entries[session->entry_count++] = (SessionEntry){copy, NULL};
    return session->entry_count;
}

const char *mg_session_source(MgSession *session, int number) {
    return number > 0 && number <= session->entry_count ? session->entries[number - 1].source
                                                        : NULL;
}

ObjFunction *mg_session_compile(MgSession *session, ASTNode *ast, const char *name) {
    Compiler *compiler = begin_script(session->vm, ast, name, (int)strlen(name));
    compiler->session = session;
    add_upvalue(compiler, 0, true);

    forget_declared_names(session);
    ASTNode *result = session_result(ast);
    int count = ast->as.block.stmts.count - (result ? 1 : 0);
    int line = 0;
    bool returned = false;
    for (int i = 0; i < count && !returned; i++) {
        ASTNode *stmt = ast->as.block.stmts.nodes[i];
        line = stmt->line;
        compile_stmt(stmt);
        returned = stmt->type == NODE_RETURN;
    }
    if (!returned) compile_session_names(session, line);

    int first = -1;
    int values = 0;
    if (result && !returned) {
        ASTNode *expr = result->as.expr_stmt.expr;
        resolve_enum_members(expr);
        line = result->line;
        values = expr->type == NODE_CALL ? SESSION_CALL_RESULTS : 1;
        first = expr->type == NODE_CALL ? compile_call_with_expected(expr, values)
                                        : compile_node(expr);
    }
    leave_scopes(-1, line, false);
    if (first < 0) first = alloc_reg();
    emit(ENCODE_ABC(OP_RETURN, first, values, 0), line);

    session->used_count = compiler->function->upvalue_count;
    for (int i = 0; i < session->used_count; i++) session->used[i] = compiler->upvalues[i].index;
    ObjFunction *function = end_script(compiler);
    if (function) session->entries[session->entry_count - 1].ast = ast;
    return function;
}

/* A variable of a session is a closed upvalue, which holds its own value. */
static ObjUpvalue *session_variable(Value value) {
    return (ObjUpvalue *)AS_OBJ(value);
}

ObjClosure *mg_session_closure(MgSession *session, ObjFunction *function) {
    VM *vm = session->vm;
    vm_push(vm, OBJ_VAL(function));
    ObjUpvalue *left = new_upvalue(vm, NULL);
    left->location = &left->closed;
    vm_root_set(vm, session->left, OBJ_VAL(left));
    ObjClosure *closure = new_closure(vm, function);
    vm_pop(vm);
    for (int i = 0; i < session->used_count; i++) {
        Value variable = vm_root_get(session->used[i] == 0
                                         ? session->left
                                         : session->names[session->used[i] - 1].variable);
        closure->upvalues[i] = session_variable(variable);
        gc_write_barrier(vm, (Obj *)closure, variable);
    }
    return closure;
}

void mg_session_keep_names(MgSession *session) {
    Value left = *session_variable(vm_root_get(session->left))->location;
    if (!IS_CLOSURE(left)) return;
    ObjClosure *holder = AS_CLOSURE(left);
    for (int i = 0; i < session->declared_count; i++) {
        Local *local = &session->declared[i];
        Value variable = OBJ_VAL(holder->upvalues[i]);
        int index = session_name_index(session, &local->name);
        if (index < 0) {
            if (session->name_count == session->name_capacity) {
                session->name_capacity = session->name_capacity < 16 ? 16
                                                                     : session->name_capacity * 2;
                session->names = mg_xrealloc(session->names, sizeof(SessionName) *
                                                                 (size_t)session->name_capacity);
            }
            index = session->name_count;
            VMRoot *root = vm_root_value(session->vm, variable);
            if (!root) mg_fatal("Out of memory keeping a variable.");
            session->names[index].variable = root;
            session->name_count++;
        } else {
            vm_root_set(session->vm, session->names[index].variable, variable);
            free((char *)session->names[index].local.name.start);
        }
        session->names[index].local = *local;
    }
    /* The names belong to the session now. */
    session->declared_count = 0;
}

/* ========================================================================
 * AST Optimizer - Constant Folding
 * Pre-computes constant expressions at compile time.
 * ======================================================================== */
static ASTNode *fold_node(ASTNode *node);

static ASTNode *fold_node(ASTNode *node) {
    if (!node) return node;

    switch (node->type) {
        case NODE_UNARY: {
            node->as.unary.operand = fold_node(node->as.unary.operand);
            ASTNode *op = node->as.unary.operand;
            if (node->as.unary.op == TOKEN_MINUS && op->type == NODE_NUMBER) {
                double val = -op->as.number.value;
                node->type = NODE_NUMBER;
                node->as.number.value = val;
                ast_free(op);
            } else if (node->as.unary.op == TOKEN_BANG && op->type == NODE_BOOL) {
                bool val = !op->as.boolean.value;
                node->type = NODE_BOOL;
                node->as.boolean.value = val;
                ast_free(op);
            }
            break;
        }
        case NODE_BINARY:
            node->as.binary.left = fold_node(node->as.binary.left);
            node->as.binary.right = fold_node(node->as.binary.right);
            ast_fold_literals(node);
            break;
        case NODE_LOGICAL: {
            node->as.logical.left = fold_node(node->as.logical.left);
            node->as.logical.right = fold_node(node->as.logical.right);
            ASTNode *l = node->as.logical.left;
            ASTNode *r = node->as.logical.right;
            if (l->type == NODE_BOOL) {
                if (node->as.logical.op == TOKEN_AND) {
                    /* true and x -> x, false and x -> false */
                    if (l->as.boolean.value) {
                        /* true and x -> x */
                        ast_free(l);
                        *node = *r;
                        free(r);
                    } else {
                        /* false and x -> false */
                        ast_free(l);
                        ast_free(r);
                        node->type = NODE_BOOL;
                        node->as.boolean.value = false;
                    }
                } else if (node->as.logical.op == TOKEN_OR) {
                    /* true or x -> true, false or x -> x */
                    if (l->as.boolean.value) {
                        ast_free(l);
                        ast_free(r);
                        node->type = NODE_BOOL;
                        node->as.boolean.value = true;
                    } else {
                        ast_free(l);
                        *node = *r;
                        free(r);
                    }
                }
            }
            break;
        }
        case NODE_BLOCK:
            for (int i = 0; i < node->as.block.stmts.count; i++)
                node->as.block.stmts.nodes[i] = fold_node(node->as.block.stmts.nodes[i]);
            break;
        case NODE_EXPRESSION_STMT:
            node->as.expr_stmt.expr = fold_node(node->as.expr_stmt.expr);
            break;
        case NODE_LET:
        case NODE_CONST:
            node->as.var_decl.initializer = fold_node(node->as.var_decl.initializer);
            break;
        case NODE_IF:
            for (ASTNode *part = node;;) {
                part->as.if_stmt.condition = fold_node(part->as.if_stmt.condition);
                part->as.if_stmt.then_branch = fold_node(part->as.if_stmt.then_branch);
                ASTNode *rest = part->as.if_stmt.else_branch;
                if (!rest || rest->type != NODE_IF) {
                    part->as.if_stmt.else_branch = fold_node(rest);
                    break;
                }
                part = rest;
            }
            break;
        case NODE_LOOP:
            node->as.loop_stmt.condition = fold_node(node->as.loop_stmt.condition);
            node->as.loop_stmt.body = fold_node(node->as.loop_stmt.body);
            break;
        case NODE_FOR_RANGE:
            node->as.for_range.start = fold_node(node->as.for_range.start);
            node->as.for_range.end = fold_node(node->as.for_range.end);
            node->as.for_range.step = fold_node(node->as.for_range.step);
            node->as.for_range.body = fold_node(node->as.for_range.body);
            break;
        case NODE_FOR_IN:
            node->as.for_in.iterable = fold_node(node->as.for_in.iterable);
            node->as.for_in.body = fold_node(node->as.for_in.body);
            break;
        case NODE_RETURN:
            for (int i = 0; i < node->as.return_stmt.values.count; i++)
                node->as.return_stmt.values.nodes[i] = fold_node(node->as.return_stmt.values.nodes[i]);
            break;
        case NODE_CALL:
            node->as.call.callee = fold_node(node->as.call.callee);
            for (int i = 0; i < node->as.call.args.count; i++)
                node->as.call.args.nodes[i] = fold_node(node->as.call.args.nodes[i]);
            break;
        case NODE_TRY:
            node->as.try_expr.expr = fold_node(node->as.try_expr.expr);
            break;
        case NODE_TRY_BLOCK:
            node->as.try_block.body = fold_node(node->as.try_block.body);
            break;
        case NODE_TRY_CATCH:
            node->as.try_catch.body = fold_node(node->as.try_catch.body);
            node->as.try_catch.catch_body = fold_node(node->as.try_catch.catch_body);
            break;
        case NODE_ASSIGN:
            node->as.assign.value = fold_node(node->as.assign.value);
            break;
        case NODE_VALUE_LIST:
            for (int i = 0; i < node->as.value_list.items.count; i++) {
                node->as.value_list.items.nodes[i] = fold_node(node->as.value_list.items.nodes[i]);
            }
            break;
        case NODE_MULTI_ASSIGN:
            node->as.multi_assign.values = fold_node(node->as.multi_assign.values);
            break;
        case NODE_FN_DECL:
            node->as.fn_decl.body = fold_node(node->as.fn_decl.body);
            break;
        case NODE_ARRAY_LITERAL:
            for (int i = 0; i < node->as.array_literal.items.count; i++)
                node->as.array_literal.items.nodes[i] = fold_node(node->as.array_literal.items.nodes[i]);
            break;
        default:
            break;
    }
    return node;
}

void optimize_ast(ASTNode *node) {
    fold_node(node);
}

/* ========================================================================
 * Debug Disassembler
 * ======================================================================== */
void disassemble_chunk(Chunk *chunk, const char *name) {
    printf("== %s ==\n", name);
    for (int offset = 0; offset < chunk->count;) {
        offset = disassemble_instruction(chunk, offset);
    }
}

static const char *opcode_names[] = {
#define MG_OPCODE_NAME(name) #name,
    MG_OPCODES(MG_OPCODE_NAME)
#undef MG_OPCODE_NAME
};

static void print_constant(Chunk *chunk, int index) {
    printf("K[%d]", index);
    if (index < 0 || index >= chunk->const_count) {
        printf("=<invalid>");
        return;
    }
    Value value = chunk->constants[index];
    printf(IS_STRING(value) ? "=\"" : "=");
    print_value(value);
    if (IS_STRING(value)) printf("\"");
}

/* Prints one data word that belongs to the instruction `op` before it. */
static void print_trailing_word(Chunk *chunk, OpCode op, int word_offset, int index) {
    Instruction word = chunk->code[word_offset];
    printf("%04d [L%d]   ", word_offset, chunk->lines[word_offset]);
    if (op == OP_NEWSTRUCT && index == 1) {
        printf("fields=%d", GET_OPCODE(word));
    } else if (op == OP_NEWSTRUCT) {
        printf("field ");
        print_constant(chunk, GET_Bx(word));
    } else if (op == OP_CLOSURE) {
        printf(GET_OPCODE(word) ? "capture R[%d]" : "capture upvalue %d", GET_A(word));
    } else if (op == OP_GETFIELD_IDX || op == OP_SETFIELD_IDX ||
               op == OP_UPDATEFIELD_IDX) {
        printf("guard ");
        print_constant(chunk, GET_Bx(word));
    } else if (op == OP_GETFIELD_W || op == OP_SETFIELD_W) {
        printf("name ");
        print_constant(chunk, GET_Bx(word));
    } else if (GET_OPCODE(word) == OP_JMP) {
        printf("JMP sBx=%d -> %04d", GET_sBx(word), word_offset + 1 + GET_sBx(word));
    } else {
        printf("AUX A=%d B=%d C=%d Bx=%d", GET_A(word), GET_B(word), GET_C(word), GET_Bx(word));
    }
    printf("\n");
}

int disassemble_instruction(Chunk *chunk, int offset) {
    Instruction inst = chunk->code[offset];
    int op = GET_OPCODE(inst);
    printf("%04d [L%d] ", offset, chunk->lines[offset]);
    if (op >= OP_COUNT) {
        printf("UNKNOWN(%d)\n", op);
        return offset + 1;
    }

    printf("%-20s ", opcode_names[op]);
    switch (op) {
        case OP_LOADK:
        case OP_GETGLOBAL:
        case OP_SETGLOBAL:
        case OP_CLOSURE:
        case OP_NEWSTRUCT:
            printf("A=%d ", GET_A(inst));
            print_constant(chunk, GET_Bx(inst));
            break;
        case OP_JMP:
        case OP_JMP_FORLOOP:
            printf("sBx=%d -> %04d", GET_sBx(inst), offset + 1 + GET_sBx(inst));
            break;
        case OP_LOOP:
            printf("sBx=%d -> %04d", GET_sBx(inst), offset + 1 - GET_sBx(inst));
            break;
        case OP_FORLOOP:
        case OP_FORLOOP_INC:
        case OP_FORPREP_STEP:
        case OP_FORLOOP_STEP:
        case OP_TESTJMP:
        case OP_TRUEJMP:
        case OP_TESTERRJMP:
            printf("A=%d sBx=%d -> %04d", GET_AsBx_A(inst), GET_AsBx_sBx(inst),
                   offset + 1 + GET_AsBx_sBx(inst));
            break;
        case OP_ADDI_LOOP:
            printf("A=%d B=%d -> %04d", GET_A(inst), GET_sB(inst), offset + 1 - GET_C(inst));
            break;
        default:
            printf("A=%d B=%d C=%d", GET_A(inst), GET_B(inst), GET_C(inst));
            break;
    }
    printf("\n");

    /* A malformed instruction is shown as a single word. */
    int width = instruction_width(chunk, offset);
    if (width == 0) width = 1;
    for (int i = 1; i < width; i++) {
        print_trailing_word(chunk, (OpCode)op, offset + i, i);
    }
    return offset + width;
}
