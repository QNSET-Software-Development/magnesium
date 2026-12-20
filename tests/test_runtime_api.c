#include <assert.h>
#include <locale.h>
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "magnesium.h"
#include "lsp.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#define TEST_NURSERY_LIMIT GC_NURSERY_BYTES

static void arm_minor_after_parent_alloc(VM *vm, size_t parent_size) {
    assert(vm != NULL);
    assert(parent_size < TEST_NURSERY_LIMIT);
    assert(vm->young_bytes <= TEST_NURSERY_LIMIT - parent_size);

    /*
     * allocate_object() collects only when the next allocation would exceed
     * the nursery limit.  Put the parent exactly on that boundary so its child
     * allocation promotes the rooted parent; the collection then restores the
     * real young-generation accounting.
     */
    vm->next_gc = SIZE_MAX;
    vm->young_bytes = TEST_NURSERY_LIMIT - parent_size;
}

static Value grow_stack(VM *vm, int arg_count, Value *args) {
    assert(arg_count == 1);
    uintptr_t args_address = (uintptr_t)args;
    uintptr_t stack_begin = (uintptr_t)vm->stack;
    uintptr_t stack_end =
        stack_begin + sizeof(Value) * (size_t)vm->stack_capacity;
    assert(args_address < stack_begin || args_address >= stack_end);

    const int pushes = vm->stack_capacity + STACK_INIT_SIZE;
    for (int i = 0; i < pushes; i++) vm_push(vm, NULL_VAL);
    for (int i = 0; i < pushes; i++) (void)vm_pop(vm);
    gc_collect(vm);
    return args[0];
}

static Value assert_compact_stack(VM *vm, int arg_count, Value *args) {
    (void)arg_count;
    (void)args;
    int expected_top = 0;
    for (int i = 0; i < vm->frame_count; i++) {
        CallFrame *frame = &vm->frames[i];
        int reg_count = frame->closure->function->reg_count;
        if (reg_count <= 0) reg_count = MAX_REGISTERS;
        int frame_top = (int)(frame->slots - vm->stack) + reg_count;
        if (frame_top > expected_top) expected_top = frame_top;
    }
    assert(vm->stack_top == expected_top);
    /* A return leaves its registers above the top until the next collection
       clears them (see gc.c), so the high-water mark can be above the top. */
    assert(vm->stack_size >= expected_top);
    int high_water = vm->stack_size;
    gc_collect(vm);
    assert(vm->stack_size == expected_top);
    for (int i = expected_top; i < high_water; i++) {
        assert(vm->stack[i] == NULL_VAL);
    }
    return TRUE_VAL;
}

static void test_gc_barriers_and_host_roots(void) {
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjArray *parent = new_array(vm);
    array_push(vm, parent, NULL_VAL);
    VMRoot *root = vm_root_value(vm, OBJ_VAL(parent));
    assert(root != NULL);

    gc_minor_collect(vm);
    assert(((Obj *)parent)->is_old);

    ObjString *first = copy_string(vm, "first", 5);
    array_set(vm, parent, 0, OBJ_VAL(first));
    gc_minor_collect(vm);

    ObjString *second = copy_string(vm, "second", 6);
    array_set(vm, parent, 0, OBJ_VAL(second));
    gc_minor_collect(vm);
    gc_minor_collect(vm);

    Value retained = array_get(parent, 0);
    assert(IS_STRING(retained));
    assert(AS_STRING(retained)->length == 6);
    assert(memcmp(string_chars(vm, AS_STRING(retained)), "second", 6) == 0);

    assert(vm_root_get(root) == OBJ_VAL(parent));
    assert(vm_root_set(vm, root, retained));
    assert(vm_root_get(root) == retained);

    ObjString *grace = copy_string(vm, "newborn-intern", 14);
    gc_minor_collect(vm);
    vm_push(vm, OBJ_VAL(grace));
    assert(copy_string(vm, "newborn-intern", 14) == grace);
    vm_pop(vm);

    vm_unroot_value(vm, root);
    vm_delete(vm);
}

static void test_dict_cache_uses_owned_keys(void) {
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjDict *dict = new_dict(vm);
    VMRoot *dict_root = vm_root_value(vm, OBJ_VAL(dict));
    assert(dict_root != NULL);
    ObjString *canonical = copy_string(vm, "cache-key", 9);
    assert(dict_set(vm, dict, canonical, INT_VAL(7)));
    assert(dict->recent_keys[0] == canonical);
    assert(vm_set_global_value(vm, "cached_dict", OBJ_VAL(dict)));

    const char *lookup_source =
        "let suffix = \"key\"\n"
        "let dynamic_key = \"cache-\" + suffix\n"
        "let @cached_lookup = @cached_dict[dynamic_key]\n";
    assert(vm_interpret_named(vm, lookup_source, "<dict-cache-lookup-test>") ==
           INTERPRET_OK);
    Value lookup = NULL_VAL;
    assert(vm_get_global_value(vm, "cached_lookup", &lookup));
    assert(IS_INT(lookup) && AS_INT(lookup) == 7);
    assert(dict->recent_keys[0] == canonical);

    ObjString *left = copy_string(vm, "cache-", 6);
    vm_push(vm, OBJ_VAL(left));
    ObjString *right = copy_string(vm, "key", 3);
    vm_push(vm, OBJ_VAL(right));
    ObjString *temporary_rope = concat_strings(vm, left, right);
    vm_push(vm, OBJ_VAL(temporary_rope));
    assert(!dict_set(vm, dict, temporary_rope, INT_VAL(9)));
    assert(dict->recent_keys[0] == canonical);
    vm_pop(vm);
    vm_pop(vm);
    vm_pop(vm);

    gc_minor_collect(vm);
    gc_minor_collect(vm);
    assert(dict->recent_keys[0] == canonical);
    Value updated = NULL_VAL;
    assert(dict_get(dict, canonical, &updated));
    assert(IS_INT(updated) && AS_INT(updated) == 9);

    assert(dict_delete(dict, canonical));
    assert(dict->recent_keys[0] == NULL && dict->recent_keys[1] == NULL);

    /* The cache holds two keys. A write reaches both, and a third key takes
       the place of the older one. */
    ObjString *keys[3];
    for (int i = 0; i < 3; i++) {
        char name[] = "k0";
        name[1] = (char)('0' + i);
        keys[i] = copy_string(vm, name, 2);
        assert(dict_set(vm, dict, keys[i], INT_VAL(i)));
    }
    assert(dict->recent_keys[0] == keys[2] && dict->recent_keys[1] == keys[1]);
    assert(!dict_set(vm, dict, keys[1], INT_VAL(10)) && !dict_set(vm, dict, keys[2], INT_VAL(20)));
    assert(AS_INT(dict->recent_values[0]) == 20 && AS_INT(dict->recent_values[1]) == 10);
    assert(vm_interpret_named(vm,
        "let d = @cached_dict let @sum = 0\n"
        "for i in 0..3 @sum += d.k1 + d.k2 d.k1 = d.k1 + 1 @sum += d.k0 end\n",
        "two-keys.mg") == INTERPRET_OK);
    Value sum = NULL_VAL;
    assert(vm_get_global_value(vm, "sum", &sum) && AS_NUMBER(sum) == 93);
    assert(dict_delete(dict, keys[1]) && dict->recent_keys[0] == NULL && dict->recent_keys[1] == NULL);

    vm_unroot_value(vm, dict_root);
    vm_delete(vm);
}

static void test_major_collection_preempts_minor_for_newborns(void) {
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjString *kind = copy_string(vm, "ThresholdOrderKind", 18);
    assert(kind != NULL);
    assert(!kind->obj.is_old);
    assert(kind->obj.gc_age == 0);

    /*
     * Make the next string allocation cross both thresholds. A direct major
     * collection protects the newborn kind string; a minor followed by a
     * major would age and then sweep it before the second string is allocated.
     */
    vm->young_bytes = TEST_NURSERY_LIMIT;
    vm->next_gc = vm->bytes_allocated;
    ObjString *message = copy_string(vm, "threshold-order-message", 23);
    assert(message != NULL);
    assert(kind != message);
    assert(kind->obj.is_old);
    assert(kind->length == 18);
    assert(memcmp(string_chars(vm, kind), "ThresholdOrderKind", 18) == 0);

    ObjError *error = new_error(vm, kind, message, NULL, 17, NULL, NULL);
    VMRoot *root = vm_root_value(vm, OBJ_VAL(error));
    assert(root != NULL);
    gc_major_collect(vm);
    assert(error->kind == kind);
    assert(error->message == message);
    assert(memcmp(string_chars(vm, error->kind),
                  "ThresholdOrderKind", 18) == 0);
    assert(memcmp(string_chars(vm, error->message),
                  "threshold-order-message", 23) == 0);

    vm_unroot_value(vm, root);
    vm_delete(vm);
}

static void test_constructor_barriers_after_forced_promotion(void) {
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjString *type_name = copy_string(vm, "BarrierHandle", 13);
    vm_push(vm, OBJ_VAL(type_name));
    arm_minor_after_parent_alloc(vm, sizeof(ObjNativeHandle));
    ObjNativeHandle *handle = new_native_handle(vm, type_name, NULL, NULL);
    vm_pop(vm);

    assert(handle->obj.is_old);
    assert(handle->methods != NULL);
    assert(!handle->methods->obj.is_old);
    VMRoot *handle_root = vm_root_value(vm, OBJ_VAL(handle));
    assert(handle_root != NULL);
    gc_minor_collect(vm);
    assert(handle->methods->obj.is_old);
    vm_unroot_value(vm, handle_root);
    vm_delete(vm);

    vm = vm_new();
    assert(vm != NULL);

    ObjString *struct_name = copy_string(vm, "BarrierStruct", 13);
    vm_push(vm, OBJ_VAL(struct_name));
    arm_minor_after_parent_alloc(vm, sizeof(ObjStruct));
    ObjStruct *structure = new_struct(vm, struct_name);
    vm_pop(vm);

    assert(structure->obj.is_old);
    assert(structure->methods != NULL);
    assert(!structure->methods->obj.is_old);
    VMRoot *struct_root = vm_root_value(vm, OBJ_VAL(structure));
    assert(struct_root != NULL);
    gc_minor_collect(vm);
    assert(structure->methods->obj.is_old);
    vm_unroot_value(vm, struct_root);
    vm_delete(vm);
}

static Value arm_closure_capture_gc(VM *vm, int arg_count, Value *args) {
    (void)args;
    assert(arg_count == 0);
    arm_minor_after_parent_alloc(
        vm, sizeof(ObjClosure) + sizeof(ObjUpvalue *));
    return NULL_VAL;
}

static void test_closure_capture_barrier_after_forced_promotion(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "arm_closure_capture_gc",
                       arm_closure_capture_gc, 0, NULL, NULL);

    const char *source =
        "fn make_closure_barrier()\n"
        "    let captured = \"kept\"\n"
        "    arm_closure_capture_gc()\n"
        "    fn read_captured()\n"
        "        return captured\n"
        "    end\n"
        "    return read_captured\n"
        "end\n"
        "let @closure_barrier_saved = make_closure_barrier()\n";
    assert(vm_interpret_named(vm, source, "<closure-barrier-test>") ==
           INTERPRET_OK);

    Value saved = NULL_VAL;
    assert(vm_get_global_value(vm, "closure_barrier_saved", &saved));
    assert(IS_CLOSURE(saved));
    ObjClosure *closure = AS_CLOSURE(saved);
    assert(closure->obj.is_old);
    assert(closure->upvalue_count == 1);
    assert(closure->upvalues[0] != NULL);
    assert(!closure->upvalues[0]->obj.is_old);

    gc_minor_collect(vm);
    assert(closure->upvalues[0]->obj.is_old);
    vm_delete(vm);
}

typedef enum {
    SERIALIZED_NAME_EDGE,
    SERIALIZED_SOURCE_EDGE,
    SERIALIZED_CONSTANT_EDGE
} SerializedFunctionEdge;

static ObjString *set_serialized_edge(VM *vm, ObjFunction *function,
                                      SerializedFunctionEdge edge) {
    const char *text = NULL;
    switch (edge) {
        case SERIALIZED_NAME_EDGE:
            text = "runtime-api-serialized-name-edge";
            break;
        case SERIALIZED_SOURCE_EDGE:
            text = "runtime-api-serialized-source-edge";
            break;
        case SERIALIZED_CONSTANT_EDGE:
            text = "runtime-api-serialized-constant-edge";
            break;
    }

    ObjString *string = copy_string(vm, text, (int)strlen(text));
    switch (edge) {
        case SERIALIZED_NAME_EDGE:
            function->name = string;
            break;
        case SERIALIZED_SOURCE_EDGE:
            function->source_name = string;
            break;
        case SERIALIZED_CONSTANT_EDGE:
            assert(chunk_add_constant(&function->chunk, OBJ_VAL(string)) == 0);
            break;
    }
    gc_write_barrier(vm, (Obj *)function, OBJ_VAL(string));
    return string;
}

static void assert_serialized_edge_barrier(const char *path,
                                           SerializedFunctionEdge edge) {
    VM *writer = vm_new();
    assert(writer != NULL);
    ObjFunction *function = new_function(writer);
    VMRoot *writer_root = vm_root_value(writer, OBJ_VAL(function));
    assert(writer_root != NULL);
    function->reg_count = 1;
    chunk_write(&function->chunk, ENCODE_ABC(OP_RETURN, 0, 0, 0), 1);
    (void)set_serialized_edge(writer, function, edge);
    assert(vm_save_bytecode(writer, function, path));
    vm_unroot_value(writer, writer_root);
    vm_delete(writer);

    VM *reader = vm_new();
    assert(reader != NULL);
    arm_minor_after_parent_alloc(reader, sizeof(ObjFunction));
    ObjFunction *loaded = vm_load_bytecode(reader, path);
    assert(loaded != NULL);
    assert(loaded->obj.is_old);

    ObjString *child = NULL;
    switch (edge) {
        case SERIALIZED_NAME_EDGE:
            child = loaded->name;
            break;
        case SERIALIZED_SOURCE_EDGE:
            child = loaded->source_name;
            break;
        case SERIALIZED_CONSTANT_EDGE:
            assert(loaded->chunk.const_count == 1);
            assert(IS_STRING(loaded->chunk.constants[0]));
            child = AS_STRING(loaded->chunk.constants[0]);
            break;
    }
    assert(child != NULL);
    assert(!child->obj.is_old);

    VMRoot *reader_root = vm_root_value(reader, OBJ_VAL(loaded));
    assert(reader_root != NULL);
    gc_minor_collect(reader);
    assert(child->obj.is_old);
    vm_unroot_value(reader, reader_root);
    vm_delete(reader);
}

static void test_deserialized_function_barriers_after_forced_promotion(void) {
    const char *path = "tests/.runtime_api_gc_barrier.mgc";
    assert_serialized_edge_barrier(path, SERIALIZED_NAME_EDGE);
    assert_serialized_edge_barrier(path, SERIALIZED_SOURCE_EDGE);
    assert_serialized_edge_barrier(path, SERIALIZED_CONSTANT_EDGE);
    assert(remove(path) == 0);
}

static ObjFunction *new_bytecode_test_function(VM *vm, int reg_count,
                                                const Instruction *code,
                                                int count) {
    ObjFunction *function = new_function(vm);
    function->reg_count = reg_count;
    for (int i = 0; i < count; i++) {
        chunk_write(&function->chunk, code[i], 1);
    }
    return function;
}

static void assert_file_starts_with(const char *path, const char *prefix) {
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t length = strlen(prefix);
    char buffer[16];
    assert(length <= sizeof(buffer));
    assert(fread(buffer, 1, length, file) == length);
    assert(memcmp(buffer, prefix, length) == 0);
    assert(fclose(file) == 0);
}

