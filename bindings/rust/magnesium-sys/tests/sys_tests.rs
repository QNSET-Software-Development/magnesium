use magnesium_sys::*;

struct VmGuard(*mut VM);

impl VmGuard {
    unsafe fn new() -> Self {
        let vm = vm_new();
        assert!(!vm.is_null(), "vm_new returned null");
        Self(vm)
    }

    fn as_ptr(&self) -> *mut VM {
        self.0
    }
}

impl Drop for VmGuard {
    fn drop(&mut self) {
        unsafe { vm_delete(self.0) };
    }
}

const QNAN: u64 = 0x7ffc000000000000;
const SIGN_BIT: u64 = 0x8000000000000000;
const TAG_NULL: u64 = 1;
const TAG_FALSE: u64 = 2;
const TAG_TRUE: u64 = 3;
const TAG_INT: u64 = 4;

#[inline(always)]
const fn null_val() -> Value {
    QNAN | TAG_NULL
}

#[inline(always)]
const fn false_val() -> Value {
    QNAN | TAG_FALSE
}

#[inline(always)]
const fn true_val() -> Value {
    QNAN | TAG_TRUE
}

#[inline(always)]
const fn int_val(n: i32) -> Value {
    QNAN | TAG_INT | ((n as u32 as u64) << 3)
}

#[inline(always)]
fn number_val(n: f64) -> Value {
    n.to_bits()
}

#[inline(always)]
fn is_null(v: Value) -> bool {
    v == null_val()
}

#[inline(always)]
fn is_bool(v: Value) -> bool {
    (v | 1) == true_val()
}

#[inline(always)]
fn is_int(v: Value) -> bool {
    (v & (SIGN_BIT | QNAN | 0x7)) == (QNAN | TAG_INT)
}

#[inline(always)]
fn is_number(v: Value) -> bool {
    (v & QNAN) != QNAN
}

#[inline(always)]
fn is_obj(v: Value) -> bool {
    (v & (SIGN_BIT | QNAN)) == (SIGN_BIT | QNAN)
}

#[inline(always)]
fn as_bool(v: Value) -> bool {
    v == true_val()
}

#[inline(always)]
fn as_int(v: Value) -> i32 {
    ((v >> 3) & 0xFFFF_FFFF) as i32
}

union ValuePun {
    as_bits: u64,
    as_num: f64,
}

#[inline(always)]
fn as_number(v: Value) -> f64 {
    if is_int(v) {
        as_int(v) as f64
    } else {
        unsafe { ValuePun { as_bits: v }.as_num }
    }
}

#[test]
fn test_vm_init_free() {
    unsafe {
        drop(VmGuard::new());
    }
}

#[test]
fn test_vm_interpret() {
    unsafe {
        let vm = VmGuard::new();

        let source = std::ffi::CString::new("print(\"hello from sys\")").unwrap();
        let result = vm_interpret(vm.as_ptr(), source.as_ptr());
        assert_eq!(result, InterpretResult::Ok);
    }
}

#[test]
fn test_vm_push_pop() {
    unsafe {
        let vm = VmGuard::new();

        vm_push(vm.as_ptr(), int_val(42));
        let v = vm_pop(vm.as_ptr());
        assert!(is_int(v));
        assert_eq!(as_int(v), 42);
    }
}

#[test]
fn test_vm_compile() {
    unsafe {
        let vm = VmGuard::new();

        let source = std::ffi::CString::new("let x = 1 + 2").unwrap();
        let func = vm_compile(vm.as_ptr(), source.as_ptr());
        assert!(!func.is_null());
    }
}

#[test]
fn test_value_null() {
    let v = null_val();
    assert!(is_null(v));
    assert!(!is_bool(v));
    assert!(!is_number(v));
    assert!(!is_obj(v));
}

#[test]
fn test_value_bool() {
    let t = true_val();
    let f = false_val();
    assert!(is_bool(t));
    assert!(as_bool(t));
    assert!(is_bool(f));
    assert!(!as_bool(f));
}

