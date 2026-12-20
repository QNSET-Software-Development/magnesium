use magnesium::{
    bytecode_format, version, version_number, HookResult, HostError, InterpretError,
    InterpretResult, NativeContext, Resumed, Value, Vm,
};
use std::cell::RefCell;
use std::rc::Rc;

fn number(value: &Value) -> f64 {
    assert!(value.is_numeric(), "expected a number");
    value.as_number()
}

fn runtime_error(result: InterpretResult) -> magnesium::MgError {
    match result {
        InterpretResult::Err(InterpretError::RuntimeError(error)) => error,
        _ => panic!("expected a runtime error"),
    }
}

#[test]
fn test_versions() {
    assert_eq!(version(), "1.3.1");
    assert_eq!(version_number(), 10301);
    assert_eq!(bytecode_format(), 0x0112);
}

#[test]
fn test_call_between_runs() {
    let mut vm = Vm::new();
    assert!(vm
        .interpret("@pair = fn(a, b) return a + b, a * b end\n@broken = fn() return 1 + \"x\" end")
        .is_ok());
    let pair = vm.get_global("pair").unwrap();
    let results = vm
        .call(&pair, &[Value::auto_val(2.0), Value::auto_val(3.0)])
        .unwrap();
    assert_eq!(results.len(), 2);
    assert_eq!(number(&results[0]), 5.0);
    assert_eq!(number(&results[1]), 6.0);

    let broken = vm.get_global("broken").unwrap();
    match vm.call(&broken, &[]) {
        Err(InterpretError::RuntimeError(error)) => {
            assert!(error.message().contains("Arithmetic needs numbers"))
        }
        _ => panic!("expected a runtime error"),
    }

    // A value from another VM is refused before the call.
    let mut other = Vm::new();
    assert!(other.interpret("@f = fn() return 1 end").is_ok());
    let foreign = other.get_global("f").unwrap();
    assert!(matches!(
        vm.call(&foreign, &[]),
        Err(InterpretError::HostError(HostError::ForeignValue))
    ));
}

#[test]
fn test_call_from_native() {
    let mut vm = Vm::new();
    vm.register_native_fn("apply", 2, |mut ctx: NativeContext| {
        let f = ctx.expect_arg(0);
        let x = ctx.expect_arg(1);
        match ctx.call(&f, &[x]) {
            Ok(results) => Value::auto_val(results[0].as_number() * 10.0),
            Err(InterpretError::RuntimeError(error)) => {
                ctx.error("CallbackError", error.message(), None)
            }
            Err(_) => ctx.error("CallbackError", "call failed", None),
        }
    })
    .unwrap();
    assert!(vm
        .interpret(
            "@ok = apply(fn(v) return v + 1 end, 4)\n\
             let value, err = apply(fn(v) return v + \"x\" end, 1)\n\
             @kind = err.kind\n"
        )
        .is_ok());
    assert_eq!(number(&vm.get_global("ok").unwrap()), 50.0);
    assert_eq!(
        vm.get_global("kind").unwrap().try_as_string(),
        Some("CallbackError")
    );
}

#[test]
fn test_resume() {
    let mut vm = Vm::new();
    assert!(vm
        .interpret("@co = coroutine.create(fn() coroutine.yield(1, 2) return \"done\" end)")
        .is_ok());
    let co = vm.get_global("co").unwrap();
    match vm.resume(&co).unwrap() {
        Resumed::Yielded(values) => {
            assert_eq!(values.len(), 2);
            assert_eq!(number(&values[0]), 1.0);
        }
        Resumed::Returned(_) => panic!("expected a yield"),
    }
    match vm.resume(&co).unwrap() {
        Resumed::Returned(values) => assert_eq!(values[0].try_as_string(), Some("done")),
        Resumed::Yielded(_) => panic!("expected a return"),
    }
    match vm.resume(&co) {
        Err(InterpretError::RuntimeError(error)) => assert_eq!(error.kind(), "StateError"),
        _ => panic!("a finished coroutine cannot be resumed"),
    }
}

