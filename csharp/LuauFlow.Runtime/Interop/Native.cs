// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Runtime.InteropServices;

namespace LuauFlow.Runtime.Interop
{
    internal static partial class Native
    {
        internal const string Library = "luauflow";
        [StructLayout(LayoutKind.Sequential)]
        internal struct Config
        {
            public IntPtr Alloc, ReadScript, Log, Observer, UserData, EntryModule;
            public uint Inbound, Outbound, MaxBytes, MemoryMB, GCStepKB, WatchdogMs;
            public byte NativeCodegen, Deterministic;
        }

        [StructLayout(LayoutKind.Sequential)]
        internal struct Slice
        {
            public IntPtr Data;
            public uint Size, Capacity, Count;
            public unsafe ReadOnlySpan<byte> Bytes => new ReadOnlySpan<byte>(Data.ToPointer(), checked((int)Size));
        }

        internal static unsafe int Write(IntPtr r, ushort id, ulong h, ReadOnlySpan<byte> bytes, ulong producer, uint seq)
        {
            if (bytes.Length > ushort.MaxValue) return -1;
            fixed (byte* p = bytes)
                return lf_inbound_write_raw_with_producer(r, id, h, (IntPtr)p, (ushort)bytes.Length, producer, seq);
        }

        internal static unsafe ReadOnlySpan<LfQueryValue> QueryArgs(IntPtr data, uint count) =>
            new ReadOnlySpan<LfQueryValue>(data.ToPointer(), checked((int)count));

        internal static unsafe void StoreResult(IntPtr address, LfQueryValue result) =>
            *(LfQueryValue*)address.ToPointer() = result;

        internal static unsafe LfReloadResult Reload(IntPtr runtime, string[] names)
        {
            var pointers = new IntPtr[names.Length];
            try
            {
                for (int i = 0; i < names.Length; ++i)
                    pointers[i] = Marshal.StringToCoTaskMemUTF8(names[i]);
                byte* result = stackalloc byte[272];
                fixed (IntPtr* p = pointers)
                {
                    if (lf_runtime_hot_reload(runtime, (IntPtr)p, (uint)names.Length, (IntPtr)result) != 0)
                        return new LfReloadResult(2, 0, 0, "Invalid reload request");
                    return new LfReloadResult(*(uint*)result, *(uint*)(result+4), *(ulong*)(result+8),
                        Marshal.PtrToStringUTF8((IntPtr)(result+16)) ?? "");
                }
            }
            finally
            {
                foreach (var p in pointers) if (p != IntPtr.Zero) Marshal.FreeCoTaskMem(p);
            }
        }

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern uint lf_get_abi_version();
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_stats(IntPtr r, out LfRuntimeStats output, uint outputSize);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern void lf_runtime_config_init(out Config c);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern IntPtr lf_runtime_create(in Config c);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern void lf_runtime_destroy(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_register_core_schemas(IntPtr r, uint mask);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_finalize_schemas(IntPtr r, out ulong hash);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_register_script_root(IntPtr r, [MarshalAs(UnmanagedType.LPUTF8Str)] string alias, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_boot(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern ulong lf_runtime_get_id(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern byte lf_runtime_get_state(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_fault_external(IntPtr r, [MarshalAs(UnmanagedType.LPUTF8Str)] string reason);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_begin_step(IntPtr r, double dt, uint index);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_outbound_view(IntPtr r, out Slice s);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_acquire_action_ticket(IntPtr r, uint index, out LuauFlowActionTicket ticket);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern void lf_runtime_end_step(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_submit_action_done(IntPtr r, in LuauFlowActionTicket ticket, byte result);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_handle_resolve_by_id(IntPtr r, ulong id, out ulong result);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern uint lf_intern_name(IntPtr r, [MarshalAs(UnmanagedType.LPUTF8Str)] string name);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern ulong lf_entity_create_seeded(IntPtr r, byte host, uint name, uint flags, ulong data, uint seed);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_entity_try_destroy(IntPtr r, ulong h, byte reason);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_register_query(IntPtr r, [MarshalAs(UnmanagedType.LPUTF8Str)] string name, IntPtr fn, IntPtr data, [In] byte[] kinds, byte arity, byte result, byte nullable, byte deterministic);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_hot_reload(IntPtr r, IntPtr modules, uint count, IntPtr result);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_configure_determinism(IntPtr r, ulong seed, ulong instructions);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_configure_deterministic_sim(IntPtr r, byte enabled);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_register_action(IntPtr r, [MarshalAs(UnmanagedType.LPUTF8Str)] string name, byte id, uint duration);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern ulong lf_runtime_get_action_catalog_hash(IntPtr r);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_position_fixed(IntPtr r, ulong h, long x, long y, long z);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_position_fixed(IntPtr r, ulong h, out long x, out long y, out long z);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_frame_hash(IntPtr r, uint frame, out ulong hash);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_inbound_write_raw_with_producer(IntPtr r, ushort id, ulong h, IntPtr payload, ushort size, ulong producer, uint seq);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_global_rng_state(IntPtr r, out RngState value);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_global_rng_state(IntPtr r, in RngState value);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_entity_rng_state(IntPtr r, ulong id, out RngState value);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_entity_rng_state(IntPtr r, ulong id, in RngState value);
    }
}
