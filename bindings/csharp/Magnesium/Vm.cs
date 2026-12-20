using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace Magnesium
{
    /// <summary>The VM a CancelHandle reaches; the Vm clears it before freeing the VM.</summary>
    internal sealed class CancelTarget
    {
        internal readonly object Lock = new object();
        internal IntPtr Vm;
    }

    /// <summary>
    /// Stops a VM's running script from another thread, for example a Stop
    /// button. Get one with Vm.GetCancelHandle(); it can be used from any
    /// thread, and does nothing once the Vm is disposed.
    /// </summary>
    public sealed class CancelHandle
    {
        private readonly CancelTarget _target;

        internal CancelHandle(CancelTarget target) => _target = target;

        /// <summary>
        /// Asks the script to stop with a CancelledError at its next check
        /// (every 1,024 calls and loop iterations, and in vm.join); its
        /// vm.spawn children are cancelled too. The request stays until
        /// Vm.ClearCancel(). Returns false when the VM no longer exists.
        /// </summary>
        public bool Cancel()
        {
            lock (_target.Lock)
            {
                if (_target.Vm == IntPtr.Zero) return false;
                Native.vm_request_cancel(_target.Vm);
                return true;
            }
        }
    }

    public partial class Vm : IDisposable
    {
        private IntPtr _raw;
        private bool _disposed;
        private readonly CancelTarget _cancel = new CancelTarget();
        private readonly List<Delegate> _nativeDelegates = new();
        private readonly List<NativeClosureWrap> _nativeClosures = new();
        internal bool IsDisposed => _disposed;

        public IntPtr RawPtr
        {
            get
            {
                ThrowIfDisposed();
                return _raw;
            }
        }

        public Vm()
        {
            _raw = Native.vm_new();
            if (_raw == IntPtr.Zero)
                throw new InvalidOperationException("Failed to allocate VM");
            _cancel.Vm = _raw;
        }

        ~Vm() => Dispose(false);

        public void Dispose()
        {
            Dispose(true);
            GC.SuppressFinalize(this);
        }

        protected virtual void Dispose(bool disposing)
        {
            if (!_disposed)
            {
                if (_raw != IntPtr.Zero)
                {
                    lock (_cancel.Lock)
                    {
                        _cancel.Vm = IntPtr.Zero;
                    }
                    Native.vm_delete(_raw);
                    _raw = IntPtr.Zero;
                }
                _nativeDelegates.Clear();
                _nativeClosures.Clear();
                ReleaseHostCallbacks();
                _disposed = true;
            }
        }

        public InterpretResult Interpret(string source)
        {
            ThrowIfDisposed();
            if (source.IndexOf('\0') >= 0)
                return InterpretResult.HostError(HostError.InteriorNul("source"));
            int raw = Native.vm_interpret(_raw, source);
            return SnapshotInterpretResult(raw);
        }

        public InterpretResult InterpretNamed(string source, string name)
        {
            ThrowIfDisposed();
            if (source.IndexOf('\0') >= 0)
                return InterpretResult.HostError(HostError.InteriorNul("source"));
            if (name.IndexOf('\0') >= 0)
                return InterpretResult.HostError(HostError.InteriorNul("name"));
            int raw = Native.vm_interpret_named(_raw, source, name);
            return SnapshotInterpretResult(raw);
        }

        public IntPtr? Compile(string source)
        {
            ThrowIfDisposed();
            if (source.IndexOf('\0') >= 0) return null;
            var fn = Native.vm_compile(_raw, source);
            return fn != IntPtr.Zero ? fn : null;
        }

        public InterpretResult RunFunction(IntPtr fn)
        {
            ThrowIfDisposed();
            int raw = Native.vm_run_function(_raw, fn);
            return SnapshotInterpretResult(raw);
        }

        public bool AddModulePath(string directory)
        {
            ThrowIfDisposed();
            if (directory.IndexOf('\0') >= 0) return false;
            return Native.vm_add_module_path(_raw, directory);
        }

        public void ClearModulePaths()
        {
            ThrowIfDisposed();
            Native.vm_clear_module_paths(_raw);
        }

        public void SetDeadline(TimeSpan timeout)
        {
            ThrowIfDisposed();
            double ms = Math.Clamp(Math.Floor(timeout.TotalMilliseconds), 0, uint.MaxValue);
            Native.vm_set_deadline(_raw, (uint)ms);
        }

        public void ClearDeadline()
        {
            ThrowIfDisposed();
            Native.vm_clear_deadline(_raw);
        }

        /// <summary>
        /// Runs scripts the host does not trust: C header imports, __ffi_bind,
        /// file access, environment variables, the working directory and
        /// vm.spawn return a PermissionError, and imports are found only in
        /// the module paths. Off by default.
        /// </summary>
        public bool Sandboxed
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_is_sandboxed(_raw);
            }
            set
            {
                ThrowIfDisposed();
                Native.vm_set_sandbox(_raw, value);
            }
        }

        /// <summary>
        /// Stops a script with a MemoryError when the memory the VM tracks for
        /// its values would pass maxBytes even after collecting garbage. Child
        /// VMs started by vm.spawn get the same limit. 0 removes it.
        /// </summary>
        public void SetMemoryLimit(ulong maxBytes)
        {
            ThrowIfDisposed();
            ulong largest = UIntPtr.Size == 4 ? uint.MaxValue : ulong.MaxValue;
            Native.vm_set_memory_limit(_raw, new UIntPtr(Math.Min(maxBytes, largest)));
        }

        public void ClearMemoryLimit()
        {
            ThrowIfDisposed();
            Native.vm_clear_memory_limit(_raw);
        }

        /// <summary>A handle that stops this VM's running script from another thread.</summary>
        public CancelHandle GetCancelHandle()
        {
            ThrowIfDisposed();
            return new CancelHandle(_cancel);
        }

        /// <summary>
        /// Asks the running script to stop, as CancelHandle.Cancel() does from
        /// another thread. The request stays until ClearCancel().
        /// </summary>
        public void RequestCancel()
        {
            ThrowIfDisposed();
            Native.vm_request_cancel(_raw);
        }

        public void ClearCancel()
        {
            ThrowIfDisposed();
            Native.vm_clear_cancel(_raw);
        }

        public bool CancelRequested
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_cancel_requested(_raw);
            }
        }

        private static readonly object FatalErrorLock = new object();
        private static Action<string>? _fatalErrorHandler;
        // Kept here so the collector cannot free the delegate native code calls.
        private static Native.FatalErrorHandler? _fatalErrorCallback;

        /// <summary>
        /// Sets a function the runtime calls with the message when it cannot
        /// continue, such as when the system runs out of memory. The runtime
        /// then prints the message and exits the process, so the handler can
        /// only log or save state, or exit itself. null removes it. A VM's own
        /// memory limit (SetMemoryLimit) is not fatal.
        /// </summary>
        public static void SetFatalErrorHandler(Action<string>? handler)
        {
            lock (FatalErrorLock)
            {
                _fatalErrorHandler = handler;
                if (handler == null)
                {
                    Native.mg_set_fatal_error_handler(null);
                    _fatalErrorCallback = null;
                    return;
                }
                _fatalErrorCallback ??= CallFatalErrorHandler;
                Native.mg_set_fatal_error_handler(_fatalErrorCallback);
            }
        }

        private static void CallFatalErrorHandler(IntPtr message)
        {
            // An exception must not unwind into native code; the process exits next anyway.
            try
            {
                _fatalErrorHandler?.Invoke(Marshal.PtrToStringUTF8(message) ?? "");
            }
            catch
            {
            }
        }

        public void Push(Value v)
        {
            ThrowIfDisposed();
            Native.vm_push(_raw, v.ToRaw());
        }

        public Value Pop()
        {
            ThrowIfDisposed();
            return Value.FromRaw(Native.vm_pop(_raw));
        }

        public GcRoot Root(Value value)
        {
            ThrowIfDisposed();
            return new GcRoot(this, value);
        }

        public void CollectGarbage()
        {
            ThrowIfDisposed();
            Native.gc_major_collect(_raw);
        }

        public void SetGlobal(string name, Value v)
        {
            ThrowIfDisposed();
            if (name.IndexOf('\0') >= 0) return;
            Native.vm_set_global_value(_raw, name, v.ToRaw());
        }

        public Value? GetGlobal(string name)
        {
            ThrowIfDisposed();
            if (name.IndexOf('\0') >= 0) return null;
            if (Native.vm_get_global_value(_raw, name, out ulong val))
                return Value.FromRaw(val);
            return null;
        }

        public void SetGlobalNumber(string name, double v) => SetGlobal(name, Value.AutoVal(v));
        public void SetGlobalBool(string name, bool v) => SetGlobal(name, Value.BoolVal(v));

        public void SetGlobalString(string name, string v)
        {
            ThrowIfDisposed();
            if (name.IndexOf('\0') >= 0 || v.IndexOf('\0') >= 0) return;
            int byteLength = Encoding.UTF8.GetByteCount(v);
            var stringObject = Native.copy_string(_raw, v, byteLength);
            if (stringObject == IntPtr.Zero) return;
            var val = Value.ObjVal(stringObject);
            Native.vm_set_global_value(_raw, name, val.ToRaw());
        }

        public unsafe string? CopyString(Value value)
        {
            ThrowIfDisposed();
            if (!value.IsString) return null;

            Native.vm_string_copy(
                _raw, value.ToRaw(), IntPtr.Zero, UIntPtr.Zero, out UIntPtr required);
            ulong requiredBytes = required.ToUInt64();
            if (requiredBytes == 0 || requiredBytes > int.MaxValue) return null;

            var bytes = new byte[(int)requiredBytes];
            fixed (byte* buffer = bytes)
            {
                if (!Native.vm_string_copy(
                        _raw,
                        value.ToRaw(),
                        (IntPtr)buffer,
                        (UIntPtr)bytes.Length,
                        out UIntPtr copiedRequired) ||
                    copiedRequired.ToUInt64() != requiredBytes)
                    return null;
            }
            return Encoding.UTF8.GetString(bytes, 0, bytes.Length - 1);
        }

        public void RegisterNative(string name, Native.NativeFnDelegate func, int arity)
        {
            ThrowIfDisposed();
            if (name.IndexOf('\0') >= 0) return;
            Native.NativeFnDelegate contained = (vm, argCount, args) =>
                InvokeContained(vm, () => func(vm, argCount, args));
            _nativeDelegates.Add(contained);
            Native.vm_register_native(_raw, name, contained, arity, IntPtr.Zero, null);
        }

        public void RegisterNativeFn(string name, int arity, Func<NativeContext, Value> f)
        {
            ThrowIfDisposed();
            if (name.IndexOf('\0') >= 0) return;
            var wrap = new NativeClosureWrap(this, f);
            _nativeClosures.Add(wrap);
            var handle = GCHandle.Alloc(wrap, GCHandleType.Weak);
            var userdata = GCHandle.ToIntPtr(handle);
            Native.vm_register_native(_raw, name, _trampoline, arity, userdata, _closureFinalizer);
        }

        public Value NewNativeHandle<T>(string type_name, T data) where T : class
        {
            ThrowIfDisposed();
            if (type_name.IndexOf('\0') >= 0) return Value.Null;
            var handle = GCHandle.Alloc(data);
            var ptr = GCHandle.ToIntPtr(handle);
            var result = Native.vm_new_native_handle(_raw, type_name, ptr,
                _handleFinalizer);
            if (result == IntPtr.Zero)
            {
                handle.Free();
                return Value.Null;
            }
            return Value.FromRaw(Native.vm_native_handle_value(result));
        }

        public void SetNativeHandleMethod(Value handle, string name,
            Native.NativeFnDelegate func, int arity)
        {
            ThrowIfDisposed();
            if (!handle.IsNativeHandle) return;
            if (name.IndexOf('\0') >= 0) return;
            Native.NativeFnDelegate contained = (vm, argCount, args) =>
                InvokeContained(vm, () => func(vm, argCount, args));
            _nativeDelegates.Add(contained);
            Native.vm_native_handle_set_method(_raw, handle.AsObj, name,
                contained, arity, IntPtr.Zero, null);
        }

        public Value NewArrayValue()
        {
            ThrowIfDisposed();
            var arr = Native.new_array(_raw);
            return arr != IntPtr.Zero ? Value.ObjVal(arr) : Value.Null;
        }

        public Value NewDictValue()
        {
            ThrowIfDisposed();
            var d = Native.new_dict(_raw);
            return d != IntPtr.Zero ? Value.ObjVal(d) : Value.Null;
        }

        public string LastErrorMessage
        {
            get
            {
                ThrowIfDisposed();
                var ptr = Native.vm_last_error(_raw);
                return ptr != IntPtr.Zero ? Marshal.PtrToStringUTF8(ptr) ?? "" : "";
            }
        }

        public int LastErrorLine
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_last_error_line(_raw);
            }
        }

        /// <summary>The 1-based byte column of the last error, or 0 when unknown.</summary>
        public int LastErrorColumn
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_last_error_column(_raw);
            }
        }

        /// <summary>How to fix the last error, or "" when there is no hint.</summary>
        public string LastErrorHint
        {
            get
            {
                ThrowIfDisposed();
                var ptr = Native.vm_last_error_hint(_raw);
                return ptr != IntPtr.Zero ? Marshal.PtrToStringUTF8(ptr) ?? "" : "";
            }
        }

        /// <summary>
        /// Every error of the last compile that failed, in the order reported; empty
        /// after a compile that worked.
        /// </summary>
        public IReadOnlyList<CompileError> CompileErrors
        {
            get
            {
                ThrowIfDisposed();
                var errors = new List<CompileError>();
                int count = Native.vm_compile_error_count(_raw);
                for (int i = 0; i < count; i++)
                {
                    if (!Native.vm_compile_error(_raw, i, out var raw)) continue;
                    errors.Add(new CompileError(
                        Text(raw.File), raw.Line, raw.Column, raw.Length, Text(raw.Message),
                        Text(raw.Label), Text(raw.Hint), Text(raw.RelatedFile), raw.RelatedLine,
                        raw.RelatedColumn, raw.RelatedLength, Text(raw.RelatedLabel)));
                }
                return errors;
            }
        }

        private static string Text(IntPtr ptr) =>
            ptr != IntPtr.Zero ? Marshal.PtrToStringUTF8(ptr) ?? "" : "";

        public void ClearError()
        {
            ThrowIfDisposed();
            Native.vm_clear_error(_raw);
        }

        public int FrameCount
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_frame_count(_raw);
            }
        }

        public long BytesAllocated
        {
            get
            {
                ThrowIfDisposed();
                return checked((long)Native.vm_bytes_allocated(_raw).ToUInt64());
            }
        }

        private static readonly Native.NativeFnDelegate _trampoline = Trampoline;
        private static readonly Native.NativeFinalizerDelegate _closureFinalizer = ClosureFinalizer;
        private static readonly Native.NativeHandleFinalizerDelegate _handleFinalizer = HandleFinalizer;

        private InterpretResult SnapshotInterpretResult(int raw)
        {
            if (raw != 2) return InterpretResult.FromRaw(raw);
            var kind = Native.vm_last_error_kind(_raw);
            return InterpretResult.FromRaw(raw, LastErrorMessage,
                kind != IntPtr.Zero ? Marshal.PtrToStringUTF8(kind) : null);
        }

        private static unsafe ulong Trampoline(IntPtr vm, int argCount, IntPtr args)
        {
            return InvokeContained(vm, () =>
            {
                var userdata = Native.mg_get_native_userdata(vm);
                if (userdata == IntPtr.Zero) return Value.Null.ToRaw();

                var handle = GCHandle.FromIntPtr(userdata);
                if (handle.Target is not NativeClosureWrap wrap ||
                    !wrap.Owner.TryGetTarget(out var owner))
                    return Value.Null.ToRaw();

                var vArgs = new Value[argCount > 0 ? argCount : 0];
                if (argCount > 0 && args != IntPtr.Zero)
                {
                    var ptr = (ulong*)args;
                    for (int i = 0; i < argCount; i++)
                        vArgs[i] = Value.FromRaw(ptr[i]);
                }

                var ctx = new NativeContext(owner, vArgs);
                return wrap.Fn(ctx).ToRaw();
            });
        }

        private static ulong InvokeContained(IntPtr vm, Func<ulong> callback)
        {
            try
            {
                return callback();
            }
            catch (Exception error)
            {
                try
                {
                    string message = $"managed callback failed: {error.Message}".Replace('\0', ' ');
                    Native.mg_runtime_error_simple(vm, message);
                }
                catch
                {
                    // No managed exception may escape a reverse P/Invoke boundary.
                }
                return Value.Null.ToRaw();
            }
        }

        private static void ClosureFinalizer(IntPtr data)
        {
            if (data == IntPtr.Zero) return;
            var handle = GCHandle.FromIntPtr(data);
            handle.Free();
        }

        private static void HandleFinalizer(IntPtr data)
        {
            if (data == IntPtr.Zero) return;
            var handle = GCHandle.FromIntPtr(data);
            handle.Free();
        }

        private class NativeClosureWrap
        {
            public WeakReference<Vm> Owner;
            public Func<NativeContext, Value> Fn;
            public NativeClosureWrap(Vm owner, Func<NativeContext, Value> fn)
            {
                Owner = new WeakReference<Vm>(owner);
                Fn = fn;
            }
        }

        private void ThrowIfDisposed()
        {
            ObjectDisposedException.ThrowIf(_disposed, this);
        }
    }
}
