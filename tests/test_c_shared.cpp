// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/c_api.h"
#include "luauflow/buffer.hpp"
#include "luauflow/generated/Core.buffer.gen.hpp"
#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <thread>
#include <chrono>

static_assert(sizeof(LfRuntimeLimitsC) == 48 && offsetof(LfRuntimeLimitsC, MaxEntities) == 28);
static_assert(sizeof(LfRuntimeResourceStatsC) == 384 && offsetof(LfRuntimeResourceStatsC, IntentDenials) == 376);
static_assert(sizeof(LfRuntimeFaultInfoC) == 624 && offsetof(LfRuntimeFaultInfoC, Module) == 48);
static_assert(sizeof(LfRuntimeStatsC) == 72 && offsetof(LfRuntimeStatsC, FrameIndex) == 64);

#define REQUIRE(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (false)

static_assert(sizeof(LfRuntimeConfigC) == 80 && offsetof(LfRuntimeConfigC, EntryModule) == 40);
static_assert(offsetof(LfRuntimeConfigC, DeterministicExecution) == 73);
static_assert(sizeof(LfBufferSlice) == 24 && offsetof(LfBufferSlice, MessageCount) == 16);
static_assert(sizeof(LfQueryArgC) == 24 && offsetof(LfQueryArgC, Value) == 8);
static_assert(sizeof(LfHotReloadResultC) == 272 && offsetof(LfHotReloadResultC, Diagnostic) == 16);
static_assert(sizeof(LfActionTicketC) == 24 && offsetof(LfActionTicketC, StartEpoch) == 20);

namespace
{
struct Host
{
    std::string Bytes;
    LfRuntime* Rt = nullptr;
    uint64_t SchemaHash = 0;
    int Calls = 0;
    uint64_t ObservedNs = 0;
    ~Host() { lf_runtime_destroy(Rt); }

