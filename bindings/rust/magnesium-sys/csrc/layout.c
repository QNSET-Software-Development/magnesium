/* Reports the C layouts that src/types.rs mirrors, so the tests can check
   that the Rust struct and enum mirrors still match. */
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

/* The name of `value` in the enum `type` as magnesium.h writes it, without
   the enum's prefix, or NULL when the enum has no such value. A kind that
   magnesium.h adds must be added here and in src/types.rs: leaving it out
   of a switch is a compile error. */
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
const char *mg_sys_c_enum_name(const char *type, int value) {
#define MG_KIND(kind) case TOKEN_##kind: return #kind;
    if (strcmp(type, "MgTokenType") == 0) {
        switch ((MgTokenType)value) {
            MG_KIND(LEFT_PAREN) MG_KIND(RIGHT_PAREN) MG_KIND(LEFT_BRACE)
            MG_KIND(RIGHT_BRACE) MG_KIND(LEFT_BRACKET) MG_KIND(RIGHT_BRACKET) MG_KIND(COMMA)
            MG_KIND(DOT) MG_KIND(MINUS) MG_KIND(PLUS) MG_KIND(SEMICOLON) MG_KIND(SLASH)
            MG_KIND(STAR) MG_KIND(COLON) MG_KIND(AT) MG_KIND(PERCENT) MG_KIND(QUESTION)
            MG_KIND(BANG) MG_KIND(BANG_EQUAL) MG_KIND(EQUAL) MG_KIND(EQUAL_EQUAL)
            MG_KIND(GREATER) MG_KIND(GREATER_EQUAL) MG_KIND(LESS) MG_KIND(LESS_EQUAL)
            MG_KIND(DOT_DOT) MG_KIND(DOT_DOT_EQUAL) MG_KIND(PLUS_EQUAL) MG_KIND(MINUS_EQUAL)
            MG_KIND(STAR_EQUAL) MG_KIND(SLASH_EQUAL) MG_KIND(PERCENT_EQUAL)
            MG_KIND(IDENTIFIER) MG_KIND(STRING) MG_KIND(INTERP_STRING) MG_KIND(NUMBER)
            MG_KIND(AND) MG_KIND(AS) MG_KIND(BREAK) MG_KIND(CATCH) MG_KIND(CONST)
            MG_KIND(CONTINUE) MG_KIND(DEFER) MG_KIND(ELSE) MG_KIND(ELSEIF) MG_KIND(END)
            MG_KIND(ENUM) MG_KIND(EXPORT) MG_KIND(FALSE) MG_KIND(FN) MG_KIND(FOR)
            MG_KIND(IF) MG_KIND(IMPORT) MG_KIND(IN) MG_KIND(LET) MG_KIND(LOOP) MG_KIND(NOT)
            MG_KIND(NULL) MG_KIND(OR) MG_KIND(RETURN) MG_KIND(STRUCT) MG_KIND(THEN)
            MG_KIND(TRUE) MG_KIND(TRY) MG_KIND(WHILE) MG_KIND(AMPERSAND) MG_KIND(ERROR)
            MG_KIND(EOF) MG_KIND(COUNT)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case NODE_##kind: return #kind;
    if (strcmp(type, "NodeType") == 0) {
        switch ((NodeType)value) {
            MG_KIND(NUMBER) MG_KIND(STRING) MG_KIND(INTERP_STRING) MG_KIND(BOOL)
            MG_KIND(NULL) MG_KIND(IDENTIFIER) MG_KIND(UNARY) MG_KIND(BINARY)
            MG_KIND(LOGICAL) MG_KIND(ASSIGN) MG_KIND(CALL) MG_KIND(INDEX) MG_KIND(TRY)
            MG_KIND(FIELD_GET) MG_KIND(FIELD_SET) MG_KIND(ARRAY_LITERAL)
            MG_KIND(DICT_LITERAL) MG_KIND(STRUCT_LITERAL) MG_KIND(VALUE_LIST)
            MG_KIND(MULTI_ASSIGN) MG_KIND(REGISTER) MG_KIND(EXPRESSION_STMT) MG_KIND(LET)
            MG_KIND(CONST) MG_KIND(BLOCK) MG_KIND(IF) MG_KIND(LOOP) MG_KIND(FOR_RANGE)
            MG_KIND(FOR_IN) MG_KIND(BREAK) MG_KIND(CONTINUE) MG_KIND(RETURN)
            MG_KIND(TRY_BLOCK) MG_KIND(TRY_CATCH) MG_KIND(DEFER) MG_KIND(FN_DECL)
            MG_KIND(STRUCT_DECL) MG_KIND(ENUM_DECL) MG_KIND(IMPORT) MG_KIND(EXPORT)
            MG_KIND(DIRECTIVE) MG_KIND(TYPE_ALIAS) MG_KIND(EXTERN_DECL)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case MG_TYPE_##kind: return #kind;
    if (strcmp(type, "MgTypeKind") == 0) {
        switch ((MgTypeKind)value) {
            MG_KIND(NAME) MG_KIND(ARRAY) MG_KIND(DICT) MG_KIND(FUNCTION) MG_KIND(SHAPE)
            MG_KIND(OPTIONAL)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case MG_DIRECTIVE_##kind: return #kind;
    if (strcmp(type, "MgDirectiveKind") == 0) {
        switch ((MgDirectiveKind)value) {
            MG_KIND(STRICT) MG_KIND(NOCHECK)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case OBJ_##kind: return #kind;
    if (strcmp(type, "ObjType") == 0) {
        switch ((ObjType)value) {
            MG_KIND(STRING) MG_KIND(ARRAY) MG_KIND(DICT) MG_KIND(FUNCTION) MG_KIND(CLOSURE)
            MG_KIND(UPVALUE) MG_KIND(NATIVE) MG_KIND(FFI) MG_KIND(NATIVE_HANDLE)
            MG_KIND(STRUCT) MG_KIND(INSTANCE) MG_KIND(ERROR) MG_KIND(VM_TASK)
            MG_KIND(COROUTINE)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case VM_TASK_##kind: return #kind;
    if (strcmp(type, "VMTaskState") == 0) {
        switch ((VMTaskState)value) {
            MG_KIND(RUNNING) MG_KIND(DONE)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case COROUTINE_##kind: return #kind;
    if (strcmp(type, "CoroutineState") == 0) {
        switch ((CoroutineState)value) {
            MG_KIND(NEW) MG_KIND(RUNNING) MG_KIND(SUSPENDED) MG_KIND(DEAD)
        }
    }
#undef MG_KIND
#define MG_KIND(kind) case INTERPRET_##kind: return #kind;
    if (strcmp(type, "InterpretResult") == 0) {
        switch ((InterpretResult)value) {
            MG_KIND(OK) MG_KIND(COMPILE_ERROR) MG_KIND(RUNTIME_ERROR) MG_KIND(YIELD)
        }
    }
#undef MG_KIND
    return NULL;
}
#pragma GCC diagnostic pop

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
    MG_SIZEOF(FieldICEntry);
    MG_SIZEOF(MethodICEntry);
    MG_SIZEOF(VMRoot);
    MG_SIZEOF(MgHookInfo);
    MG_SIZEOF(NodeList);
    MG_SIZEOF(KVPair);
    MG_SIZEOF(KVList);
    MG_SIZEOF(Param);
    MG_SIZEOF(ASTNode);
    MG_SIZEOF(MgCompileError);
#undef MG_SIZEOF

    /* The members of the unions in MgTypeRef and ASTNode have no type name in
       C. A union's size hides a change to any member but its largest. */
#define MG_SIZEOF_AS(type, owner, member) \
    if (strcmp(name, #type) == 0) return sizeof(((owner *)0)->as.member)
    MG_SIZEOF_AS(MgTypeName, MgTypeRef, name);
    MG_SIZEOF_AS(MgTypeArray, MgTypeRef, array);
    MG_SIZEOF_AS(MgTypeOptional, MgTypeRef, optional);
    MG_SIZEOF_AS(MgTypeDict, MgTypeRef, dict);
    MG_SIZEOF_AS(MgTypeFunction, MgTypeRef, function);
    MG_SIZEOF_AS(MgTypeShape, MgTypeRef, shape);
    MG_SIZEOF_AS(ASTNumber, ASTNode, number);
    MG_SIZEOF_AS(ASTString, ASTNode, string);
    MG_SIZEOF_AS(ASTBoolean, ASTNode, boolean);
    MG_SIZEOF_AS(ASTIdentifier, ASTNode, identifier);
    MG_SIZEOF_AS(ASTUnary, ASTNode, unary);
    MG_SIZEOF_AS(ASTBinary, ASTNode, binary);
    MG_SIZEOF_AS(ASTLogical, ASTNode, logical);
    MG_SIZEOF_AS(ASTAssign, ASTNode, assign);
    MG_SIZEOF_AS(ASTCall, ASTNode, call);
    MG_SIZEOF_AS(ASTIndex, ASTNode, index_expr);
    MG_SIZEOF_AS(ASTTry, ASTNode, try_expr);
    MG_SIZEOF_AS(ASTFieldGet, ASTNode, field_get);
    MG_SIZEOF_AS(ASTFieldSet, ASTNode, field_set);
    MG_SIZEOF_AS(ASTArrayLiteral, ASTNode, array_literal);
    MG_SIZEOF_AS(ASTDictLiteral, ASTNode, dict_literal);
    MG_SIZEOF_AS(ASTStructLiteral, ASTNode, struct_literal);
    MG_SIZEOF_AS(ASTExprStmt, ASTNode, expr_stmt);
    MG_SIZEOF_AS(ASTVarDecl, ASTNode, var_decl);
    MG_SIZEOF_AS(ASTBlock, ASTNode, block);
    MG_SIZEOF_AS(ASTIf, ASTNode, if_stmt);
    MG_SIZEOF_AS(ASTLoop, ASTNode, loop_stmt);
    MG_SIZEOF_AS(ASTForRange, ASTNode, for_range);
    MG_SIZEOF_AS(ASTForIn, ASTNode, for_in);
    MG_SIZEOF_AS(ASTReturn, ASTNode, return_stmt);
    MG_SIZEOF_AS(ASTTryBlock, ASTNode, try_block);
    MG_SIZEOF_AS(ASTTryCatch, ASTNode, try_catch);
    MG_SIZEOF_AS(ASTDefer, ASTNode, defer_stmt);
    MG_SIZEOF_AS(ASTFnDecl, ASTNode, fn_decl);
    MG_SIZEOF_AS(ASTStructDecl, ASTNode, struct_decl);
    MG_SIZEOF_AS(ASTEnumDecl, ASTNode, enum_decl);
    MG_SIZEOF_AS(ASTImport, ASTNode, import_stmt);
    MG_SIZEOF_AS(ASTExport, ASTNode, export_stmt);
    MG_SIZEOF_AS(ASTDirective, ASTNode, directive);
    MG_SIZEOF_AS(ASTTypeAlias, ASTNode, type_alias);
    MG_SIZEOF_AS(ASTValueList, ASTNode, value_list);
    MG_SIZEOF_AS(ASTMultiAssign, ASTNode, multi_assign);
    MG_SIZEOF_AS(ASTRegister, ASTNode, reg_ref);
    MG_SIZEOF_AS(ASTExternDecl, ASTNode, extern_decl);
#undef MG_SIZEOF_AS
    return 0;
}
