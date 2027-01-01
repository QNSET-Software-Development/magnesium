/* ========================================================================
 * Generational mark-and-sweep collector with tri-color marking. Objects
 * never move. allocate_object (object.c) runs a minor collection when the
 * young generation passes vm->nursery_limit and a major one when the heap
 * passes vm->next_gc.
 *
 * The young objects are listed in vm->young. The others are found by going
 * through the slabs, whose free slots have size class 0, and the list of
 * large objects.
 *
 * Minor collection: marks from all roots and from the remembered set but
 * does not trace into old objects. Young objects that were reached move to
 * the old generation. The others are freed, except those that C code may
 * still hold in its variables (see protect_unrooted), which stay young.
 *
 * Major collection: marks from the roots, again with the objects C code may
 * hold, sweeps the whole heap and sets both limits from what survived.
 * Everything left is old.
 *
 * Both kinds clear the inline caches, so no cache entry can match a new
 * object that reuses a freed object's memory.
 *
 * Write barrier: when an old object stores a reference to a young one,
 * gc_write_barrier adds the old object to vm->remembered_set, so a minor
 * collection finds the young object through it. For a large array or dict,
 * gc_write_barrier_slot adds only the slot, to vm->remembered_slots.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "magnesium.h"

/* ========================================================================
 * Gray Stack (for tri-color marking)
 * ======================================================================== */
static void push_gray(VM *vm, Obj *obj) {
    if (vm->gray_count >= vm->gray_capacity) {
        vm->gray_capacity = vm->gray_capacity < 8 ? 8 : vm->gray_capacity * 2;
        vm->gray_stack = realloc(vm->gray_stack, sizeof(Obj *) * vm->gray_capacity);
        if (!vm->gray_stack) {
            mg_fatal("GC: out of memory for gray stack.");
        }
    }
    vm->gray_stack[vm->gray_count++] = obj;
}

/* Slots from `top` up to `*size`, a stack's high-water mark, are dead: a
   return leaves its frame's values there instead of clearing them, which
   saves work on every call. A collection clears them before it frees
   anything, so a slot that comes back into use, below a new frame's top,
   never holds a freed object. */
static void clear_dead_stack(Value *stack, int top, int *size, int capacity) {
    if (!stack) return;
    int end = *size > capacity ? capacity : *size;
    for (int i = top < 0 ? 0 : top; i < end; i++) {
        stack[i] = NULL_VAL;
    }
    if (*size > top) *size = top;
}
/* ========================================================================
 * Mark Phase
 * ======================================================================== */
/* Inlined where a loop marks many values. */
static MG_ALWAYS_INLINE void mark_object(VM *vm, Obj *object) {
    if (!object) return;
    if (vm->minor_gc_active && object->is_old) return;
    if (object->is_marked) return;
    object->is_marked = true;
    /* Text refers to nothing, and there is a lot of it. */
    if (object->type == OBJ_STRING && !((ObjString *)object)->is_rope) return;
    push_gray(vm, object);
}

static MG_ALWAYS_INLINE void mark_value(VM *vm, Value value) {
    if (IS_OBJ(value)) mark_object(vm, AS_OBJ(value));
}

void gc_mark_object(VM *vm, Obj *object) {
    mark_object(vm, object);
}

void gc_mark_value(VM *vm, Value value) {
    mark_value(vm, value);
}

static void mark_table(VM *vm, Table *table) {
    for (int i = 0; i < table->capacity; i++) {
        TableEntry *entry = &table->entries[i];
        if (entry->key != NULL && entry->key != TOMBSTONE_KEY) {
            gc_mark_object(vm, (Obj *)entry->key);
            gc_mark_value(vm, entry->value);
        }
    }
}

/* The int-to-string cache is weak, like the string table, so it never keeps
   memory alive: entries whose strings this collection frees are dropped. The
   string table needs no pass over its entries, since free_object takes each
   freed string out of it. */
static void int_str_cache_remove_unmarked(VM *vm, bool minor) {
    int kept = 0;
    for (int i = 0; i < vm->int_str_cache_used_count; i++) {
        uint32_t index = vm->int_str_cache_used[i];
        Obj *string = (Obj *)vm->int_str_cache[index];
        /* A minor collection leaves the old and the protected ones alone. */
        if (string->is_marked || (minor && (string->is_old || string->gc_age != 0))) {
            vm->int_str_cache_used[kept++] = index;
        } else {
            vm->int_str_cache[index] = NULL;
        }
    }
    vm->int_str_cache_used_count = kept;
}