static void test_bytecode_save_preflight_rejects_invalid_graphs(void) {
    const char *path = "tests/.runtime_api_invalid_save.mgc";
    const Instruction return_code[] = {
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjFunction *function =
        new_bytecode_test_function(vm, 1, return_code, 1);
    VMRoot *root = vm_root_value(vm, OBJ_VAL(function));
    assert(root != NULL);

    FILE *sentinel = fopen(path, "wb");
    assert(sentinel != NULL);
    assert(fwrite("keep", 1, 4, sentinel) == 4);
    assert(fclose(sentinel) == 0);

    int saved_count = function->chunk.count;
    function->chunk.count = -1;
    assert(!vm_save_bytecode(vm, function, path));
    function->chunk.count = saved_count;

    Instruction *saved_code = function->chunk.code;
    function->chunk.code = NULL;
    assert(!vm_save_bytecode(vm, function, path));
    function->chunk.code = saved_code;

    int *saved_lines = function->chunk.lines;
    function->chunk.lines = NULL;
    assert(!vm_save_bytecode(vm, function, path));
    function->chunk.lines = saved_lines;

    assert(chunk_add_constant(&function->chunk, OBJ_VAL(function)) == 0);
    assert(!vm_save_bytecode(vm, function, path));

    ObjArray *unsupported = new_array(vm);
    function->chunk.constants[0] = OBJ_VAL(unsupported);
    gc_write_barrier(vm, (Obj *)function, OBJ_VAL(unsupported));
    assert(!vm_save_bytecode(vm, function, path));

    Value *saved_constants = function->chunk.constants;
    function->chunk.constants = NULL;
    assert(!vm_save_bytecode(vm, function, path));
    function->chunk.constants = saved_constants;

    int saved_const_count = function->chunk.const_count;
    function->chunk.const_count = -1;
    assert(!vm_save_bytecode(vm, function, path));
    function->chunk.const_count = saved_const_count;

    assert_file_starts_with(path, "keep");
    assert(remove(path) == 0);
    vm_unroot_value(vm, root);
    vm_delete(vm);
}

#define TEST_BYTECODE_FUNCTION_DEPTH 65

static void test_bytecode_function_depth_limits(void) {
    const char *path = "tests/.runtime_api_depth.mgc";
    const Instruction return_code[] = {
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjFunction *functions[TEST_BYTECODE_FUNCTION_DEPTH];
    VMRoot *roots[TEST_BYTECODE_FUNCTION_DEPTH];
    for (int i = 0; i < TEST_BYTECODE_FUNCTION_DEPTH; i++) {
        functions[i] =
            new_bytecode_test_function(vm, 1, return_code, 1);
        roots[i] = vm_root_value(vm, OBJ_VAL(functions[i]));
        assert(roots[i] != NULL);
    }
    for (int i = 0; i + 1 < TEST_BYTECODE_FUNCTION_DEPTH; i++) {
        assert(chunk_add_constant(&functions[i]->chunk,
                                  OBJ_VAL(functions[i + 1])) == 0);
        gc_write_barrier(vm, (Obj *)functions[i],
                         OBJ_VAL(functions[i + 1]));
    }

    assert(vm_save_bytecode(vm, functions[1], path));
    assert(!vm_save_bytecode(vm, functions[0], path));
    assert(vm_load_bytecode(vm, path) != NULL);
    assert(remove(path) == 0);

    for (int i = TEST_BYTECODE_FUNCTION_DEPTH - 1; i >= 0; i--) {
        vm_unroot_value(vm, roots[i]);
    }
    vm_delete(vm);
}

static void write_test_item(FILE *file, const void *item, size_t size) {
    assert(fwrite(item, size, 1, file) == 1);
}

static void write_nested_bytecode_function(FILE *file, int remaining) {
    int zero = 0;
    int one = 1;
    int32_t null_string = -1;
    Instruction return_instruction =
        ENCODE_ABC(OP_RETURN, 0, 0, 0);

    write_test_item(file, &zero, sizeof(int));
    write_test_item(file, &zero, sizeof(int));
    write_test_item(file, &one, sizeof(int));
    write_test_item(file, &null_string, sizeof(int32_t));
    write_test_item(file, &null_string, sizeof(int32_t));
    write_test_item(file, &one, sizeof(int));
    write_test_item(file, &return_instruction, sizeof(Instruction));
    write_test_item(file, &one, sizeof(int));   /* line */
    write_test_item(file, &one, sizeof(int));   /* column */

    int constant_count = remaining > 1 ? 1 : 0;
    write_test_item(file, &constant_count, sizeof(int));
    if (constant_count != 0) {
        uint8_t function_type = 4;
        write_test_item(file, &function_type, sizeof(uint8_t));
        write_nested_bytecode_function(file, remaining - 1);
    }
}

/* Reading a string constant can run a collection while the rest of the
   constant array is still unread. Those slots must already hold valid values
   so the collector never follows leftover heap bytes. */
static void test_bytecode_load_collects_during_constants(void) {
    const char *path = "tests/.runtime_api_constants.mgc";
    int const_count;
    {
        VM *vm = vm_new();
        assert(vm != NULL);
        char source[1024];
        int used = 0;
        for (int i = 0; i < 16; i++) {
            used += snprintf(source + used, sizeof(source) - (size_t)used,
                             "let @c%d = \"constant %d\"\n", i, i);
        }
        ObjFunction *function = vm_compile(vm, source);
        assert(function != NULL);
        const_count = function->chunk.const_count;
        VMRoot *root = vm_root_value(vm, OBJ_VAL(function));
        assert(vm_save_bytecode(vm, function, path));
        vm_unroot_value(vm, root);
        vm_delete(vm);
    }

    VM *vm = vm_new();
    assert(vm != NULL);
    /* With the name interned, the function object is the only allocation
       before the constant array. */
    VMRoot *name_root = vm_root_value(vm, OBJ_VAL(copy_string(vm, "<script>", 8)));
    assert(name_root != NULL);

    /* Leave object-shaped garbage in the free blocks the constant array is
       likely to reuse. Allocators may pick any free block of a size, so
       fill many. */
    enum { JUNK_BLOCKS = 1024 };
    static Value *junk[JUNK_BLOCKS];
    for (int b = 0; b < JUNK_BLOCKS; b++) {
        junk[b] = (Value *)malloc(sizeof(Value) * (size_t)const_count);
        assert(junk[b] != NULL);
        for (int i = 0; i < const_count; i++) junk[b][i] = OBJ_VAL((Obj *)(uintptr_t)0x10);
    }
    for (int b = 0; b < JUNK_BLOCKS; b++) free(junk[b]);

    /* Run a minor collection on the first string constant. */
    vm->next_gc = SIZE_MAX;
    vm->young_bytes = TEST_NURSERY_LIMIT - sizeof(ObjFunction) - sizeof(ObjString) + 1;
    ObjFunction *loaded = vm_load_bytecode(vm, path);
    assert(loaded != NULL);
    assert(vm_run_function(vm, loaded) == INTERPRET_OK);
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "c15", &value));
    assert(IS_STRING(value) && AS_STRING(value)->length == 11);

    vm_unroot_value(vm, name_root);
    vm_delete(vm);
    assert(remove(path) == 0);
}

static void test_bytecode_load_rejects_excessive_depth(void) {
    const char *path = "tests/.runtime_api_excessive_depth.mgc";
    const uint32_t magic = 0x4D470000u | mg_bytecode_format();
    VM *vm = vm_new();
    assert(vm != NULL);
    /* One level less loads, so the depth alone is what gets a file refused. */
    for (int depth = TEST_BYTECODE_FUNCTION_DEPTH - 1; depth <= TEST_BYTECODE_FUNCTION_DEPTH;
         depth++) {
        FILE *file = fopen(path, "wb");
        assert(file != NULL);
        write_test_item(file, &magic, sizeof(uint32_t));
        write_nested_bytecode_function(file, depth);
        assert(fclose(file) == 0);
        bool loaded = vm_load_bytecode(vm, path) != NULL;
        assert(loaded == (depth < TEST_BYTECODE_FUNCTION_DEPTH));
    }
    assert(strstr(vm_last_error(vm), "truncated, damaged or fails verification") != NULL);
    vm_delete(vm);
    assert(remove(path) == 0);
}

static bool try_save_bytecode_shape(VM *vm, const char *path,
                                    int reg_count,
                                    const Instruction *code, int count) {
    ObjFunction *function =
        new_bytecode_test_function(vm, reg_count, code, count);
    VMRoot *root = vm_root_value(vm, OBJ_VAL(function));
    assert(root != NULL);
    bool result = vm_save_bytecode(vm, function, path);
    vm_unroot_value(vm, root);
    return result;
}

static void test_bytecode_instruction_boundaries(void) {
    const char *path = "tests/.runtime_api_instruction_shape.mgc";
    VM *vm = vm_new();
    assert(vm != NULL);

    const Instruction fallthrough[] = {
        ENCODE_ABC(OP_LOADNIL, 0, 0, 0),
    };
    assert(!try_save_bytecode_shape(vm, path, 1, fallthrough, 1));

    const Instruction skip_past_end[] = {
        ENCODE_ABC(OP_LOADBOOL, 0, 1, 1),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    assert(!try_save_bytecode_shape(vm, path, 1, skip_past_end, 2));

    const Instruction standalone_aux[] = {
        ENCODE_ABC(OP_AUX, 0, 0, 0),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    assert(!try_save_bytecode_shape(vm, path, 1, standalone_aux, 2));

    ObjFunction *inner = new_function(vm);
    VMRoot *inner_root = vm_root_value(vm, OBJ_VAL(inner));
    assert(inner_root != NULL);
    inner->reg_count = 1;
    inner->upvalue_count = 1;
    chunk_write(&inner->chunk, ENCODE_ABC(OP_RETURN, 0, 0, 0), 1);

    const Instruction metadata_jump[] = {
        ENCODE_sBx(OP_JMP, 1),
        ENCODE_ABx(OP_CLOSURE, 0, 0),
        ENCODE_ABC(1, 0, 0, 0),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    ObjFunction *outer =
        new_bytecode_test_function(vm, 1, metadata_jump, 4);
    VMRoot *outer_root = vm_root_value(vm, OBJ_VAL(outer));
    assert(outer_root != NULL);
    assert(chunk_add_constant(&outer->chunk, OBJ_VAL(inner)) == 0);
    gc_write_barrier(vm, (Obj *)outer, OBJ_VAL(inner));
    assert(!vm_save_bytecode(vm, outer, path));
    vm_unroot_value(vm, outer_root);
    vm_unroot_value(vm, inner_root);

    /* A field slot needs its AUX name word, which must be a string constant.
       The slot itself can be anything: the VM checks it against the name. */
    const Instruction unguarded_field[] = {
        ENCODE_ABC(OP_SETFIELD_IDX, 0, 1, 255),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    assert(!try_save_bytecode_shape(vm, path, 2, unguarded_field, 2));

    ObjFunction *guarded = new_bytecode_test_function(vm, 2, (Instruction[]){
        ENCODE_ABC(OP_SETFIELD_IDX, 0, 1, 255),
        ENCODE_ABx(OP_AUX, 0, 0),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    }, 3);
    VMRoot *guarded_root = vm_root_value(vm, OBJ_VAL(guarded));
    assert(guarded_root != NULL);
    ObjString *field_name = copy_string(vm, "x", 1);
    assert(chunk_add_constant(&guarded->chunk, OBJ_VAL(field_name)) == 0);
    gc_write_barrier(vm, (Obj *)guarded, OBJ_VAL(field_name));
    assert(vm_save_bytecode(vm, guarded, path));
    assert(vm_load_bytecode(vm, path) != NULL);
    vm_unroot_value(vm, guarded_root);

    /* The wide field forms also take their name from an AUX word, which
       must name a string constant. */
    const Instruction nameless_wide_field[] = {
        ENCODE_ABC(OP_GETFIELD_W, 0, 1, 0),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    assert(!try_save_bytecode_shape(vm, path, 2, nameless_wide_field, 2));

    const Instruction wide_field[] = {
        ENCODE_ABC(OP_SETFIELD_W, 0, 1, 0),
        ENCODE_ABx(OP_AUX, 0, 0),
        ENCODE_ABC(OP_RETURN, 0, 0, 0),
    };
    ObjFunction *number_named = new_bytecode_test_function(vm, 2, wide_field, 3);
    VMRoot *number_named_root = vm_root_value(vm, OBJ_VAL(number_named));
    assert(number_named_root != NULL);
    assert(chunk_add_constant(&number_named->chunk, NUMBER_VAL(7)) == 0);
    assert(!vm_save_bytecode(vm, number_named, path));
    vm_unroot_value(vm, number_named_root);

    ObjFunction *string_named = new_bytecode_test_function(vm, 2, wide_field, 3);
    VMRoot *string_named_root = vm_root_value(vm, OBJ_VAL(string_named));
    assert(string_named_root != NULL);
    ObjString *wide_name = copy_string(vm, "y", 1);
    assert(chunk_add_constant(&string_named->chunk, OBJ_VAL(wide_name)) == 0);
    gc_write_barrier(vm, (Obj *)string_named, OBJ_VAL(wide_name));
    assert(vm_save_bytecode(vm, string_named, path));
    assert(vm_load_bytecode(vm, path) != NULL);
    vm_unroot_value(vm, string_named_root);

    ObjFunction *upvalue_function =
        new_bytecode_test_function(vm, 1, (Instruction[]){
            ENCODE_ABC(OP_GETUPVAL, 0, 1, 0),
            ENCODE_ABC(OP_RETURN, 0, 0, 0),
        }, 2);
    VMRoot *upvalue_root =
        vm_root_value(vm, OBJ_VAL(upvalue_function));
    assert(upvalue_root != NULL);
    upvalue_function->upvalue_count = 2;
    assert(vm_save_bytecode(vm, upvalue_function, path));
    assert(vm_load_bytecode(vm, path) != NULL);
    vm_unroot_value(vm, upvalue_root);

    assert(remove(path) == 0);
    vm_delete(vm);
}

static void test_interpolated_escape_line_tracking(void) {
    const char *source =
        "_\"left\\\n"
        "right\"\n"
        "let value = 1\n";
    Scanner scanner;
    scanner_init(&scanner, source);

    Token interpolated = scan_token(&scanner);
    assert(interpolated.type == TOKEN_INTERP_STRING);
    Token let_token = scan_token(&scanner);
    assert(let_token.type == TOKEN_LET);
    assert(let_token.line == 3);
}

static void test_string_and_global_api(void) {
    VM *vm = vm_new();
    assert(vm != NULL);

    ObjString *left = copy_string(vm, "ab", 2);
    vm_push(vm, OBJ_VAL(left));
    ObjString *right = copy_string(vm, "cd", 2);
    vm_push(vm, OBJ_VAL(right));
    ObjString *rope = concat_strings(vm, left, right);
    vm_pop(vm);
    vm_pop(vm);

    char buffer[5];
    size_t required = 0;
    assert(vm_string_length(OBJ_VAL(rope)) == 4);
    assert(vm_string_copy(vm, OBJ_VAL(rope), buffer, sizeof(buffer), &required));
    assert(required == sizeof(buffer));
    assert(memcmp(buffer, "abcd", sizeof(buffer)) == 0);

    assert(vm_set_global_value(vm, "answer", INT_VAL(1)));
    assert(vm_set_global_value(vm, "answer", INT_VAL(2)));
    Value answer = NULL_VAL;
    assert(vm_get_global_value(vm, "answer", &answer));
    assert(IS_INT(answer) && AS_INT(answer) == 2);

    vm_delete(vm);
}

static void test_stack_relocation_and_error_unwind(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "grow_stack", grow_stack, 1, NULL, NULL);
    ObjNativeHandle *stable_handle =
        vm_new_native_handle(vm, "StableHandle", NULL, NULL);
    assert(stable_handle != NULL);
    assert(vm_native_handle_set_method(vm, stable_handle, "grow",
                                       grow_stack, 1, NULL, NULL));
    assert(vm_set_global_value(vm, "stable_handle",
                               vm_native_handle_value(stable_handle)));

    const char *grow_source =
        "let captured = 41\n"
        "fn read_captured()\n"
        "    return captured\n"
        "end\n"
        "let @native_arg_after_growth = grow_stack(\"stable\")\n"
        "let @native_handle_after_growth = @stable_handle.grow()\n"
        "let @after_growth = read_captured()\n";
    assert(vm_interpret_named(vm, grow_source, "<api-stack-test>") == INTERPRET_OK);

    Value after_growth = NULL_VAL;
    assert(vm_get_global_value(vm, "after_growth", &after_growth));
    assert(IS_NUMBER(after_growth) && AS_NUMBER(after_growth) == 41);
    Value native_arg_after_growth = NULL_VAL;
    assert(vm_get_global_value(vm, "native_arg_after_growth",
                               &native_arg_after_growth));
    assert(IS_STRING(native_arg_after_growth));
    assert(AS_STRING(native_arg_after_growth)->length == 6);
    assert(memcmp(string_chars(vm, AS_STRING(native_arg_after_growth)),
                  "stable", 6) == 0);
    Value native_handle_after_growth = NULL_VAL;
    assert(vm_get_global_value(vm, "native_handle_after_growth",
                               &native_handle_after_growth));
    assert(IS_NATIVE_HANDLE(native_handle_after_growth));
    assert(AS_NATIVE_HANDLE(native_handle_after_growth) == stable_handle);

    const char *failing_source =
        "let captured = \"kept\"\n"
        "fn saved_reader()\n"
        "    return captured\n"
        "end\n"
        "let @saved_reader = saved_reader\n"
        "error(\"expected test failure\")\n";
    assert(vm_interpret_named(vm, failing_source, "<api-unwind-test>") ==
           INTERPRET_RUNTIME_ERROR);

    const char *reuse_source = "let @after_error = @saved_reader()\n";
    assert(vm_interpret_named(vm, reuse_source, "<api-reuse-test>") == INTERPRET_OK);
    Value after_error = NULL_VAL;
    assert(vm_get_global_value(vm, "after_error", &after_error));
    assert(IS_STRING(after_error));
    assert(AS_STRING(after_error)->length == 4);
    assert(memcmp(string_chars(vm, AS_STRING(after_error)), "kept", 4) == 0);

    vm_delete(vm);
}

static void test_return_releases_dead_stack_windows(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "assert_compact_stack", assert_compact_stack,
                       0, NULL, NULL);

    const char *source =
        "fn wide_frame()\n"
        "    let a00 = 0\n"
        "    let a01 = 1\n"
        "    let a02 = 2\n"
        "    let a03 = 3\n"
        "    let a04 = 4\n"
        "    let a05 = 5\n"
        "    let a06 = 6\n"
        "    let a07 = 7\n"
        "    let a08 = 8\n"
        "    let a09 = 9\n"
        "    let a10 = 10\n"
        "    let a11 = 11\n"
        "    let a12 = 12\n"
        "    let a13 = 13\n"
        "    let a14 = 14\n"
        "    let a15 = 15\n"
        "    return a00 + a15\n"
        "end\n"
        "fn caller()\n"
        "    let value = wide_frame()\n"
        "    assert_compact_stack()\n"
        "    return value\n"
        "end\n"
        "let @compact_result = caller()\n";
    assert(vm_interpret_named(vm, source, "<api-return-stack-test>") ==
           INTERPRET_OK);
    Value result = NULL_VAL;
    assert(vm_get_global_value(vm, "compact_result", &result));
    assert(IS_NUMBER(result) && AS_NUMBER(result) == 15);
    vm_delete(vm);
}

static void test_ffi_glue_null_inputs(void) {
    mg_runtime_error_simple(NULL, NULL);
    assert(mg_get_native_userdata(NULL) == NULL);
}

static char *make_large_nested_compile_source(size_t literal_size) {
    static const char *prefix =
        "let @compiler_gc_before = 11\n"
        "fn compiler_gc_nested()\n";
    static const char *line_prefixes[] = {
        "    let first = \"",
        "    let second = \"",
        "    let third = \"",
        "    let fourth = \"",
        "    let fifth = \"",
        "    let last = \"",
    };
    static const char *suffix =
        "    return len(first) + len(last)\n"
        "end\n"
        "let @compiler_gc_result = compiler_gc_nested()\n"
        "let @compiler_gc_after = 22\n";
    const size_t literal_count = sizeof(line_prefixes) / sizeof(line_prefixes[0]);
    size_t total = strlen(prefix) + strlen(suffix) + 1;
    for (size_t i = 0; i < literal_count; i++) {
        size_t overhead = strlen(line_prefixes[i]) + 2; /* closing quote + newline */
        assert(literal_size <= SIZE_MAX - total - overhead);
        total += literal_size + overhead;
    }

    char *source = (char *)malloc(total);
    assert(source != NULL);
    char *cursor = source;
    size_t prefix_len = strlen(prefix);
    memcpy(cursor, prefix, prefix_len);
    cursor += prefix_len;
    for (size_t i = 0; i < literal_count; i++) {
        size_t line_prefix_len = strlen(line_prefixes[i]);
        memcpy(cursor, line_prefixes[i], line_prefix_len);
        cursor += line_prefix_len;
        memset(cursor, (int)('a' + i), literal_size);
        cursor += literal_size;
        *cursor++ = '"';
        *cursor++ = '\n';
    }
    size_t suffix_len = strlen(suffix);
    memcpy(cursor, suffix, suffix_len);
    cursor += suffix_len;
    *cursor = '\0';
    assert((size_t)(cursor - source) + 1 == total);
    return source;
}

static void preintern_compiler_builtins(VM *vm) {
    static const char *builtins[] = {
        "print", "len", "push", "type", "tostring", "tonumber",
        "assert", "error", "input", "Err", "Error", "math", "string",
        "array", "dict", "io", "fs", "path", "os", "process", "task",
        "vm", "coroutine", "__builtin_print", "__builtin_len",
        "__builtin_push", "__builtin_type", "__builtin_tostring",
        "__builtin_tonumber", "__ffi_bind"
    };
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        (void)copy_string(vm, builtins[i], (int)strlen(builtins[i]));
    }
}

static char *make_compiler_global_root_source(size_t literal_size) {
    static const char *prefix =
        "extern const compiler_gc_host_value: number\n"
        "let filler = \"";
    static const char *suffix =
        "\"\n"
        "let second_filler = \"force-major-collection\"\n"
        "let @compiler_gc_host_copy = compiler_gc_host_value\n";
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    assert(literal_size <= SIZE_MAX - prefix_len - suffix_len - 1);
    size_t total = prefix_len + literal_size + suffix_len + 1;
    char *source = (char *)malloc(total);
    assert(source != NULL);
    memcpy(source, prefix, prefix_len);
    memset(source + prefix_len, 'g', literal_size);
    memcpy(source + prefix_len + literal_size, suffix, suffix_len + 1);
    return source;
}

static void test_compiler_global_names_are_gc_roots(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm->stack_size == 0);
    assert(vm->stack_top == 0);
    preintern_compiler_builtins(vm);

    /*
     * compiler_init allocates one function and one unique name string, then
     * the extern declaration allocates its analysis-only name. Put those three
     * allocations exactly on the nursery boundary. The large following
     * literal triggers a minor collection, and its external character storage
     * makes the next string allocation trigger a major collection.
     */
    size_t setup_size = sizeof(ObjFunction) + 2 * sizeof(ObjString);
    assert(setup_size < TEST_NURSERY_LIMIT);
    vm->young_bytes = TEST_NURSERY_LIMIT - setup_size;
    assert(vm->next_gc < SIZE_MAX - 65536);
    size_t literal_size = vm->next_gc + 65536;
    char *source = make_compiler_global_root_source(literal_size);
    ObjFunction *function = vm_compile_named(
        vm, source, "<compiler-global-root-test>");
    free(source);

    assert(function != NULL);
    assert(vm->host_roots == NULL);
    assert(vm->stack_size == 0);
    assert(vm->stack_top == 0);
    vm_delete(vm);
}

static void test_active_compiler_functions_are_gc_roots(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm->host_roots == NULL);

    /*
     * Size literals from the current major-GC threshold so compilation
     * deterministically crosses multiple major collections without relying on
     * a platform-specific VM initialization footprint.
     */
    assert(vm->next_gc < SIZE_MAX - 65536);
    size_t literal_size = vm->next_gc + 65536;
    char *source = make_large_nested_compile_source(literal_size);
    assert(vm_interpret_named(vm, source, "<compiler-gc-root-test>") ==
           INTERPRET_OK);
    free(source);

    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "compiler_gc_before", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 11);
    assert(vm_get_global_value(vm, "compiler_gc_result", &value));
    assert(IS_NUMERIC(value));
    assert(AS_NUMBER(value) == (double)(literal_size * 2));
    assert(vm_get_global_value(vm, "compiler_gc_after", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 22);
    assert(vm->host_roots == NULL);
    assert(vm->stack_size == 0);
    assert(vm->stack_top == 0);

    /* Compiler failures must release the active-function root as well. */
    assert(vm_compile(vm, "break\n") == NULL);
    assert(vm->host_roots == NULL);
    assert(vm->stack_size == 0);
    assert(vm->stack_top == 0);

    vm_delete(vm);
}