    void Create(bool deterministic)
    {
        LfRuntimeConfigC config;
        lf_runtime_config_init(&config);
        config.EnableNativeCodegen = 0;
        config.DeterministicExecution = deterministic;
        config.UserData = this;
        if (!deterministic)
            config.OnOutboundReady = [](void* ctx, const uint8_t*, uint32_t, uint32_t, uint32_t) {
                const auto start = std::chrono::steady_clock::now();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                static_cast<Host*>(ctx)->ObservedNs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            };
        config.EntryModule = deterministic ? "@game/lockstep" : "@game/queries";
        config.Log = [](void*, uint8_t, const char* text) { std::fprintf(stderr, "%s\n", text); };
        config.ReadScript = [](void* ctx, const char* path, uint8_t** data, size_t* size, uint8_t* compiled, LfVfsFreeFn*) -> int32_t {
            const std::string_view name(path);
            auto dir = std::filesystem::path(__FILE__).parent_path();
            if (name.starts_with("@game/"))
                dir /= "fixtures/host";
            else if (name.starts_with("@luauflow/"))
                dir = dir.parent_path() / "Scripts/LuauFlow";
            else if (name.starts_with("@luauflow-gen/"))
                dir = dir.parent_path() / "Scripts/Generated";
            else
                return 0;
            std::ifstream input(dir / name.substr(name.find('/') + 1), std::ios::binary);
            if (!input)
                return 0;
            auto& bytes = static_cast<Host*>(ctx)->Bytes;
            bytes.assign(std::istreambuf_iterator<char>(input), {});
            *data = reinterpret_cast<uint8_t*>(bytes.data());
            *size = bytes.size();
            *compiled = 0;
            return 1;
        };
        Rt = lf_runtime_create(&config);
        REQUIRE(Rt && lf_runtime_get_state(Rt) == LF_STATE_UNINITIALIZED);
        REQUIRE(lf_runtime_register_script_root(Rt, "game", "Scripts/Game") == 0);
        REQUIRE(lf_runtime_register_core_schemas(Rt, deterministic ? 5u : 0u) == 0);
        uint64_t a = 0, b = 0;
        REQUIRE(lf_runtime_finalize_schemas(Rt, &a) == 0 && a);
        REQUIRE(lf_runtime_finalize_schemas(Rt, &b) == 0 && a == b);
        SchemaHash = a;
    }
};

int32_t Sample(void* data, const LfQueryArgC* args, uint32_t count, LfQueryResultC* out)
{
    auto& host = *static_cast<Host*>(data);
    REQUIRE(count == 4 && args[0].Value.EntityId && args[1].Value.Number == 12.5);
    REQUIRE(args[2].Value.Boolean && args[3].Value.Vec3[2] == 3);
    ++host.Calls;
    LfRuntimeStatsC stats{};
    REQUIRE(lf_runtime_get_stats(host.Rt, &stats, sizeof stats) != 0);
    lf_runtime_destroy(host.Rt);
    REQUIRE(lf_runtime_get_state(host.Rt) == LF_STATE_INVALID && !lf_runtime_get_id(host.Rt));
    REQUIRE(lf_runtime_boot(host.Rt) != 0 && lf_runtime_begin_step(host.Rt, 0.02, 2) != 0);
    REQUIRE(lf_runtime_fault_external(host.Rt, "reentrant") != 0);
    if (host.Calls == 1)
        return -1;
    out->Kind = LF_QUERY_NIL;
    return 0;
}

void QueryTest()
{
    Host host;
    host.Create(false);
    auto* rt = host.Rt;
    uint8_t kinds[]{LF_QUERY_ENTITY, LF_QUERY_NUMBER, LF_QUERY_BOOL, LF_QUERY_VEC3};
    REQUIRE(lf_runtime_register_query(rt, "sample", Sample, &host, kinds, 4, LF_QUERY_NUMBER, 1, 0) == 0);
    kinds[0] = LF_QUERY_NIL;
    REQUIRE(lf_runtime_register_query(rt, "bad", Sample, &host, kinds, 4, LF_QUERY_NUMBER, 1, 0) != 0);
    REQUIRE(lf_runtime_boot(rt) == 0 && lf_runtime_get_id(rt));
    const auto h = lf_entity_create(rt, LF_HOST_TYPE_OBJECT, lf_intern_name(rt, "Agent"), 0, 0);
    LfHandle resolved = 0;
    REQUIRE(lf_handle_resolve_by_id(rt, h, &resolved) != 0);
    REQUIRE(lf_handle_resolve_by_id(rt, lf::Handle{h}.GetEntityId(), &resolved) == 0 && resolved == h);
    LfRuntimeStatsC stats{};
    REQUIRE(lf_runtime_get_stats(rt, &stats, sizeof stats) == 0 && stats.VMBytes > 0);
    const auto before = stats.VMBytes;
    REQUIRE(lf_runtime_get_stats(rt, &stats, 71) != 0 && stats.VMBytes == before);
    REQUIRE(lf_runtime_get_stats(rt, nullptr, sizeof stats) != 0);
    std::thread other([&] { REQUIRE(lf_runtime_get_stats(rt, &stats, sizeof stats) != 0); });
    other.join();
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(lf_runtime_begin_step(rt, 0.02, 1) == 0 && host.Calls == 2);
    REQUIRE(lf_runtime_get_stats(rt, &stats, sizeof stats) != 0);
    lf_runtime_destroy(rt);
    LfBufferSlice borrowed{};
    REQUIRE(lf_outbound_view(rt, &borrowed) == 0 && borrowed.Data);
    REQUIRE(lf_runtime_fault_external(rt, "during borrow") != 0);
    REQUIRE(lf_entity_try_destroy(rt, h, 0) == LF_DESTROY_OK);
    REQUIRE(lf_entity_try_destroy(rt, h, 0) == LF_DESTROY_INVALID);
    lf_runtime_end_step(rt);
    REQUIRE(lf_handle_resolve_by_id(rt, lf::Handle{h}.GetEntityId(), &resolved) != 0);
    REQUIRE(lf_runtime_get_stats(rt, &stats, sizeof stats) == 0);
    REQUIRE(stats.FrameIndex == 1 && stats.NativeStepNanoseconds > 0 && stats.PeakVMBytes >= stats.VMBytes);
    REQUIRE(stats.Reserved == 0 && stats.AllocatedBytes >= before);
    const auto elapsed = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count());
    REQUIRE(host.ObservedNs > 0 && stats.NativeStepNanoseconds + host.ObservedNs <= elapsed);
    LfHotReloadResultC reload{};
    const char* modules[]{"@game/nonexistent"};
    REQUIRE(lf_runtime_hot_reload(rt, modules, 1, &reload) == 0);
    REQUIRE(lf_runtime_fault_external(rt, "expected host error") == 0);
    REQUIRE(lf_runtime_get_state(rt) == LF_STATE_FAULTED);
    REQUIRE(lf_runtime_boot(rt) == 0);
    REQUIRE(lf_runtime_get_stats(rt, &stats, sizeof stats) == 0);
    REQUIRE(stats.FrameIndex == 0 && stats.NativeStepNanoseconds == 0);
}

