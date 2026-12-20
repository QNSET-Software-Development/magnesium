use std::fs;
use std::path::Path;
use std::process::Command;

use magnesium::Vm;

fn repo_root() -> &'static Path {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .parent()
        .unwrap()
}

fn read_expected(test_name: &str) -> String {
    let path = repo_root()
        .join("tests/expected")
        .join(format!("{}.expected", test_name));
    fs::read_to_string(&path)
        .unwrap_or_else(|error| panic!("failed to read {}: {}", path.display(), error))
}

fn normalize_output(output: &str) -> String {
    output
        .replace("\r\n", "\n")
        .replace('\r', "\n")
        .trim_end()
        .to_string()
}

fn run_mg_binary(test_name: &str) -> (String, bool) {
    let binary = std::env::var_os("MAGNESIUM_BIN")
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| {
            repo_root().join(if cfg!(windows) {
                "magnesium.exe"
            } else {
                "magnesium"
            })
        });
    let relative_path = format!("tests/{}.mg", test_name);
    let output = Command::new(binary)
        .args([&relative_path])
        .current_dir(repo_root())
        .output()
        .expect("failed to run magnesium binary");
    let stdout = String::from_utf8_lossy(&output.stdout);
    let stderr = String::from_utf8_lossy(&output.stderr);
    // stdout then stderr, as run_tests.ps1 compares them.
    let combined = format!("{}{}", stdout, stderr);
    let success = output.status.success();
    (normalize_output(&combined), success)
}

fn check_binary_test(test_name: &str) {
    let expected = normalize_output(&read_expected(test_name));
    let (actual, _) = run_mg_binary(test_name);
    assert_eq!(actual, expected, "output mismatch for {}", test_name);
}

macro_rules! mg_binary_test {
    ($($name:ident),* $(,)?) => {
        $(
            #[test]
            fn $name() {
                check_binary_test(stringify!($name));
            }
        )*
    };
}

mg_binary_test!(
    test_arrays,
    test_asan_smoke,
    test_bit,
    test_block_comments,
    test_builtin_failure_shape,
    test_call_arg_order,
    test_closure_queue_stress,
    test_closures,
    test_closure_scopes,
    test_collections_edge,
    test_const,
    test_const_shadow,
    test_control,
    test_coroutine,
    test_defer,
    test_dictiter,
    test_dict_lookup_comparison,
    test_dict_lookup_rule,
    test_dicts,
    test_dict_keys,
    test_dotcall,
    test_dot_question,
    test_enum,
    test_enum_members,
    test_enum_strict,
    test_error_anonymous_fn,
    test_error_arity,
    test_error_assign_type,
    test_error_bit_fraction,
    test_error_break,
    test_error_continue,
    test_error_dict_lookup_chain,
    test_error_dict_lookup_key,
    test_error_dict_key_null,
    test_error_else_if,
    test_error_enum_member,
    test_error_enum_runtime_write,
    test_error_enum_strict,
    test_error_enum_write,
    test_error_field_set,
    test_error_field_write,
    test_error_fn_const,
    test_error_for_in_type,
    test_error_handling_full,
    test_error_hex_too_large,
    test_error_ffi_type,
    test_error_import_backslash,
    test_error_keyword_name,
    test_error_missing_bracket,
    test_error_multi_assign_count,
    test_error_number_literal,
    test_error_other_language_words,
    test_error_question_toplevel,
    test_error_range_outside_for,
    test_error_range_step_collection,
    test_error_range_step_zero,
    test_error_string_escape,
    test_error_struct_field,
    test_error_suggestions,
    test_error_text_length,
    test_errors_runtime,
    test_errors_syntax,
    test_error_type,
    test_error_unclosed_block,
    test_error_undefined,
    test_error_unknown_field,
    test_ffi,
    test_fn,
    test_fold,
    test_for_conditional_update,
    test_for_field_prop,
    test_for_in_long_body,
    test_for_in_registers,
    test_gc_stress,
    test_hof,
    test_import_cache_paths,
    test_import,
    test_import_missing,
    test_import_private,
    test_import_relative,
    test_import_repeat,
    test_loop_update,
    test_many_constants,
    test_math,
    test_multi_assign,
    test_multiret,
    test_nan_equality,
    test_negative_zero,
    test_number_literals,
    test_operator_errors,
    test_other_language_names,
    test_question_fused,
    test_question_try,
    test_random,
    test_range_hardening,
    test_range_step,
    test_spawn_nested,
    test_std_error_question,
    test_std_fs_path_process,
    test_std,
    test_string_escapes,
    test_structs,
    test_task,
    test_tonumber_grammar,
    test_trailing_commas,
    test_try_block_assign,
    test_try_update_atomic,
    test_typed_fields,
    test_value_format,
    test_vars,
    test_vm_deadline,
    test_vm_isolation,
    test_while,
);

#[test]
fn test_native_fn_from_mg() {
    unsafe extern "C" fn rust_add(
        _vm: *mut magnesium_sys::VM,
        arg_count: libc::c_int,
        args: *mut magnesium_sys::Value,
    ) -> magnesium_sys::Value {
        if arg_count < 2 {
            return magnesium::Value::null().to_raw();
        }
        let a = magnesium::Value::from_raw(*args.offset(0)).as_number();
        let b = magnesium::Value::from_raw(*args.offset(1)).as_number();
        magnesium::Value::number_val(a + b).to_raw()
    }

    let mut vm = Vm::new();
    unsafe { vm.register_native("rust_add", Some(rust_add), 2) };
    let val = vm.get_global("rust_add");
    assert!(
        val.is_some(),
        "native function should be findable via get_global"
    );
}
