using System;
using System.Runtime.InteropServices;
using System.Text;

namespace Magnesium
{
    /// <summary>Where a script is when the VM calls its hook (see Vm.SetHook).</summary>
    public readonly record struct HookInfo(ulong Ticks, string Function, string File, int Line, int Depth);

    // Host-side control of a VM: calling script functions and resuming
    // coroutines, resolving imports, hooks and tick counts, loading bytecode
    // from memory, peak memory, and the runtime's version.
    public partial class Vm
    {
        private const int MaxResults = 256;

        private Func<string, string, (string Name, string Source)?>? _moduleResolver;
        // Kept here so the collector cannot free the delegates native code calls.
        private Native.ModuleResolverDelegate? _moduleResolverCallback;
        private Func<HookInfo, bool>? _hook;
        private Native.HookDelegate? _hookCallback;

        /// <summary>The version of the runtime this program runs with, such as "1.3.1".</summary>
        public static string Version => Marshal.PtrToStringUTF8(Native.mg_version()) ?? "";

        /// <summary>The runtime's version as major * 10000 + minor * 100 + patch.</summary>
        public static int VersionNumber => Native.mg_version_number();

        /// <summary>The bytecode format this runtime reads and writes. A .mgc file loads only in a runtime with the same format.</summary>
        public static uint BytecodeFormat => Native.mg_bytecode_format();

        /// <summary>
        /// Calls a Magnesium function, or a native function, with args, under
        /// the VM's deadline, cancellation and memory limit; results gets the
        /// values it returned. It also works from inside a native function
        /// while a script runs: then a failure is returned and cleared from
        /// the VM, so the callback decides what happens next (return
        /// ctx.Error(...) for a recoverable error, or throw to stop the
        /// script). The results are not rooted; use Root to keep any across
        /// allocation.
        /// </summary>
        public unsafe InterpretResult Call(Value callable, Value[] args, out Value[] results)
        {
            ThrowIfDisposed();
            results = Array.Empty<Value>();
            if (args.Length >= 256)
                return InterpretResult.HostError(new HostError(HostErrorKind.InputTooLong, "too many arguments"));
            var rawArgs = new ulong[Math.Max(args.Length, 1)];
            for (int i = 0; i < args.Length; i++) rawArgs[i] = args[i].ToRaw();
            var rawResults = new ulong[MaxResults];
            bool nested = Native.vm_frame_count(_raw) > 0;
            int status;
            int count;
            fixed (ulong* argPtr = rawArgs)
            fixed (ulong* resultPtr = rawResults)
            {
                status = Native.vm_call(_raw, callable.ToRaw(), args.Length, argPtr,
                                        resultPtr, MaxResults, out count);
            }
            return FinishHostCall(status, rawResults, count, nested, out results);
        }

        /// <summary>
        /// Resumes a coroutine (made with coroutine.create) until it yields,
        /// returns or fails. On success results gets the yielded or returned
        /// values, and finished says whether it returned. Errors are handled
        /// as in Call.
        /// </summary>
        public unsafe InterpretResult Resume(Value coroutine, out Value[] results, out bool finished)
        {
            ThrowIfDisposed();
            var rawResults = new ulong[MaxResults];
            bool nested = Native.vm_frame_count(_raw) > 0;
            int status;
            int count;
            fixed (ulong* resultPtr = rawResults)
            {
                status = Native.vm_resume(_raw, coroutine.ToRaw(), resultPtr, MaxResults, out count);
            }
            finished = status == 0;
            if (status == 3) status = 0;  // a yield is a successful step
            return FinishHostCall(status, rawResults, count, nested, out results);
        }

        private InterpretResult FinishHostCall(int status, ulong[] rawResults, int count,
                                               bool nested, out Value[] results)
        {
            if (status != 0)
            {
                results = Array.Empty<Value>();
                var failure = SnapshotInterpretResult(status);
                if (nested) Native.vm_clear_error(_raw);
                return failure;
            }
            int kept = Math.Clamp(count, 0, MaxResults);
            results = new Value[kept];
            for (int i = 0; i < kept; i++) results[i] = Value.FromRaw(rawResults[i]);
            return InterpretResult.Ok();
        }

        /// <summary>Saves a compiled function as a .mgc file. Returns false if it cannot be saved.</summary>
        public bool SaveBytecode(IntPtr function, string path)
        {
            ThrowIfDisposed();
            if (path.IndexOf('\0') >= 0) return false;
            return Native.vm_save_bytecode(_raw, function, path);
        }

        /// <summary>
        /// Loads a .mgc file. Returns null when it is rejected;
        /// LastErrorMessage says why.
        /// </summary>
        public IntPtr? LoadBytecode(string path)
        {
            ThrowIfDisposed();
            if (path.IndexOf('\0') >= 0) return null;
            var function = Native.vm_load_bytecode(_raw, path);
            return function != IntPtr.Zero ? function : null;
        }

        /// <summary>
        /// Loads a .mgc image from memory, with the same checks as loading a
        /// file. Returns null when the image is rejected; LastErrorMessage
        /// says why.
        /// </summary>
        public unsafe IntPtr? LoadBytecodeFromMemory(byte[] bytes)
        {
            ThrowIfDisposed();
            IntPtr function;
            fixed (byte* data = bytes)
            {
                function = Native.vm_load_bytecode_from_memory(_raw, data, (UIntPtr)bytes.Length);
            }
            return function != IntPtr.Zero ? function : null;
        }