static bool function_contains_opcode_pair(ObjFunction *function,
                                          OpCode first, OpCode second) {
    for (int i = 0; i + 1 < function->chunk.count; i++) {
        if ((OpCode)GET_OPCODE(function->chunk.code[i]) == first &&
            (OpCode)GET_OPCODE(function->chunk.code[i + 1]) == second) {
            return true;
        }
    }
    for (int i = 0; i < function->chunk.const_count; i++) {
        Value constant = function->chunk.constants[i];
        if (IS_FUNCTION(constant) &&
            function_contains_opcode_pair(AS_FUNCTION(constant),
                                          first, second)) {
            return true;
        }
    }
    return false;
}

static bool function_contains_opcode(ObjFunction *function, OpCode op) {
    for (int i = 0; i < function->chunk.count; i++) {
        if ((OpCode)GET_OPCODE(function->chunk.code[i]) == op) return true;
    }
    for (int i = 0; i < function->chunk.const_count; i++) {
        Value constant = function->chunk.constants[i];
        if (IS_FUNCTION(constant) && function_contains_opcode(AS_FUNCTION(constant), op)) {
            return true;
        }
    }
    return false;
}

/* Every fused `?` instruction is followed by a TESTERRJMP over an error path
   of exactly MG_FUSED_ERROR_PATH_WORDS instructions. */
static bool fused_error_paths_are_fixed(ObjFunction *function) {
    for (int i = 0; i < function->chunk.count; i++) {
        OpCode op = (OpCode)GET_OPCODE(function->chunk.code[i]);
        if (op != OP_GETFIELD_PROP && op != OP_ADDLOCAL_FIELD_PROP &&
            op != OP_SUBLOCAL_FIELD_PROP) {
            continue;
        }
        if (i + 1 >= function->chunk.count) return false;
        Instruction test = function->chunk.code[i + 1];
        if ((OpCode)GET_OPCODE(test) != OP_TESTERRJMP ||
            GET_AsBx_sBx(test) != MG_FUSED_ERROR_PATH_WORDS) {
            return false;
        }
    }
    for (int i = 0; i < function->chunk.const_count; i++) {
        Value constant = function->chunk.constants[i];
        if (IS_FUNCTION(constant) && !fused_error_paths_are_fixed(AS_FUNCTION(constant))) {
            return false;
        }
    }
    return true;
}

static void test_fused_question_layout(void) {
    /* Where the error path needs no cleanup, `?` lookups use the fused
       instructions: at top level, in a function, and inside try (whose
       two-instruction path is padded). */
    static const char *plain =
        "let config = &< value = 7 >\n"
        "let total = 0\n"
        "for i in 0..3\n"
        "    total = total + config<\"value\">?\n"
        "end\n"
        "fn in_function(d)\n"
        "    let t = 0\n"
        "    t = t - d<\"value\">?\n"
        "    return t\n"
        "end\n"
        "fn in_try(d)\n"
        "    try\n"
        "        let v = d<\"missing\">?\n"
        "        return v\n"
        "    catch e\n"
        "        return -1\n"
        "    end\n"
        "end\n"
        "let @plain_result = total + in_function(config)? + in_try(config)?\n";
    /* With a defer to run or a captured local to close, the path is longer,
       so GETFIELD_TRY and an ordinary TESTERRJMP are used instead. */
    static const char *cleanup =
        "fn with_defer(d, log)\n"
        "    defer push(log, \"cleanup\")\n"
        "    let t = 1\n"
        "    t = t + d<\"value\">?\n"
        "    return t\n"
        "end\n"
        "fn with_capture(d)\n"
        "    let t = 2\n"
        "    let read = fn() return t end\n"
        "    t = t + d<\"value\">?\n"
        "    return read()\n"
        "end\n"
        "fn missing_with_defer(d, log)\n"
        "    defer push(log, \"missing cleanup\")\n"
        "    return d<\"missing\">?\n"
        "end\n"
        "let log = []\n"
        "let config = &< value = 7 >\n"
        "let v, e = missing_with_defer(config, log)\n"
        "let @cleanup_result = with_defer(config, log)? + with_capture(config)?\n"
        "let @cleanup_log = len(log)\n"
        "let @cleanup_kind = e.kind\n";

    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *function = vm_compile_named(vm, plain, "<fused-layout-plain>");
    assert(function != NULL);
    assert(function_contains_opcode(function, OP_ADDLOCAL_FIELD_PROP));
    assert(function_contains_opcode(function, OP_SUBLOCAL_FIELD_PROP));
    assert(function_contains_opcode(function, OP_GETFIELD_PROP));
    assert(fused_error_paths_are_fixed(function));
    assert(vm_run_function(vm, function) == INTERPRET_OK);
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "plain_result", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 21.0 - 7.0 - 1.0);
    vm_delete(vm);

    vm = vm_new();
    assert(vm != NULL);
    function = vm_compile_named(vm, cleanup, "<fused-layout-cleanup>");
    assert(function != NULL);
    assert(!function_contains_opcode(function, OP_ADDLOCAL_FIELD_PROP));
    assert(!function_contains_opcode(function, OP_GETFIELD_PROP));
    assert(function_contains_opcode(function, OP_GETFIELD_TRY));
    assert(vm_run_function(vm, function) == INTERPRET_OK);
    assert(vm_get_global_value(vm, "cleanup_result", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 8.0 + 9.0);
    assert(vm_get_global_value(vm, "cleanup_log", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 2.0);
    assert(vm_get_global_value(vm, "cleanup_kind", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "KeyError") == 0);
    vm_delete(vm);
}

static void test_numbers_ignore_locale(void) {
    /* A host program may switch the C locale to one whose decimal separator
       is ','. Literals, printing and tonumber must still use '.'. */
    static const char *locales[] = {"de-DE", "de_DE.UTF-8", "de_DE.utf8", "de_DE",
                                    "fr_FR.UTF-8", "fr_FR.utf8", NULL};
    const char *set = NULL;
    for (int i = 0; locales[i] && !set; i++) set = setlocale(LC_ALL, locales[i]);
    if (!set || strcmp(localeconv()->decimal_point, ",") != 0) {
        printf("test_numbers_ignore_locale: no ',' locale available, skipped\n");
        setlocale(LC_ALL, "C");
        return;
    }
    VM *vm = vm_new();
    assert(vm != NULL);
    static const char *source =
        "let @literal = 3.14\n"
        "let @sum = 0.5 + 0.25\n"
        "let @text = tostring(2.5) + \" \" + tostring(1 / 3) + \" \" + _\"{0.125}\"\n"
        "let @parsed = tonumber(\"2.5\")\n"
        "let @comma = tonumber(\"2,5\")\n";
    assert(vm_interpret_named(vm, source, "<locale-test>") == INTERPRET_OK);
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "literal", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 3.14);
    assert(vm_get_global_value(vm, "sum", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 0.75);
    assert(vm_get_global_value(vm, "text", &value));
    assert(IS_STRING(value));
    size_t text_length = 0;
    char *text = format_value(value, &text_length);
    assert(text != NULL && strcmp(text, "2.5 0.3333333333333333 0.125") == 0);
    free(text);
    assert(vm_get_global_value(vm, "parsed", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 2.5);
    assert(vm_get_global_value(vm, "comma", &value));
    assert(IS_NULL(value));
    vm_delete(vm);
    setlocale(LC_ALL, "C");
}

static void test_deadline_interrupts_join(void) {
    /* A script waiting in vm.join for a child that never finishes still
       stops at its own deadline. vm.spawn finds the child next to the
       script's name. */
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_set_deadline(vm, 200);
    static const char *source =
        "let child = vm.spawn(\"infinite_child.mg\")\n"
        "let value, err = vm.join(child)\n"
        "let @after_join = true\n";
    assert(vm_interpret_named(vm, source, "tests/fixtures/join_deadline_api.mg") ==
           INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "DeadlineError") == 0);
    Value value = NULL_VAL;
    assert(!vm_get_global_value(vm, "after_join", &value));
    vm_delete(vm);
}

/* A thread that asks a VM to cancel after a delay, like a host's Stop
   button. */
typedef struct {
    VM *vm;
    int delay_ms;
} CancelLater;

#ifdef _WIN32
static DWORD WINAPI cancel_later_main(LPVOID arg) {
    CancelLater *later = (CancelLater *)arg;
    Sleep((DWORD)later->delay_ms);
    vm_request_cancel(later->vm);
    return 0;
}
#else
static void *cancel_later_main(void *arg) {
    CancelLater *later = (CancelLater *)arg;
    struct timespec pause = {later->delay_ms / 1000, (long)(later->delay_ms % 1000) * 1000000L};
    nanosleep(&pause, NULL);
    vm_request_cancel(later->vm);
    return NULL;
}
#endif

static InterpretResult interpret_cancelled_after(VM *vm, int delay_ms, const char *source,
                                                 const char *name) {
    CancelLater later = {vm, delay_ms};
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, cancel_later_main, &later, 0, NULL);
    assert(thread != NULL);
#else
    pthread_t thread;
    assert(pthread_create(&thread, NULL, cancel_later_main, &later) == 0);
#endif
    InterpretResult result = vm_interpret_named(vm, source, name);
#ifdef _WIN32
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
#else
    pthread_join(thread, NULL);
#endif
    return result;
}

static void test_host_cancel(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(!vm_cancel_requested(vm));
    assert(interpret_cancelled_after(vm, 100, "let n = 0\nloop\n    n = n + 1\nend\n",
                                     "<cancel-loop>") == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "CancelledError") == 0);
    assert(vm_cancel_requested(vm));

    /* The request stays, so the next run stops at its first check, until
       the host clears it. */
    static const char *counting =
        "let total = 0\n"
        "for i in 0..100000\n"
        "    total = total + i\n"
        "end\n"
        "let @counted = total\n";
    assert(vm_interpret_named(vm, counting, "<cancel-sticky>") == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "CancelledError") == 0);
    vm_clear_cancel(vm);
    assert(!vm_cancel_requested(vm));
    assert(vm_interpret_named(vm, counting, "<cancel-cleared>") == INTERPRET_OK);
    vm_delete(vm);
}

static void test_host_cancel_stops_join_and_children(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    /* A script waiting in vm.join stops. */
    static const char *waiting =
        "let child = vm.spawn(\"infinite_child.mg\")\n"
        "let value, err = vm.join(child)\n"
        "let @after_join = true\n";
    assert(interpret_cancelled_after(vm, 100, waiting, "tests/fixtures/cancel_join_api.mg") ==
           INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "CancelledError") == 0);
    Value value = NULL_VAL;
    assert(!vm_get_global_value(vm, "after_join", &value));
    vm_clear_cancel(vm);

    /* A child the script never waited for is cancelled with it. */
    static const char *busy =
        "let @child = vm.spawn(\"infinite_child.mg\")\n"
        "let n = 0\n"
        "loop\n"
        "    n = n + 1\n"
        "end\n";
    assert(interpret_cancelled_after(vm, 100, busy, "tests/fixtures/cancel_children_api.mg") ==
           INTERPRET_RUNTIME_ERROR);
    vm_clear_cancel(vm);
    static const char *check =
        "let ok, err = vm.join(@child, 5000)\n"
        "let @child_kind = err.kind\n";
    assert(vm_interpret_named(vm, check, "tests/fixtures/cancel_check_api.mg") == INTERPRET_OK);
    assert(vm_get_global_value(vm, "child_kind", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "CancelledError") == 0);
    vm_delete(vm);
}

/* The language server, driven in process: each message's responses and
   notifications are collected, one per line. */
typedef struct {
    char text[65536];
    size_t length;
} LspCapture;

static void lsp_capture(const char *json, void *userdata) {
    LspCapture *capture = (LspCapture *)userdata;
    size_t length = strlen(json);
    assert(capture->length + length + 2 < sizeof(capture->text));
    memcpy(capture->text + capture->length, json, length);
    capture->length += length;
    capture->text[capture->length++] = '\n';
    capture->text[capture->length] = '\0';
}

static const char *lsp_send(LspCapture *capture, const char *message, int *exit_code) {
    capture->length = 0;
    capture->text[0] = '\0';
    int code = mg_lsp_handle_message(message);
    if (exit_code) *exit_code = code;
    return capture->text;
}

static void test_language_server(void) {
    static LspCapture capture;
    mg_lsp_reset();
    mg_lsp_set_sink(lsp_capture, &capture);
    int code = 0;
    const char *out;

    /* Ids come back as the client wrote them, numbers or strings. */
    out = lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}",
                   &code);
    assert(code == -1);
    assert(strstr(out, "\"id\":1,") != NULL);
    assert(strstr(out, "\"enumMember\"") != NULL && strstr(out, "\"defaultLibrary\"") != NULL);
    out = lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}", NULL);
    assert(out[0] == '\0');

    /* An unknown request gets "method not found"; an unknown notification
       gets nothing. */
    out = lsp_send(&capture,
                   "{\"jsonrpc\":\"2.0\",\"id\":\"req-7\",\"method\":\"workspace/unknown\"}", NULL);
    assert(strstr(out, "\"id\":\"req-7\"") != NULL && strstr(out, "-32601") != NULL);
    out = lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"method\":\"$/cancelRequest\",\"params\":{}}",
                   NULL);
    assert(out[0] == '\0');

    /* Diagnostics mark the exact text, with the hint and a related place. */
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":"
        "{\"uri\":\"untitled:a\",\"languageId\":\"magnesium\",\"version\":1,"
        "\"text\":\"let total = 0\\nprint(totl)\\n\"}}}", NULL);
    assert(strstr(out, "publishDiagnostics") != NULL);
    assert(strstr(out, "\"start\":{\"line\":1,\"character\":6},"
                       "\"end\":{\"line\":1,\"character\":10}") != NULL);
    assert(strstr(out, "Undefined variable 'totl'.\\nhint: The closest name is 'total'.") != NULL);
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":"
        "{\"uri\":\"untitled:a\",\"version\":2},\"contentChanges\":[{"
        "\"text\":\"let items = [1, 2\\nprint(items)\\n\"}]}}", NULL);
    assert(strstr(out, "Expected ']' to close the array.") != NULL);
    assert(strstr(out, "\"relatedInformation\":[{\"location\":{\"uri\":\"untitled:a\","
                       "\"range\":{\"start\":{\"line\":0,\"character\":12}") != NULL);
    assert(strstr(out, "the array starts here") != NULL);
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didChange\",\"params\":{\"textDocument\":"
        "{\"uri\":\"untitled:a\",\"version\":3},\"contentChanges\":[{"
        "\"text\":\"fn add(a, b)\\n    return a + b\\nend\\nlet total = add(1, 2)\\n"
        "print(math.sqrt(total))\\n\"}]}}", NULL);
    assert(strstr(out, "\"diagnostics\":[]") != NULL);

    /* Semantic tokens: names only, with standard types and modifiers. */
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/semanticTokens/full\","
        "\"params\":{\"textDocument\":{\"uri\":\"untitled:a\"}}}", NULL);
    assert(strstr(out, "\"data\":[0,3,3,5,1,0,4,1,7,1,0,3,1,7,1,1,11,1,7,0,0,4,1,7,0,"
                       "2,4,5,8,1,0,8,3,5,0,1,0,5,5,4,0,6,4,0,4,0,5,4,5,4,0,5,5,8,0]") != NULL);

    /* The formatter indents a while loop, and completion knows while, step
       and the bit module. */
    lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":"
        "{\"uri\":\"untitled:b\",\"languageId\":\"magnesium\",\"version\":1,"
        "\"text\":\"while n < 3\\nn += 1\\nend\\nbit.\\n\"}}}", NULL);
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/formatting\","
        "\"params\":{\"textDocument\":{\"uri\":\"untitled:b\"}}}", NULL);
    assert(strstr(out, "\"newText\":\"while n < 3\\n    n += 1\\nend\\nbit.\\n\"") != NULL);
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"textDocument/completion\",\"params\":{"
        "\"textDocument\":{\"uri\":\"untitled:b\"},\"position\":{\"line\":3,\"character\":4}}}",
        NULL);
    assert(strstr(out, "\"label\":\"band\"") != NULL && strstr(out, "\"label\":\"while\"") == NULL);
    out = lsp_send(&capture,
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"textDocument/hover\",\"params\":{"
        "\"textDocument\":{\"uri\":\"untitled:b\"},\"position\":{\"line\":0,\"character\":2}}}",
        NULL);
    assert(strstr(out, "Repeats its body while the condition is true") != NULL);

    /* exit says whether shutdown came first. */
    lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}", &code);
    assert(code == 1);
    out = lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"shutdown\"}", NULL);
    assert(strstr(out, "\"id\":6,\"result\":null") != NULL);
    lsp_send(&capture, "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}", &code);
    assert(code == 0);

    mg_lsp_set_sink(NULL, NULL);
    mg_lsp_reset();
}

