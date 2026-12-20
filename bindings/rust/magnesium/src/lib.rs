#![allow(clippy::missing_safety_doc)]
pub use magnesium_sys;

pub mod array;
pub mod ast;
pub mod chunk;
pub mod dict;
pub mod error;
pub mod gc;
pub mod host;
pub mod lexer;
pub mod native;
pub mod objects;
pub mod string;
pub mod value;
pub mod vm;

pub use array::MgArray;
pub use ast::AstNode;
pub use chunk::MgChunk;
pub use dict::MgDict;
pub use error::{CompileError, HostError, InterpretError, InterpretResult, MgError, RelatedPlace};
pub use gc::GcRoot;
pub use host::{bytecode_format, version, version_number, HookInfo, HookResult, Resumed};
pub use lexer::{Scanner, Token};
pub use native::NativeContext;
pub use objects::{MgClosure, MgCoroutine, MgFfi, MgFunction, MgInstance, MgStruct};
pub use string::MgString;
pub use value::Value;
pub use vm::{set_fatal_error_handler, BorrowedVm, CancelHandle, Ffi1, Ffi2, FunctionHandle, Vm};