void RunOracle(const char* destination, bool filtered)
{
    Host host;
    host.Create(true);
    auto* rt = host.Rt;
    if (filtered)
    {
        const uint16_t rules[] = {lf::gen::Core::Id::EmitSignal, lf::gen::CorePresentation::Id::PlayAction,
            lf::gen::CoreDeterminism::Id::StopMoveFixed, lf::gen::CoreDeterminism::Id::MoveToFixed};
        REQUIRE(lf_runtime_set_intent_allowlist(rt, rules, 4) == 0);
    }
    REQUIRE(lf_runtime_configure_determinism(rt, 777, 0) == 0);
    REQUIRE(lf_runtime_configure_deterministic_sim(rt, 1) == 0);
    REQUIRE(lf_runtime_register_action(rt, "Wave", 7, 60) == 0);
    REQUIRE(lf_runtime_register_action(rt, "Wave", 8, 60) != 0);
    const auto wave = lf_intern_name(rt, "Wave");
    REQUIRE(lf_runtime_register_action(rt, "Unexpected", 7, 60) != 0);
    REQUIRE(lf_intern_name(rt, "Wave") == wave);
    REQUIRE(lf_runtime_boot(rt) == 0);
    const auto catalog = lf_runtime_get_action_catalog_hash(rt);
    REQUIRE(catalog && lf_runtime_register_action(rt, "Other", 1, 1) != 0);
    const auto name = lf_intern_name(rt, "Agent");
    REQUIRE(lf_intern_name(rt, "Unexpected") == 0); // Frozen at deterministic boot.
    auto a = lf_entity_create_seeded(rt, LF_HOST_TYPE_OBJECT, name, 1, 0, 123);
    auto b = lf_entity_create_seeded(rt, LF_HOST_TYPE_OBJECT, name, filtered ? 2 : 0, 0, 456);
    REQUIRE(a && b && lf_runtime_set_position_fixed(rt, a, -4000, 2000, 500) == 0);
    REQUIRE(lf_runtime_set_position_fixed(rt, b, 100, 200, 300) == 0);
    REQUIRE(lf_runtime_set_position_fixed(rt, b, (1LL << 53) + 1, 0, 0) != 0);
    REQUIRE(lf_runtime_set_position_fixed(rt, b ^ (3ULL << 56), 1, 2, 3) != 0);
    std::ofstream file(destination, std::ios::binary | (filtered ? std::ios::app : std::ios::trunc));
    REQUIRE(file);
    auto write = [&file](const auto& value) { file.write(reinterpret_cast<const char*>(&value), sizeof(value)); };
    write(catalog);
    write(host.SchemaHash);
    write(lf_runtime_get_policy_hash(rt));
    REQUIRE((lf_runtime_get_policy_hash(rt) != 0) == filtered);
    int results[6]{};
    int64_t position[3]{};
    uint32_t playStart = 0, lastResult = 0;
    int expectedStage = 1;
    for (uint32_t i = 1; i <= 10000; ++i)
    {
        REQUIRE(lf_runtime_begin_step(rt, 0.02, i) == 0);
        LfBufferSlice frame{};
        REQUIRE(lf_outbound_view(rt, &frame) == 0);
        REQUIRE(lf_runtime_set_position_fixed(rt, b, 0, 0, 0) != 0);
        write(frame.Size);
        file.write(reinterpret_cast<const char*>(frame.Data), frame.Size);
        size_t offset = sizeof(lf::FrameHeader);
        int stage = 0;
        for (uint32_t j = 0; j < frame.MessageCount; ++j)
        {
            LfActionTicketC ticket{};
            REQUIRE(lf_acquire_action_ticket(rt, j, &ticket) == LF_TICKET_NO_TICKET_VALID);
            REQUIRE(offset + sizeof(lf::MessageHeader) <= frame.Size);
            auto msg = lf::ReadUnaligned<lf::MessageHeader>(frame.Data + offset);
            offset += sizeof(msg);
            REQUIRE(offset + msg.PayloadSize <= frame.Size);
            if (msg.MessageId == lf::gen::Core::Id::EmitSignal)
            {
                using Signal = lf::gen::Core::EmitSignal;
                REQUIRE(msg.PayloadSize == sizeof(Signal));
                const auto signal = lf::ReadUnaligned<Signal>(frame.Data + offset);
                stage = signal.Param / 10;
                REQUIRE(stage == expectedStage);
                expectedStage = stage % 5 + 1;
                lastResult = i;
                REQUIRE(signal.Param % 10 == (stage == 4 ? 2 : (stage == 5 || (filtered && stage == 2)) ? 1 : 0));
                if (stage == 3)
                    REQUIRE(i == playStart + 3);
                ++results[stage];
            }
            else if (msg.MessageId == lf::gen::CoreDeterminism::Id::MoveToEntityFixed)
                REQUIRE(!filtered);
            else if (msg.MessageId == lf::gen::CorePresentation::Id::PlayAction)
                playStart = i;
            offset += msg.PayloadSize;
        }
        REQUIRE(offset == frame.Size && i - lastResult <= 64);
        lf_runtime_end_step(rt);
        uint64_t hash = 0;
        REQUIRE(lf_runtime_get_frame_hash(rt, i, &hash) == 0);
        REQUIRE(lf_runtime_get_position_fixed(rt, b, position, position + 1, position + 2) == 0);
        if (stage == 1)
            REQUIRE(position[0] >= 12000 && position[0] <= 17000 && position[1] == -3000 && position[2] == 120);
        if (filtered && stage == 2) REQUIRE(position[0] >= 12000 && position[0] <= 17000);
        if (!filtered && stage == 2)
            REQUIRE(position[0] == -4000 && position[1] == 2000 && position[2] == 500);
        write(hash);
        write(position);
    }
    for (int i = 1; i <= 5; ++i)
        REQUIRE(results[i] > 50);
    LfRuntimeResourceStatsC stats{};
    stats.Size = sizeof(stats);
    stats.Version = 1;
    REQUIRE(lf_runtime_get_resource_stats(rt, &stats) == 0);
    REQUIRE(filtered ? stats.IntentDenials > 50 : !stats.IntentDenials);
    file.flush();
    REQUIRE(file.good());
    std::printf("10000 frames, catalog %016llx, move/follow/play/stop/fail %d/%d/%d/%d/%d\n",
        static_cast<unsigned long long>(catalog), results[1], results[2], results[3], results[4], results[5]);
}
}

int main(int argc, char** argv)
{
    REQUIRE(lf_get_abi_version() == LF_ABI_VERSION && argc == 2);
    QueryTest();
    RunOracle(argv[1], false);
    RunOracle(argv[1], true);
}
