/* ========================================================================
 * .mgc bytecode files: saving a compiled function tree, loading it back,
 * and the verifier that checks every loaded function (registers, constant
 * types, jump targets and instruction boundaries) before it can run.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "magnesium.h"

/* First field of a .mgc file: 'M' 'G' and bytecode format 1.19. Like every
   field it is stored little-endian, so a file starts 12 01 47 4D. */
#define MGC_MAGIC 0x4D470113

#define BYTECODE_MAX_FUNCTION_DEPTH 64u
#define BYTECODE_MAX_FUNCTIONS 65536u
#define BYTECODE_MAX_FUNCTION_INSTRUCTIONS (1 << 20)
#define BYTECODE_MAX_FUNCTION_CONSTANTS MAX_CONSTANTS
#define BYTECODE_MAX_TOTAL_INSTRUCTIONS ((uint64_t)1 << 22)
#define BYTECODE_MAX_TOTAL_CONSTANTS ((uint64_t)1 << 22)
#define BYTECODE_MAX_TOTAL_STRING_BYTES ((uint64_t)64 << 20)
#define BYTECODE_MAX_STRING_LENGTH (1 << 20)
#define BYTECODE_MAX_ROPE_DEPTH 256u
#define BYTECODE_MAX_ROPE_NODES 65536u

typedef struct {
    unsigned depth;
    uint64_t function_count;
    uint64_t instruction_count;
    uint64_t constant_count;
    uint64_t string_bytes;
} BytecodeReadContext;

typedef struct {
    unsigned depth;
    ObjFunction *active[BYTECODE_MAX_FUNCTION_DEPTH];
    uint64_t function_count;
    uint64_t instruction_count;
    uint64_t constant_count;
    uint64_t string_bytes;
} BytecodeWriteValidationContext;

static bool validate_function(ObjFunction *function);
static bool validate_serializable_function(
    BytecodeWriteValidationContext *context, ObjFunction *function);

static bool add_to_budget(uint64_t *total, uint64_t amount,
                          uint64_t maximum) {
    if (amount > maximum - *total) return false;
    *total += amount;
    return true;
}

static bool write_items(FILE *f, const void *data, size_t size, size_t count) {
    return count == 0 || fwrite(data, size, count, f) == count;
}

/* Where a .mgc file is read from: an open file, or bytes in memory. Both go
   through the same reader, limits and verifier. */
typedef struct {
    FILE *file;
    const uint8_t *data;
    size_t size;
    size_t pos;
} ByteReader;

static bool reader_read(ByteReader *r, void *out, size_t length) {
    if (length == 0) return true;
    if (r->file) return fread(out, 1, length, r->file) == length;
    if (length > r->size - r->pos) return false;
    memcpy(out, r->data + r->pos, length);
    r->pos += length;
    return true;
}

static bool reader_at_end(ByteReader *r) {
    if (r->file) return fgetc(r->file) == EOF && !ferror(r->file);
    return r->pos == r->size;
}

/* Every multi-byte field in a .mgc file is little-endian, whatever the byte
   order of the host that wrote or reads it. */
static bool write_u32(FILE *f, uint32_t value) {
    uint8_t bytes[4] = {(uint8_t)value, (uint8_t)(value >> 8),
                        (uint8_t)(value >> 16), (uint8_t)(value >> 24)};
    return fwrite(bytes, 1, 4, f) == 4;
}

static bool write_i32(FILE *f, int32_t value) {
    return write_u32(f, (uint32_t)value);
}

static bool write_u64(FILE *f, uint64_t value) {
    return write_u32(f, (uint32_t)value) && write_u32(f, (uint32_t)(value >> 32));
}

