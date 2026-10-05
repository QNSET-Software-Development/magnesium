/* Reports the C layouts that src/types.rs mirrors, so the tests can check
   that the Rust struct mirrors and the OpCode enum still match. */
#include <string.h>
#include "magnesium.h"

/* The name of opcode `op` as written in MG_OPCODES, or NULL past the end. */
const char *mg_sys_c_opcode_name(int op) {
    static const char *names[] = {
#define MG_OPCODE_NAME(name) #name,
        MG_OPCODES(MG_OPCODE_NAME)
#undef MG_OPCODE_NAME
    };
    return op >= 0 && op < OP_COUNT ? names[op] : NULL;
}

size_t mg_sys_c_sizeof(const char *name) {
#define MG_SIZEOF(type) if (strcmp(name, #type) == 0) return sizeof(type)
    MG_SIZEOF(Token);
    MG_SIZEOF(Scanner);
    MG_SIZEOF(MgTypeField);
    MG_SIZEOF(MgTypeRef);
    MG_SIZEOF(Obj);
    MG_SIZEOF(ObjString);
    MG_SIZEOF(ObjArray);
    MG_SIZEOF(DictEntry);
    MG_SIZEOF(ObjDict);
    MG_SIZEOF(TableEntry);
    MG_SIZEOF(Table);
    MG_SIZEOF(Chunk);
    MG_SIZEOF(ObjFunction);
    MG_SIZEOF(ObjUpvalue);
    MG_SIZEOF(ObjClosure);
    MG_SIZEOF(CallFrame);
    MG_SIZEOF(SavedVMContext);
    MG_SIZEOF(ObjNative);
    MG_SIZEOF(ObjFFI);
    MG_SIZEOF(ObjNativeHandle);
    MG_SIZEOF(ObjStruct);
    MG_SIZEOF(ObjInstance);
    MG_SIZEOF(ObjError);
    MG_SIZEOF(ObjVMTask);
    MG_SIZEOF(ObjCoroutine);
    MG_SIZEOF(GlobalICEntry);
    MG_SIZEOF(FieldICEntry);
    MG_SIZEOF(MethodICEntry);
    MG_SIZEOF(DictICEntry);
    MG_SIZEOF(VMRoot);
    MG_SIZEOF(NodeList);
    MG_SIZEOF(KVPair);
    MG_SIZEOF(KVList);
    MG_SIZEOF(Param);
    MG_SIZEOF(ASTNode);
#undef MG_SIZEOF
    return 0;
}
