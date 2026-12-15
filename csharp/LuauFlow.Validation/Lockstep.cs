// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Buffers.Binary;
using System.IO;
using LuauFlow.Runtime;
using LuauFlow.Protocol.Core;

namespace LuauFlow.Validation
{
    public sealed class Lockstep : ILuauFlowDispatcher
    {
        private readonly byte[] _oracle;
        private int _offset, _signals, _moves;
        private Lockstep(byte[] data) { _oracle = data; }
        private ReadOnlySpan<byte> Read(int length)
        {
            var bytes = new ReadOnlySpan<byte>(_oracle, _offset, length);
            _offset += length;
            return bytes;
        }
        private ulong U64() => BinaryPrimitives.ReadUInt64LittleEndian(Read(8));
        private void Compare(in LfOutboundFrame frame)
        {
            int length = BinaryPrimitives.ReadInt32LittleEndian(Read(4));
            if (!frame.Bytes.SequenceEqual(Read(length))) throw new InvalidDataException("Outbound mismatch at " + frame.FrameIndex);
        }
        public bool Dispatch(in LfMessageView msg, in LuauFlowActionTicket ticket, bool hasTicket)
        {
            if (hasTicket || ticket.IsValid) throw new InvalidDataException("Simulator leaked a host ticket");
            if (msg.MessageId == EmitSignal.MessageId) ++_signals;
            if (msg.HasAsyncToken) ++_moves;
            if (msg.MessageId == LuauFlow.Protocol.CoreDeterminism.MoveToEntityFixed.MessageId &&
                msg.PayloadTarget.HostType != 1) throw new InvalidDataException("Payload not resolved");
            return true;
        }
        public void FlushFrame() { }
        public void OnRuntimeUnavailable(ulong id, LfUnavailableReason reason) { }

        public static string Run(string root, ILuauFlowScriptSource? source = null)
        {
            var test = new Lockstep(File.ReadAllBytes(Path.Combine(root, "host-oracle.bin")));
            source ??= new DirectoryScriptSource(Path.Combine(root, "Scripts"));
            string baseline = RunConfiguration(test, source, false);
#if !LF_LEGACY_SDK
            RunConfiguration(test, source, true);
            if (test._offset != test._oracle.Length) throw new InvalidDataException("Trailing oracle bytes");
#endif
            return baseline;
        }

        private static string RunConfiguration(Lockstep test, ILuauFlowScriptSource source, bool filtered)
        {
            test._signals = test._moves = 0;
            var options = LuauFlowOptions.CoreDeterministic(source, "@game/lockstep", 777);
#if !LF_LEGACY_SDK
            if (filtered) options.Policy = new LfRuntimePolicy
            {
                Intents = new ushort[] { Protocol.CoreDeterminism.MoveToFixed.MessageId,
                    Protocol.CorePresentation.PlayAction.MessageId, EmitSignal.MessageId,
                    Protocol.CoreDeterminism.StopMoveFixed.MessageId, EmitSignal.MessageId }
            };
#endif
            options.Actions.Add(("Wave", 7, 60));
            options.ExpectedCatalogHash = test.U64();
            options.Log = (level, text) => { if (level >= 3) Console.Error.WriteLine(text); };
            using var runtime = LuauFlowRuntime.Create(options);
            var driver = runtime.RegisterDriver(options.Driver);
            runtime.RegisterDispatcher(LfHostType.Object, test);
            runtime.Outbound += test.Compare;
            if (!runtime.Boot()) throw new InvalidOperationException("Lockstep Boot failed", runtime.LastError);
#if LF_LEGACY_SDK
            if (runtime.SchemaHash != test.U64() || test.U64() != 0)
#else
            if (runtime.SchemaHash != test.U64() || runtime.PolicyHash != test.U64())
#endif
                throw new InvalidDataException("Schema or policy mismatch");
            var name = runtime.InternName("Agent");
            var a = runtime.CreateEntity(LfHostType.Object, name, 1, 0, 123);
            var b = runtime.CreateEntity(LfHostType.Object, name, filtered ? 2u : 0u, 0, 456);
            if (!runtime.SetPositionFixed(a, -4000, 2000, 500) || !runtime.SetPositionFixed(b, 100, 200, 300))
                throw new InvalidOperationException("Initial position rejected");
            for (uint i = 1; i <= 10000; ++i)
            {
                if (runtime.ExecuteStep(driver, i, 0.02) != LfStepStatus.Ok ||
                    !runtime.GetFrameHash(i, out var hash) || hash != test.U64() ||
                    !runtime.GetPositionFixed(b, out var x, out var y, out var z) ||
                    x != (long)test.U64() || y != (long)test.U64() || z != (long)test.U64())
                    throw new InvalidDataException("Lockstep mismatch at frame " + i, runtime.LastError);
            }
#if LF_LEGACY_SDK
            if (test._signals < 1000 || test._moves < 1000)
#else
            if (!runtime.TryGetResourceStats(out var stats) || (filtered ? stats.IntentDenials < 50 : stats.IntentDenials != 0) ||
                test._signals < 1000 || test._moves < 1000)
#endif
                throw new InvalidDataException("Incomplete replay");
            return "10000 frames matched, catalog " + runtime.ActionCatalogHash.ToString("X16") + ", completed " + test._signals;
        }
    }
}
