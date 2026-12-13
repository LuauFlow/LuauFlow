// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using LuauFlow.Protocol;

namespace LuauFlow.ECS
{
    // Reference map for hosts that keep lifecycle and component arrays separate.
    public sealed class SoaEcsWorld : IEcsEntityKeyMap
    {
        private readonly int[] _versions;
        private readonly bool[] _alive;
        private readonly LfHandle[] _handles;
        public readonly LfVec3f[] Positions, Velocities, Goals;
        public readonly uint[] States;
        public SoaEcsWorld(int capacity)
        {
            _versions = new int[capacity];
            _alive = new bool[capacity];
            _handles = new LfHandle[capacity];
            Positions = new LfVec3f[capacity];
            Velocities = new LfVec3f[capacity];
            Goals = new LfVec3f[capacity];
            States = new uint[capacity];
        }
        public EcsEntityKey Create(int index)
        {
            if (_alive[index]) throw new InvalidOperationException("Live slot");
            _alive[index] = true;
            _handles[index] = default;
            Positions[index] = Velocities[index] = Goals[index] = default;
            States[index] = 0;
            return new EcsEntityKey(index, ++_versions[index]);
        }
        public void Remove(EcsEntityKey key) { if (IsAlive(key)) _alive[key.Index] = false; }
        public bool IsAlive(EcsEntityKey k) => (uint)k.Index < _alive.Length && _alive[k.Index] && _versions[k.Index] == k.Version;
        public bool TryBind(EcsEntityKey k, LfHandle h)
        {
            if (!IsAlive(k) || _handles[k.Index].Raw != 0) return false;
            _handles[k.Index] = h;
            return true;
        }
        public bool TryResolve(EcsEntityKey k, out LfHandle h)
        {
            h = IsAlive(k) ? _handles[k.Index] : default;
            return h.Raw != 0;
        }
        public void Unbind(EcsEntityKey k, LfHandle h)
        {
            if ((uint)k.Index < _versions.Length && _versions[k.Index] == k.Version && _handles[k.Index].Raw == h.Raw)
                _handles[k.Index] = default;
        }
    }
}