static void blacken_object(VM *vm, Obj *object);

static void mark_roots(VM *vm) {
    for (VMRoot *root = vm->host_roots; root; root = root->next) {
        gc_mark_value(vm, root->value);
    }
    for (NativeArgRoot *root = vm->native_arg_roots; root; root = root->previous) {
        for (int i = 0; i < root->count; i++) {
            gc_mark_value(vm, root->values[i]);
        }
    }

    clear_dead_stack(vm->stack, vm->stack_top, &vm->stack_size, vm->stack_capacity);
    int top = vm->stack_top > vm->stack_capacity ? vm->stack_capacity : vm->stack_top;
    for (int i = 0; i < top; i++) {
        gc_mark_value(vm, vm->stack[i]);
    }

    for (int i = 0; i < vm->frame_count; i++) {
        gc_mark_object(vm, (Obj *)vm->frames[i].closure);
    }

    for (ObjUpvalue *upvalue = vm->open_upvalues; upvalue; upvalue = upvalue->next) {
        gc_mark_object(vm, (Obj *)upvalue);
    }

    if (vm->current_coroutine) {
        gc_mark_object(vm, (Obj *)vm->current_coroutine);
    }
    for (int i = 0; i < vm->yield_count; i++) {
        gc_mark_value(vm, vm->yield_values[i]);
    }
    for (int i = 0; i < vm->native_return_count; i++) {
        gc_mark_value(vm, vm->native_return_values[i]);
    }

    for (SavedVMContext *ctx = vm->saved_contexts; ctx; ctx = ctx->next) {
        clear_dead_stack(ctx->stack, ctx->stack_top, &ctx->stack_size, ctx->stack_capacity);
        int saved_top = ctx->stack_top > ctx->stack_capacity ? ctx->stack_capacity : ctx->stack_top;
        for (int i = 0; i < saved_top; i++) {
            gc_mark_value(vm, ctx->stack[i]);
        }
        for (int i = 0; i < ctx->frame_count; i++) {
            gc_mark_object(vm, (Obj *)ctx->frames[i].closure);
        }
        for (ObjUpvalue *upvalue = ctx->open_upvalues; upvalue; upvalue = upvalue->next) {
            gc_mark_object(vm, (Obj *)upvalue);
        }
        if (ctx->current_coroutine) {
            gc_mark_object(vm, (Obj *)ctx->current_coroutine);
        }
        for (int i = 0; i < ctx->yield_count; i++) {
            gc_mark_value(vm, ctx->yield_values[i]);
        }
        for (int i = 0; i < ctx->native_return_count; i++) {
            gc_mark_value(vm, ctx->native_return_values[i]);
        }
    }

    mark_table(vm, &vm->globals);

    for (int i = 0; i < vm->task_queue.count; i++) {
        gc_mark_object(vm, (Obj *)vm->task_queue.items[i]);
    }

    for (int i = 0; i < vm->vm_tasks.count; i++) {
        gc_mark_object(vm, (Obj *)vm->vm_tasks.items[i]);
    }
}

/* The array or dict may have become smaller since. */
static void mark_remembered_slot(VM *vm, const RememberedSlot *remembered) {
    int slot = remembered->slot;
    if (remembered->object->type == OBJ_ARRAY) {
        ObjArray *array = (ObjArray *)remembered->object;
        if (slot < array->count) gc_mark_value(vm, array->items[slot]);
    } else {
        ObjDict *dict = (ObjDict *)remembered->object;
        if (slot < dict->entry_count && dict->entries[slot].key != DICT_DELETED_KEY) {
            gc_mark_value(vm, dict->entries[slot].key);
            gc_mark_value(vm, dict->entries[slot].value);
        }
    }
}

