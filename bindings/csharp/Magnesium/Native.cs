using System;
using System.Runtime.InteropServices;
using System.Text;

namespace Magnesium
{
    public static class Native
    {
        // Matches the canonical library name produced by `make install` and
        // install.ps1 (libmagnesium.{so,dylib,dll}). The bare "magnesium"
        // name collided with the managed Magnesium.dll assembly on Windows.
        private const string DllName = "libmagnesium";

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_new();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_delete(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_interpret(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string source);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_interpret_named(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string source,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_compile(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string source);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_compile_named(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string source,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_run_function(IntPtr vm, IntPtr function);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_add_module_path(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string directory);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_clear_module_paths(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_push(IntPtr vm, ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong vm_pop(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_root_value(IntPtr vm, ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_root_set(IntPtr vm, IntPtr root, ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong vm_root_get(IntPtr root);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_unroot_value(IntPtr vm, IntPtr root);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void gc_major_collect(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_set_global_value(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string name, ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_get_global_value(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string name, out ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_register_native(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name,
            NativeFnDelegate function,
            int arity,
            IntPtr userdata,
            NativeFinalizerDelegate? finalizer);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_new_native_handle(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string type_name,
            IntPtr data,
            NativeHandleFinalizerDelegate finalizer);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_native_handle_set_method(
            IntPtr vm,
            IntPtr handle,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string name,
            NativeFnDelegate function,
            int arity,
            IntPtr userdata,
            NativeFinalizerDelegate? finalizer);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_native_handle_data(
            ulong value, [MarshalAs(UnmanagedType.LPUTF8Str)] string type_name);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong vm_native_handle_value(IntPtr handle);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr new_array(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr new_dict(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr copy_string(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string chars, int length);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void mg_runtime_error_simple(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string message);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong mg_error_value(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string kind,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string message,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string? hint);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_clear_error(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_last_error(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_last_error_kind(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_set_deadline(IntPtr vm, uint msFromNow);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_clear_deadline(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_set_sandbox(IntPtr vm, [MarshalAs(UnmanagedType.I1)] bool enabled);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_is_sandboxed(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_set_memory_limit(IntPtr vm, UIntPtr maxBytes);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_clear_memory_limit(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_request_cancel(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_clear_cancel(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_cancel_requested(IntPtr vm);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate void FatalErrorHandler(IntPtr message);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void mg_set_fatal_error_handler(FatalErrorHandler? handler);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_last_error_line(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_last_error_column(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_last_error_hint(IntPtr vm);

        [StructLayout(LayoutKind.Sequential)]
        public struct MgCompileError
        {
            public IntPtr File;
            public int Line;
            public int Column;
            public int Length;
            public IntPtr Message;
            public IntPtr Label;
            public IntPtr Hint;
            public IntPtr RelatedFile;
            public int RelatedLine;
            public int RelatedColumn;
            public int RelatedLength;
            public IntPtr RelatedLabel;
        }

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_compile_error_count(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_compile_error(IntPtr vm, int index, out MgCompileError error);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_frame_count(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr vm_bytes_allocated(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern UIntPtr vm_peak_bytes_allocated(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_reset_peak_bytes_allocated(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern unsafe int vm_call(
            IntPtr vm, ulong callable, int argc, ulong* args,
            ulong* results, int maxResults, out int resultCount);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern unsafe int vm_resume(
            IntPtr vm, ulong coroutine, ulong* results, int maxResults, out int resultCount);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_save_bytecode(
            IntPtr vm, IntPtr function, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_load_bytecode(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern unsafe IntPtr vm_load_bytecode_from_memory(
            IntPtr vm, byte* data, UIntPtr size);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public delegate bool ModuleResolverDelegate(
            IntPtr vm, IntPtr importer, IntPtr path, IntPtr userdata);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_set_module_resolver(
            IntPtr vm, ModuleResolverDelegate? resolver, IntPtr userdata);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern unsafe bool vm_provide_module(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string canonicalName,
            byte* source, UIntPtr length);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_forget_module(
            IntPtr vm, [MarshalAs(UnmanagedType.LPUTF8Str)] string? canonicalName);

        [StructLayout(LayoutKind.Sequential)]
        public struct MgHookInfo
        {
            public ulong Ticks;
            public IntPtr Function;
            public IntPtr File;
            public int Line;
            public int Depth;
        }

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public delegate bool HookDelegate(IntPtr vm, IntPtr info, IntPtr userdata);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_set_hook(
            IntPtr vm, HookDelegate? hook, uint interval, IntPtr userdata);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern ulong vm_ticks(IntPtr vm);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void vm_raise_error(
            IntPtr vm,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string kind,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string message);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr mg_version();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int mg_version_number();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint mg_bytecode_format();

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr vm_string_chars(ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int vm_string_length(ulong value);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        [return: MarshalAs(UnmanagedType.I1)]
        public static extern bool vm_string_copy(
            IntPtr vm,
            ulong value,
            IntPtr buffer,
            UIntPtr capacity,
            out UIntPtr required);

        [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
        public static extern IntPtr mg_get_native_userdata(IntPtr vm);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate ulong NativeFnDelegate(IntPtr vm, int arg_count, IntPtr args);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate void NativeFinalizerDelegate(IntPtr data);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate void NativeHandleFinalizerDelegate(IntPtr data);
    }
}
