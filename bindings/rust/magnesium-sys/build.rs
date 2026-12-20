use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rustc-check-cfg=cfg(mg_layout_probe)");
    let vendored = env::var("CARGO_FEATURE_VENDORED").is_ok();
    let system = env::var("CARGO_FEATURE_SYSTEM").is_ok();

    if let Ok(repo_root) = env::var("MAGNESIUM_REPO_ROOT") {
        build_repo_root(PathBuf::from(&repo_root));
    } else if vendored {
        build_vendored();
    } else if system {
        build_system();
    } else {
        panic!(
            "magnesium-sys: no build mode selected.\n\
             Enable one of: `vendored` (default), `system`, or set MAGNESIUM_REPO_ROOT."
        );
    }
}

fn build_repo_root(repo_root: PathBuf) {
    assert!(
        repo_root.join("src/magnesium.h").exists(),
        "MAGNESIUM_REPO_ROOT={:?} does not contain src/magnesium.h",
        repo_root
    );

    build_sources(&repo_root);
}

fn build_vendored() {
    let repo_root = find_repo_root();
    build_sources(&repo_root);
}

fn build_sources(repo_root: &std::path::Path) {
    let src_dir = repo_root.join("src");

    let lib_src = [
        "lexer.c",
        "parser.c",
        "compiler.c",
        "typecheck.c",
        "object.c",
        "gc.c",
        "vm.c",
        "serialize.c",
        "mg_ffi_glue.c",
    ];

    let mut build = cc::Build::new();
    build.warnings(false).opt_level(3).include(&src_dir);

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();

    // The cc crate reports clang-cl as an MSVC-like compiler, so ask for it by
    // name: clang-cl has computed goto, cl.exe does not.
    let compiler = build.get_compiler();
    if compiler.is_like_msvc() && !compiler.is_like_clang_cl() {
        panic!(
            "magnesium-sys: the Magnesium VM needs computed-goto dispatch (labels as values), \
             which cl.exe does not support; its switch-dispatch fallback is an unsupported \
             work in progress. For an MSVC target, build with clang-cl \
             (CC_x86_64_pc_windows_msvc=clang-cl); or build for a GNU target such as \
             x86_64-pc-windows-gnu with LLVM-MinGW."
        );
    }
    if compiler.is_like_msvc() {
        build.flag("/std:c11").flag("/clang:-ffp-contract=off");
    } else {
        build.flag("-std=c11").flag("-ffp-contract=off");
    }

    if target_os == "linux" {
        build.define("_GNU_SOURCE", None).flag("-pthread");
    } else if target_os == "windows" {
        build.define("_CRT_SECURE_NO_WARNINGS", None);
    } else if target_os == "macos" {
        build.flag("-pthread");
    }

    for file in &lib_src {
        let path = src_dir.join(file);
        assert!(
            path.exists(),
            "vendored source not found: {}",
            path.display()
        );
        build.file(&path);
    }

    // Lets the tests compare the Rust struct mirrors with the C layout.
    let layout_probe = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap()).join("csrc/layout.c");
    println!("cargo:rerun-if-changed={}", layout_probe.display());
    build.file(&layout_probe);
    println!("cargo:rustc-cfg=mg_layout_probe");

    build.compile("magnesium");

    if target_os != "windows" {
        println!("cargo:rustc-link-lib=m");
        println!("cargo:rustc-link-lib=pthread");
    }
    if target_os != "windows" && target_os != "macos" {
        println!("cargo:rustc-link-lib=dl");
    }

    emit_rerun_if_changed(repo_root);
}

fn build_system() {
    let lib = pkg_config::probe_library("magnesium").expect(
        "magnesium-sys: `system` feature enabled but libmagnesium not found via pkg-config.\n\
             Install Magnesium first: `sudo make install` (from the Magnesium repo root).",
    );
    let target_family = env::var("CARGO_CFG_TARGET_FAMILY").unwrap_or_default();

    for path in &lib.include_paths {
        println!("cargo:include={}", path.display());
    }

    if target_family == "unix" {
        for path in &lib.link_paths {
            println!("cargo:rustc-link-arg=-Wl,-rpath,{}", path.display());
        }
    }
}

fn emit_rerun_if_changed(repo_root: &std::path::Path) {
    // Every C source and header, so a header-only change also rebuilds.
    let src_dir = repo_root.join("src");
    if let Ok(entries) = std::fs::read_dir(&src_dir) {
        for entry in entries.flatten() {
            let p = entry.path();
            if p.extension().map(|e| e == "c" || e == "h").unwrap_or(false) {
                println!("cargo:rerun-if-changed={}", p.display());
            }
        }
    }
}

fn find_repo_root() -> PathBuf {
    let dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let repo_root = dir
        .parent()
        .and_then(|p| p.parent())
        .and_then(|p| p.parent())
        .expect("expected bindings/rust/magnesium-sys - three levels up from repo root");
    assert!(
        repo_root.join("src/magnesium.h").exists(),
        "repo root {:?} does not contain src/magnesium.h - cannot use vendored build without C source tree",
        repo_root
    );
    repo_root.to_path_buf()
}