/* A failed compile keeps every error with its place, label, hint and
   related place, and the first one is also the last error. */
static void test_compile_errors(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    static const char *source =
        "let total = 0\n"
        "print(totl)\n"
        "const LIMIT = 3\n"
        "LIMIT = 4\n";
    assert(vm_compile_named(vm, source, "errors_api.mg") == NULL);
    assert(vm_compile_error_count(vm) == 2);
    assert(strcmp(vm_last_error_kind(vm), "CompileError") == 0);
    assert(strcmp(vm_last_error(vm), "Undefined variable 'totl'.") == 0);
    assert(vm_last_error_line(vm) == 2 && vm_last_error_column(vm) == 7);

    MgCompileError error;
    assert(vm_compile_error(vm, 0, &error));
    assert(strcmp(error.file, "errors_api.mg") == 0);
    assert(error.line == 2 && error.column == 7 && error.length == 4);
    assert(strcmp(error.label, "not found") == 0);
    assert(strcmp(error.hint, "The closest name is 'total'.") == 0);
    assert(error.related_line == 0 && strcmp(error.related_label, "") == 0);

    assert(vm_compile_error(vm, 1, &error));
    assert(strcmp(error.message, "Cannot assign to 'LIMIT': it is a constant.") == 0);
    assert(error.line == 4 && error.column == 1 && error.length == 5);
    assert(error.related_line == 3 && error.related_column == 7 && error.related_length == 5);
    assert(strcmp(error.related_label, "declared as a constant here") == 0);
    assert(!vm_compile_error(vm, 2, &error));
    assert(!vm_compile_error(vm, -1, &error));

    /* An unclosed block points at the line that opened it. */
    assert(vm_compile_named(vm, "if true then\n    print(1)\n", "open.mg") == NULL);
    assert(vm_compile_error_count(vm) == 1);
    assert(vm_compile_error(vm, 0, &error));
    assert(error.line == 1 && error.column == 1 && error.length == 2);
    assert(strcmp(error.message, "This 'if' block has no 'end'.") == 0);
    assert(strcmp(error.label, "never closed") == 0);

    /* A compile that works, and vm_clear_error, leave no errors. */
    assert(vm_compile_named(vm, "let ok = 1\n", "fine.mg") != NULL);
    assert(vm_compile_error_count(vm) == 0);
    assert(vm_compile_named(vm, "print(nope)\n", "again.mg") == NULL);
    vm_clear_error(vm);
    assert(vm_compile_error_count(vm) == 0);
    assert(strcmp(vm_last_error_kind(vm), "") == 0);
    vm_delete(vm);
}

static void test_anonymous_function_in_errors(void) {
    /* An anonymous function is <fn> in the error, not "script". */
    VM *vm = vm_new();
    assert(vm != NULL);
    static const char *source =
        "fn apply(f)\n"
        "    return f(1)\n"
        "end\n"
        "apply(fn(x)\n"
        "    return x - \"a\"\n"
        "end)\n";
    assert(vm_interpret_named(vm, source, "anonymous_api.mg") == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_function(vm), "<fn>") == 0);
    assert(strstr(vm_last_error_trace(vm), "  at <fn> (anonymous_api.mg:5:") != NULL);
    assert(strstr(vm_last_error_trace(vm), "  at apply (anonymous_api.mg:2:") != NULL);
    assert(vm_last_error_line(vm) == 5 && vm_last_error_column(vm) == 14);
    assert(strstr(vm_last_error_hint(vm), "tostring") != NULL);

    /* Top-level code compiled without a name is named "<script>", as with
       vm_compile, so it is never taken for an anonymous function. */
    ObjFunction *function = vm_compile_named(vm, "let y = 1 - \"a\"\n", NULL);
    assert(function != NULL);
    assert(vm_run_function(vm, function) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_function(vm), "<script>") == 0);
    vm_delete(vm);
}

static Value find_user(VM *vm, int arg_count, Value *args) {
    if (arg_count == 1 && IS_STRING(args[0]) && strcmp(AS_CSTRING(args[0]), "ada") == 0) {
        return NUMBER_VAL(1);
    }
    return mg_error_value(vm, "NotFound", "no such user", "Check the name.");
}

static void test_native_error_value(void) {
    /* A host function fails the way the built-ins do: the script gets null
       and the error, `?` passes it on and try catches it. */
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "find_user", find_user, 1, NULL, NULL);
    static const char *source =
        "let found, missing = find_user(\"bob\")\n"
        "let @kind = missing.kind\n"
        "let @message = missing.message\n"
        "let @hint = missing.hint\n"
        "let @line = missing.line\n"
        "let @found_is_null = found == null\n"
        "fn wrapped()\n"
        "    return find_user(\"bob\")?\n"
        "end\n"
        "let value, passed = wrapped()\n"
        "let @passed_kind = passed.kind\n"
        "let caught = \"none\"\n"
        "try\n"
        "    find_user(\"bob\")?\n"
        "catch err\n"
        "    caught = err.kind\n"
        "end\n"
        "let @caught = caught\n";
    assert(vm_interpret_named(vm, source, "native_error_api.mg") == INTERPRET_OK);
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "kind", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "NotFound") == 0);
    assert(vm_get_global_value(vm, "message", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "no such user") == 0);
    assert(vm_get_global_value(vm, "hint", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "Check the name.") == 0);
    assert(vm_get_global_value(vm, "line", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 1.0);
    assert(vm_get_global_value(vm, "found_is_null", &value));
    assert(IS_BOOL(value) && AS_BOOL(value));
    assert(vm_get_global_value(vm, "passed_kind", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "NotFound") == 0);
    assert(vm_get_global_value(vm, "caught", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "NotFound") == 0);
    vm_delete(vm);
}

static void test_fused_update_in_try_layout(void) {
    /* Inside try the fused `?` update is used only as the first term of an
       update, where a failure cannot leave a half-done value for catch. */
    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *first = vm_compile_named(vm,
        "let d = &< a = 1 >\n"
        "let t = 0\n"
        "try\n"
        "    t = t + d<\"a\">?\n"
        "catch e\n"
        "    t = -1\n"
        "end\n",
        "<try-first-term>");
    assert(first != NULL);
    assert(function_contains_opcode(first, OP_ADDLOCAL_FIELD_PROP));
    assert(fused_error_paths_are_fixed(first));

    ObjFunction *later = vm_compile_named(vm,
        "let d = &< a = 1 >\n"
        "let t = 0\n"
        "let s = 5\n"
        "try\n"
        "    t = t + s + d<\"a\">?\n"
        "catch e\n"
        "    t = -1\n"
        "end\n",
        "<try-later-term>");
    assert(later != NULL);
    assert(!function_contains_opcode(later, OP_ADDLOCAL_FIELD_PROP));
    vm_delete(vm);
}

static void test_local_update_loop_execution(void) {
    static const char *source =
        "let add_value = 0\n"
        "let add_step = 2\n"
        "loop\n"
        "    if add_value >= 6 then break end\n"
        "    add_value = add_value + add_step\n"
        "end\n"
        "let @fused_add = add_value\n"
        "let sub_value = 6\n"
        "let sub_step = 2\n"
        "loop\n"
        "    if sub_value <= 0 then break end\n"
        "    sub_value = sub_value - sub_step\n"
        "end\n"
        "let @fused_sub = sub_value\n"
        "let double_value = 0.5\n"
        "let double_step = 0.25\n"
        "loop\n"
        "    if double_value >= 1.5 then break end\n"
        "    double_value = double_value + double_step\n"
        "end\n"
        "let @fused_double = double_value\n"
        "let overflow_value = 2147483646\n"
        "let overflow_step = 2\n"
        "loop\n"
        "    if overflow_value > 2147483646 then break end\n"
        "    overflow_value = overflow_value + overflow_step\n"
        "end\n"
        "let @fused_overflow = overflow_value\n"
        "let text = \"\"\n"
        "let piece = \"x\"\n"
        "let repeats = 0\n"
        "loop\n"
        "    if repeats >= 3 then break end\n"
        "    repeats = repeats + 1\n"
        "    text = text + piece\n"
        "end\n"
        "let @fused_text = text\n";

    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *function =
        vm_compile_named(vm, source, "<local-update-loop-test>");
    assert(function != NULL);
    assert(function_contains_opcode_pair(function, OP_ADDLOCAL, OP_LOOP));
    assert(function_contains_opcode_pair(function, OP_SUBLOCAL, OP_LOOP));
    assert(vm_run_function(vm, function) == INTERPRET_OK);

    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "fused_add", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 6.0);
    assert(vm_get_global_value(vm, "fused_sub", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 0.0);
    assert(vm_get_global_value(vm, "fused_double", &value));
    assert(IS_NUMBER(value) && AS_DOUBLE(value) == 1.5);
    assert(vm_get_global_value(vm, "fused_overflow", &value));
    assert(IS_NUMBER(value) && AS_DOUBLE(value) == 2147483648.0);
    assert(vm_get_global_value(vm, "fused_text", &value));
    assert(IS_STRING(value));
    assert(vm_string_length(value) == 3);
    assert(memcmp(vm_string_chars_resolved(vm, value), "xxx", 3) == 0);

    ObjFunction *infinite = vm_compile_named(
        vm,
        "let value = 0\n"
        "let step = 1\n"
        "loop\n"
        "    value = value + step\n"
        "end\n",
        "<local-update-loop-cancel-test>");
    assert(infinite != NULL);
    assert(function_contains_opcode_pair(infinite, OP_ADDLOCAL, OP_LOOP));
    vm->suppress_error_output = true;
    vm->interrupt_counter = 1; /* check on the next back edge */
    MG_ATOMIC_STORE_BOOL(vm->cancel_requested, true);
    assert(vm_run_function(vm, infinite) == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "cancelled") != NULL);

    vm_delete(vm);
}

static void test_range_loop_entry_cancellation(void) {
    static const char *source =
        "for i in 0..10\n"
        "    let value = i\n"
        "end\n";
    static const char *branching_source =
        "let total = 0\n"
        "for i in 0..2\n"
        "    if i % 3 == 0 then\n"
        "        total = total + 1\n"
        "    elseif i % 3 == 1 then\n"
        "        total = total + 2\n"
        "    else\n"
        "        total = total + 3\n"
        "    end\n"
        "end\n";

    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *function =
        vm_compile_named(vm, source, "<range-loop-cancel-test>");
    assert(function != NULL);

    vm->suppress_error_output = true;
    vm->interrupt_counter = 1; /* check on the next back edge */
    MG_ATOMIC_STORE_BOOL(vm->cancel_requested, true);
    assert(vm_run_function(vm, function) == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "cancelled") != NULL);
    vm_delete(vm);

    vm = vm_new();
    assert(vm != NULL);
    function = vm_compile_named(
        vm, branching_source, "<range-branch-cancel-test>");
    assert(function != NULL);

    vm->suppress_error_output = true;
    vm->interrupt_counter = 2; /* check on the second back edge */
    MG_ATOMIC_STORE_BOOL(vm->cancel_requested, true);
    assert(vm_run_function(vm, function) == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "cancelled") != NULL);
    vm_delete(vm);
}

static void test_wide_field_constant_local_update(void) {
    size_t capacity = 32768;
    char *source = (char *)malloc(capacity);
    assert(source != NULL);

    size_t length = (size_t)snprintf(source, capacity, "if false then\n");
    assert(length < capacity);
    for (int i = 0; i < 300; i++) {
        int written = snprintf(source + length, capacity - length,
                               "    print(\"filler-%03d\")\n", i);
        assert(written > 0);
        assert((size_t)written < capacity - length);
        length += (size_t)written;
    }
    int written = snprintf(
        source + length, capacity - length,
        "end\n"
        "let config = &< value = 7 >\n"
        "let total = 1\n"
        "total = total + config<\"value\">?\n"
        "let @wide_field_total = total\n");
    assert(written > 0);
    assert((size_t)written < capacity - length);

    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *function =
        vm_compile_named(vm, source, "<wide-field-constant-test>");
    free(source);
    assert(function != NULL);
    assert(function->chunk.const_count > UINT8_MAX);
    assert(!function_contains_opcode(function, OP_ADDLOCAL_FIELD_PROP));
    assert(vm_run_function(vm, function) == INTERPRET_OK);

    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "wide_field_total", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 8.0);
    vm_delete(vm);
}

static Value host_fail(VM *vm, int arg_count, Value *args) {
    (void)arg_count;
    (void)args;
    ObjString *kind = copy_string(vm, "HostError", 9);
    vm_push(vm, OBJ_VAL(kind));
    ObjString *message = copy_string(vm, "host failed", 11);
    vm_push(vm, OBJ_VAL(message));
    ObjError *error = new_error(vm, kind, message, NULL, 0, NULL, NULL);
    vm_pop(vm);
    vm_pop(vm);
    return OBJ_VAL(error);
}

static void assert_global_is_null(VM *vm, const char *name) {
    Value value = TRUE_VAL;
    assert(vm_get_global_value(vm, name, &value));
    assert(IS_NULL(value));
}

/* A host native that returns an Err behaves like a script function
   returning null, err, through every call instruction. */
static void test_host_native_failure_shape(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "host_fail", host_fail, 0, NULL, NULL);
    ObjNativeHandle *handle = vm_new_native_handle(vm, "FailHandle", NULL, NULL);
    assert(handle != NULL);
    /* A handle method receives the handle as its first argument. */
    assert(vm_native_handle_set_method(vm, handle, "fail", host_fail, 1, NULL, NULL));
    assert(vm_set_global_value(vm, "fail_handle", vm_native_handle_value(handle)));

    const char *source =
        "let @global_call = host_fail()\n"
        "let local_fail = host_fail\n"
        "let @local_call = local_fail()\n"
        "let @method_call = @fail_handle.fail()\n"
        "let value, err = host_fail()\n"
        "let @pair_value = value\n"
        "let @pair_kind = err.kind\n";
    assert(vm_interpret_named(vm, source, "<api-failure-shape>") == INTERPRET_OK);

    assert_global_is_null(vm, "global_call");
    assert_global_is_null(vm, "local_call");
    assert_global_is_null(vm, "method_call");
    assert_global_is_null(vm, "pair_value");
    Value pair_kind = NULL_VAL;
    assert(vm_get_global_value(vm, "pair_kind", &pair_kind));
    assert(IS_STRING(pair_kind));
    assert(AS_STRING(pair_kind)->length == 9);
    assert(memcmp(string_chars(vm, AS_STRING(pair_kind)), "HostError", 9) == 0);

    vm_delete(vm);
}

/* A host deadline stops a running script with a DeadlineError, also when the
   script only calls functions and never loops. */
static void test_host_deadline(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(strcmp(vm_last_error_kind(vm), "") == 0);

    vm_set_deadline(vm, 30);
    assert(vm_interpret_named(vm, "let i = 0\nloop\n    i = i + 1\nend\n",
                              "<api-deadline-loop>") == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "DeadlineError") == 0);
    assert(strstr(vm_last_error(vm), "deadline") != NULL);

    vm_set_deadline(vm, 30);
    const char *recursion =
        "fn fib(n)\n"
        "    if n < 2 then return n end\n"
        "    return fib(n - 1) + fib(n - 2)\n"
        "end\n"
        "let @result = fib(45)\n";
    assert(vm_interpret_named(vm, recursion, "<api-deadline-calls>") ==
           INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "DeadlineError") == 0);

    /* An expired deadline stops every run until it is cleared. */
    assert(vm_interpret_named(vm, "let @late = 1\nloop\nend\n", "<api-deadline-expired>") ==
           INTERPRET_RUNTIME_ERROR);
    vm_clear_deadline(vm);
    assert(vm_interpret_named(vm, "let @after = 1 + 1\n", "<api-deadline-cleared>") ==
           INTERPRET_OK);
    assert(strcmp(vm_last_error_kind(vm), "") == 0);

    assert(vm_interpret_named(vm, "error(\"boom\")\n", "<api-runtime-error>") ==
           INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "RuntimeError") == 0);
    vm_delete(vm);
}

/* Host module paths are searched after the importing file's directory and
   before the working directory, in the order they were added. */