static void mark_roots_minor(VM *vm) {
    for (VMRoot *root = vm->host_roots; root; root = root->next) {
        gc_mark_value(vm, root->value);
    }
    for (NativeArgRoot *root = vm->native_arg_roots; root; root = root->previous) {
        for (int i = 0; i < root->count; i++) {
            gc_mark_value(vm, root->values[i]);
        }
    }

    clear_dead_stack(vm->stack, vm->stack_top, &vm->stack_size, vm->stack_capacity);
    int top = vm->stack_top > vm->stack_capacity ? vm->stack_capacity : vm->stack_top;
    for (int i = 0; i < top; i++) {
        gc_mark_value(vm, vm->stack[i]);
    }

    for (int i = 0; i < vm->frame_count; i++) {
        gc_mark_object(vm, (Obj *)vm->frames[i].closure);
    }

    for (ObjUpvalue *upvalue = vm->open_upvalues; upvalue; upvalue = upvalue->next) {
        gc_mark_object(vm, (Obj *)upvalue);
    }

    if (vm->current_coroutine) {
        gc_mark_object(vm, (Obj *)vm->current_coroutine);
    }
    for (int i = 0; i < vm->yield_count; i++) {
        gc_mark_value(vm, vm->yield_values[i]);
    }
    for (int i = 0; i < vm->native_return_count; i++) {
        gc_mark_value(vm, vm->native_return_values[i]);
    }

    for (SavedVMContext *ctx = vm->saved_contexts; ctx; ctx = ctx->next) {
        clear_dead_stack(ctx->stack, ctx->stack_top, &ctx->stack_size, ctx->stack_capacity);
        int saved_top = ctx->stack_top > ctx->stack_capacity ? ctx->stack_capacity : ctx->stack_top;
        for (int i = 0; i < saved_top; i++) {
            gc_mark_value(vm, ctx->stack[i]);
        }
        for (int i = 0; i < ctx->frame_count; i++) {
            gc_mark_object(vm, (Obj *)ctx->frames[i].closure);
        }
        for (ObjUpvalue *upvalue = ctx->open_upvalues; upvalue; upvalue = upvalue->next) {
            gc_mark_object(vm, (Obj *)upvalue);
        }
        if (ctx->current_coroutine) {
            gc_mark_object(vm, (Obj *)ctx->current_coroutine);
        }
        for (int i = 0; i < ctx->yield_count; i++) {
            gc_mark_value(vm, ctx->yield_values[i]);
        }
        for (int i = 0; i < ctx->native_return_count; i++) {
            gc_mark_value(vm, ctx->native_return_values[i]);
        }
    }

    for (int i = 0; i < vm->task_queue.count; i++) {
        gc_mark_object(vm, (Obj *)vm->task_queue.items[i]);
    }

    for (int i = 0; i < vm->vm_tasks.count; i++) {
        gc_mark_object(vm, (Obj *)vm->vm_tasks.items[i]);
    }

    mark_table(vm, &vm->globals);

    for (int i = 0; i < vm->remembered_count; i++) {
        blacken_object(vm, vm->remembered_set[i]);
    }
    for (int i = 0; i < vm->remembered_slot_count; i++) {
        mark_remembered_slot(vm, &vm->remembered_slots[i]);
    }
}

/* What a single instruction may have made and not stored yet, at most. */
#define UNSTORED_OBJECTS 256

static void protect_range(VM *vm, int from, int to) {
    for (int i = from < 0 ? 0 : from; i < to; i++) {
        Obj *object = vm->young[i];
        if (vm->minor_gc_active) {
            /* It stays, as a young object, and so does all it refers to. */
            object->gc_age = 1;
            blacken_object(vm, object);
        } else {
            gc_mark_object(vm, object);
        }
    }
}

/* Keeps the new objects that C code may hold in variables, where the
   collector cannot see them: what a host made since the last collection, or
   the running native function since it was called. An object is kept like
   this once: C code that needs one for longer has to root it. The script's
   own values are all in registers, except for those the current instruction
   is still working with. */
static void protect_unrooted(VM *vm) {
    int count = vm->young_count;
    if (vm->frame_count == 0) {
        protect_range(vm, vm->host_from, count);
        return;
    }
    int from = vm->calling_native ? vm->native_from : count - UNSTORED_OBJECTS;
    if (from < vm->host_to) from = vm->host_to;
    protect_range(vm, vm->host_from, vm->host_to);
    protect_range(vm, from, count);
}

/* After a collection, all that C code may hold has had its one chance. */
static void restart_young(VM *vm, int kept) {
    vm->young_count = kept;
    vm->host_from = kept;
    vm->host_to = kept;
    vm->native_from = kept;
}