#[test]
fn test_value_int() {
    let v = int_val(99);
    assert!(is_int(v));
    assert!(!is_number(v));
    assert_eq!(as_int(v), 99);
    assert_eq!(as_number(v), 99.0);
}

#[test]
fn test_value_number() {
    let v = number_val(4.56);
    assert!(is_number(v));
    assert!(!is_int(v));
    assert!((as_number(v) - 4.56).abs() < f64::EPSILON);
}

#[test]
fn test_value_bits_roundtrip() {
    let v = int_val(-7);
    let bits = v;
    let v2: Value = bits;
    assert_eq!(as_int(v2), -7);
}

// csrc/layout.c reports the C side of these checks. It is compiled whenever
// the crate builds the C sources, which sets the mg_layout_probe cfg.
#[cfg(mg_layout_probe)]
extern "C" {
    fn mg_sys_c_opcode_name(op: libc::c_int) -> *const libc::c_char;
    fn mg_sys_c_enum_name(type_: *const libc::c_char, value: libc::c_int) -> *const libc::c_char;
    fn mg_sys_c_sizeof(name: *const libc::c_char) -> libc::size_t;
}

/// `EqiTest` -> `EQI_TEST`, the spelling used in the C header. A trailing `_`,
/// as in `Struct_`, is dropped.
#[cfg(mg_layout_probe)]
fn c_spelling(variant: &str) -> String {
    let mut name = String::new();
    for (i, ch) in variant.trim_end_matches('_').chars().enumerate() {
        if ch.is_ascii_uppercase() && i > 0 {
            name.push('_');
        }
        name.push(ch.to_ascii_uppercase());
    }
    name
}

#[cfg(mg_layout_probe)]
#[test]
fn test_opcode_mirror_matches_c_header() {
    let count = OpCode::Count as libc::c_int;
    for op in 0..count {
        // OpCode is repr(C) with contiguous discriminants 0..Count.
        let variant: OpCode = unsafe { std::mem::transmute(op) };
        let rust_name = c_spelling(&format!("{:?}", variant));
        let c_name = unsafe { mg_sys_c_opcode_name(op) };
        assert!(!c_name.is_null(), "C has no opcode {} ({})", op, rust_name);
        let c_name = unsafe { std::ffi::CStr::from_ptr(c_name) }
            .to_str()
            .unwrap();
        assert_eq!(rust_name, c_name, "opcode {} differs", op);
    }
    assert!(
        unsafe { mg_sys_c_opcode_name(count) }.is_null(),
        "C has more opcodes than OpCode::Count"
    );
}

#[cfg(mg_layout_probe)]
#[test]
fn test_enum_mirrors_match_c_header() {
    let mut mismatches = Vec::new();
    // Each enum with its last variant.
    macro_rules! check {
        ($($ty:ident::$last:ident),* $(,)?) => {$(
            let type_name = std::ffi::CString::new(stringify!($ty)).unwrap();
            let c_name = |value: libc::c_int| unsafe {
                let name = mg_sys_c_enum_name(type_name.as_ptr(), value);
                if name.is_null() {
                    None
                } else {
                    Some(std::ffi::CStr::from_ptr(name).to_str().unwrap())
                }
            };
            let last = $ty::$last as libc::c_int;
            for value in 0..=last {
                // The mirrors are repr(C) with contiguous discriminants 0..=last.
                let variant: $ty = unsafe { std::mem::transmute(value) };
                let rust_name = c_spelling(&format!("{:?}", variant));
                if c_name(value) != Some(rust_name.as_str()) {
                    mismatches.push(format!(
                        "{} {}: C {:?}, Rust {}",
                        stringify!($ty), value, c_name(value), rust_name
                    ));
                }
            }
            if let Some(name) = c_name(last + 1) {
                mismatches.push(format!(
                    "{} {}: C {}, not in Rust",
                    stringify!($ty), last + 1, name
                ));
            }
        )*};
    }
    check!(
        MgTokenType::Count,
        NodeType::ExternDecl,
        MgTypeKind::Shape,
        MgDirectiveKind::Nocheck,
        ObjType::Coroutine,
        VMTaskState::Done,
        CoroutineState::Dead,
        InterpretResult::Yield,
    );
    assert!(
        mismatches.is_empty(),
        "Rust mirrors differ from the C enums:\n{}",
        mismatches.join("\n")
    );
}