static bool read_u32(ByteReader *r, uint32_t *out) {
    uint8_t bytes[4];
    if (!reader_read(r, bytes, 4)) return false;
    *out = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 |
           (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
    return true;
}

static bool read_i32(ByteReader *r, int32_t *out) {
    uint32_t value;
    if (!read_u32(r, &value)) return false;
    *out = (int32_t)value;
    return true;
}

static bool read_int(ByteReader *r, int *out) {
    int32_t value;
    if (!read_i32(r, &value)) return false;
    *out = value;
    return true;
}

static bool read_u64(ByteReader *r, uint64_t *out) {
    uint32_t low, high;
    if (!read_u32(r, &low) || !read_u32(r, &high)) return false;
    *out = (uint64_t)high << 32 | low;
    return true;
}

static bool write_string(FILE *f, ObjString *string) {
    if (string == NULL) return write_i32(f, -1);
    if (!write_i32(f, string->length)) return false;
    if (string->is_rope) {
        for (int i = 0; i < string->length; i++) {
            char ch = string_char_at(string, i);
            if (!write_items(f, &ch, sizeof(char), 1)) return false;
        }
    } else {
        if (!write_items(f, string->chars, sizeof(char), (size_t)string->length)) return false;
    }
    return true;
}

static bool read_string(VM *vm, ByteReader *r, bool allow_null,
                        BytecodeReadContext *context, ObjString **out) {
    int32_t length;
    if (!read_i32(r, &length)) return false;
    if (length == -1) {
        if (!allow_null) return false;
        *out = NULL;
        return true;
    }
    if (length < 0 || length > BYTECODE_MAX_STRING_LENGTH ||
        !add_to_budget(&context->string_bytes, (uint64_t)length,
                       BYTECODE_MAX_TOTAL_STRING_BYTES)) {
        return false;
    }

    char *chars = malloc((size_t)length + 1);
    if (!chars) return false;
    if (!reader_read(r, chars, (size_t)length)) {
        free(chars);
        return false;
    }
    chars[length] = '\0';
    *out = take_string(vm, chars, length);
    return true;
}

static bool write_value(VM *vm, FILE *f, Value value);
static bool read_value(VM *vm, ByteReader *r, BytecodeReadContext *context,
                       Value *out);

static bool write_function(VM *vm, FILE *f, ObjFunction *function) {
    if (!write_i32(f, function->arity) ||
        !write_i32(f, function->upvalue_count) ||
        !write_i32(f, function->reg_count) ||
        !write_string(f, function->name) ||
        !write_string(f, function->source_name)) {
        return false;
    }

    Chunk *chunk = &function->chunk;
    if (!write_i32(f, chunk->count)) return false;
    for (int i = 0; i < chunk->count; i++) {
        if (!write_u32(f, chunk->code[i])) return false;
    }
    for (int i = 0; i < chunk->count; i++) {
        if (!write_i32(f, chunk->lines[i])) return false;
    }
    for (int i = 0; i < chunk->count; i++) {
        if (!write_i32(f, chunk->columns ? chunk->columns[i] : 0)) return false;
    }
    if (!write_i32(f, chunk->const_count)) return false;

    for (int i = 0; i < chunk->const_count; i++) {
        if (!write_value(vm, f, chunk->constants[i])) return false;
    }
    return true;
}

static ObjFunction *read_function(VM *vm, ByteReader *r,
                                  BytecodeReadContext *context) {
    if (context->depth >= BYTECODE_MAX_FUNCTION_DEPTH ||
        context->function_count >= BYTECODE_MAX_FUNCTIONS) {
        return NULL;
    }
    context->depth++;
    context->function_count++;

    ObjFunction *function = new_function(vm);
    vm_push(vm, OBJ_VAL(function));
    bool ok = false;

    if (!read_int(r, &function->arity) ||
        !read_int(r, &function->upvalue_count) ||
        !read_int(r, &function->reg_count)) {
        goto done;
    }
    if (function->arity < 0 || function->arity > 256 ||
        function->upvalue_count < 0 || function->upvalue_count > 256 ||
        function->reg_count < 0 || function->reg_count > 256) {
        goto done;
    }
    if (!read_string(vm, r, true, context, &function->name)) goto done;
    if (function->name) {
        gc_write_barrier(vm, (Obj *)function, OBJ_VAL(function->name));
    }
    if (!read_string(vm, r, true, context, &function->source_name)) goto done;
    if (function->source_name) {
        gc_write_barrier(vm, (Obj *)function, OBJ_VAL(function->source_name));
    }

    Chunk *chunk = &function->chunk;
    if (!read_int(r, &chunk->count)) goto done;
    if (chunk->count < 0 ||
        chunk->count > BYTECODE_MAX_FUNCTION_INSTRUCTIONS ||
        !add_to_budget(&context->instruction_count,
                       (uint64_t)chunk->count,
                       BYTECODE_MAX_TOTAL_INSTRUCTIONS)) {
        goto done;
    }
    chunk->capacity = chunk->count;
    if (chunk->count > 0) {
        chunk->code = malloc(sizeof(Instruction) * (size_t)chunk->count);
        if (!chunk->code) goto done;
        for (int i = 0; i < chunk->count; i++) {
            if (!read_u32(r, &chunk->code[i])) goto done;
        }
    }

    if (chunk->count > 0) {
        chunk->lines = malloc(sizeof(int) * (size_t)chunk->count);
        if (!chunk->lines) goto done;
        for (int i = 0; i < chunk->count; i++) {
            if (!read_int(r, &chunk->lines[i])) goto done;
        }
        /* Columns only point errors into the source; a negative one is
           not something the compiler writes. */
        chunk->columns = malloc(sizeof(int) * (size_t)chunk->count);
        if (!chunk->columns) goto done;
        for (int i = 0; i < chunk->count; i++) {
            if (!read_int(r, &chunk->columns[i]) || chunk->columns[i] < 0) goto done;
        }
    }

    if (!read_int(r, &chunk->const_count)) goto done;
    if (chunk->const_count < 0 ||
        chunk->const_count > BYTECODE_MAX_FUNCTION_CONSTANTS ||
        !add_to_budget(&context->constant_count,
                       (uint64_t)chunk->const_count,
                       BYTECODE_MAX_TOTAL_CONSTANTS)) {
        goto done;
    }
    chunk->const_capacity = chunk->const_count;
    if (chunk->const_count > 0) {
        chunk->constants = malloc(sizeof(Value) * (size_t)chunk->const_count);
        if (!chunk->constants) goto done;
        /* Reading a string constant can run the GC, which marks every
           constant of this rooted function, so none may be uninitialized. */
        for (int i = 0; i < chunk->const_count; i++) {
            chunk->constants[i] = NULL_VAL;
        }
    }
    for (int i = 0; i < chunk->const_count; i++) {
        if (!read_value(vm, r, context, &chunk->constants[i])) goto done;
        gc_write_barrier(vm, (Obj *)function, chunk->constants[i]);
    }

    if (!validate_function(function)) goto done;
    ok = true;

done:
    vm_pop(vm);
    context->depth--;
    return ok ? function : NULL;
}

static bool write_value(VM *vm, FILE *f, Value value) {
    if (IS_NUMERIC(value)) {
        uint8_t type = 0;
        return write_items(f, &type, sizeof(uint8_t), 1) &&
               write_u64(f, value);
    } else if (IS_NULL(value)) {
        uint8_t type = 1;
        return write_items(f, &type, sizeof(uint8_t), 1);
    } else if (IS_BOOL(value)) {
        uint8_t type = 2;
        uint8_t b = AS_BOOL(value) ? 1 : 0;
        return write_items(f, &type, sizeof(uint8_t), 1) &&
               write_items(f, &b, sizeof(uint8_t), 1);
    } else if (IS_OBJ(value)) {
        switch (AS_OBJ(value)->type) {
            case OBJ_STRING: {
                uint8_t type = 3;
                return write_items(f, &type, sizeof(uint8_t), 1) &&
                       write_string(f, AS_STRING(value));
            }
            case OBJ_FUNCTION: {
                uint8_t type = 4;
                return write_items(f, &type, sizeof(uint8_t), 1) &&
                       write_function(vm, f, AS_FUNCTION(value));
            }
            default:
                fprintf(stderr, "Cannot serialize object type %d\n", AS_OBJ(value)->type);
                return false;
        }
    }
    return false;
}

static bool read_value(VM *vm, ByteReader *r, BytecodeReadContext *context,
                       Value *out) {
    uint8_t type;
    if (!reader_read(r, &type, sizeof(uint8_t))) return false;
    switch (type) {
        case 0: { /* Number */
            Value val;
            if (!read_u64(r, &val)) return false;
            if (!IS_NUMERIC(val)) return false;
            *out = val;
            return true;
        }
        case 1:
            *out = NULL_VAL;
            return true;
        case 2: { /* Bool */
            uint8_t b;
            if (!reader_read(r, &b, sizeof(uint8_t)) || b > 1) return false;
            *out = BOOL_VAL(b);
            return true;
        }
        case 3: {
            ObjString *string;
            if (!read_string(vm, r, false, context, &string)) return false;
            *out = OBJ_VAL(string);
            return true;
        }
        case 4: {
            ObjFunction *function = read_function(vm, r, context);
            if (!function) return false;
            *out = OBJ_VAL(function);
            return true;
        }
        default:
            return false;
    }
}

static bool validate_rope_shape(ObjString *string, ObjString **active,
                                unsigned depth, uint64_t *node_count) {
    if (!string || string->obj.type != OBJ_STRING ||
        string->length < 0 ||
        string->length > BYTECODE_MAX_STRING_LENGTH ||
        *node_count >= BYTECODE_MAX_ROPE_NODES) {
        return false;
    }
    (*node_count)++;

    if (!string->is_rope) {
        return string->chars != NULL &&
               string->capacity >= string->length;
    }

    if (depth >= BYTECODE_MAX_ROPE_DEPTH ||
        !string->left || !string->right ||
        string->left->obj.type != OBJ_STRING ||
        string->right->obj.type != OBJ_STRING ||
        string->left->length < 0 || string->right->length < 0 ||
        (uint64_t)string->left->length +
                (uint64_t)string->right->length !=
            (uint64_t)string->length) {
        return false;
    }
    for (unsigned i = 0; i < depth; i++) {
        if (active[i] == string) return false;
    }

    active[depth] = string;
    return validate_rope_shape(string->left, active, depth + 1,
                               node_count) &&
           validate_rope_shape(string->right, active, depth + 1,
                               node_count);
}

static bool validate_serializable_string(
    BytecodeWriteValidationContext *context, ObjString *string) {
    ObjString *active[BYTECODE_MAX_ROPE_DEPTH];
    uint64_t node_count = 0;
    if (!validate_rope_shape(string, active, 0, &node_count)) return false;
    return add_to_budget(&context->string_bytes, (uint64_t)string->length,
                         BYTECODE_MAX_TOTAL_STRING_BYTES);
}

static bool validate_serializable_value(
    BytecodeWriteValidationContext *context, Value value) {
    if (IS_NUMERIC(value) || IS_NULL(value) || IS_BOOL(value)) return true;
    if (!IS_OBJ(value)) return false;

    Obj *object = AS_OBJ(value);
    if (!object) return false;
    if (object->type == OBJ_STRING) {
        return validate_serializable_string(context, (ObjString *)object);
    }
    return object->type == OBJ_FUNCTION;
}

static bool validate_serializable_function(
    BytecodeWriteValidationContext *context, ObjFunction *function) {
    if (!function || function->obj.type != OBJ_FUNCTION ||
        context->depth >= BYTECODE_MAX_FUNCTION_DEPTH ||
        context->function_count >= BYTECODE_MAX_FUNCTIONS) {
        return false;
    }
    for (unsigned i = 0; i < context->depth; i++) {
        if (context->active[i] == function) return false;
    }

    if (function->arity < 0 || function->arity > MAX_REGISTERS ||
        function->upvalue_count < 0 ||
        function->upvalue_count > MAX_UPVALUES ||
        function->reg_count <= 0 ||
        function->reg_count > MAX_REGISTERS) {
        return false;
    }

    Chunk *chunk = &function->chunk;
    if (chunk->count <= 0 ||
        chunk->count > BYTECODE_MAX_FUNCTION_INSTRUCTIONS ||
        chunk->capacity < chunk->count ||
        !chunk->code || !chunk->lines ||
        chunk->const_count < 0 ||
        chunk->const_count > BYTECODE_MAX_FUNCTION_CONSTANTS ||
        chunk->const_capacity < chunk->const_count ||
        (chunk->const_count > 0 && !chunk->constants)) {
        return false;
    }

    context->active[context->depth++] = function;
    context->function_count++;
    bool ok = false;

    if (!add_to_budget(&context->instruction_count,
                       (uint64_t)chunk->count,
                       BYTECODE_MAX_TOTAL_INSTRUCTIONS) ||
        !add_to_budget(&context->constant_count,
                       (uint64_t)chunk->const_count,
                       BYTECODE_MAX_TOTAL_CONSTANTS)) {
        goto done;
    }
    if ((function->name &&
         !validate_serializable_string(context, function->name)) ||
        (function->source_name &&
         !validate_serializable_string(context, function->source_name))) {
        goto done;
    }

    for (int i = 0; i < chunk->const_count; i++) {
        if (!validate_serializable_value(context, chunk->constants[i])) {
            goto done;
        }
    }
    if (!validate_function(function)) goto done;

    for (int i = 0; i < chunk->const_count; i++) {
        Value value = chunk->constants[i];
        if (IS_OBJ(value) && AS_OBJ(value)->type == OBJ_FUNCTION &&
            !validate_serializable_function(context,
                                            AS_FUNCTION(value))) {
            goto done;
        }
    }
    ok = true;

done:
    context->depth--;
    return ok;
}

static bool valid_reg(ObjFunction *function, int reg) {
    return reg >= 0 && reg < function->reg_count;
}

static bool valid_reg_span(ObjFunction *function, int first, int count) {
    return count >= 0 && first >= 0 && first + count <= function->reg_count;
}

static bool valid_const(ObjFunction *function, int index) {
    return index >= 0 && index < function->chunk.const_count;
}

static bool const_is_string(ObjFunction *function, int index) {
    return valid_const(function, index) && IS_STRING(function->chunk.constants[index]);
}

static bool const_is_function(ObjFunction *function, int index) {
    return valid_const(function, index) && IS_FUNCTION(function->chunk.constants[index]);
}

static bool const_is_numeric(ObjFunction *function, int index) {
    return valid_const(function, index) && IS_NUMERIC(function->chunk.constants[index]);
}

static bool valid_abs_target(ObjFunction *function, int target) {
    return target >= 0 && target < function->chunk.count;
}

static bool valid_sbx_target(ObjFunction *function, int offset, Instruction inst) {
    return valid_abs_target(function, offset + 1 + GET_sBx(inst));
}

static bool valid_loop_target(ObjFunction *function, int offset, Instruction inst) {
    return valid_abs_target(function, offset + 1 - GET_sBx(inst));
}

static bool valid_asbx_target(ObjFunction *function, int offset, Instruction inst) {
    return valid_abs_target(function, offset + 1 + GET_AsBx_sBx(inst));
}

static bool validate_inline_jump(ObjFunction *function, int offset) {
    if (offset + 1 >= function->chunk.count) return false;
    Instruction jump = function->chunk.code[offset + 1];
    if (GET_OPCODE(jump) != OP_JMP) return false;
    return valid_abs_target(function, offset + 2 + GET_sBx(jump));
}

/* GETFIELD_PROP and the *LOCAL_FIELD_PROP updates run the TESTERRJMP after
   them themselves (see the VM), so one must follow, jumping over an error
   path of exactly MG_FUSED_ERROR_PATH_WORDS instructions: on success the VM
   skips that distance without reading the jump. The TESTERRJMP's own checks
   cover its register and target. */
static bool followed_by_error_test(const Chunk *chunk, int offset) {
    return offset + 1 < chunk->count &&
           GET_OPCODE(chunk->code[offset + 1]) == OP_TESTERRJMP &&
           GET_AsBx_sBx(chunk->code[offset + 1]) == MG_FUSED_ERROR_PATH_WORDS;
}

/* UPDATEFIELD and UPDATEFIELD_IDX run the two instructions after them when
   they can, so those must be a sum of the field just read and the write of
   that sum to the same field. Their own checks cover the registers. */
static bool followed_by_field_update(const Chunk *chunk, int offset) {
    Instruction inst = chunk->code[offset];
    bool by_slot = GET_OPCODE(inst) == OP_UPDATEFIELD_IDX;
    int math_offset = offset + (by_slot ? 2 : 1);
    int set_offset = math_offset + 1;
    if (set_offset + (by_slot ? 1 : 0) >= chunk->count) return false;
    Instruction math = chunk->code[math_offset];
    Instruction set = chunk->code[set_offset];
    int op = GET_OPCODE(math);
    if ((op != OP_ADD && op != OP_SUB && op != OP_ADDI && op != OP_SUBI) ||
        GET_B(math) != GET_A(inst) || GET_A(set) != GET_B(inst) ||
        GET_A(inst) == GET_B(inst) || GET_A(math) == GET_B(inst)) {
        return false;
    }
    if (!by_slot) {
        return GET_OPCODE(set) == OP_SETFIELD && GET_B(set) == GET_C(inst) &&
               GET_C(set) == GET_A(math);
    }
    return GET_OPCODE(set) == OP_SETFIELD_IDX && GET_C(set) == GET_C(inst) &&
           GET_B(set) == GET_A(math) &&
           chunk->code[set_offset + 1] == chunk->code[offset + 1];
}

static bool valid_instruction_target(const uint8_t *starts, int count,
                                     long long target) {
    return target >= 0 && target < count && starts[(int)target] != 0;
}

int instruction_width(const Chunk *chunk, int offset) {
    if (!chunk || offset < 0 || offset >= chunk->count) return 0;
    Instruction inst = chunk->code[offset];
    int op = GET_OPCODE(inst);
    int remaining = chunk->count - offset;

    switch (op) {
        case OP_EQI_TEST:
        case OP_NEQI_TEST:
        case OP_LTI_TEST:
        case OP_LEI_TEST:
        case OP_GTI_TEST:
        case OP_GEI_TEST:
        case OP_MODI_EQI_TEST:
        case OP_MODI_NEQI_TEST:
        case OP_EQ_TEST:
        case OP_NEQ_TEST:
        case OP_LT_TEST:
        case OP_LE_TEST:
        case OP_TESTSET:
        case OP_ADD_GT_TEST:
        case OP_ADD_GE_TEST:
        case OP_SUB_GT_TEST:
        case OP_SUB_GE_TEST:
        case OP_ITER_NEXT:
            return remaining >= 2 && GET_OPCODE(chunk->code[offset + 1]) == OP_JMP ? 2 : 0;

        case OP_ADDSUB:
        case OP_SUBADD:
        case OP_MULADD:
        case OP_MULSUB:
        case OP_GETFIELD_IDX:
        case OP_SETFIELD_IDX:
        case OP_UPDATEFIELD_IDX:
        case OP_GETFIELD_W:
        case OP_SETFIELD_W:
            return remaining >= 2 && GET_OPCODE(chunk->code[offset + 1]) == OP_AUX ? 2 : 0;

        case OP_CLOSURE: {
            int k = GET_Bx(inst);
            if (k >= chunk->const_count || !IS_FUNCTION(chunk->constants[k])) return 0;
            int captures = AS_FUNCTION(chunk->constants[k])->upvalue_count;
            if (captures < 0 || captures > MAX_UPVALUES || 1 + captures > remaining) return 0;
            return 1 + captures;
        }

        case OP_NEWSTRUCT: {
            if (remaining < 2) return 0;
            int field_count = GET_OPCODE(chunk->code[offset + 1]);
            return 2 + field_count <= remaining ? 2 + field_count : 0;
        }

        case OP_AUX:
            return 0;

        default:
            return op < OP_COUNT ? 1 : 0;
    }
}

/*
 * Validate instruction boundaries separately from operands. Several
 * instructions consume inline data words (AUX records, closure captures,
 * struct field metadata, or an inline JMP). Those words are not legal jump
 * targets even when their numeric offsets are inside the chunk.
 */
static bool validate_control_flow(ObjFunction *function) {
    Chunk *chunk = &function->chunk;
    int count = chunk->count;
    uint8_t *starts = calloc((size_t)count, sizeof(uint8_t));
    int *spans = calloc((size_t)count, sizeof(int));
    if (!starts || !spans) {
        free(starts);
        free(spans);
        return false;
    }

    bool ok = false;
    for (int offset = 0; offset < count;) {
        int span = instruction_width(chunk, offset);
        if (span == 0) goto done;
        starts[offset] = 1;
        spans[offset] = span;
        offset += span;
    }

    for (int offset = 0; offset < count; offset++) {
        if (!starts[offset]) continue;

        Instruction inst = chunk->code[offset];
        OpCode op = (OpCode)GET_OPCODE(inst);
        long long next = (long long)offset + spans[offset];
        long long target;

        switch (op) {
            case OP_RETURN:
                break;

            case OP_JMP:
                target = (long long)offset + 1 + GET_sBx(inst);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            case OP_FORPREP:
                /* It reads the jump after it, which goes to the FORLOOP. */
                if (!valid_instruction_target(starts, count, next) ||
                    GET_OPCODE(chunk->code[next]) != OP_JMP) goto done;
                target = next + 1 + GET_sBx(chunk->code[next]);
                if (!valid_instruction_target(starts, count, target) ||
                    !valid_instruction_target(starts, count, target + 1)) goto done;
                if (GET_OPCODE(chunk->code[target]) != OP_FORLOOP &&
                    GET_OPCODE(chunk->code[target]) != OP_FORLOOP_INC) goto done;
                break;

            case OP_JMP_FORLOOP:
                target = (long long)offset + 1 + GET_sBx(inst);
                if (!valid_instruction_target(starts, count, target)) goto done;
                if (GET_OPCODE(chunk->code[target]) != OP_FORLOOP &&
                    GET_OPCODE(chunk->code[target]) != OP_FORLOOP_INC) goto done;
                break;

            case OP_LOOP:
                if (GET_sBx(inst) <= 0) goto done;
                target = (long long)offset + 1 - GET_sBx(inst);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            case OP_ADDI_LOOP:
                if (GET_C(inst) == 0) goto done;
                target = (long long)offset + 1 - GET_C(inst);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            case OP_LOADBOOL:
                target = (long long)offset + 1 + (GET_C(inst) != 0);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            case OP_TESTJMP:
            case OP_TRUEJMP:
            case OP_TESTERRJMP:
            case OP_FORPREP_STEP:
            case OP_FORLOOP:
            case OP_FORLOOP_INC:
            case OP_FORLOOP_STEP:
                if (!valid_instruction_target(starts, count,
                                              (long long)offset + 1)) {
                    goto done;
                }
                /* TESTJMP, TRUEJMP, TESTERRJMP and FORPREP_STEP do not check
                   for interrupts, so a backward one could loop past a
                   deadline; the compiler only makes forward ones. The
                   FORLOOP family jumps back to its loop's body and checks. */
                if ((op == OP_TESTJMP || op == OP_TRUEJMP || op == OP_TESTERRJMP ||
                     op == OP_FORPREP_STEP) &&
                    GET_AsBx_sBx(inst) < 0) {
                    goto done;
                }
                target =
                    (long long)offset + 1 + GET_AsBx_sBx(inst);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            case OP_EQI_TEST:
            case OP_NEQI_TEST:
            case OP_LTI_TEST:
            case OP_LEI_TEST:
            case OP_GTI_TEST:
            case OP_GEI_TEST:
            case OP_MODI_EQI_TEST:
            case OP_MODI_NEQI_TEST:
            case OP_EQ_TEST:
            case OP_NEQ_TEST:
            case OP_LT_TEST:
            case OP_LE_TEST:
            case OP_TESTSET:
            case OP_ADD_GT_TEST:
            case OP_ADD_GE_TEST:
            case OP_SUB_GT_TEST:
            case OP_SUB_GE_TEST:
            case OP_ITER_NEXT:
                if (!valid_instruction_target(starts, count, next)) goto done;
                /* A fused test takes its JMP word without checking for
                   interrupts, so it must not jump backward. ITER_NEXT's JMP
                   runs as an ordinary instruction. */
                if (op != OP_ITER_NEXT && GET_sBx(chunk->code[offset + 1]) < 0) goto done;
                target = next + GET_sBx(chunk->code[offset + 1]);
                if (!valid_instruction_target(starts, count, target)) goto done;
                break;

            default:
                if (!valid_instruction_target(starts, count, next)) goto done;
                break;
        }
    }

    ok = true;

done:
    free(starts);
    free(spans);
    return ok;
}

static bool validate_function(ObjFunction *function) {
    if (!function ||
        function->arity < 0 || function->arity > MAX_REGISTERS ||
        function->upvalue_count < 0 ||
        function->upvalue_count > MAX_UPVALUES ||
        function->reg_count <= 0 || function->reg_count > MAX_REGISTERS) {
        return false;
    }

    Chunk *chunk = &function->chunk;
    if (chunk->count <= 0 || chunk->count > (1 << 20) ||
        !chunk->code || !chunk->lines ||
        chunk->const_count < 0 || chunk->const_count > MAX_CONSTANTS ||
        (chunk->const_count > 0 && !chunk->constants)) {
        return false;
    }

    for (int offset = 0; offset < chunk->count; offset++) {
        Instruction inst = chunk->code[offset];
        int op = GET_OPCODE(inst);
        if (op < 0 || op >= OP_COUNT) return false;

        switch ((OpCode)op) {
            case OP_LOADK:
                if (!valid_reg(function, GET_A(inst)) || !valid_const(function, GET_Bx(inst))) return false;
                break;
            case OP_LOADBOOL:
                if (!valid_reg(function, GET_A(inst))) return false;
                if (GET_C(inst) && offset + 1 >= chunk->count) return false;
                break;
            case OP_LOADNIL:
            case OP_CLOSE_UPVAL:
                if (!valid_reg(function, GET_A(inst))) return false;
                break;
            case OP_MOVE:
            case OP_NEG:
            case OP_NOT:
            case OP_FORPREP:
            case OP_ARRAY_PUSH:
            case OP_ITER_PREP:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_B(inst))) return false;
                if (op == OP_FORPREP && !valid_reg(function, GET_A(inst) + 1)) return false;
                if (op == OP_ITER_PREP && GET_A(inst) < 2) return false;
                break;
            case OP_GETUPVAL:
            case OP_SETUPVAL:
                if (!valid_reg(function, GET_A(inst)) ||
                    (int)GET_B(inst) >= function->upvalue_count) return false;
                break;
            case OP_GETGLOBAL:
            case OP_SETGLOBAL:
                if (!valid_reg(function, GET_A(inst)) || !const_is_string(function, GET_Bx(inst))) return false;
                break;
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_MOD:
            case OP_EQ:
            case OP_NEQ:
            case OP_LT:
            case OP_LE:
            case OP_SETINDEX:
            case OP_GETINDEX:
            case OP_GETINDEX_TRY:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !valid_reg(function, GET_C(inst))) return false;
                if (op == OP_GETINDEX_TRY && !valid_reg(function, GET_A(inst) + 1)) return false;
                break;
            case OP_ADDK:
            case OP_SUBK:
            case OP_MULK:
            case OP_DIVK:
            case OP_MODK:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !const_is_numeric(function, GET_C(inst))) return false;
                break;
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_DIVI:
            case OP_MODI:
            case OP_EQI:
            case OP_NEQI:
            case OP_LTI:
            case OP_LEI:
            case OP_GTI:
            case OP_GEI:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_B(inst))) return false;
                break;
            case OP_EQI_TEST:
            case OP_NEQI_TEST:
            case OP_LTI_TEST:
            case OP_LEI_TEST:
            case OP_GTI_TEST:
            case OP_GEI_TEST:
            case OP_MODI_EQI_TEST:
            case OP_MODI_NEQI_TEST:
                if (!valid_reg(function, GET_A(inst)) || !validate_inline_jump(function, offset)) return false;
                break;
            case OP_EQ_TEST:
            case OP_NEQ_TEST:
            case OP_LT_TEST:
            case OP_LE_TEST:
            case OP_TESTSET:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !validate_inline_jump(function, offset)) return false;
                break;
            case OP_TESTJMP:
            case OP_TRUEJMP:
            case OP_TESTERRJMP:
                if (!valid_reg(function, GET_AsBx_A(inst)) || !valid_asbx_target(function, offset, inst)) return false;
                break;
            case OP_LEN:
                if (GET_C(inst) == 0 || GET_C(inst) > MG_LEN_ANY) return false;
                /* fallthrough */
            case OP_TOSTRING:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_B(inst))) return false;
                break;
            case OP_JMP:
            case OP_JMP_FORLOOP:
                if (!valid_sbx_target(function, offset, inst)) return false;
                break;
            case OP_LOOP:
                if (!valid_loop_target(function, offset, inst)) return false;
                break;
            case OP_FORLOOP:
            case OP_FORLOOP_INC:
                if (!valid_reg(function, GET_AsBx_A(inst)) ||
                    !valid_reg(function, GET_AsBx_A(inst) + 1) ||
                    !valid_asbx_target(function, offset, inst)) return false;
                break;
            case OP_FORPREP_STEP:
            case OP_FORLOOP_STEP:
                if (!valid_reg_span(function, GET_AsBx_A(inst), 5) ||
                    !valid_asbx_target(function, offset, inst)) return false;
                break;
            case OP_ADDLOCAL_MULI:
            case OP_SUBLOCAL_MULI:
            case OP_ADDLOCAL_DIVI:
            case OP_SUBLOCAL_DIVI:
            case OP_ADDLOCAL_MODI:
            case OP_SUBLOCAL_MODI:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_B(inst))) return false;
                break;
            case OP_ADDLOCAL_MULK:
            case OP_SUBLOCAL_MULK:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !const_is_numeric(function, GET_C(inst))) return false;
                break;
            case OP_CLOSURE: {
                if (!valid_reg(function, GET_A(inst)) || !const_is_function(function, GET_Bx(inst))) return false;
                ObjFunction *inner = AS_FUNCTION(chunk->constants[GET_Bx(inst)]);
                if (offset + inner->upvalue_count >= chunk->count) return false;
                for (int i = 0; i < inner->upvalue_count; i++) {
                    Instruction up = chunk->code[offset + 1 + i];
                    int is_local = GET_OPCODE(up);
                    int index = GET_A(up);
                    if (is_local != 0 && is_local != 1) return false;
                    if (is_local) {
                        if (!valid_reg(function, index)) return false;
                    } else if (index >= function->upvalue_count) {
                        return false;
                    }
                }
                offset += inner->upvalue_count;
                break;
            }
            case OP_CALL:
            case OP_MCALL: {
                int base = GET_A(inst);
                int arg_count = GET_B(inst);
                int expected = GET_C(inst) - 1;
                if (!valid_reg_span(function, base, arg_count + 1) ||
                    !valid_reg_span(function, base, expected)) return false;
                break;
            }
            case OP_MCALLFIELD:
            case OP_MCALLFIELD0: {
                int base = GET_A(inst);
                int arg_count = GET_B(inst);
                if (!const_is_string(function, GET_C(inst)) ||
                    !valid_reg_span(function, base, arg_count + 1)) return false;
                break;
            }
            case OP_CALLR: {
                int base = GET_A(inst);
                int callee = GET_B(inst);
                int arg_count = GET_C(inst);
                if (!valid_reg(function, callee) ||
                    !valid_reg_span(function, base, arg_count + 1) ||
                    !valid_reg(function, base)) return false;
                break;
            }
            case OP_CALLSELF: {
                int base = GET_A(inst);
                int arg_count = GET_B(inst);
                int expected = GET_C(inst) - 1;
                if (!valid_reg_span(function, base, arg_count + 1) ||
                    !valid_reg_span(function, base, expected)) return false;
                break;
            }
            case OP_ADDUP:
                if ((int)GET_A(inst) >= function->upvalue_count ||
                    !valid_reg(function, GET_B(inst))) return false;
                break;
            case OP_ADDLOCAL:
            case OP_SUBLOCAL:
            case OP_ADDLOCAL_LEN:
            case OP_SUBLOCAL_LEN:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst))) return false;
                break;
            case OP_ADDLOCAL_FIELD_PROP:
            case OP_SUBLOCAL_FIELD_PROP:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !const_is_string(function, GET_C(inst)) ||
                    !followed_by_error_test(chunk, offset)) return false;
                break;
            case OP_ADDSUB:
            case OP_SUBADD:
            case OP_MULADD:
            case OP_MULSUB:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    !valid_reg(function, GET_C(inst)) ||
                    offset + 1 >= chunk->count) return false;
                Instruction aux_word = chunk->code[offset + 1];
                if (GET_OPCODE(aux_word) != OP_AUX ||
                    !valid_reg(function, GET_Bx(aux_word))) return false;
                offset++;
                break;
            case OP_ADD_GT_TEST:
            case OP_ADD_GE_TEST:
            case OP_SUB_GT_TEST:
            case OP_SUB_GE_TEST:
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    offset + 1 >= chunk->count) return false;
                Instruction jmp_word = chunk->code[offset + 1];
                if (GET_OPCODE(jmp_word) != OP_JMP) return false;
                offset++;
                break;
            case OP_CALLG: {
                int base = GET_A(inst);
                int arg_count = GET_B(inst);
                if (!valid_reg_span(function, base, arg_count + 1) || !const_is_string(function, GET_C(inst))) return false;
                break;
            }
            case OP_RETURN:
                /* B = 0 returns null through R[A], so R[A] must exist. */
                if (!valid_reg_span(function, GET_A(inst), GET_B(inst)) ||
                    (GET_B(inst) == 0 && !valid_reg(function, GET_A(inst)))) {
                    return false;
                }
                break;
            case OP_NEWARRAY:
                if (!valid_reg(function, GET_A(inst)) ||
                    (GET_C(inst) > 0 &&
                     (!valid_reg(function, GET_B(inst)) ||
                      !valid_reg(function, GET_B(inst) + GET_C(inst) - 1)))) return false;
                break;
            case OP_NEWDICT:
            case OP_SEALDICT:
                if (!valid_reg(function, GET_A(inst))) return false;
                break;
            case OP_GETFIELD:
            case OP_UPDATEFIELD:
            case OP_GETFIELD_TRY:
            case OP_GETFIELD_PROP:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_B(inst)) || !const_is_string(function, GET_C(inst))) return false;
                if (op == OP_GETFIELD_TRY && !valid_reg(function, GET_A(inst) + 1)) return false;
                if (op == OP_GETFIELD_PROP && !followed_by_error_test(chunk, offset)) return false;
                if (op == OP_UPDATEFIELD && !followed_by_field_update(chunk, offset)) return false;
                break;
            case OP_SETFIELD:
                if (!valid_reg(function, GET_A(inst)) || !const_is_string(function, GET_B(inst)) || !valid_reg(function, GET_C(inst))) return false;
                break;
            case OP_GETFIELD_IDX:
            case OP_SETFIELD_IDX:
            case OP_UPDATEFIELD_IDX:
            case OP_GETFIELD_W:
            case OP_SETFIELD_W: {
                /* The AUX word names the field: the guard for the slot in C,
                   or the field itself for the wide forms. */
                if (!valid_reg(function, GET_A(inst)) ||
                    !valid_reg(function, GET_B(inst)) ||
                    offset + 1 >= chunk->count) return false;
                Instruction name_aux = chunk->code[offset + 1];
                if (GET_OPCODE(name_aux) != OP_AUX ||
                    !const_is_string(function, GET_Bx(name_aux))) return false;
                if (op == OP_UPDATEFIELD_IDX && !followed_by_field_update(chunk, offset)) return false;
                offset++;
                break;
            }
            case OP_AUX:
                return false;
            case OP_ITER_NEXT:
                if (!valid_reg(function, GET_A(inst)) || !valid_reg(function, GET_A(inst) + 1) ||
                    GET_B(inst) < 2 || !valid_reg(function, GET_B(inst)) ||
                    GET_C(inst) > 1 || !validate_inline_jump(function, offset)) return false;
                break;
            case OP_NEWSTRUCT: {
                if (!valid_reg(function, GET_A(inst)) || !const_is_string(function, GET_Bx(inst))) return false;
                if (offset + 1 >= chunk->count) return false;
                int field_count = GET_OPCODE(chunk->code[offset + 1]);
                if (field_count < 0 || field_count > MAX_REGISTERS || offset + 1 + field_count >= chunk->count) return false;
                for (int i = 0; i < field_count; i++) {
                    if (!const_is_string(function, GET_Bx(chunk->code[offset + 2 + i]))) return false;
                }
                offset += 1 + field_count;
                break;
            }
            case OP_ADDI_LOOP: {
                if (!valid_reg(function, GET_A(inst)) || GET_C(inst) == 0) return false;
                break;
            }
            case OP_COUNT:
                return false;
        }
    }

    return validate_control_flow(function);
}