static void blacken_object(VM *vm, Obj *object) {
    switch (object->type) {
        case OBJ_STRING:
            if (((ObjString *)object)->is_rope) {
                gc_mark_object(vm, (Obj *)((ObjString *)object)->left);
                gc_mark_object(vm, (Obj *)((ObjString *)object)->right);
            }
            break;

        case OBJ_UPVALUE: {
            /* An open variable of a suspended coroutine is on a stack that is
               not a root, and that is freed with the coroutine. So it keeps
               the coroutine, which `closed` names until then, and a value a
               closure stored in it since the last collection. */
            ObjUpvalue *upvalue = (ObjUpvalue *)object;
            gc_mark_value(vm, upvalue->closed);
            gc_mark_value(vm, *upvalue->location);
            break;
        }

        case OBJ_FUNCTION: {
            ObjFunction *fn = (ObjFunction *)object;
            gc_mark_object(vm, (Obj *)fn->name);
            gc_mark_object(vm, (Obj *)fn->source_name);
            for (int i = 0; i < fn->chunk.const_count; i++) {
                gc_mark_value(vm, fn->chunk.constants[i]);
            }
            break;
        }

        case OBJ_CLOSURE: {
            ObjClosure *closure = (ObjClosure *)object;
            gc_mark_object(vm, (Obj *)closure->function);
            for (int i = 0; i < closure->upvalue_count; i++) {
                gc_mark_object(vm, (Obj *)closure->upvalues[i]);
            }
            break;
        }

        case OBJ_NATIVE:
            gc_mark_object(vm, (Obj *)((ObjNative *)object)->name);
            break;

        case OBJ_FFI:
            gc_mark_object(vm, (Obj *)((ObjFFI *)object)->name);
            break;

        case OBJ_NATIVE_HANDLE: {
            ObjNativeHandle *handle = (ObjNativeHandle *)object;
            gc_mark_object(vm, (Obj *)handle->type_name);
            gc_mark_object(vm, (Obj *)handle->methods);
            break;
        }

        case OBJ_ARRAY: {
            ObjArray *array = (ObjArray *)object;
            for (int i = 0; i < array->count; i++) {
                mark_value(vm, array->items[i]);
            }
            break;
        }

        case OBJ_DICT: {
            ObjDict *dict = (ObjDict *)object;
            for (int i = 0; i < dict->entry_count; i++) {
                if (dict->entries[i].key != DICT_DELETED_KEY) {
                    mark_value(vm, dict->entries[i].key);
                    mark_value(vm, dict->entries[i].value);
                }
            }
            break;
        }

        case OBJ_STRUCT: {
            ObjStruct *s = (ObjStruct *)object;
            gc_mark_object(vm, (Obj *)s->name);
            gc_mark_object(vm, (Obj *)s->methods);
            for (int i = 0; i < s->field_count; i++) {
                gc_mark_object(vm, (Obj *)s->field_names[i]);
            }
            mark_table(vm, &s->field_index);
            break;
        }

        case OBJ_INSTANCE: {
            ObjInstance *inst = (ObjInstance *)object;
            gc_mark_object(vm, (Obj *)inst->klass);
            for (int i = 0; i < inst->klass->field_count; i++) {
                mark_value(vm, inst->fields[i]);
            }
            break;
        }

        case OBJ_ERROR: {
            ObjError *err = (ObjError *)object;
            gc_mark_object(vm, (Obj *)err->kind);
            gc_mark_object(vm, (Obj *)err->message);
            gc_mark_object(vm, (Obj *)err->file);
            gc_mark_object(vm, (Obj *)err->function);
            gc_mark_object(vm, (Obj *)err->hint);
            break;
        }

        case OBJ_VM_TASK:
            break;

        case OBJ_COROUTINE: {
            ObjCoroutine *co = (ObjCoroutine *)object;
            gc_mark_object(vm, (Obj *)co->closure);
            /* A running coroutine's stack is the VM's current stack, cleared
               with it; its own top and size are up to date only while it is
               suspended. */
            if (co->state != COROUTINE_RUNNING) {
                clear_dead_stack(co->stack, co->stack_top, &co->stack_size, co->stack_capacity);
            }
            int top = co->stack_top > co->stack_capacity ? co->stack_capacity : co->stack_top;
            for (int i = 0; i < top; i++) {
                gc_mark_value(vm, co->stack[i]);
            }
            for (int i = 0; i < co->frame_count; i++) {
                gc_mark_object(vm, (Obj *)co->frames[i].closure);
            }
            for (ObjUpvalue *upvalue = co->open_upvalues; upvalue; upvalue = upvalue->next) {
                gc_mark_object(vm, (Obj *)upvalue);
            }
            break;
        }
    }
}