#[test]
fn test_module_resolver() {
    let mut vm = Vm::new();
    vm.set_sandbox(true);
    let source = Rc::new(RefCell::new(String::from(
        "export fn twice(n) return n * 2 end",
    )));
    let seen = Rc::new(RefCell::new(Vec::new()));
    {
        let source = Rc::clone(&source);
        let seen = Rc::clone(&seen);
        vm.set_module_resolver(move |importer, path| {
            seen.borrow_mut().push(format!("{importer} -> {path}"));
            match path {
                "util" => Some(("plugin:util".to_string(), source.borrow().clone())),
                "panics" => panic!("resolver failure"),
                _ => None,
            }
        });
    }
    let plugin = "import \"util\" as u\n@result = u.twice(21)\n";
    assert!(vm.interpret_named(plugin, "plugin:main").is_ok());
    assert_eq!(number(&vm.get_global("result").unwrap()), 42.0);
    assert_eq!(seen.borrow()[0], "plugin:main -> util");

    // Reload: new source, then forget the cached module.
    *source.borrow_mut() = String::from("export fn twice(n) return n * 3 end");
    assert!(vm.forget_module("plugin:util"));
    assert!(vm.interpret_named(plugin, "plugin:main").is_ok());
    assert_eq!(number(&vm.get_global("result").unwrap()), 63.0);
    assert!(vm.forget_all_modules());

    // A panicking resolver fails the import instead of unwinding into C.
    assert!(vm
        .compile_named("import \"panics\"\n", "plugin:main")
        .is_none());
    vm.clear_module_resolver();
    assert!(vm.compile_named(plugin, "plugin:main").is_none());
}

#[test]
fn test_hook_budget_and_ticks() {
    let mut vm = Vm::new();
    let calls = Rc::new(RefCell::new(0u32));
    {
        let calls = Rc::clone(&calls);
        vm.set_hook(5000, move |info| {
            *calls.borrow_mut() += 1;
            if info.ticks >= 5000 {
                HookResult::Stop {
                    kind: "BudgetError".to_string(),
                    message: "The tick budget is used up.".to_string(),
                }
            } else {
                HookResult::Continue
            }
        });
    }
    let error = runtime_error(vm.interpret("let i = 0\nloop\n    i += 1\nend\n"));
    assert_eq!(error.kind(), "BudgetError");
    assert_eq!(*calls.borrow(), 1);
    assert!(vm.ticks() >= 5000);

    // A panicking hook stops the script with a HookError.
    vm.set_hook(1, |_| panic!("hook failure"));
    let error = runtime_error(vm.interpret("for i in 0..10\n    let x = i\nend\n"));
    assert_eq!(error.kind(), "HookError");
    vm.clear_hook();
    assert!(vm.interpret("for i in 0..10\n    let x = i\nend\n").is_ok());
}

#[test]
fn test_bytecode_from_memory_and_peak_memory() {
    let mut vm = Vm::new();
    let function = vm.compile_named("@answer = 6 * 7\n", "memory.mg").unwrap();
    let path = std::env::temp_dir().join(format!("mg_rust_memory_{}.mgc", std::process::id()));
    let path_text = path.to_str().unwrap();
    assert!(vm.save_bytecode(&function, path_text));
    let bytes = std::fs::read(&path).unwrap();
    let _ = std::fs::remove_file(&path);

    let mut loader = Vm::new();
    let loaded = loader.load_bytecode_from_memory(&bytes).unwrap();
    assert!(loader.run_compiled(&loaded).is_ok());
    assert_eq!(number(&loader.get_global("answer").unwrap()), 42.0);

    let error = loader
        .load_bytecode_from_memory(&bytes[..bytes.len() - 1])
        .unwrap_err();
    assert_eq!(error.kind(), "BytecodeError");
    let error = loader.load_bytecode_from_memory(b"nope").unwrap_err();
    assert_eq!(error.message(), "Not a Magnesium bytecode file.");

    loader.reset_peak_bytes_allocated();
    let before = loader.peak_bytes_allocated();
    assert!(loader
        .interpret("let rows = []\nfor i in 0..1000\n    push(rows, [i, i, i, i])\nend\n")
        .is_ok());
    assert!(loader.peak_bytes_allocated() > before);
}