static void test_module_paths(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const char *source =
        "import \"math\" as m\n"
        "let @squared = m.square(4)\n";
    assert(vm_compile_named(vm, source, "<api-module-paths>") == NULL);

    assert(!vm_add_module_path(vm, ""));
    assert(vm_add_module_path(vm, "tests/fixtures"));
    assert(vm_add_module_path(vm, "tests/modules/"));
    assert(vm_interpret_named(vm, source, "<api-module-paths>") == INTERPRET_OK);
    Value squared = NULL_VAL;
    assert(vm_get_global_value(vm, "squared", &squared));
    assert(IS_NUMERIC(squared) && AS_NUMBER(squared) == 16);

    vm_clear_module_paths(vm);
    assert(vm_compile_named(vm, source, "<api-module-paths>") == NULL);
    vm_delete(vm);
}

/* Error texts are heap strings: a long message, file name or trace is kept
   whole instead of being cut off at a fixed buffer size. */
static void test_long_error_text(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;

    char name[720];
    char expected_file[720];
    memcpy(name, "long\\", 5);
    memset(name + 5, 'd', 700);
    memcpy(name + 705, "\\s.mg", 6);
    size_t name_length = strlen(name);
    for (size_t i = 0; i <= name_length; i++) {
        expected_file[i] = name[i] == '\\' ? '/' : name[i];
    }

    char source[1100];
    memcpy(source, "error(\"", 7);
    memset(source + 7, 'x', 1000);
    memcpy(source + 1007, "\")\n", 4);

    assert(vm_interpret_named(vm, source, name) == INTERPRET_RUNTIME_ERROR);
    assert(strlen(vm_last_error(vm)) == 1000);
    assert(strcmp(vm_last_error_file(vm), expected_file) == 0);
    assert(strstr(vm_last_error_trace(vm), expected_file) != NULL);

    vm_clear_error(vm);
    assert(strcmp(vm_last_error(vm), "") == 0);
    assert(strcmp(vm_last_error_file(vm), "") == 0);
    assert(strcmp(vm_last_error_trace(vm), "") == 0);
    vm_delete(vm);
}

/* A sandboxed VM refuses the built-ins that reach outside it, and finds
   imports only in the host's module paths. */
static void test_sandbox(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    assert(!vm_is_sandboxed(vm));
    vm_set_sandbox(vm, true);
    assert(vm_is_sandboxed(vm));

    const char *refused =
        "let kinds = []\n"
        "let text, e1 = fs.read(\"tests/c_math.h\")\n"
        "push(kinds, e1.kind)\n"
        "let written, e2 = io.write_file(\"tests/.runtime_api_sandbox.txt\", \"x\")\n"
        "push(kinds, e2.kind)\n"
        "let home, e3 = os.getenv(\"PATH\")\n"
        "push(kinds, e3.kind)\n"
        "let dir, e4 = process.cwd()\n"
        "push(kinds, e4.kind)\n"
        "let task, e5 = vm.spawn(\"tests/fixtures/isolated_child.mg\")\n"
        "push(kinds, e5.kind)\n"
        "let bound, e6 = __ffi_bind(\"sqrt\", 1)\n"
        "push(kinds, e6.kind)\n"
        "let @refused_kinds = kinds\n";
    assert(vm_interpret_named(vm, refused, "<api-sandbox>") == INTERPRET_OK);
    Value kinds = NULL_VAL;
    assert(vm_get_global_value(vm, "refused_kinds", &kinds) && IS_ARRAY(kinds));
    assert(AS_ARRAY(kinds)->count == 6);
    for (int i = 0; i < AS_ARRAY(kinds)->count; i++) {
        Value kind = AS_ARRAY(kinds)->items[i];
        assert(IS_STRING(kind) && strcmp(AS_CSTRING(kind), "PermissionError") == 0);
    }
    FILE *written = fopen("tests/.runtime_api_sandbox.txt", "rb");
    assert(written == NULL);

    /* No C headers; modules only from module paths, never escaping them. */
    assert(vm_compile_named(vm, "import \"tests/c_math.h\"\n", "<api-sandbox>") == NULL);
    const char *by_cwd = "import \"tests/modules/math\" as m\nlet @sq = m.square(3)\n";
    assert(vm_compile_named(vm, by_cwd, "<api-sandbox>") == NULL);
    assert(vm_add_module_path(vm, "tests/modules"));
    const char *by_module_path = "import \"math\" as m\nlet @sq = m.square(3)\n";
    assert(vm_interpret_named(vm, by_module_path, "<api-sandbox>") == INTERPRET_OK);
    Value squared = NULL_VAL;
    assert(vm_get_global_value(vm, "sq", &squared));
    assert(IS_NUMERIC(squared) && AS_NUMBER(squared) == 9);
    assert(vm_compile_named(vm, "import \"../modules/math\"\n", "<api-sandbox>") == NULL);
    assert(vm_compile_named(vm, "import \"shapes/../math\"\n", "<api-sandbox>") == NULL);

    /* Turning the sandbox off restores everything. */
    vm_set_sandbox(vm, false);
    assert(!vm_is_sandboxed(vm));
    assert(vm_compile_named(vm, by_cwd, "<api-sandbox>") != NULL);
    assert(vm_interpret_named(vm, "let text, err = fs.read(\"tests/c_math.h\")\n"
                                  "let @read_failed = err != null\n",
                              "<api-sandbox>") == INTERPRET_OK);
    Value read_failed = NULL_VAL;
    assert(vm_get_global_value(vm, "read_failed", &read_failed));
    assert(read_failed == FALSE_VAL);
    vm_delete(vm);
}

static bool memory_error_stops(VM *vm, const char *source) {
    return vm_interpret_named(vm, source, "<api-memory>") == INTERPRET_RUNTIME_ERROR &&
           strcmp(vm_last_error_kind(vm), "MemoryError") == 0;
}

/* Live memory past the limit stops a script with a MemoryError; garbage
   does not count, and the VM runs again once the memory is free. */
static void test_memory_limit(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    vm_set_memory_limit(vm, (size_t)8 * 1024 * 1024);

    /* Allocates far more than the limit, but keeps little of it. */
    const char *churn =
        "let total = 0\n"
        "for i in 0..200000\n"
        "    total = total + len(tostring(i) + \"xy\")\n"
        "end\n"
        "let @churned = total\n";
    assert(vm_interpret_named(vm, churn, "<api-memory>") == INTERPRET_OK);
    Value churned = NULL_VAL;
    assert(vm_get_global_value(vm, "churned", &churned));
    assert(IS_NUMERIC(churned) && AS_NUMBER(churned) == 1488890);

    /* New objects kept alive. */
    assert(memory_error_stops(vm,
        "let kept = []\n"
        "let i = 0\n"
        "loop\n"
        "    push(kept, \"item \" + tostring(i))\n"
        "    i = i + 1\n"
        "end\n"));
    assert(strstr(vm_last_error(vm), "Memory limit of 8388608 bytes exceeded.") != NULL);

    /* The kept strings are garbage after that run, so the next one runs. */
    assert(vm_interpret_named(vm, "let @after = len(\"after\")\n", "<api-memory>") ==
           INTERPRET_OK);
    assert(strcmp(vm_last_error_kind(vm), "") == 0);
    assert(vm_bytes_allocated(vm) <= (size_t)8 * 1024 * 1024);

    /* An array growing without new objects, noticed by the loop check. */
    assert(memory_error_stops(vm,
        "let numbers = []\n"
        "let i = 0\n"
        "loop\n"
        "    push(numbers, i)\n"
        "    i = i + 1\n"
        "end\n"));

    /* Growth sized by the script is refused before it happens. */
    assert(memory_error_stops(vm, "let s = string.repeat(\"abcdefgh\", 2000000)\n"));
    assert(memory_error_stops(vm, "let s = string.replace(string.repeat(\"a\", 100000), \"a\", string.repeat(\"b\", 100))\n"));
    assert(memory_error_stops(vm, "let a = []\na[2000000] = 1\n"));
    assert(memory_error_stops(vm,
        "let a = [1, 2, 3, 4]\n"
        "for i in 0..40\n"
        "    array.extend(a, a)\n"
        "end\n"));
    assert(memory_error_stops(vm,
        "let s = \"abcdefgh\"\n"
        "loop\n"
        "    s = s + s\n"
        "end\n"));

    /* A coroutine that passes the limit fails with the MemoryError, and the
       script goes on once that memory is garbage. */
    const char *in_coroutine =
        "fn hog()\n"
        "    let kept = []\n"
        "    loop\n"
        "        push(kept, [1, 2, 3])\n"
        "    end\n"
        "end\n"
        "let co = coroutine.create(hog)\n"
        "let ok, err = coroutine.resume(co)\n"
        "let @coroutine_kind = err.kind\n";
    assert(vm_interpret_named(vm, in_coroutine, "<api-memory>") == INTERPRET_OK);
    Value coroutine_kind = NULL_VAL;
    assert(vm_get_global_value(vm, "coroutine_kind", &coroutine_kind));
    assert(IS_STRING(coroutine_kind) &&
           strcmp(AS_CSTRING(coroutine_kind), "MemoryError") == 0);

    /* Children started by vm.spawn get the same limit. */
    const char *spawn =
        "let handle, err = vm.spawn(\"tests/fixtures/memory_hog.mg\")\n"
        "let ok, join_err = vm.join(handle)\n"
        "let @child_kind = join_err.kind\n";
    assert(vm_interpret_named(vm, spawn, "<api-memory>") == INTERPRET_OK);
    Value child_kind = NULL_VAL;
    assert(vm_get_global_value(vm, "child_kind", &child_kind));
    assert(IS_STRING(child_kind) && strcmp(AS_CSTRING(child_kind), "MemoryError") == 0);

    /* Compiling can pass the limit too, and then nothing runs. */
    gc_collect(vm);
    vm_set_memory_limit(vm, vm_bytes_allocated(vm) / 2);
    assert(vm_compile_named(vm, "let @compiled = \"a new string constant\"\n",
                            "<api-memory>") == NULL);
    assert(strcmp(vm_last_error_kind(vm), "MemoryError") == 0);

    /* Without the limit, the same scripts run. */
    vm_clear_memory_limit(vm);
    assert(vm_interpret_named(vm, "let a = []\na[2000000] = 1\nlet @filled = len(a)\n",
                              "<api-memory>") == INTERPRET_OK);
    Value filled = NULL_VAL;
    assert(vm_get_global_value(vm, "filled", &filled));
    assert(IS_NUMERIC(filled) && AS_NUMBER(filled) == 2000001);
    vm_delete(vm);
}

/* Writes to values that cannot hold them are runtime errors. */
static void test_invalid_writes(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    static const struct {
        const char *source;
        const char *message;
    } cases[] = {
        {"let n = null\nn.x = 1\n",
         "Cannot set the field 'x' on null."},
        {"let s = \"text\"\ns.x = 1\n",
         "Cannot set the field 'x' on a string (\"text\")."},
        {"let items = [1]\nitems[\"x\"] = 1\n",
         "An array index must be a number, but got a string (\"x\")."},
        {"let d = &<>\nd[null] = 2\n",
         "A dict key cannot be null."},
        {"let n = 5\nn[0] = 1\n",
         "Cannot set an index on a number (5)."},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert(vm_interpret_named(vm, cases[i].source, "<api-writes>") ==
               INTERPRET_RUNTIME_ERROR);
        assert(strcmp(vm_last_error(vm), cases[i].message) == 0);
    }
    vm_delete(vm);
}

/* More constants than an instruction can name is a compile error. */
static void test_constant_limit(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const int count = MAX_CONSTANTS + 10;
    size_t capacity = (size_t)count * 32 + 64;
    char *source = (char *)malloc(capacity);
    assert(source != NULL);
    int length = snprintf(source, capacity, "let words = []\n");
    for (int i = 0; i < count; i++) {
        length += snprintf(source + length, capacity - (size_t)length,
                           "push(words, \"w%d\")\n", i);
    }
    snprintf(source + length, capacity - (size_t)length, "print(len(words))\n");
    assert(vm_compile_named(vm, source, "<api-constants>") == NULL);
    free(source);
    vm_delete(vm);
}

/* Whether chunk_add_constant's scan, fed a function's constants in order,
   gives each one back its own index, i.e. no constant repeats an earlier
   one. Checks nested functions too. */
static bool constants_match_scan(ObjFunction *function) {
    Chunk scan;
    chunk_init(&scan);
    bool same = true;
    for (int i = 0; i < function->chunk.const_count && same; i++) {
        same = chunk_add_constant(&scan, function->chunk.constants[i]) == i;
    }
    chunk_free(&scan);
    for (int i = 0; i < function->chunk.const_count && same; i++) {
        Value constant = function->chunk.constants[i];
        if (IS_FUNCTION(constant)) same = constants_match_scan(AS_FUNCTION(constant));
    }
    return same;
}

/* The compiler finds repeated constants through a hash index rather than a
   scan, and must build the same table the scan did: repeats share the first
   slot after the index grows and around a nested function's own index, and
   0.0 and -0.0 stay apart. */
static void test_constant_index_matches_scan(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const int count = 600;
    size_t capacity = (size_t)count * 128 + 1024;
    char *source = (char *)malloc(capacity);
    assert(source != NULL);
    int length = snprintf(source, capacity, "let @words = []\nlet @nums = []\n");
    for (int i = 0; i < count; i++) {
        length += snprintf(source + length, capacity - (size_t)length,
                           "push(words, \"w%d\")\npush(nums, %d.5)\n", i, i);
    }
    length += snprintf(source + length, capacity - (size_t)length,
                       "fn inner()\n    let local = []\n");
    for (int i = count - 1; i >= 0; i--) {
        length += snprintf(source + length, capacity - (size_t)length,
                           "    push(local, \"w%d\")\n    push(local, %d.5)\n", i, i);
    }
    length += snprintf(source + length, capacity - (size_t)length,
                       "    return local\nend\n");
    for (int i = 0; i < count; i += 7) {
        length += snprintf(source + length, capacity - (size_t)length,
                           "push(words, \"w%d\")\npush(nums, %d.5)\n", i, i);
    }
    /* The range start puts 0.0 in the table next to -0.0. */
    snprintf(source + length, capacity - (size_t)length,
             "for i in 0..1\nend\n"
             "let @neg = -0.0\n"
             "let @neg_is_negative = 1 / neg < 0\n"
             "let @word_count = len(words)\n"
             "let @last_word = words[len(words) - 1]\n"
             "let @last_num = nums[len(nums) - 1]\n"
             "let @inner_count = len(inner())\n");
    ObjFunction *function = vm_compile_named(vm, source, "<api-constant-index>");
    free(source);
    assert(function != NULL);
    assert(constants_match_scan(function));
    /* 600 strings and 600 numbers once each, not again for the repeats. */
    assert(function->chunk.const_count >= 2 * count);
    assert(function->chunk.const_count < 2 * count + 32);

    assert(vm_run_function(vm, function) == INTERPRET_OK);
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "neg_is_negative", &value));
    assert(IS_BOOL(value) && AS_BOOL(value));
    assert(vm_get_global_value(vm, "word_count", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == count + (count + 6) / 7);
    assert(vm_get_global_value(vm, "last_word", &value));
    assert(IS_STRING(value) && strcmp(AS_CSTRING(value), "w595") == 0);
    assert(vm_get_global_value(vm, "last_num", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 595.5);
    assert(vm_get_global_value(vm, "inner_count", &value));
    assert(IS_NUMERIC(value) && AS_NUMBER(value) == 2 * count);
    vm_delete(vm);
}

/* Static enum accesses compile to numbers, and the enum's dict is read-only
   at run time whatever writes to it: field and index writes through another
   name, the dict functions that change a dict, and the C API. A .mgc file
   keeps the read-only enum. */
static void test_enum_is_read_only(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const char *source =
        "enum Color { Red, Green }\n"
        "let @Saved = Color\n"
        "let @green = Color.Green\n"
        "let @red = Color<\"Red\">\n";
    ObjFunction *function = vm_compile_named(vm, source, "<api-enum>");
    assert(function != NULL);
    assert(!function_contains_opcode(function, OP_GETFIELD));
    assert(!function_contains_opcode(function, OP_GETINDEX));
    assert(function_contains_opcode(function, OP_SEALDICT));
    const char *path = "tests/.runtime_api_enum.mgc";
    assert(vm_save_bytecode(vm, function, path));
    assert(vm_run_function(vm, function) == INTERPRET_OK);

    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, "green", &value) && AS_NUMBER(value) == 1);
    assert(vm_get_global_value(vm, "red", &value) && AS_NUMBER(value) == 0);
    Value saved = NULL_VAL;
    assert(vm_get_global_value(vm, "Saved", &saved) && IS_DICT(saved));
    ObjDict *dict = AS_DICT(saved);
    assert(dict->read_only);

    /* The dict owns "Red", so the interned copy stays alive. */
    ObjString *red = copy_string(vm, "Red", 3);
    assert(!dict_set(vm, dict, red, NUMBER_VAL(7)));
    assert(!dict_delete(dict, red));

    const char *writes[] = {
        "let alias = @Saved\nalias.Red = 7\n",
        "let alias = @Saved\nalias[\"Green\"] = 7\n",
        "let alias = @Saved\nalias.Blue = 7\n",
        "dict.set(@Saved, \"Red\", 7)\n",
        "dict.delete(@Saved, \"Red\")\n",
        "dict.clear(@Saved)\n",
        "dict.merge(@Saved, &< Red = 7 >)\n",
    };
    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); i++) {
        assert(vm_interpret_named(vm, writes[i], "<api-enum-write>") == INTERPRET_RUNTIME_ERROR);
        assert(strstr(vm_last_error(vm), "an enum") != NULL);
    }
    assert(dict->count == 2);
    assert(dict_get(dict, red, &value) && AS_NUMBER(value) == 0);
    assert(dict_get(dict, copy_string(vm, "Green", 5), &value) && AS_NUMBER(value) == 1);
    vm_delete(vm);

    vm = vm_new();
    assert(vm != NULL);
    ObjFunction *loaded = vm_load_bytecode(vm, path);
    assert(loaded != NULL);
    assert(vm_run_function(vm, loaded) == INTERPRET_OK);
    assert(vm_get_global_value(vm, "Saved", &saved) && IS_DICT(saved));
    assert(AS_DICT(saved)->read_only);
    assert(vm_interpret_named(vm, "dict.set(@Saved, \"Red\", 7)\n", "<api-enum-mgc>") ==
           INTERPRET_RUNTIME_ERROR);
    assert(remove(path) == 0);
    vm_delete(vm);
}

/* A key-only dict loop whose variable is a function's last register
   compiles to code the bytecode verifier accepts. */