static void trace_references(VM *vm) {
    while (vm->gray_count > 0) {
        Obj *object = vm->gray_stack[--vm->gray_count];
        blacken_object(vm, object);
    }
}

/* ========================================================================
 * Sweep Phase
 * ======================================================================== */
/* Frees what an object owns, and returns the bytes that gives back, with the
   object's own memory. */
static size_t release_object(VM *vm, Obj *object) {
    size_t freed = object_size(object);
    switch (object->type) {
        case OBJ_STRING: {
            ObjString *string = (ObjString *)object;
            if (string->is_interned) table_delete(&vm->strings, string);
            if (!string->is_rope && !string_is_inline(string)) {
                freed += (size_t)string->length + 1;
                free(string->chars);
            }
            break;
        }
        case OBJ_FUNCTION: {
            ObjFunction *fn = (ObjFunction *)object;
            chunk_free(&fn->chunk);
            break;
        }
        case OBJ_CLOSURE: {
            break;
        }
        case OBJ_UPVALUE:
            break;
        case OBJ_NATIVE: {
            ObjNative *native = (ObjNative *)object;
            if (native->userdata_finalizer && native->userdata)
                native->userdata_finalizer(native->userdata);
            break;
        }
        case OBJ_FFI:
            break;
        case OBJ_NATIVE_HANDLE: {
            ObjNativeHandle *handle = (ObjNativeHandle *)object;
            if (handle->finalizer && handle->data) {
                handle->finalizer(handle->data);
            }
            break;
        }
        case OBJ_ARRAY: {
            ObjArray *array = (ObjArray *)object;
            if (!array_is_inline(array)) {
                freed += sizeof(Value) * (size_t)array->capacity;
                free(array->items);
            }
            break;
        }
        case OBJ_DICT: {
            ObjDict *dict = (ObjDict *)object;
            if (!dict_is_inline(dict)) {
                freed += dict_block_size(dict);
                free(dict->entries);
            }
            break;
        }
        case OBJ_STRUCT: {
            ObjStruct *s = (ObjStruct *)object;
            freed += sizeof(ObjString *) * (size_t)s->field_count;
            free(s->field_names);
            table_free(&s->field_index);
            break;
        }
        case OBJ_INSTANCE: {
            break;
        }
        case OBJ_ERROR:
            break;
        case OBJ_VM_TASK: {
            ObjVMTask *task = (ObjVMTask *)object;
            if (task->path) freed += strlen(task->path) + 1;
            vm_task_destroy(task);
            break;
        }
        case OBJ_COROUTINE: {
            ObjCoroutine *co = (ObjCoroutine *)object;
            freed += sizeof(Value) * (size_t)co->stack_capacity;
            free(co->stack);
            freed += sizeof(CallFrame) * (size_t)co->frame_capacity;
            free(co->frames);
            break;
        }
    }

    return freed;
}

static void free_large(VM *vm, LargeObject *large) {
    if (large->previous) large->previous->next = large->next;
    else vm->large_objects = large->next;
    if (large->next) large->next->previous = large->previous;
    free(large);
}

static void free_object(VM *vm, Obj *object) {
    vm->bytes_allocated -= release_object(vm, object);
    if (object->size_class != 0) {
        FreeSlot *slot = (FreeSlot *)object;
        FreeSlot **list = &vm->slab_free_lists[object->size_class - 1];
        object->size_class = 0;
        slot->next = *list;
        *list = slot;
    } else {
        free_large(vm, (LargeObject *)object - 1);
    }
}

/* Slabs without an object that are kept for later: 1 MiB, or as many as are in
   use. */
#define SPARE_SLABS 16

/* Frees every object that was not marked, and builds the free lists again in
   the order of memory, so that new objects lie close together. */