        /// <summary>
        /// Asks resolver first for every import compiled from now on, in
        /// sandbox mode too. It gets the importing file's name and the import
        /// path, and returns the module's canonical name and source, or null
        /// to let the VM search files as usual. The canonical name is the
        /// module's key in the module cache; a scheme of its own, such as
        /// "plugin:tools/brush", keeps it apart from file paths. A resolver
        /// that throws fails the import.
        /// </summary>
        public void SetModuleResolver(Func<string, string, (string Name, string Source)?> resolver)
        {
            ThrowIfDisposed();
            _moduleResolver = resolver;
            _moduleResolverCallback ??= ResolveModule;
            Native.vm_set_module_resolver(_raw, _moduleResolverCallback, IntPtr.Zero);
        }

        public void ClearModuleResolver()
        {
            ThrowIfDisposed();
            Native.vm_set_module_resolver(_raw, null, IntPtr.Zero);
            _moduleResolver = null;
        }

        /// <summary>Drops a module from the cache, so the next import of it runs the module again. Returns false if it was not cached.</summary>
        public bool ForgetModule(string canonicalName)
        {
            ThrowIfDisposed();
            if (canonicalName.IndexOf('\0') >= 0) return false;
            return Native.vm_forget_module(_raw, canonicalName);
        }

        /// <summary>Drops every module from the cache. Returns false if none was cached.</summary>
        public bool ForgetAllModules()
        {
            ThrowIfDisposed();
            return Native.vm_forget_module(_raw, null);
        }

        /// <summary>
        /// Calls hook every interval ticks (one tick per call and per loop
        /// iteration), at calls and loop iterations rather than on every line.
        /// Ticks depend only on the script and its input, so a tick budget
        /// stops a script at the same point on every machine. The hook returns
        /// false to stop the script, with the error it raised with RaiseError
        /// or else a HookError; a hook that throws stops it with a HookError.
        /// </summary>
        public void SetHook(uint interval, Func<HookInfo, bool> hook)
        {
            ThrowIfDisposed();
            _hook = hook;
            _hookCallback ??= RunHook;
            Native.vm_set_hook(_raw, _hookCallback, interval, IntPtr.Zero);
        }

        public void ClearHook()
        {
            ThrowIfDisposed();
            Native.vm_set_hook(_raw, null, 0, IntPtr.Zero);
            _hook = null;
        }

        /// <summary>The VM's tick count so far.</summary>
        public ulong Ticks
        {
            get
            {
                ThrowIfDisposed();
                return Native.vm_ticks(_raw);
            }
        }

        /// <summary>Raises a runtime error with an error kind; the running script stops when control returns to it.</summary>
        public void RaiseError(string kind, string message)
        {
            ThrowIfDisposed();
            Native.vm_raise_error(_raw, kind.Replace('\0', ' '), message.Replace('\0', ' '));
        }

        /// <summary>The most memory the VM has had allocated at once since it was created or the peak was last reset.</summary>
        public long PeakBytesAllocated
        {
            get
            {
                ThrowIfDisposed();
                return checked((long)Native.vm_peak_bytes_allocated(_raw).ToUInt64());
            }
        }

        public void ResetPeakBytesAllocated()
        {
            ThrowIfDisposed();
            Native.vm_reset_peak_bytes_allocated(_raw);
        }

        private unsafe bool ResolveModule(IntPtr vm, IntPtr importer, IntPtr path, IntPtr userdata)
        {
            // No managed exception may escape a reverse P/Invoke boundary.
            try
            {
                var resolver = _moduleResolver;
                if (resolver == null) return false;
                var module = resolver(Marshal.PtrToStringUTF8(importer) ?? "",
                                      Marshal.PtrToStringUTF8(path) ?? "");
                if (module == null) return false;
                var (name, source) = module.Value;
                if (name.IndexOf('\0') >= 0) return true;  // claimed without providing: the import fails
                byte[] bytes = Encoding.UTF8.GetBytes(source);
                fixed (byte* data = bytes)
                {
                    Native.vm_provide_module(vm, name, data, (UIntPtr)bytes.Length);
                }
                return true;
            }
            catch
            {
                return true;
            }
        }

        private bool RunHook(IntPtr vm, IntPtr infoPtr, IntPtr userdata)
        {
            try
            {
                var hook = _hook;
                if (hook == null) return true;
                var raw = Marshal.PtrToStructure<Native.MgHookInfo>(infoPtr);
                var info = new HookInfo(raw.Ticks,
                                        Marshal.PtrToStringUTF8(raw.Function) ?? "",
                                        Marshal.PtrToStringUTF8(raw.File) ?? "",
                                        raw.Line, raw.Depth);
                return hook(info);
            }
            catch
            {
                try
                {
                    Native.vm_raise_error(vm, "HookError", "The host's hook threw an exception.");
                }
                catch
                {
                }
                return false;
            }
        }

        private void ReleaseHostCallbacks()
        {
            _moduleResolver = null;
            _moduleResolverCallback = null;
            _hook = null;
            _hookCallback = null;
        }
    }
}