static void test_for_in_key_loop_saves(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const char *source =
        "fn count_keys(d)\n"
        "    let n = 0\n"
        "    for k in d\n"
        "        n = n + 1\n"
        "    end\n"
        "    return n\n"
        "end\n"
        "let @keys = count_keys(&< a = 1, b = 2 >)\n";
    ObjFunction *function = vm_compile_named(vm, source, "<api-for-in>");
    assert(function != NULL);
    const char *path = "tests/.runtime_api_for_in.mgc";
    assert(vm_save_bytecode(vm, function, path));
    ObjFunction *loaded = vm_load_bytecode(vm, path);
    assert(loaded != NULL);
    assert(vm_run_function(vm, loaded) == INTERPRET_OK);
    Value keys = NULL_VAL;
    assert(vm_get_global_value(vm, "keys", &keys));
    assert(IS_NUMERIC(keys) && AS_NUMBER(keys) == 2);
    assert(remove(path) == 0);
    vm_delete(vm);
}

/* tostring caches the strings of small integers, but the cache keeps none
   of them alive. */
static void test_int_string_cache_is_weak(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    gc_collect(vm);
    size_t before = vm_bytes_allocated(vm);
    const char *source =
        "let total = 0\n"
        "for i in 0..200000\n"
        "    total = total + len(tostring(i))\n"
        "end\n"
        "let @digits = total\n";
    assert(vm_interpret_named(vm, source, "<api-int-cache>") == INTERPRET_OK);
    assert(vm->int_str_cache_used_count > 0);
    /* The first collection keeps the newest objects once. */
    gc_collect(vm);
    gc_collect(vm);
    assert(vm->int_str_cache_used_count == 0);
    assert(vm_bytes_allocated(vm) < before + (size_t)64 * 1024);

    /* A cached string that is still referenced stays cached. (A loop keeps
       the compiler from folding the call.) */
    const char *keep =
        "let @kept = \"\"\n"
        "for i in 12345..12346\n"
        "    kept = tostring(i)\n"
        "end\n";
    assert(vm_interpret_named(vm, keep, "<api-int-cache>") == INTERPRET_OK);
    gc_collect(vm);
    gc_collect(vm);
    assert(vm->int_str_cache_used_count == 1);
    assert(vm->int_str_cache[12345] != NULL);
    assert(strcmp(vm->int_str_cache[12345]->chars, "12345") == 0);
    vm_delete(vm);
}

static unsigned char *read_whole_file(const char *path, size_t *size) {
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 0);
    rewind(file);
    unsigned char *bytes = malloc((size_t)length);
    assert(bytes != NULL);
    assert(fread(bytes, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *size = (size_t)length;
    return bytes;
}

static void assert_load_error(VM *vm, const char *expected_part) {
    assert(strcmp(vm_last_error_kind(vm), "BytecodeError") == 0);
    assert(strstr(vm_last_error(vm), expected_part) != NULL);
}

static void test_versions_and_bytecode_from_memory(void) {
    assert(strcmp(mg_version(), MG_VERSION_STRING) == 0);
    assert(mg_version_number() == MG_VERSION_NUMBER);
    assert(MG_VERSION_NUMBER == MG_VERSION_MAJOR * 10000 + MG_VERSION_MINOR * 100 + MG_VERSION_PATCH);
    assert(mg_bytecode_format() == 0x0112);

    const char *path = "tests/.runtime_api_memory_load.mgc";
    VM *writer = vm_new();
    assert(writer != NULL);
    ObjFunction *function = vm_compile_named(writer,
        "fn twice(n) return n * 2 end\n"
        "let @answer = twice(21)\n", "<api-memory-load>");
    assert(function != NULL);
    assert(vm_save_bytecode(writer, function, path));
    vm_delete(writer);

    size_t size = 0;
    unsigned char *bytes = read_whole_file(path, &size);
    remove(path);

    /* The image runs the same from memory as from a file. */
    VM *vm = vm_new();
    assert(vm != NULL);
    ObjFunction *loaded = vm_load_bytecode_from_memory(vm, bytes, size);
    assert(loaded != NULL);
    assert(vm_run_function(vm, loaded) == INTERPRET_OK);
    Value answer = NULL_VAL;
    assert(vm_get_global_value(vm, "answer", &answer));
    assert(IS_NUMERIC(answer) && AS_NUMBER(answer) == 42);

    /* Every rejection says why. */
    assert(vm_load_bytecode_from_memory(vm, bytes, size - 1) == NULL);
    assert_load_error(vm, "truncated, damaged or fails verification");

    unsigned char *longer = malloc(size + 1);
    assert(longer != NULL);
    memcpy(longer, bytes, size);
    longer[size] = 0;
    assert(vm_load_bytecode_from_memory(vm, longer, size + 1) == NULL);
    assert_load_error(vm, "truncated, damaged or fails verification");
    free(longer);

    bytes[0] = 0x11;  /* format 1.17, which 1.3.0 wrote, instead of 1.18 */
    assert(vm_load_bytecode_from_memory(vm, bytes, size) == NULL);
    assert_load_error(vm, "This bytecode is format 1.17; Magnesium " MG_VERSION_STRING
                          " reads format 1.18.");
    bytes[0] = 0x12;

    bytes[3] = 'X';
    assert(vm_load_bytecode_from_memory(vm, bytes, size) == NULL);
    assert_load_error(vm, "Not a Magnesium bytecode file.");
    bytes[3] = 0x4D;

    assert(vm_load_bytecode_from_memory(vm, NULL, 0) == NULL);
    assert_load_error(vm, "Not a Magnesium bytecode file.");
    assert(vm_load_bytecode(vm, "tests/.runtime_api_missing.mgc") == NULL);
    assert_load_error(vm, "Cannot open the file.");

    /* A successful load clears the previous error. */
    assert(vm_load_bytecode_from_memory(vm, bytes, size) != NULL);
    assert(vm_last_error(vm)[0] == '\0');
    free(bytes);
    vm_delete(vm);
}

static Value global_or_fail(VM *vm, const char *name) {
    Value value = NULL_VAL;
    assert(vm_get_global_value(vm, name, &value));
    return value;
}

/* host_apply(f, x): calls f(x) from inside the running script, returns 10x. */
static Value host_apply(VM *vm, int argc, Value *args) {
    assert(argc == 2);
    Value result = NULL_VAL;
    int count = 0;
    if (vm_call(vm, args[0], 1, &args[1], &result, 1, &count) != INTERPRET_OK) {
        /* Turn the failure into an error value the script can handle. */
        char message[256];
        snprintf(message, sizeof(message), "callback failed: %s", vm_last_error(vm));
        vm_clear_error(vm);
        return mg_error_value(vm, "CallbackError", message, NULL);
    }
    assert(count == 1);
    assert(IS_NUMERIC(result));
    return NUMBER_VAL(AS_NUMBER(result) * 10);
}

/* host_recurse(f): calls f() from inside the script, without limit. */
static Value host_recurse(VM *vm, int argc, Value *args) {
    assert(argc == 1);
    if (vm_call(vm, args[0], 0, NULL, NULL, 0, NULL) != INTERPRET_OK) return NULL_VAL;
    return TRUE_VAL;
}

static void test_host_call(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm_interpret_named(vm,
        "@pair = fn(a, b) return a + b, a * b end\n"
        "@make_counter = fn()\n"
        "    let n = 0\n"
        "    return fn()\n"
        "        n += 1\n"
        "        return n\n"
        "    end\n"
        "end\n"
        "@broken = fn(x) return x + \"text\" end\n"
        "@forever = fn()\n"
        "    let i = 0\n"
        "    loop\n"
        "        i += 1\n"
        "    end\n"
        "end\n"
        "@queue = fn() task.run(fn() @ran = true end) return 1 end\n"
        "@require = dict.require\n"
        "@empty = &< >\n"
        "@text = \"abc\"\n",
        "<api-host-call>") == INTERPRET_OK);

    /* Between runs, with every result, and with fewer slots than results. */
    Value args[2] = {NUMBER_VAL(2), NUMBER_VAL(3)};
    Value results[4] = {NULL_VAL, NULL_VAL, NULL_VAL, NULL_VAL};
    int count = -1;
    assert(vm_call(vm, global_or_fail(vm, "pair"), 2, args, results, 4, &count) == INTERPRET_OK);
    assert(count == 2);
    assert(AS_NUMBER(results[0]) == 5 && AS_NUMBER(results[1]) == 6);
    results[1] = NULL_VAL;
    assert(vm_call(vm, global_or_fail(vm, "pair"), 2, args, results, 1, &count) == INTERPRET_OK);
    assert(count == 2 && AS_NUMBER(results[0]) == 5 && IS_NULL(results[1]));

    /* Wrong argument count and a value that is not a function. */
    assert(vm_call(vm, global_or_fail(vm, "pair"), 1, args, results, 4, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error(vm), "This function takes 2 arguments, but this call passes 1.") == 0);
    assert(vm_call(vm, NUMBER_VAL(1), 0, NULL, results, 4, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error(vm), "vm_call() needs a function, but got a number (1).") == 0);

    /* Native functions, including one that fails. (The arguments are globals,
       so no collection can free them while the call is prepared.) */
    Value text = global_or_fail(vm, "text");
    assert(vm_call(vm, global_or_fail(vm, "len"), 1, &text, results, 4, &count) == INTERPRET_OK);
    assert(count == 1 && AS_NUMBER(results[0]) == 3);
    Value require_args[2] = {global_or_fail(vm, "empty"), text};
    assert(vm_call(vm, global_or_fail(vm, "require"), 2, require_args, results, 4, &count) == INTERPRET_OK);
    assert(count == 2 && IS_NULL(results[0]) && IS_ERROR_OBJ(results[1]));

    /* A closure keeps its state from one host call to the next. */
    assert(vm_call(vm, global_or_fail(vm, "make_counter"), 0, NULL, results, 1, &count) == INTERPRET_OK);
    VMRoot *counter = vm_root_value(vm, results[0]);
    for (int i = 1; i <= 3; i++) {
        assert(vm_call(vm, vm_root_get(counter), 0, NULL, results, 1, &count) == INTERPRET_OK);
        assert(count == 1 && AS_NUMBER(results[0]) == i);
    }
    vm_unroot_value(vm, counter);

    /* A runtime error, the deadline, and tasks queued during the call. */
    Value one = NUMBER_VAL(1);
    assert(vm_call(vm, global_or_fail(vm, "broken"), 1, &one, results, 1, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "Arithmetic needs numbers") != NULL);
    vm_set_deadline(vm, 50);
    assert(vm_call(vm, global_or_fail(vm, "forever"), 0, NULL, results, 1, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "DeadlineError") == 0);
    vm_clear_deadline(vm);
    assert(vm_call(vm, global_or_fail(vm, "queue"), 0, NULL, results, 1, &count) == INTERPRET_OK);
    assert(IS_BOOL(global_or_fail(vm, "ran")) && AS_BOOL(global_or_fail(vm, "ran")));

    /* From inside a running script: the script's own state survives, the
       call survives collections, and a failure reaches the script as an
       error value. */
    vm_register_native(vm, "host_apply", host_apply, 2, NULL, NULL);
    vm_register_native(vm, "host_recurse", host_recurse, 1, NULL, NULL);
    assert(vm_interpret_named(vm,
        "let before = \"kept\"\n"
        "let total = 0\n"
        "for i in 0..3000\n"
        "    total += host_apply(fn(v) return [v, [v]][1][0] + 1 end, i)\n"
        "end\n"
        "@total = total\n"
        "@before = before\n"
        "let value, err = host_apply(fn(v) return v + \"x\" end, 1)\n"
        "@failed = err.kind\n"
        "@failed_message = err.message\n",
        "<api-host-call-nested>") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "total")) == 10.0 * (2999.0 * 3000.0 / 2.0 + 3000.0));
    assert(strcmp(vm_string_chars_resolved(vm, global_or_fail(vm, "before")), "kept") == 0);
    assert(strcmp(vm_string_chars_resolved(vm, global_or_fail(vm, "failed")), "CallbackError") == 0);
    assert(strstr(vm_string_chars_resolved(vm, global_or_fail(vm, "failed_message")),
                  "Arithmetic needs numbers") != NULL);

    /* Host calls inside host calls stop at MG_MAX_HOST_CALL_DEPTH. */
    assert(vm_interpret_named(vm,
        "@again = fn() return host_recurse(@again) end\n"
        "host_recurse(@again)\n",
        "<api-host-call-depth>") == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "host calls are nested") != NULL);
    vm_delete(vm);
}

/* host_step(co): resumes co from inside the running script; returns what it
   yielded or returned, or "failed". */
static Value host_step(VM *vm, int argc, Value *args) {
    assert(argc == 1);
    Value result = NULL_VAL;
    int count = 0;
    InterpretResult status = vm_resume(vm, args[0], &result, 1, &count);
    if (status == INTERPRET_RUNTIME_ERROR) {
        vm_clear_error(vm);
        return OBJ_VAL(copy_string(vm, "failed", 6));
    }
    return count > 0 ? result : NULL_VAL;
}

static void test_host_resume(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm_interpret_named(vm,
        "@steps = coroutine.create(fn()\n"
        "    coroutine.yield(1, 2)\n"
        "    coroutine.yield(3)\n"
        "    return \"done\"\n"
        "end)\n"
        "@failing = coroutine.create(fn()\n"
        "    coroutine.yield(1)\n"
        "    return 1 + \"x\"\n"
        "end)\n"
        "@progress = coroutine.create(fn()\n"
        "    let parts = []\n"
        "    for i in 0..2000\n"
        "        push(parts, [i, tostring(i)])\n"
        "        coroutine.yield(i)\n"
        "    end\n"
        "    return len(parts)\n"
        "end)\n",
        "<api-host-resume>") == INTERPRET_OK);

    Value results[4];
    int count = -1;
    Value steps = global_or_fail(vm, "steps");
    assert(vm_resume(vm, steps, results, 4, &count) == INTERPRET_YIELD);
    assert(count == 2 && AS_NUMBER(results[0]) == 1 && AS_NUMBER(results[1]) == 2);
    assert(vm_resume(vm, steps, results, 4, &count) == INTERPRET_YIELD);
    assert(count == 1 && AS_NUMBER(results[0]) == 3);
    assert(vm_resume(vm, steps, results, 4, &count) == INTERPRET_OK);
    assert(count == 1 && strcmp(vm_string_chars_resolved(vm, results[0]), "done") == 0);
    assert(vm_resume(vm, steps, results, 4, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "StateError") == 0);
    assert(strcmp(vm_last_error(vm), "This coroutine has finished.") == 0);
    assert(vm_resume(vm, NUMBER_VAL(1), results, 4, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strcmp(vm_last_error_kind(vm), "TypeError") == 0);

    Value failing = global_or_fail(vm, "failing");
    assert(vm_resume(vm, failing, results, 4, &count) == INTERPRET_YIELD);
    assert(vm_resume(vm, failing, results, 4, &count) == INTERPRET_RUNTIME_ERROR);
    assert(strstr(vm_last_error(vm), "Arithmetic needs numbers") != NULL);

    /* One step per "frame", with collections in between. */
    Value progress = global_or_fail(vm, "progress");
    int steps_seen = 0;
    InterpretResult status;
    while ((status = vm_resume(vm, progress, results, 1, &count)) == INTERPRET_YIELD) {
        assert(count == 1 && AS_NUMBER(results[0]) == steps_seen);
        steps_seen++;
        if (steps_seen % 500 == 0) gc_collect(vm);
    }
    assert(status == INTERPRET_OK && steps_seen == 2000);
    assert(count == 1 && AS_NUMBER(results[0]) == 2000);

    /* From inside a running script. */
    vm_register_native(vm, "host_step", host_step, 1, NULL, NULL);
    assert(vm_interpret_named(vm,
        "let co = coroutine.create(fn() coroutine.yield(\"a\") return \"b\" end)\n"
        "@seen = host_step(co) + host_step(co) + host_step(co)\n",
        "<api-host-resume-nested>") == INTERPRET_OK);
    assert(strcmp(vm_string_chars_resolved(vm, global_or_fail(vm, "seen")), "abfailed") == 0);
    vm_delete(vm);
}

typedef struct {
    const char *util_source;   /* what "util" resolves to */
    int calls;
    char last_importer[64];
} ResolverState;

static bool test_resolver(VM *vm, const char *importer, const char *path, void *userdata) {
    ResolverState *state = userdata;
    state->calls++;
    snprintf(state->last_importer, sizeof(state->last_importer), "%s", importer);
    if (strcmp(path, "util") == 0) {
        return vm_provide_module(vm, "plugin:util", state->util_source, strlen(state->util_source));
    }
    if (strcmp(path, "helpers") == 0) {
        const char *source = "export fn plus_one(n) return n + 1 end\n";
        return vm_provide_module(vm, "plugin:helpers", source, strlen(source));
    }
    if (strcmp(path, "broken") == 0) {
        const char *source = "export fn oops( return 1 end\n";
        return vm_provide_module(vm, "plugin:broken", source, strlen(source));
    }
    if (strcmp(path, "claimed") == 0) return true;  /* claims it without providing it */
    return false;
}

static void test_module_resolver(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_set_sandbox(vm, true);
    ResolverState state = {
        "import \"helpers\" as h\n"
        "@loads = @loads + 1\n"
        "export fn twice(n) return h.plus_one(n) * 2 - 2 end\n",
        0, ""
    };
    vm_set_module_resolver(vm, test_resolver, &state);
    assert(vm_set_global_value(vm, "loads", NUMBER_VAL(0)));

    /* A provided module that imports another one, in sandbox mode. */
    const char *plugin = "import \"util\" as u\n@result = u.twice(21)\n";
    assert(vm_interpret_named(vm, plugin, "plugin:main") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "result")) == 42);
    assert(strcmp(state.last_importer, "plugin:util") == 0);
    assert(AS_NUMBER(global_or_fail(vm, "loads")) == 1);

    /* The module cache: importing again does not run the module again. */
    assert(vm_interpret_named(vm, plugin, "plugin:main") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "loads")) == 1);

    /* Reloading: new source is compiled in, but the cached module is used
       until it is forgotten. */
    state.util_source =
        "@loads = @loads + 1\n"
        "export fn twice(n) return n * 3 end\n";
    assert(vm_interpret_named(vm, plugin, "plugin:main") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "result")) == 42);
    assert(vm_forget_module(vm, "plugin:util"));
    assert(!vm_forget_module(vm, "plugin:util"));
    assert(vm_interpret_named(vm, plugin, "plugin:main") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "result")) == 63);
    assert(AS_NUMBER(global_or_fail(vm, "loads")) == 2);
    assert(vm_forget_module(vm, NULL));
    assert(!vm_forget_module(vm, NULL));

    /* Errors in a provided module, and a module claimed but not provided. */
    assert(vm_compile_named(vm, "import \"broken\"\n", "plugin:main") == NULL);
    assert(vm_compile_named(vm, "import \"claimed\"\n", "plugin:main") == NULL);

    /* Anything else falls through to the file search, which a sandbox limits
       to the module paths. */
    assert(vm_compile_named(vm, "import \"math\" as m\n", "plugin:main") == NULL);
    assert(vm_add_module_path(vm, "tests/modules/"));
    assert(vm_interpret_named(vm, "import \"math\" as m\n@squared = m.square(5)\n",
                              "plugin:main") == INTERPRET_OK);
    assert(AS_NUMBER(global_or_fail(vm, "squared")) == 25);

    /* Without the resolver, provided modules are gone. */
    vm_set_module_resolver(vm, NULL, NULL);
    int calls = state.calls;
    assert(vm_compile_named(vm, plugin, "plugin:main") == NULL);
    assert(state.calls == calls);
    vm_delete(vm);
}