#[cfg(mg_layout_probe)]
#[test]
fn test_struct_mirrors_match_c_layout() {
    let mut mismatches = Vec::new();
    macro_rules! check {
        ($($ty:ident),* $(,)?) => {$(
            let name = std::ffi::CString::new(stringify!($ty)).unwrap();
            let c_size = unsafe { mg_sys_c_sizeof(name.as_ptr()) };
            let rust_size = std::mem::size_of::<$ty>();
            if c_size != rust_size {
                mismatches.push(format!(
                    "{}: C {} bytes, Rust {} bytes",
                    stringify!($ty), c_size, rust_size
                ));
            }
        )*};
    }
    check!(
        Token,
        Scanner,
        MgTypeField,
        MgTypeRef,
        Obj,
        ObjString,
        ObjArray,
        DictEntry,
        ObjDict,
        TableEntry,
        Table,
        Chunk,
        ObjFunction,
        ObjUpvalue,
        ObjClosure,
        CallFrame,
        SavedVMContext,
        ObjNative,
        ObjFFI,
        ObjNativeHandle,
        ObjStruct,
        ObjInstance,
        ObjError,
        ObjVMTask,
        ObjCoroutine,
        GlobalICEntry,
        FieldICEntry,
        MethodICEntry,
        DictICEntry,
        VMRoot,
        NodeList,
        KVPair,
        KVList,
        Param,
        ASTNode,
        MgCompileError,
        MgHookInfo,
        MgTypeName,
        MgTypeArray,
        MgTypeDict,
        MgTypeFunction,
        MgTypeShape,
        ASTNumber,
        ASTString,
        ASTBoolean,
        ASTIdentifier,
        ASTUnary,
        ASTBinary,
        ASTLogical,
        ASTAssign,
        ASTCall,
        ASTIndex,
        ASTTry,
        ASTFieldGet,
        ASTFieldSet,
        ASTArrayLiteral,
        ASTDictLiteral,
        ASTStructLiteral,
        ASTExprStmt,
        ASTVarDecl,
        ASTBlock,
        ASTIf,
        ASTLoop,
        ASTForRange,
        ASTForIn,
        ASTReturn,
        ASTTryBlock,
        ASTTryCatch,
        ASTDefer,
        ASTFnDecl,
        ASTStructDecl,
        ASTEnumDecl,
        ASTImport,
        ASTExport,
        ASTDirective,
        ASTTypeAlias,
        ASTValueList,
        ASTMultiAssign,
        ASTRegister,
        ASTExternDecl,
    );
    assert!(
        mismatches.is_empty(),
        "Rust mirrors differ from the C layout:\n{}",
        mismatches.join("\n")
    );
}

#[test]
fn test_copy_string() {
    unsafe {
        let vm = VmGuard::new();

        let s = std::ffi::CString::new("hello").unwrap();
        let str_obj = copy_string(vm.as_ptr(), s.as_ptr(), 5);
        assert!(!str_obj.is_null());
        assert_eq!((*str_obj).length, 5);
    }
}

#[test]
fn test_new_array() {
    unsafe {
        let vm = VmGuard::new();

        let arr = new_array(vm.as_ptr());
        assert!(!arr.is_null());
        assert_eq!((*arr).count, 0);
    }
}