static void sweep(VM *vm) {
    FreeSlot **ends[SLAB_CLASS_COUNT];
    for (int i = 0; i < SLAB_CLASS_COUNT; i++) ends[i] = &vm->slab_free_lists[i];
    int used = 0;
    int spare = 0;
    Slab **link = &vm->slab_blocks;
    while (*link) {
        Slab *slab = *link;
        size_t slot_size = slab_slot_size(slab->class_index);
        uint8_t *end = slab->memory + SLAB_SIZE / slot_size * slot_size;
        FreeSlot **list = ends[slab->class_index];
        bool empty = true;
        for (uint8_t *at = slab->memory; at < end; at += slot_size) {
            Obj *object = (Obj *)at;
            if (object->size_class != 0) {
                if (object->is_marked) {
                    object->is_marked = false;
                    object->is_old = true;
                    object->gc_age = 0;
                    empty = false;
                    continue;
                }
                vm->bytes_allocated -= release_object(vm, object);
                object->size_class = 0;
            }
            *list = (FreeSlot *)object;
            list = &((FreeSlot *)object)->next;
        }
        if (!empty) {
            used++;
        } else if (spare >= SPARE_SLABS && spare >= used) {
            /* The list goes on from before this slab. */
            *link = slab->next;
            free(slab->memory);
            free(slab);
            continue;
        } else {
            spare++;
        }
        ends[slab->class_index] = list;
        link = &slab->next;
    }
    for (int i = 0; i < SLAB_CLASS_COUNT; i++) *ends[i] = NULL;

    LargeObject *large = vm->large_objects;
    while (large) {
        LargeObject *next = large->next;
        Obj *object = (Obj *)(large + 1);
        if (object->is_marked) {
            object->is_marked = false;
            object->is_old = true;
            object->gc_age = 0;
        } else {
            free_object(vm, object);
        }
        large = next;
    }
}

/* ========================================================================
 * Remembered Set
 * ======================================================================== */
void remembered_set_add(VM *vm, Obj *old_obj) {
    /* A collection scans every young object anyway. */
    if (!old_obj->is_old || old_obj->gc_age != 0) return;
    old_obj->gc_age = 1;
    if (vm->remembered_count >= vm->remembered_capacity) {
        vm->remembered_capacity = vm->remembered_capacity < 16 ? 16 : vm->remembered_capacity * 2;
        vm->remembered_set = realloc(vm->remembered_set, sizeof(Obj *) * vm->remembered_capacity);
        if (!vm->remembered_set) {
            mg_fatal("GC: out of memory for remembered set.");
        }
    }
    vm->remembered_set[vm->remembered_count++] = old_obj;
}

/* A loop can store into the same slots for as long as it makes no objects, so
   the list has a limit. Past it, objects are remembered as a whole. */
#define MAX_REMEMBERED_SLOTS (1 << 18)

void remembered_slot_add(VM *vm, Obj *old_obj, int slot) {
    if (old_obj->gc_age != 0) return;
    if (vm->remembered_slot_count == vm->remembered_slot_capacity) {
        if (vm->remembered_slot_count >= MAX_REMEMBERED_SLOTS) {
            remembered_set_add(vm, old_obj);
            return;
        }
        vm->remembered_slot_capacity = vm->remembered_slot_capacity < 256
            ? 256 : vm->remembered_slot_capacity * 2;
        vm->remembered_slots = (RememberedSlot *)mg_xrealloc(
            vm->remembered_slots,
            sizeof(RememberedSlot) * (size_t)vm->remembered_slot_capacity);
    }
    vm->remembered_slots[vm->remembered_slot_count++] = (RememberedSlot){old_obj, slot};
}

static void remembered_set_clear(VM *vm) {
    vm->remembered_slot_count = 0;
    for (int i = 0; i < vm->remembered_count; i++) {
        vm->remembered_set[i]->gc_age = 0;
    }
    vm->remembered_count = 0;
}

/* ========================================================================
 * Public API: Minor Collection
 * ======================================================================== */
/* The caches are weak: they must not hold an address past a collection, which
   can free the object and give its memory to another. */
static void clear_caches(VM *vm) {
    memset(vm->field_ic, 0, sizeof(vm->field_ic));
    memset(vm->method_ic, 0, sizeof(vm->method_ic));
    if (vm->upvalue_cache) {
        memset(vm->upvalue_cache, 0, sizeof(ObjUpvalue *) * (size_t)vm->upvalue_cache_capacity);
    }
}