typedef struct {
    int events;
    int in_f;
    int on_line[16];
    uint64_t stop_at;          /* budget: stop once ticks reach it (0 = never) */
    uint64_t stopped_at;
    bool remove_self;
    bool call_back;            /* use vm_call from inside the hook */
} HookState;

static bool test_hook(VM *vm, const MgHookInfo *info, void *userdata) {
    HookState *state = userdata;
    state->events++;
    if (strcmp(info->function, "f") == 0) state->in_f++;
    if (info->line >= 0 && info->line < 16) state->on_line[info->line]++;
    if (state->remove_self) vm_set_hook(vm, NULL, 0, NULL);
    if (state->call_back) {
        Value fn = NULL_VAL, result = NULL_VAL;
        int count = 0;
        assert(vm_get_global_value(vm, "observe", &fn));
        assert(vm_call(vm, fn, 0, NULL, &result, 1, &count) == INTERPRET_OK);
    }
    if (state->stop_at && info->ticks >= state->stop_at) {
        state->stopped_at = info->ticks;
        vm_raise_error(vm, "BudgetError", "The tick budget is used up.");
        return false;
    }
    return true;
}

static const char *hook_script =
    "fn f()\n"                 /* line 1 */
    "    let total = 0\n"      /* 2 */
    "    for i in 0..10\n"     /* 3 */
    "        total += i\n"     /* 4 */
    "    end\n"                /* 5 */
    "    return total\n"       /* 6 */
    "end\n"                    /* 7 */
    "let sum = 0\n"            /* 8 */
    "for j in 0..5\n"          /* 9 */
    "    sum += f()\n"         /* 10 */
    "end\n";                   /* 11 */

static void test_hooks_and_ticks(void) {
    /* One tick per call, loop entry and loop iteration: in f, 5 loop entries
       and 50 iterations; in the script, 1 loop entry, 5 calls and 5
       iterations. A range loop's entry and iterations are on its `for` line.
       The count is the same with and without a hook. */
    HookState state = {0};
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_set_hook(vm, test_hook, 1, &state);
    assert(vm_interpret_named(vm, hook_script, "hooks.mg") == INTERPRET_OK);
    assert(state.events == 66 && state.in_f == 55);
    assert(state.on_line[3] == 55 && state.on_line[4] == 0);
    assert(state.on_line[9] == 6 && state.on_line[10] == 5);
    assert(vm_ticks(vm) == 66);
    vm_delete(vm);

    vm = vm_new();
    assert(vm_interpret_named(vm, hook_script, "hooks.mg") == INTERPRET_OK);
    assert(vm_ticks(vm) == 66);

    /* A hook every 10 ticks sees every tenth tick. */
    memset(&state, 0, sizeof(state));
    vm_set_hook(vm, test_hook, 10, &state);
    assert(vm_interpret_named(vm, hook_script, "hooks.mg") == INTERPRET_OK);
    assert(state.events == 6);
    assert(vm_ticks(vm) == 132);

    /* A hook that removes itself runs once; one that returns false stops
       the script with a HookError. */
    memset(&state, 0, sizeof(state));
    state.remove_self = true;
    vm_set_hook(vm, test_hook, 1, &state);
    assert(vm_interpret_named(vm, hook_script, "hooks.mg") == INTERPRET_OK);
    assert(state.events == 1);
    vm_delete(vm);

    /* A tick budget stops a script at the same point on every run. */
    int stopped_value[2];
    for (int run = 0; run < 2; run++) {
        memset(&state, 0, sizeof(state));
        state.stop_at = 5000;
        vm = vm_new();
        vm_set_hook(vm, test_hook, 5000, &state);
        assert(vm_interpret_named(vm,
            "let @i = 0\n"
            "loop\n"
            "    @i = @i + 1\n"
            "end\n", "budget.mg") == INTERPRET_RUNTIME_ERROR);
        assert(strcmp(vm_last_error_kind(vm), "BudgetError") == 0);
        assert(state.events == 1 && state.stopped_at == 5000);
        stopped_value[run] = (int)AS_NUMBER(global_or_fail(vm, "i"));
        vm_delete(vm);
    }
    assert(stopped_value[0] == stopped_value[1] && stopped_value[0] > 0);

    /* The hook may call into the VM; it is not called again meanwhile. */
    memset(&state, 0, sizeof(state));
    state.call_back = true;
    vm = vm_new();
    assert(vm_interpret_named(vm,
        "@observe = fn()\n"
        "    let n = 0\n"
        "    for i in 0..100\n"
        "        n += i\n"
        "    end\n"
        "    return n\n"
        "end\n", "observe.mg") == INTERPRET_OK);
    vm_set_hook(vm, test_hook, 1, &state);
    assert(vm_interpret_named(vm, hook_script, "hooks.mg") == INTERPRET_OK);
    assert(state.events == 66);
    vm_delete(vm);

    /* An iteration that skips the body of an `if` jumps straight back to the
       loop start from the fused test; it still counts as an iteration, so a
       budget or deadline stops such a loop. */
    vm = vm_new();
    assert(vm_interpret_named(vm,
        "let n = 0\n"
        "for i in 0..100000\n"
        "    if i < 0 then n = n + 2 end\n"
        "end\n", "skip.mg") == INTERPRET_OK);
    assert(vm_ticks(vm) == 100001);
    vm_delete(vm);
}

static void test_dict_value_keys(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm_interpret_named(vm, "let @d = &< >", "keys.mg") == INTERPRET_OK);
    ObjDict *dict = AS_DICT(global_or_fail(vm, "d"));

    assert(dict_key_is_valid(INT_VAL(1)) && dict_key_is_valid(NUMBER_VAL(1.5)));
    assert(dict_key_is_valid(TRUE_VAL) && dict_key_is_valid(OBJ_VAL(dict)));
    assert(!dict_key_is_valid(NULL_VAL) && !dict_key_is_valid(NUMBER_VAL(NAN)));

    /* 1.0 and 1 are one key; the first set adds it, the second updates it. */
    Value out = NULL_VAL;
    assert(dict_set_value(vm, dict, NUMBER_VAL(1.0), TRUE_VAL));
    assert(dict_get_value(dict, INT_VAL(1), &out) && out == TRUE_VAL);
    assert(!dict_set_value(vm, dict, INT_VAL(1), FALSE_VAL));
    assert(dict_get_value(dict, NUMBER_VAL(1.0), &out) && out == FALSE_VAL);

    /* -0 is stored as 0. */
    assert(dict_set_value(vm, dict, NUMBER_VAL(-0.0), INT_VAL(7)));
    assert(dict_get_value(dict, INT_VAL(0), &out) && AS_INT(out) == 7);

    /* An invalid key stores nothing and is never found. */
    assert(!dict_set_value(vm, dict, NULL_VAL, TRUE_VAL));
    assert(!dict_get_value(dict, NULL_VAL, &out));
    assert(!dict_get_value(dict, NUMBER_VAL(NAN), &out));

    assert(dict_set_value(vm, dict, TRUE_VAL, INT_VAL(3)));
    assert(dict->count == 3);
    assert(dict_delete_value(dict, NUMBER_VAL(1.0)));
    assert(!dict_get_value(dict, INT_VAL(1), &out));
    assert(!dict_delete_value(dict, INT_VAL(1)));

    /* Scripts see the same keys. */
    assert(vm_interpret_named(vm,
        "assert(@d[0] == 7 and @d[-0] == 7 and @d[true] == 3 and @d[1] == null)",
        "keys.mg") == INTERPRET_OK);
    vm_delete(vm);
}

static void test_peak_memory(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    gc_collect(vm);
    vm_reset_peak_bytes_allocated(vm);
    size_t start = vm_bytes_allocated(vm);
    assert(vm_peak_bytes_allocated(vm) == start);

    /* About a megabyte of arrays, dropped when the script ends. */
    assert(vm_interpret_named(vm,
        "let rows = []\n"
        "for i in 0..1000\n"
        "    let row = []\n"
        "    for j in 0..100\n"
        "        push(row, j)\n"
        "    end\n"
        "    push(rows, row)\n"
        "end\n", "<api-peak>") == INTERPRET_OK);
    gc_collect(vm);
    gc_collect(vm);
    size_t after = vm_bytes_allocated(vm);
    size_t peak = vm_peak_bytes_allocated(vm);
    assert(peak >= start + (size_t)1000 * 100 * sizeof(Value));
    assert(after < peak);

    vm_reset_peak_bytes_allocated(vm);
    assert(vm_peak_bytes_allocated(vm) == after);
    vm_delete(vm);
}

static jmp_buf fatal_jump;
static char fatal_message[64];

static void leave_fatal_error(const char *message) {
    snprintf(fatal_message, sizeof(fatal_message), "%s", message);
    longjmp(fatal_jump, 1);
}

/* mg_fatal calls the host's handler first. The test jumps out of it, which
   is only safe here because mg_fatal is called directly, outside any VM. */
static void test_fatal_error_handler(void) {
    mg_set_fatal_error_handler(leave_fatal_error);
    if (setjmp(fatal_jump) == 0) {
        mg_fatal("Out of memory.");
    }
    assert(strcmp(fatal_message, "Out of memory.") == 0);
    mg_set_fatal_error_handler(NULL);
}

/* `head`, `count` copies of `open`, `middle`, `count` copies of `close`, then
   `tail`. */
static char *repeated_source(const char *head, const char *open, const char *middle,
                             const char *close, const char *tail, int count) {
    size_t open_length = strlen(open);
    size_t close_length = strlen(close);
    size_t size = strlen(head) + strlen(middle) + strlen(tail) +
                  (open_length + close_length) * (size_t)count + 1;
    char *source = malloc(size);
    assert(source != NULL);
    char *at = source + sprintf(source, "%s", head);
    for (int i = 0; i < count; i++, at += open_length) memcpy(at, open, open_length);
    at += sprintf(at, "%s", middle);
    for (int i = 0; i < count; i++, at += close_length) memcpy(at, close, close_length);
    strcpy(at, tail);
    return source;
}

/* The error of compiling `count` copies, or "" when it compiles. */
static const char *limit_error(VM *vm, const char *head, const char *open, const char *middle,
                               const char *close, const char *tail, int count) {
    char *source = repeated_source(head, open, middle, close, tail, count);
    ObjFunction *function = vm_compile_named(vm, source, "limit.mg");
    free(source);
    assert((function == NULL) == (vm_last_error(vm)[0] != '\0'));
    return vm_last_error(vm);
}

/* Code nested too deeply, or an expression that is too long, is a compile
   error. It never overflows the C stack, however far past the limit it is. */
static void test_source_limits(void) {
    static const struct {
        const char *head, *open, *middle, *close, *tail;
    } nested[] = {
        {"let a = ", "(", "1", ")", ""},
        {"let a = ", "[", "", "]", ""},
        {"let a = ", "&< k = ", "1", " >", ""},
        {"let a = ", "- ", "1", "", ""},
        {"let f = null let a = ", "f(", "1", ")", ""},
        {"let a = ", "_\"{", "1", "}\"", ""},
        {"", "if true then ", "", "end ", ""},
        {"", "loop ", "break ", "end ", ""},
        {"", "for i in 0..1 ", "", "end ", ""},
        {"", "try ", "", "catch e end ", ""},
        {"let a = ", "fn() return ", "1", " end", ""},
        {"let a: ", "[", "number", "]", " = null"},
    };
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    for (size_t i = 0; i < sizeof(nested) / sizeof(nested[0]); i++) {
        static const int counts[] = {100, 250, 2000, 50000};
        for (size_t k = 0; k < sizeof(counts) / sizeof(counts[0]); k++) {
            const char *error = limit_error(vm, nested[i].head, nested[i].open, nested[i].middle,
                                            nested[i].close, nested[i].tail, counts[k]);
            const char *expected = counts[k] <= MG_MAX_NESTING
                ? "" : "This code is nested more than 200 levels deep.";
            if (strcmp(error, expected) != 0) {
                fprintf(stderr, "%d of '%s': %s\n", counts[k], nested[i].open, error);
                assert(false);
            }
            assert(vm_compile_error_count(vm) == (expected[0] ? 1 : 0));
        }
    }

    /* A chain is not nested, but each link takes a register. */
    static const char *const links[] = {" + x", " and x", ".x", "[0]", "()"};
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        assert(limit_error(vm, "let x = null let a = x", links[i], "", "", "", 120)[0] == '\0');
        assert(strstr(limit_error(vm, "let x = null let a = x", links[i], "", "", "", 300),
                      "more than 256 registers") != NULL);
        assert(strcmp(limit_error(vm, "let x = null let a = x", links[i], "", "", "", 50000),
                      "This expression is too long.") == 0);
    }

    /* Literals are joined while they are read, and an elseif does not nest,
       so neither has a limit. */
    char *source = repeated_source("let @sum = 0", " + 1", " let @text = \"\"", "", "", 20000);
    assert(vm_interpret_named(vm, source, "limit.mg") == INTERPRET_OK);
    free(source);
    Value value;
    assert(vm_get_global_value(vm, "sum", &value) && AS_NUMBER(value) == 20000.0);
    source = repeated_source("let @text = \"\"", " + \"ab\"", "", "", "", 2000);
    assert(vm_interpret_named(vm, source, "limit.mg") == INTERPRET_OK);
    free(source);
    assert(vm_get_global_value(vm, "text", &value) && AS_STRING(value)->length == 4000);
    source = repeated_source("let x = 5 let @which = 0 if x == 0 then @which = 1 ",
                             "elseif x == 9 then @which = 2 ", "else @which = 3 end", "", "", 5000);
    assert(vm_interpret_named(vm, source, "limit.mg") == INTERPRET_OK);
    free(source);
    assert(vm_get_global_value(vm, "which", &value) && AS_NUMBER(value) == 3.0);
    vm_delete(vm);
}

/* Whether code of up to 8 instructions, with the string constants "x" and
   "y", is accepted both when it is saved and when it is loaded. */
static bool accepts_code(VM *vm, const Instruction *code, int count) {
    const char *path = "tests/.runtime_api_accepts.mgc";
    ObjFunction *function = new_bytecode_test_function(vm, 3, code, count);
    VMRoot *root = vm_root_value(vm, OBJ_VAL(function));
    assert(root != NULL);
    for (int i = 0; i < 2; i++) {
        ObjString *name = copy_string(vm, i == 0 ? "x" : "y", 1);
        assert(chunk_add_constant(&function->chunk, OBJ_VAL(name)) == i);
        gc_write_barrier(vm, (Obj *)function, OBJ_VAL(name));
    }
    bool accepted = vm_save_bytecode(vm, function, path);
    if (accepted) {
        assert(vm_load_bytecode(vm, path) != NULL);
        assert(remove(path) == 0);
    }
    vm_unroot_value(vm, root);
    return accepted;
}

/* The compare-and-jump instructions only jump forward, since they do not
   check for interrupts, and an update of a field is only accepted together
   with the sum and the write it runs itself. */
static void test_bytecode_tests_and_field_updates(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    const Instruction end = ENCODE_ABC(OP_RETURN, 0, 0, 0);

    static const OpCode tests[] = {OP_EQ_TEST, OP_NEQ_TEST, OP_LT_TEST, OP_LE_TEST};
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        Instruction test = ENCODE_ABC(tests[i], 0, 1, 0);
        assert(accepts_code(vm, (Instruction[]){test, ENCODE_sBx(OP_JMP, 1), end, end}, 4));
        assert(!accepts_code(vm, (Instruction[]){test, ENCODE_sBx(OP_JMP, -2), end, end}, 4));
        assert(!accepts_code(vm, (Instruction[]){test, ENCODE_sBx(OP_JMP, 9), end, end}, 4));
        assert(!accepts_code(vm, (Instruction[]){test, end, end, end}, 4));
        assert(!accepts_code(vm, (Instruction[]){ENCODE_ABC(tests[i], 0, 3, 0),
                                                 ENCODE_sBx(OP_JMP, 1), end, end}, 4));
    }
    assert(accepts_code(vm, (Instruction[]){ENCODE_AsBx(OP_TRUEJMP, 0, 1), end, end}, 3));
    assert(!accepts_code(vm, (Instruction[]){ENCODE_AsBx(OP_TRUEJMP, 0, -1), end, end}, 3));
    assert(!accepts_code(vm, (Instruction[]){ENCODE_AsBx(OP_TRUEJMP, 3, 1), end, end}, 3));

    const Instruction update = ENCODE_ABC(OP_UPDATEFIELD, 1, 0, 0);
    const Instruction add = ENCODE_ABC(OP_ADD, 1, 1, 2);
    const Instruction set = ENCODE_ABC(OP_SETFIELD, 0, 0, 1);
    assert(accepts_code(vm, (Instruction[]){update, add, set, end}, 4));
    assert(accepts_code(vm, (Instruction[]){update, ENCODE_ABC(OP_SUBI, 2, 1, 5),
                                            ENCODE_ABC(OP_SETFIELD, 0, 0, 2), end}, 4));
    const Instruction wrong_updates[][4] = {
        {update, end, end, end},
        {update, add, end, end},
        {update, ENCODE_ABC(OP_MUL, 1, 1, 2), set, end},     /* not a sum */
        {update, ENCODE_ABC(OP_ADD, 1, 2, 1), set, end},     /* not of the field */
        {update, add, ENCODE_ABC(OP_SETFIELD, 0, 1, 1), end},   /* another field */
        {update, add, ENCODE_ABC(OP_SETFIELD, 2, 0, 1), end},   /* another object */
        {update, add, ENCODE_ABC(OP_SETFIELD, 0, 0, 2), end},   /* another value */
        {ENCODE_ABC(OP_UPDATEFIELD, 0, 0, 0), ENCODE_ABC(OP_ADD, 1, 0, 2), set, end},
        {end, end, update, end},
    };
    for (size_t i = 0; i < sizeof(wrong_updates) / sizeof(wrong_updates[0]); i++) {
        assert(!accepts_code(vm, wrong_updates[i], 4));
    }

    const Instruction by_slot = ENCODE_ABC(OP_UPDATEFIELD_IDX, 1, 0, 4);
    const Instruction set_slot = ENCODE_ABC(OP_SETFIELD_IDX, 0, 1, 4);
    const Instruction x = ENCODE_ABx(OP_AUX, 0, 0);
    const Instruction y = ENCODE_ABx(OP_AUX, 0, 1);
    assert(accepts_code(vm, (Instruction[]){by_slot, x, add, set_slot, x, end}, 6));
    assert(!accepts_code(vm, (Instruction[]){by_slot, x, add, set_slot, y, end}, 6));
    assert(!accepts_code(vm, (Instruction[]){by_slot, x, add,
                                             ENCODE_ABC(OP_SETFIELD_IDX, 0, 1, 3), x, end}, 6));
    assert(!accepts_code(vm, (Instruction[]){by_slot, x, add, set, end, end}, 6));
    assert(!accepts_code(vm, (Instruction[]){by_slot, add, set_slot, x, end, end}, 6));
    vm_delete(vm);
}