#[test]
fn test_array_push_get() {
    unsafe {
        let vm = VmGuard::new();

        let arr = new_array(vm.as_ptr());
        array_push(vm.as_ptr(), arr, int_val(10));
        array_push(vm.as_ptr(), arr, int_val(20));
        assert_eq!((*arr).count, 2);

        let v0 = array_get(arr, 0);
        let v1 = array_get(arr, 1);
        assert_eq!(as_int(v0), 10);
        assert_eq!(as_int(v1), 20);
    }
}

#[test]
fn test_new_dict() {
    unsafe {
        let vm = VmGuard::new();

        let dict = new_dict(vm.as_ptr());
        assert!(!dict.is_null());
        assert_eq!((*dict).count, 0);
    }
}

#[test]
fn test_dict_set_get() {
    unsafe {
        let vm = VmGuard::new();

        let dict = new_dict(vm.as_ptr());
        let key = copy_string(
            vm.as_ptr(),
            std::ffi::CString::new("x").unwrap().as_ptr(),
            1,
        );
        dict_set(vm.as_ptr(), dict, key, int_val(42));

        let mut result: Value = 0;
        let found = dict_get(dict, key, &mut result);
        assert!(found);
        assert_eq!(as_int(result), 42);
    }
}

#[test]
fn test_gc_collect() {
    unsafe {
        let vm = VmGuard::new();

        let source = std::ffi::CString::new("let x = 1 let y = 2").unwrap();
        vm_interpret(vm.as_ptr(), source.as_ptr());
        gc_collect(vm.as_ptr());
    }
}

#[test]
fn test_table_api() {
    unsafe {
        let mut table: Table = std::mem::zeroed();
        table_init(&mut table);

        let vm = VmGuard::new();

        let key = copy_string(
            vm.as_ptr(),
            std::ffi::CString::new("test").unwrap().as_ptr(),
            4,
        );
        table_set(&mut table, key, int_val(99));

        let mut val: Value = 0;
        let found = table_get(&mut table, key, &mut val);
        assert!(found);
        assert_eq!(as_int(val), 99);

        table_free(&mut table);
    }
}

#[test]
fn test_scanner() {
    unsafe {
        let source = std::ffi::CString::new("let x = 1").unwrap();
        let mut scanner: Scanner = std::mem::zeroed();
        scanner_init(&mut scanner, source.as_ptr());

        let tok = scan_token(&mut scanner);
        assert_eq!(tok.type_, MgTokenType::Let);

        let tok2 = scan_token(&mut scanner);
        assert_eq!(tok2.type_, MgTokenType::Identifier);
    }
}

#[test]
fn test_scanner_last_kinds() {
    unsafe {
        let source = std::ffi::CString::new("while & $").unwrap();
        let mut scanner: Scanner = std::mem::zeroed();
        scanner_init(&mut scanner, source.as_ptr());

        for expected in [
            MgTokenType::While,
            MgTokenType::Ampersand,
            MgTokenType::Error,
            MgTokenType::Eof,
        ] {
            assert_eq!(scan_token(&mut scanner).type_, expected);
        }
    }
}

#[test]
fn test_parse() {
    unsafe {
        let source = std::ffi::CString::new("let x = 1 + 2").unwrap();
        let mut had_error: bool = false;
        let ast = parse(source.as_ptr(), &mut had_error);
        assert!(!had_error);
        assert!(!ast.is_null());
        ast_free(ast);
    }
}