bool vm_save_bytecode(VM *vm, ObjFunction *function, const char *path) {
    if (!vm || !path) return false;
    BytecodeWriteValidationContext context = {0};
    if (!validate_serializable_function(&context, function) || function->upvalue_count != 0) {
        return false;
    }

    FILE *f = mg_fopen(path, "wb");
    if (!f) return false;

    bool ok = write_u32(f, MGC_MAGIC) &&
              write_function(vm, f, function) &&
              !ferror(f);
    if (fclose(f) != 0) ok = false;
    return ok;
}

uint32_t mg_bytecode_format(void) {
    return MGC_MAGIC & 0xFFFFu;
}

/* Reads one whole .mgc image. On failure it leaves the reason in the VM's
   last error. */
static ObjFunction *load_bytecode(VM *vm, ByteReader *r) {
    vm_clear_error(vm);
    uint32_t magic;
    if (!read_u32(r, &magic) || (magic >> 16) != (MGC_MAGIC >> 16)) {
        vm_record_error(vm, "BytecodeError", "Not a Magnesium bytecode file.");
        return NULL;
    }
    if (magic != MGC_MAGIC) {
        uint32_t format = magic & 0xFFFFu;
        vm_record_error(vm, "BytecodeError",
                        "This bytecode is format %u.%u; Magnesium %s reads format %u.%u. "
                        "Compile the source again with this runtime.",
                        (unsigned)(format >> 8), (unsigned)(format & 0xFFu), MG_VERSION_STRING,
                        (unsigned)(mg_bytecode_format() >> 8),
                        (unsigned)(mg_bytecode_format() & 0xFFu));
        return NULL;
    }

    BytecodeReadContext context = {0};
    ObjFunction *function = read_function(vm, r, &context);
    /* No function surrounds the script itself, so it has nothing to capture. */
    if (!function || function->upvalue_count != 0 || !reader_at_end(r)) {
        /* An allocation stopped by the memory limit already left a MemoryError. */
        if (!vm->memory_limit_reported) {
            vm_record_error(vm, "BytecodeError",
                            "The bytecode is truncated, damaged or fails verification.");
        }
        return NULL;
    }
    return function;
}

ObjFunction *vm_load_bytecode(VM *vm, const char *path) {
    if (!vm || !path) return NULL;
    FILE *f = mg_fopen(path, "rb");
    if (!f) {
        vm_clear_error(vm);
        vm_record_error(vm, "BytecodeError", "Cannot open the file.");
        return NULL;
    }
    ByteReader reader = {f, NULL, 0, 0};
    ObjFunction *function = load_bytecode(vm, &reader);
    fclose(f);
    return function;
}

ObjFunction *vm_load_bytecode_from_memory(VM *vm, const void *data, size_t size) {
    if (!vm || (!data && size > 0)) return NULL;
    ByteReader reader = {NULL, (const uint8_t *)data, size, 0};
    return load_bytecode(vm, &reader);
}
