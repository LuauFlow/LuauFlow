// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace LuauFlow.Runtime
{
    // IL2CPP recognizes this attribute by name, independent of its assembly.
    [AttributeUsage(AttributeTargets.Method)]
    internal sealed class MonoPInvokeCallbackAttribute : Attribute
    {
        public MonoPInvokeCallbackAttribute(Type signature) { }
    }

    public sealed partial class LuauFlowRuntime
    {
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int ReadFn(IntPtr ctx, IntPtr path, out IntPtr data, out UIntPtr size, out byte compiled, out IntPtr free);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate void FreeFn(IntPtr ctx, IntPtr bytes);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate void LogFn(IntPtr ctx, byte level, IntPtr message);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int QueryFn(IntPtr ctx, IntPtr args, uint argc, IntPtr result);

        private static readonly ReadFn ReadCallback = Read;
        private static readonly FreeFn FreeCallback = Release;
        private static readonly IntPtr FreeAddress = Marshal.GetFunctionPointerForDelegate(FreeCallback);
        private static readonly LogFn Logger = Log;
        private static readonly QueryFn QueryCallback = Query;
        private readonly List<GCHandle> _roots = new();
        private bool _reverse;
        private Exception? _failure, _reloadError;
        private bool _reloading;
        private void CaptureLoadException(Exception e)
        {
            if (_reloading) _reloadError ??= e;
            else _failure ??= e;
        }

        private sealed class Registration
        {
            internal readonly LuauFlowRuntime Runtime;
            internal readonly LfQuery Fn;
            internal Registration(LuauFlowRuntime owner, LfQuery fn) { Runtime = owner; Fn = fn; }
        }

        private IntPtr Root(object target)
        {
            var root = GCHandle.Alloc(target);
            _roots.Add(root);
            return GCHandle.ToIntPtr(root);
        }

        private static LuauFlowRuntime Get(IntPtr ctx) => (LuauFlowRuntime)GCHandle.FromIntPtr(ctx).Target!;

        [MonoPInvokeCallback(typeof(ReadFn))]
        private static int Read(IntPtr ctx, IntPtr path, out IntPtr data, out UIntPtr size, out byte compiled, out IntPtr free)
        {
            data = free = IntPtr.Zero;
            size = UIntPtr.Zero;
            compiled = 0;
            var runtime = Get(ctx);
            runtime._reverse = true;
            ++_reverseDepth;
            try
            {
                string name = Marshal.PtrToStringUTF8(path)!;
                byte[] bytes;
                if (runtime._options.Source is ILuauFlowScriptSourceEx typed)
                {
                    var result = typed.Read(name, out bytes, out var format);
                    if (result != LfScriptReadResult.Found) return result == LfScriptReadResult.Missing ? 0 : -1;
                    if (format != LfScriptFormat.Source && format != LfScriptFormat.Bytecode) return -1;
                    compiled = (byte)format;
                }
                else if (!runtime._options.Source.TryRead(name, out bytes)) return 0;
                var limit = runtime._options.Policy?.Limits.MaxModuleBytes ?? 0;
                if (limit != 0 && bytes.Length > limit && (name.EndsWith(".luau", StringComparison.Ordinal) ||
                    name.EndsWith(".luauc", StringComparison.Ordinal)))
                {
                    size = (UIntPtr)(uint)bytes.Length;
                    return 1; // Native checks the advertised length before copying or dereferencing.
                }
                data = Marshal.AllocHGlobal(Math.Max(1, bytes.Length));
                Marshal.Copy(bytes, 0, data, bytes.Length);
                size = (UIntPtr)(uint)bytes.Length;
                free = FreeAddress;
                return 1;
            }
            catch (Exception e)
            {
                if (data != IntPtr.Zero) Marshal.FreeHGlobal(data);
                data = IntPtr.Zero;
                runtime.CaptureLoadException(e);
                return -1;
            }
            finally { --_reverseDepth; runtime._reverse = false; }
        }

        [MonoPInvokeCallback(typeof(FreeFn))]
        private static void Release(IntPtr ctx, IntPtr bytes)
        {
            try { Marshal.FreeHGlobal(bytes); }
            catch (Exception e) { Get(ctx)._failure ??= e; }
        }

        [MonoPInvokeCallback(typeof(LogFn))]
        private static void Log(IntPtr ctx, byte level, IntPtr message)
        {
            var runtime = Get(ctx);
            runtime._reverse = true;
            ++_reverseDepth;
            try { if (level >= 2) runtime._options.Log?.Invoke(level, Marshal.PtrToStringUTF8(message) ?? ""); }
            catch (Exception e) { runtime._failure ??= e; }
            finally { --_reverseDepth; runtime._reverse = false; }
        }

        [MonoPInvokeCallback(typeof(QueryFn))]
        private static int Query(IntPtr ctx, IntPtr args, uint argc, IntPtr result)
        {
            var entry = (Registration)GCHandle.FromIntPtr(ctx).Target!;
            var runtime = entry.Runtime;
            runtime._reverse = true;
            ++_reverseDepth;
            try
            {
                var value = entry.Fn(Interop.Native.QueryArgs(args, argc));
                Interop.Native.StoreResult(result, value);
                return 0;
            }
            catch (Exception e) { runtime._failure ??= e; return -1; }
            finally { --_reverseDepth; runtime._reverse = false; }
        }

        private readonly List<(string Name, byte[] Kinds, LfQueryKind Result, LfQuery Fn, bool Nullable, bool Allowed)> _directQueries = new();

        public void RegisterQuery(string name, LfQueryKind[] arguments, LfQueryKind result,
            LfQuery fn, bool nullable = false, bool deterministicAllowed = false)
        {
            if (!_registering || !IsOwner) RequireOwner();
            if (_state != LfRuntimeState.Uninitialized || arguments.Length > 16 || fn == null)
                throw new InvalidOperationException("Invalid query registration");
            var kinds = new byte[arguments.Length];
            for (int i=0; i<kinds.Length; i++) kinds[i] = (byte)arguments[i];
            var query = (Text(name), kinds, result, fn, nullable, deterministicAllowed);
            InstallQuery(query);
            if (!_registering) _directQueries.Add(query);
        }

        private void InstallQuery((string Name, byte[] Kinds, LfQueryKind Result, LfQuery Fn, bool Nullable, bool Allowed) q)
        {
            var handle = Root(new Registration(this, q.Fn));
            try
            {
                Check(Interop.Native.lf_runtime_register_query(_rt, q.Name, Marshal.GetFunctionPointerForDelegate(QueryCallback),
                    handle, q.Kinds, (byte)q.Kinds.Length, (byte)q.Result, (byte)(q.Nullable ? 1 : 0),
                    (byte)(q.Allowed ? 1 : 0)), "query " + q.Name);
            }
            catch
            {
                _roots[_roots.Count - 1].Free();
                _roots.RemoveAt(_roots.Count - 1);
                throw;
            }
        }
    }
}