#[test]
fn test_parsed_nodes_read_back() {
    const SOURCE: &str = "let a, b = 1, 2
a, b = b, a
while a a = b end
loop break end
for i in 0..=9 step 3 print(i) end
fn f(d) return d.name? end
type Id = number
extern const limit: number
";
    unsafe fn number(node: *mut ASTNode) -> f64 {
        assert_eq!((*node).type_, NodeType::Number);
        (*node).as_.number.value
    }
    unsafe {
        let source = std::ffi::CString::new(SOURCE).unwrap();
        let mut had_error = false;
        let ast = parse(source.as_ptr(), &mut had_error);
        assert!(!had_error);
        assert_eq!((*ast).type_, NodeType::Block);
        let stmts = (*ast).as_.block.stmts;
        let stmts = std::slice::from_raw_parts(stmts.nodes, stmts.count as usize);
        let kinds: Vec<NodeType> = stmts.iter().map(|stmt| (**stmt).type_).collect();
        assert_eq!(
            kinds,
            [
                NodeType::Let,
                NodeType::ExpressionStmt,
                NodeType::Loop,
                NodeType::Loop,
                NodeType::ForRange,
                NodeType::FnDecl,
                NodeType::TypeAlias,
                NodeType::ExternDecl,
            ]
        );

        let values = (*stmts[0]).as_.var_decl.initializer;
        assert_eq!((*values).type_, NodeType::ValueList);
        let items = (*values).as_.value_list.items;
        assert_eq!(items.count, 2);
        assert_eq!(number(*items.nodes.add(1)), 2.0);

        let assign = (*stmts[1]).as_.expr_stmt.expr;
        assert_eq!((*assign).type_, NodeType::MultiAssign);
        assert_eq!((*assign).as_.multi_assign.targets.count, 2);
        let values = (*assign).as_.multi_assign.values;
        assert_eq!((*values).type_, NodeType::ValueList);

        let while_loop = (*stmts[2]).as_.loop_stmt;
        assert_eq!((*while_loop.condition).type_, NodeType::Identifier);
        assert_eq!((*while_loop.body).type_, NodeType::Block);
        let plain_loop = (*stmts[3]).as_.loop_stmt;
        assert!(plain_loop.condition.is_null());
        assert_eq!((*plain_loop.body).type_, NodeType::Block);

        let range = (*stmts[4]).as_.for_range;
        assert_eq!(number(range.start), 0.0);
        assert_eq!(number(range.end), 9.0);
        assert_eq!(number(range.step), 3.0);
        assert!(range.inclusive);
        assert_eq!((*range.body).type_, NodeType::Block);

        let body = (*(*stmts[5]).as_.fn_decl.body).as_.block.stmts;
        let returned = (**body.nodes).as_.return_stmt.values;
        let lookup = (*(*(*returned.nodes)).as_.try_expr.expr).as_.index_expr;
        assert!(lookup.field_syntax);
        assert_eq!((*lookup.object).type_, NodeType::Identifier);
        assert_eq!((*lookup.index).type_, NodeType::String);

        ast_free(ast);
    }
}

#[test]
fn test_typecheck_api() {
    unsafe {
        let source = std::ffi::CString::new("!strict\nlet x: number = \"bad\"").unwrap();
        let mut had_error: bool = false;
        let ast = parse(source.as_ptr(), &mut had_error);
        assert!(!had_error);
        assert!(!ast.is_null());
        assert!(mg_ast_has_strict(ast));
        assert!(!mg_typecheck_ast(ast, false));
        ast_free(ast);
    }
}

#[test]
fn test_vm_interpret_named() {
    unsafe {
        let vm = VmGuard::new();

        let source = std::ffi::CString::new("let x = 1 + 2 print(x)").unwrap();
        let name = std::ffi::CString::new("<test>").unwrap();
        let result = vm_interpret_named(vm.as_ptr(), source.as_ptr(), name.as_ptr());
        assert_eq!(result, InterpretResult::Ok);
    }
}

#[test]
fn test_runtime_version_matches_constants() {
    unsafe {
        let version = std::ffi::CStr::from_ptr(mg_version()).to_str().unwrap();
        let expected = format!(
            "{}.{}.{}",
            MG_VERSION_MAJOR, MG_VERSION_MINOR, MG_VERSION_PATCH
        );
        assert_eq!(version, expected);
        assert_eq!(
            mg_version_number(),
            MG_VERSION_MAJOR * 10000 + MG_VERSION_MINOR * 100 + MG_VERSION_PATCH
        );
        assert_eq!(mg_bytecode_format(), 0x0112);
    }
}
