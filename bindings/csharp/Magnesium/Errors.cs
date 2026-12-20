using System;

namespace Magnesium
{
    public enum InterpretErrorKind
    {
        CompileError,
        RuntimeError,
        Yield,
        HostError,
    }

    public class HostError : Exception
    {
        public HostErrorKind Kind { get; }
        public HostError(HostErrorKind kind, string message) : base(message) { Kind = kind; }

        public static HostError InteriorNul(string field) =>
            new HostError(HostErrorKind.InteriorNul, $"Interior nul byte in field: {field}");

        public static HostError AllocationFailed(string op) =>
            new HostError(HostErrorKind.AllocationFailed, $"Allocation failed: {op}");
    }

    public enum HostErrorKind
    {
        InteriorNul,
        AllocationFailed,
        InputTooLong,
    }

    /// <summary>
    /// One error of a failed compile, from Vm.CompileErrors. Lines and columns are
    /// 1-based, columns and lengths count bytes, and 0 means unknown. RelatedLine is
    /// 0 when there is no second place, such as where an unclosed bracket opened.
    /// </summary>
    public sealed class CompileError
    {
        public string File { get; }
        public int Line { get; }
        public int Column { get; }
        public int Length { get; }
        public string Message { get; }
        public string Label { get; }
        public string Hint { get; }
        public string RelatedFile { get; }
        public int RelatedLine { get; }
        public int RelatedColumn { get; }
        public int RelatedLength { get; }
        public string RelatedLabel { get; }

        public CompileError(string file, int line, int column, int length, string message,
                            string label, string hint, string relatedFile, int relatedLine,
                            int relatedColumn, int relatedLength, string relatedLabel)
        {
            File = file;
            Line = line;
            Column = column;
            Length = length;
            Message = message;
            Label = label;
            Hint = hint;
            RelatedFile = relatedFile;
            RelatedLine = relatedLine;
            RelatedColumn = relatedColumn;
            RelatedLength = relatedLength;
            RelatedLabel = relatedLabel;
        }

        public override string ToString() => $"{File}:{Line}:{Column}: {Message}";
    }

    public class InterpretError : Exception
    {
        public InterpretErrorKind Kind { get; }
        public string? RuntimeErrorMessage { get; }
        // "RuntimeError", "DeadlineError", "CancelledError" or "MemoryError" for a
        // runtime error.
        public string? RuntimeErrorKind { get; }

        public InterpretError(InterpretErrorKind kind, string message, string? runtimeErrMsg = null,
                              string? runtimeErrKind = null)
            : base(message)
        {
            Kind = kind;
            RuntimeErrorMessage = runtimeErrMsg;
            RuntimeErrorKind = runtimeErrKind;
        }
    }

    public readonly struct InterpretResult
    {
        public bool IsOk { get; }
        public bool IsErr => !IsOk;
        public InterpretError? Error { get; }

        private InterpretResult(bool ok, InterpretError? error = null)
        {
            IsOk = ok;
            Error = error;
        }

        public static InterpretResult Ok() => new InterpretResult(true);
        public static InterpretResult Err(InterpretError e) => new InterpretResult(false, e);

        public static InterpretResult FromRaw(int raw, string? runtimeErrorMessage = null,
                                              string? runtimeErrorKind = null)
        {
            return raw switch
            {
                0 => Ok(),
                1 => Err(new InterpretError(InterpretErrorKind.CompileError, "Compile error")),
                2 => Err(new InterpretError(
                    InterpretErrorKind.RuntimeError,
                    string.IsNullOrEmpty(runtimeErrorMessage)
                        ? "Runtime error"
                        : runtimeErrorMessage,
                    runtimeErrorMessage,
                    string.IsNullOrEmpty(runtimeErrorKind) ? "RuntimeError" : runtimeErrorKind)),
                3 => Err(new InterpretError(InterpretErrorKind.Yield, "Yield")),
                _ => Err(new InterpretError(
                    InterpretErrorKind.HostError,
                    $"Unknown native interpret result: {raw}")),
            };
        }

        public static InterpretResult HostError(HostError e) =>
            Err(new InterpretError(InterpretErrorKind.HostError, e.Message));
    }
}