void gc_minor_collect(VM *vm) {
    vm->minor_gc_active = true;
    /* Only collections lower bytes_allocated, so its peak is reached just
       before one. */
    if (vm->bytes_allocated > vm->peak_bytes_allocated) {
        vm->peak_bytes_allocated = vm->bytes_allocated;
    }

    clear_caches(vm);

    protect_unrooted(vm);
    trace_references(vm);
    mark_roots_minor(vm);
    trace_references(vm);
    int_str_cache_remove_unmarked(vm, true);

    int kept = 0;
    size_t kept_bytes = 0;
    for (int i = 0; i < vm->young_count; i++) {
        Obj *object = vm->young[i];
        if (object->is_marked) {
            object->is_marked = false;
            object->is_old = true;
            object->gc_age = 0;
        } else if (object->gc_age != 0) {
            object->gc_age = 0;
            kept_bytes += object_size(object);
            vm->young[kept++] = object;
        } else {
            free_object(vm, object);
        }
    }
    restart_young(vm, kept);
    vm->young_bytes = kept_bytes;

    remembered_set_clear(vm);
    vm->minor_gc_active = false;
}

/* ========================================================================
 * Public API: Major Collection
 * ======================================================================== */
size_t gc_nursery_limit(const VM *vm) {
    size_t limit = vm->bytes_allocated / 4;
    if (limit < GC_NURSERY_MIN_BYTES) limit = GC_NURSERY_MIN_BYTES;
    return limit < vm->nursery_max ? limit : vm->nursery_max;
}

void gc_major_collect(VM *vm) {
    vm->minor_gc_active = false;
    if (vm->bytes_allocated > vm->peak_bytes_allocated) {
        vm->peak_bytes_allocated = vm->bytes_allocated;
    }
    clear_caches(vm);
    size_t before = vm->bytes_allocated;

    protect_unrooted(vm);
    mark_roots(vm);
    trace_references(vm);
    int_str_cache_remove_unmarked(vm, false);
    remembered_set_clear(vm);
    sweep(vm);
    restart_young(vm, 0);
    vm->young_bytes = 0;

    size_t growth = vm->bytes_allocated * (GC_HEAP_GROW_FACTOR - 1);
    if (before - vm->bytes_allocated < before / 8) {
        /* Nearly all of it was still in use, so the program is building
           something. The next one waits longer. */
        growth += growth < GC_MAX_EXTRA_GROWTH_BYTES ? growth : GC_MAX_EXTRA_GROWTH_BYTES;
    }
    if (growth < GC_MIN_GROWTH_BYTES) growth = GC_MIN_GROWTH_BYTES;
    vm->next_gc = vm->bytes_allocated + growth;
    vm->nursery_limit = gc_nursery_limit(vm);
}

/* ========================================================================
 * Backward-compatible alias
 * ======================================================================== */
void gc_collect(VM *vm) {
    gc_major_collect(vm);
}

/* ========================================================================
 * Memory Limit
 * ======================================================================== */
bool gc_memory_limit_reached(VM *vm, size_t incoming) {
    vm->memory_limit_crossed = false;
    if (vm->memory_limit == 0) return false;
    if (vm->memory_limit_reported) return true;
    if (incoming <= vm->memory_limit &&
        vm->bytes_allocated <= vm->memory_limit - incoming) {
        return false;
    }
    vm->memory_limit_reported = true;
    char message[96];
    snprintf(message, sizeof(message), "Memory limit of %llu bytes exceeded.",
             (unsigned long long)vm->memory_limit);
    vm_raise_error(vm, "MemoryError", message);
    return true;
}

/* Free ALL objects (called at VM shutdown) */
void gc_free_all(VM *vm) {
    while (vm->large_objects) free_object(vm, (Obj *)(vm->large_objects + 1));
    for (Slab *slab = vm->slab_blocks; slab; slab = slab->next) {
        size_t slot_size = slab_slot_size(slab->class_index);
        uint8_t *end = slab->memory + SLAB_SIZE / slot_size * slot_size;
        for (uint8_t *at = slab->memory; at < end; at += slot_size) {
            if (((Obj *)at)->size_class != 0) release_object(vm, (Obj *)at);
        }
    }
    for (Slab *slab = vm->slab_blocks; slab;) {
        Slab *next = slab->next;
        free(slab->memory);
        free(slab);
        slab = next;
    }
    free(vm->young);
    vm->young = NULL;
    vm->young_count = 0;
    vm->young_capacity = 0;
    vm->slab_blocks = NULL;
    for (int i = 0; i < SLAB_CLASS_COUNT; i++) {
        vm->slab_free_lists[i] = NULL;
    }

    free(vm->remembered_set);
    vm->remembered_set = NULL;
    vm->remembered_count = 0;
    vm->remembered_capacity = 0;
    free(vm->remembered_slots);
    vm->remembered_slots = NULL;
    vm->remembered_slot_count = 0;
    vm->remembered_slot_capacity = 0;
}