/* A UTF-8 byte order mark at the start of a file is not part of it. */
static void test_byte_order_mark(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->suppress_error_output = true;
    assert(vm_interpret_named(vm, "\xEF\xBB\xBFlet @x = 1", "bom.mg") == INTERPRET_OK);
    Value value;
    assert(vm_get_global_value(vm, "x", &value) && AS_NUMBER(value) == 1.0);
    assert(vm_interpret_named(vm, "\xEF\xBB\xBFprint(nope)", "bom.mg") == INTERPRET_COMPILE_ERROR);
    MgCompileError error;
    assert(vm_compile_error(vm, 0, &error));
    assert(error.line == 1 && error.column == 7 && error.length == 4);
    /* Only the first one is skipped. */
    assert(vm_interpret_named(vm, "\xEF\xBB\xBF\xEF\xBB\xBFprint(1)", "bom.mg") ==
           INTERPRET_COMPILE_ERROR);
    vm_delete(vm);
}

/* An old object joins the remembered set once, however often it is given a
   young one, and can join it again after a collection. */
static void test_remembered_set_holds_each_object_once(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    ObjArray *old_arrays[50];
    for (int i = 0; i < 50; i++) {
        old_arrays[i] = new_array(vm);
        assert(vm_root_value(vm, OBJ_VAL(old_arrays[i])) != NULL);
    }
    gc_major_collect(vm);
    for (int round = 0; round < 3; round++) {
        assert(vm->remembered_count == 0);
        for (int turn = 0; turn < 4; turn++) {
            for (int i = 0; i < 50; i++) {
                assert(old_arrays[i]->obj.is_old);
                array_push(vm, old_arrays[i], OBJ_VAL(new_array(vm)));
            }
        }
        assert(vm->remembered_count == 50);
        if (round == 1) gc_major_collect(vm);
        else gc_minor_collect(vm);
    }
    for (int i = 0; i < 50; i++) {
        assert(old_arrays[i]->count == 12);
        for (int k = 0; k < 12; k++) {
            assert(IS_ARRAY(old_arrays[i]->items[k]) && AS_ARRAY(old_arrays[i]->items[k])->count == 0);
        }
    }
    /* A young object never needs remembering. */
    ObjArray *young = new_array(vm);
    remembered_set_add(vm, (Obj *)young);
    assert(vm->remembered_count == 0 && young->obj.gc_age == 0);
    vm_delete(vm);
}

/* The table of strings and a dict keep the size their contents need, however
   many strings and keys have come and gone. */
static void test_tables_do_not_keep_growing(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    ObjDict *dict = new_dict(vm);
    assert(vm_root_value(vm, OBJ_VAL(dict)) != NULL);
    for (int round = 0; round < 100; round++) {
        for (int i = 0; i < 2000; i++) {
            char text[32];
            int length = snprintf(text, sizeof(text), "key %d %d", round, i);
            ObjString *key = copy_string(vm, text, length);
            dict_set(vm, dict, key, TRUE_VAL);
            if (i >= 3) {
                length = snprintf(text, sizeof(text), "key %d %d", round, i - 3);
                assert(dict_delete(dict, copy_string(vm, text, length)));
            }
        }
        gc_minor_collect(vm);
        gc_minor_collect(vm);
    }
    assert(dict->count == 300);
    assert(dict->capacity <= 1024);
    assert(vm->strings.capacity <= 16384);
    /* A freed string is gone from the table, and its text can come back. */
    ObjString *again = copy_string(vm, "key 5 5", 7);
    assert(table_find_string(&vm->strings, "key 5 5", 7, again->hash) == again);
    vm_delete(vm);
}

/* Text made while running is not entered in the string table, but is equal to
   the same text in it, hashes the same, and gives all its memory back. */
static void test_text_outside_the_string_table(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    char big[501];
    memset(big, 'x', 500);
    big[500] = '\0';
    const struct { const char *chars; int length; } texts[] = {
        {"", 0}, {"hello", 5}, {big, 127}, {big, 128}, {big, 500},
    };
    gc_major_collect(vm);
    gc_major_collect(vm);
    size_t before = vm->bytes_allocated;
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        int length = texts[i].length;
        int interned = vm->strings.count;
        ObjString *made = new_text(vm, texts[i].chars, length);
        VMRoot *made_root = vm_root_value(vm, OBJ_VAL(made));
        char *buffer = malloc((size_t)length + 1);
        assert(buffer != NULL);
        memcpy(buffer, texts[i].chars, (size_t)length);
        buffer[length] = '\0';
        ObjString *taken = take_text(vm, buffer, length);
        VMRoot *taken_root = vm_root_value(vm, OBJ_VAL(taken));
        assert(made != taken && !made->is_interned && !taken->is_interned);
        assert(string_is_inline(made) == (length <= 127));
        assert(string_is_inline(taken) == (length <= 127));
        assert(made->length == length && made->chars[length] == '\0');
        assert(strings_equal(made, taken) && values_equal(OBJ_VAL(made), OBJ_VAL(taken)));
        assert(vm->strings.count == interned);

        ObjString *shared = copy_string(vm, texts[i].chars, length);
        VMRoot *shared_root = vm_root_value(vm, OBJ_VAL(shared));
        assert(shared != made && strings_equal(shared, made));
        assert(string_hash(made) == string_hash(shared) && string_hash(made) != 0);
        ObjDict *dict = new_dict(vm);
        VMRoot *dict_root = vm_root_value(vm, OBJ_VAL(dict));
        dict_set(vm, dict, made, INT_VAL(7));
        Value value;
        assert(dict_get(dict, shared, &value) && AS_INT(value) == 7);
        dict_set(vm, dict, taken, INT_VAL(8));
        assert(dict->count == 1 && dict_get(dict, made, &value) && AS_INT(value) == 8);

        /* A copy of part of a string that dies in the collection the copy
           itself starts. */
        vm->young_bytes = TEST_NURSERY_LIMIT;
        ObjString *part = new_text(vm, string_chars(vm, new_text(vm, "abcdef", 6)) + 2, 3);
        assert(memcmp(part->chars, "cde", 4) == 0);

        vm_unroot_value(vm, dict_root);
        vm_unroot_value(vm, shared_root);
        vm_unroot_value(vm, taken_root);
        vm_unroot_value(vm, made_root);
    }
    gc_major_collect(vm);
    gc_major_collect(vm);
    assert(vm->bytes_allocated == before);

    vm->suppress_error_output = true;
    assert(vm_interpret_named(vm, "let @n = 5000000 let @t = tostring(@n) let @u = tostring(len(@t))",
                              "text.mg") == INTERPRET_OK);
    Value text;
    assert(vm_get_global_value(vm, "t", &text) && !AS_STRING(text)->is_interned);
    assert(vm_get_global_value(vm, "u", &text) && AS_STRING(text)->is_interned);
    vm_delete(vm);
}

/* The host gets the depth limit of nested coroutines as an error too. */
static Value host_resume_again(VM *vm, int argc, Value *args) {
    assert(argc == 1);
    Value result = NULL_VAL;
    int count = 0;
    if (vm_resume(vm, args[0], &result, 1, &count) == INTERPRET_RUNTIME_ERROR) {
        assert(strcmp(vm_last_error_kind(vm), "StateError") == 0);
        vm_clear_error(vm);
        return INT_VAL(0);
    }
    return INT_VAL(AS_INT(result) + 1);
}

static void test_coroutine_depth_for_hosts(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "resume_again", host_resume_again, 1, NULL, NULL);
    char source[512];
    snprintf(source, sizeof(source),
        "fn dive(levels)\n"
        "    if levels == 0 then return 0 end\n"
        "    return resume_again(coroutine.create(fn() return dive(levels - 1) end))\n"
        "end\n"
        "let @few = dive(20) let @all = dive(%d) let @after = dive(3)\n",
        MG_MAX_COROUTINE_DEPTH + 50);
    assert(vm_interpret_named(vm, source, "depth.mg") == INTERPRET_OK);
    Value value;
    assert(vm_get_global_value(vm, "few", &value) && AS_INT(value) == 20);
    assert(vm_get_global_value(vm, "all", &value) && AS_INT(value) == MG_MAX_COROUTINE_DEPTH);
    assert(vm_get_global_value(vm, "after", &value) && AS_INT(value) == 3);
    assert(vm->coroutine_depth == 0 && vm->saved_contexts == NULL);
    vm_delete(vm);
}

/* A variable of a suspended coroutine is on the coroutine's own stack. A
   closure that uses it keeps it alive without the coroutine, and what the
   closure stores in it stays alive too. The collector runs at every
   allocation here, and other coroutines take over memory that was freed. */
static void test_variables_of_suspended_coroutines(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm->nursery_limit = 1;
    const char *source =
        "let @unused = null\n"
        "fn other()\n"
        "    let x = 5\n"
        "    @unused = fn() x += 1 return x end\n"
        "    coroutine.yield(1)\n"
        "end\n"
        "fn churn(n)\n"
        "    let junk = []\n"
        "    for i in 0..n junk = [i, coroutine.create(other)] coroutine.resume(junk[1]) end\n"
        "    return 0\n"
        "end\n"
        "fn clear(a, b, c, d, e, f, g) let h = 1 let i = 2 let j = 3 return 0 end\n"
        "let @next = null\n"
        "fn start()\n"
        "    let co = coroutine.create(fn()\n"
        "        let x = 41\n"
        "        @next = fn() x += 1 return x end\n"
        "        coroutine.yield(1)\n"
        "    end)\n"
        "    return coroutine.resume(co)\n"
        "end\n"
        "let @churn = churn let @clear = clear\n"
        "start()\n";
    const char *later =
        "let churn = @churn let clear = @clear\n"
        "churn(500) let @first = @next() churn(500) let @second = @next()\n"
        "let @store = null\n"
        "let @co = coroutine.create(fn()\n"
        "    let x = \"start\"\n"
        "    @store = fn(v) x = v end\n"
        "    coroutine.yield(1)\n"
        "    coroutine.yield(x)\n"
        "end)\n"
        "fn begin() return coroutine.resume(@co) end\n"
        "fn put() @store([7, 8]) return 0 end\n"
        "begin() churn(500) put() clear(1, 2, 3, 4, 5, 6, 7) churn(500)\n"
        "let @kept = begin()\n";
    assert(vm_interpret_named(vm, source, "suspended.mg") == INTERPRET_OK);
    gc_major_collect(vm);
    assert(vm_interpret_named(vm, later, "suspended.mg") == INTERPRET_OK);
    Value value;
    assert(vm_get_global_value(vm, "first", &value) && AS_NUMBER(value) == 42);
    assert(vm_get_global_value(vm, "second", &value) && AS_NUMBER(value) == 43);
    assert(vm_get_global_value(vm, "kept", &value) && IS_ARRAY(value));
    assert(AS_ARRAY(value)->count == 2 && AS_NUMBER(AS_ARRAY(value)->items[0]) == 7);
    vm_delete(vm);
}

/* The calls and loops of a coroutine count as ticks like any others, and a
   script cannot hide from its deadline in coroutines. */
static void test_coroutine_ticks_and_limits(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    assert(vm_interpret_named(vm,
        "fn idle() let n = 0 for i in 0..100 n += i end return n end\n"
        "let co = coroutine.create(fn() while true idle() coroutine.yield(1) end end)\n"
        "for i in 0..50 coroutine.resume(co) end\n",
        "ticks.mg") == INTERPRET_OK);
    /* 51 for the loop of the script; for each resume a call, the 101 of the
       loop in idle(), and from the second resume on an iteration. */
    assert(vm_ticks(vm) == 51 + 50 * 102 + 49);

    const char *hiding[] = {
        "while true coroutine.resume(coroutine.create(fn() error(\"again\") end)) end\n",
        "while true coroutine.resume(coroutine.create(fn() while true end end)) end\n",
        ("let co = coroutine.create(fn() while true coroutine.yield(1) end end)\n"
         "while true coroutine.resume(co) end\n"),
        "fn f() let co = coroutine.create(fn() f() end) coroutine.resume(co) f() end f()\n",
    };
    for (size_t i = 0; i < sizeof(hiding) / sizeof(hiding[0]); i++) {
        vm_set_deadline(vm, 30);
        assert(vm_interpret_named(vm, hiding[i], "hiding.mg") == INTERPRET_RUNTIME_ERROR);
        assert(strcmp(vm_last_error_kind(vm), "DeadlineError") == 0);
        assert(vm->coroutine_depth == 0 && vm->saved_contexts == NULL && vm->frame_count == 0);
        assert(!vm->suppress_error_output && !vm->current_coroutine && vm->stack_top == 0);
    }
    vm_set_deadline(vm, 0);
    vm_delete(vm);
}

/* A host function that calls back into the script from a coroutine, and
   coroutine.resume itself called by a host. */
static Value host_call_back(VM *vm, int argc, Value *args) {
    Value result = NULL_VAL;
    int count = 0;
    assert(argc == 2);
    InterpretResult status = vm_call(vm, args[0], 1, &args[1], &result, 1, &count);
    return status == INTERPRET_OK ? result : NULL_VAL;
}

static void test_coroutines_across_host_calls(void) {
    VM *vm = vm_new();
    assert(vm != NULL);
    vm_register_native(vm, "call_back", host_call_back, 2, NULL, NULL);
    const char *source =
        "fn numbers(n) return coroutine.create(fn() for i in 0..n coroutine.yield(i) end end) end\n"
        "fn take(co) return coroutine.resume(co) + coroutine.resume(co) end\n"
        "let co = coroutine.create(fn()\n"
        "    coroutine.yield(call_back(take, numbers(5)))\n"
        "    coroutine.yield(call_back(coroutine.resume, numbers(5)))\n"
        "    let v, err = call_back(fn(x) return coroutine.yield(x) end, 1)\n"
        "    coroutine.yield(v == null)\n"
        "    let inner = numbers(3)\n"
        "    call_back(coroutine.resume, inner)\n"
        "    return coroutine.resume(inner)\n"
        "end)\n"
        "let @a = coroutine.resume(co) let @b = coroutine.resume(co)\n"
        "let @c = coroutine.resume(co) let @d = coroutine.resume(co)\n"
        "let @status = coroutine.status(co)\n";
    assert(vm_interpret_named(vm, source, "across.mg") == INTERPRET_OK);
    Value value;
    assert(vm_get_global_value(vm, "a", &value) && AS_NUMBER(value) == 1);
    assert(vm_get_global_value(vm, "b", &value) && AS_NUMBER(value) == 0);
    assert(vm_get_global_value(vm, "c", &value) && value == TRUE_VAL);
    assert(vm_get_global_value(vm, "d", &value) && AS_NUMBER(value) == 1);
    assert(vm_get_global_value(vm, "status", &value) && strcmp(AS_CSTRING(value), "dead") == 0);
    assert(vm->coroutine_depth == 0 && vm->saved_contexts == NULL);
    vm_delete(vm);
}

int main(void) {
    test_gc_barriers_and_host_roots();
    test_dict_cache_uses_owned_keys();
    test_major_collection_preempts_minor_for_newborns();
    test_constructor_barriers_after_forced_promotion();
    test_closure_capture_barrier_after_forced_promotion();
    test_deserialized_function_barriers_after_forced_promotion();
    test_bytecode_save_preflight_rejects_invalid_graphs();
    test_bytecode_function_depth_limits();
    test_bytecode_load_rejects_excessive_depth();
    test_bytecode_load_collects_during_constants();
    test_bytecode_instruction_boundaries();
    test_interpolated_escape_line_tracking();
    test_string_and_global_api();
    test_stack_relocation_and_error_unwind();
    test_return_releases_dead_stack_windows();
    test_ffi_glue_null_inputs();
    test_compiler_global_names_are_gc_roots();
    test_active_compiler_functions_are_gc_roots();
    test_local_update_loop_execution();
    test_range_loop_entry_cancellation();
    test_wide_field_constant_local_update();
    test_fused_question_layout();
    test_numbers_ignore_locale();
    test_deadline_interrupts_join();
    test_host_cancel();
    test_host_cancel_stops_join_and_children();
    test_anonymous_function_in_errors();
    test_compile_errors();
    test_language_server();
    test_native_error_value();
    test_fused_update_in_try_layout();
    test_host_native_failure_shape();
    test_module_paths();
    test_host_deadline();
    test_long_error_text();
    test_sandbox();
    test_memory_limit();
    test_int_string_cache_is_weak();
    test_for_in_key_loop_saves();
    test_enum_is_read_only();
    test_constant_limit();
    test_constant_index_matches_scan();
    test_invalid_writes();
    test_versions_and_bytecode_from_memory();
    test_host_call();
    test_host_resume();
    test_module_resolver();
    test_hooks_and_ticks();
    test_peak_memory();
    test_dict_value_keys();
    test_source_limits();
    test_bytecode_tests_and_field_updates();
    test_byte_order_mark();
    test_remembered_set_holds_each_object_once();
    test_tables_do_not_keep_growing();
    test_text_outside_the_string_table();
    test_coroutine_depth_for_hosts();
    test_variables_of_suspended_coroutines();
    test_coroutine_ticks_and_limits();
    test_coroutines_across_host_calls();
    test_fatal_error_handler();
    return 0;
}
