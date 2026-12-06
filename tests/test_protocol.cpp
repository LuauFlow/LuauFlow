// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"

#include <algorithm>
#include <array>

namespace acceptance
{
namespace
{
constexpr auto GoldenHash = 0x94D51253A553B371ull;
constexpr std::uint32_t GoldenFrame = 0xFFFFFFFE;
constexpr Handle GoldenHost{0xA75B123456654321ull};
constexpr Handle GoldenId{GoldenHost.GetEntityId()};
constexpr NameId GoldenName = 0x12345678;

std::string CSharpSource(std::string_view filename)
{
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();
    return ReadTextFile(root / "csharp/LuauFlow.Protocol.Tests" / filename);
}

std::vector<std::uint8_t> HexBytes(std::string_view text)
{
    REQUIRE(text.size() % 2 == 0);
    const auto digit = [](char ch) {
        REQUIRE((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F'));
        return ch <= '9' ? ch - '0' : ch - 'A' + 10;
    };
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(digit(text[i]) * 16 + digit(text[i + 1])));
    return bytes;
}

std::string_view NextQuoted(std::string_view& source)
{
    const auto start = source.find('"');
    REQUIRE(start != source.npos);
    const auto end = source.find('"', start + 1);
    REQUIRE(end != source.npos);
    const auto value = source.substr(start + 1, end - start - 1);
    source.remove_prefix(end + 1);
    return value;
}

std::vector<std::uint8_t> ReadFrameGolden(std::string_view source, std::string_view marker)
{
    const auto start = source.find(marker);
    REQUIRE(start != source.npos);
    source.remove_prefix(start + marker.size());
    const auto stop = source.find(';');
    REQUIRE(stop != source.npos);
    source = source.substr(0, stop);
    std::string hex;
    while (source.find('"') != source.npos)
        hex += NextQuoted(source);
    return HexBytes(hex);
}

void AppendLuauBytes(std::string& code, std::span<const std::uint8_t> bytes)
{
    constexpr std::string_view digits = "0123456789ABCDEF";
    code += '"';
    for (auto byte : bytes)
    {
        code += "\\x";
        code += digits[byte >> 4];
        code += digits[byte & 15];
    }
    code += '"';
}

template<class T>
void Append(std::vector<std::uint8_t>& frame, const T& value)
{
    const auto offset = frame.size();
    frame.resize(offset + sizeof(T));
    std::memcpy(frame.data() + offset, &value, sizeof(T));
}

template<class T>
void AppendMessage(std::vector<std::uint8_t>& frame, Handle target, const T& payload)
{
    Append(frame, MessageHeader{T::MessageId, T::WireSize, static_cast<std::uint32_t>(target.Raw),
        static_cast<std::uint32_t>(target.Raw >> 32)});
    Append(frame, payload);
}

void CheckOutboundFrame(BufferSlice output, const SchemaRegistry& schema)
{
    FrameReader reader(output);
    auto view = reader.Next();
    const auto move = Payload<Det::MoveToEntityFixed>(view);
    REQUIRE(view.Target == GoldenId && move.Token == GoldenName && move.SpeedMode == 36);
    REQUIRE(ReadUnaligned<Handle>(view.Payload + offsetof(Det::MoveToEntityFixed, GoalEntity)) == GoldenId);
    REQUIRE(ReadUnaligned<Fixed>(view.Payload + offsetof(Det::MoveToEntityFixed, AcceptRadius)).Raw == Fixed::MaxRaw);
    view = reader.Next();
    const auto mirror = Payload<Presentation::SetSyncedState>(view);
    REQUIRE(view.Target == GoldenId && static_cast<std::uint32_t>(mirror.StateFlags) == 9 && mirror.Stance == 2);
    REQUIRE(mirror.ActionId == 3 && mirror.ActionCounter == 4 && mirror.Reserved == 5);
    REQUIRE(ReadUnaligned<Handle>(view.Payload + offsetof(Presentation::SetSyncedState, LookAt)) == GoldenId);
    view = reader.Next();
    REQUIRE(view.MessageId == Det::StopMoveFixed::MessageId && view.Target == GoldenId && view.PayloadSize == 0);
    view = reader.Next();
    const auto log = Payload<Core::DebugLog>(view);
    REQUIRE(view.Target.IsZero() && log.Level == 17 && log.Text == GoldenName);
    REQUIRE(ReadUnaligned<Fixed>(view.Payload + offsetof(Core::DebugLog, Value)).Raw == 1);
    reader.ExpectEnd();

    OutboundBuffer validator(static_cast<std::uint32_t>(output.Size), static_cast<std::uint32_t>(output.Size));
    const auto restore = [&] { std::memcpy(validator.Storage().Data(), output.Data, output.Size); };
    const auto reject = [&](std::size_t size, std::uint32_t count) {
        REQUIRE(validator.Validate(size, count, schema) == BufferStatus::InvalidFrame);
        REQUIRE(validator.View().Data == nullptr);
    };
    restore();
    REQUIRE(validator.Validate(output.Size, 4, schema) == BufferStatus::Ok);
    reject(output.Size - 1, 4);
    reject(output.Size + 1, 4);
    reject(output.Size, 3);
    for (const auto replacement : {std::uint16_t{0xFFFF}, Det::DamagedFixed::MessageId,
             Det::MoveToFixed::MessageId})
    {
        restore();
        std::memcpy(validator.Storage().Data() + sizeof(FrameHeader), &replacement, sizeof(replacement));
        reject(output.Size, 4);
    }
    restore();
    const Fixed invalid{Fixed::MaxRaw + 1};
    std::memcpy(validator.Storage().Data() + sizeof(FrameHeader) + sizeof(MessageHeader) +
        offsetof(Det::MoveToEntityFixed, AcceptRadius), &invalid, sizeof(invalid));
    reject(output.Size, 4);
    restore();
    validator.Storage().Data()[offsetof(FrameHeader, Flags)] = 0;
    reject(output.Size, 4);
}
}

void FullCoreSchema()
{
    // The generator tests execute the YAML canonicalization, direction/extension
    // rules and project metadata cases. Here those built-in schemas meet the VM.
    World core;
    core.SetEntry(R"lua(
assert(boot.modules.Core and not boot.modules.CorePresentation)
assert(not boot.modules.CoreRealtime and not boot.modules.CoreDeterminism)
)lua");
    core.Boot();
    REQUIRE(core.Vm.GetSchemaRegistry().GetCombinedHash() == 0x6F2E702F2FCB0DE4ull);
    const auto* cancel = core.Vm.GetSchemaRegistry().FindMessageMeta(Core::CancelAction::MessageId);
    REQUIRE(cancel && cancel->Dir == BufferDir::Outbound && !cancel->HasAsyncToken);
    core.Step();
}

void CrossLangBinaryFixture()
{
    // FrameTests.cs and WireTests.cs own the existing C# golden data. Consume
    // their literals directly so the three language gates exercise identical bytes.
    const auto csharpFrames = CSharpSource("FrameTests.cs");
    const auto inbound = ReadFrameGolden(csharpFrames, "const string InboundHex =");
    const auto outbound = ReadFrameGolden(csharpFrames, "const string OutboundHex =");
    std::vector<std::uint8_t> oddFrame(1 + sizeof(FrameHeader));
    AppendMessage(oddFrame, GoldenHost, Core::EntitySpawned{GoldenName, 0xAB987654, 0xF1E2D3C4, 0xDDEE});
    AppendMessage(oddFrame, GoldenHost, Det::DamagedFixed{GoldenHost, {Fixed::MinRaw + 1}, GoldenName});
    AppendMessage(oddFrame, {}, Realtime::MovementEvent{0x3A, -2.5f});
    FrameHeader header;
    header.Flags = FrameHeader::SortedFlag;
    header.SchemaHashLo = static_cast<std::uint32_t>(GoldenHash);
    header.SchemaHashHi = static_cast<std::uint32_t>(GoldenHash >> 32);
    header.FrameIndex = GoldenFrame;
    header.MessageCount = 3;
    header.PayloadBytes = static_cast<std::uint32_t>(oddFrame.size() - 1 - sizeof(FrameHeader));
    std::memcpy(oddFrame.data() + 1, &header, sizeof(header));
    REQUIRE(std::ranges::equal(std::span(oddFrame).subspan(1), inbound));
    const auto fromOdd = ReadUnaligned<FrameHeader>(oddFrame.data() + 1);
    REQUIRE(fromOdd.FrameIndex == GoldenFrame && fromOdd.MessageCount == 3);

    std::string code = "local cppFrame = ";
    AppendLuauBytes(code, oddFrame);
    code += "\nlocal fixedVectors = {\n";
    const auto csharpWire = CSharpSource("WireTests.cs");
    const auto method = csharpWire.find("public void FixedBoundsMatchGoldenInt64Bytes(");
    REQUIRE(method != csharpWire.npos);
    const auto tests = csharpWire.rfind("[TestMethod]", method);
    REQUIRE(tests != csharpWire.npos);
    std::string_view vectors(csharpWire.data() + tests, method - tests);
    constexpr std::int64_t expected[] = {0, 1, Fixed::MinRaw - 1, Fixed::MinRaw,
        Fixed::MinRaw + 1, Fixed::MaxRaw, Fixed::MaxRaw + 1};
    for (const auto raw : expected)
    {
        const auto bytes = HexBytes(NextQuoted(vectors));
        REQUIRE(bytes.size() == sizeof(Fixed));
        std::array<std::uint8_t, sizeof(Fixed) + 1> odd{};
        std::memcpy(odd.data() + 1, bytes.data(), bytes.size());
        const auto value = ReadUnaligned<Fixed>(odd.data() + 1);
        REQUIRE(value.Raw == raw && value.IsInValidRange() == (raw >= Fixed::MinRaw && raw <= Fixed::MaxRaw));
        code += "    {";
        AppendLuauBytes(code, odd);
        code += value.IsInValidRange() ? ", " + std::to_string(raw) + "},\n" : ", false},\n";
    }
    REQUIRE(vectors.find("[DataRow") == vectors.npos);
    code += "}\n";
    code += ReadTextFile(std::filesystem::path(__FILE__).parent_path() / "fixtures/protocol.luau");

    World world(true);
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    Realtime::RegisterSchema(world.Vm.GetSchemaRegistry());
    Det::RegisterSchema(world.Vm.GetSchemaRegistry());
    world.SetEntry(code);
    world.Boot();
    const auto frame = world.Vm.BeginStep(0.01, GoldenFrame);
    REQUIRE(frame.Status == StepStatus::Ok && frame.MessageCount == 4);
    const auto output = world.Vm.GetOutboundView();
    REQUIRE(std::ranges::equal(std::span(output.Data, output.Size), outbound));
    CheckOutboundFrame(output, world.Vm.GetSchemaRegistry());
    world.Vm.EndStep();
}

void SchemaHashPolicies()
{
    using RegisterSchema = void (*)(SchemaRegistry&);
    const std::pair<RegisterSchema, std::string_view> optional[] = {
        {Presentation::RegisterSchema, "CorePresentation"},
        {Realtime::RegisterSchema, "CoreRealtime"},
        {Det::RegisterSchema, "CoreDeterminism"},
    };
    for (const auto& [registerModule, name] : optional)
    {
        World world(true);
        registerModule(world.Vm.GetSchemaRegistry());
        world.SetEntry("assert(boot.modules.Core and boot.modules." + std::string(name) + ")");
        world.Boot();
        REQUIRE(world.Vm.GetSchemaRegistry().GetModuleCount() == 2);
        world.Step();
    }
    World all(true);
    for (const auto& [registerModule, name] : optional)
    {
        REQUIRE(!name.empty());
        registerModule(all.Vm.GetSchemaRegistry());
    }
    all.SetEntry(R"lua(
assert(boot.modules.Core and boot.modules.CorePresentation and boot.modules.CoreRealtime and boot.modules.CoreDeterminism)
)lua");
    all.Boot();
    REQUIRE(all.Vm.GetSchemaRegistry().GetCombinedHash() == GoldenHash);
    all.Step();

    World mismatch;
    mismatch.SetEntry(R"lua(
local altered = table.clone(boot.schemaHashes.Core)
altered.SchemaHashLo = altered.SchemaHashLo + 1
boot = { stepLoop = boot.stepLoop, schemaHashes = { Core = altered } }
)lua");
    REQUIRE(!mismatch.Vm.Boot(mismatch.Config));
    REQUIRE(mismatch.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(mismatch.Vfs.Log.find("SchemaHash mismatch") != std::string::npos);
    REQUIRE(mismatch.Vfs.Bytes == 0);
    mismatch.SetEntry("");
    mismatch.Boot();
    mismatch.Step();

    World imports;
    constexpr std::string_view missing[] = {"CorePresentation"};
    REQUIRE(imports.Vm.GetSchemaRegistry().Register("Acceptance", 1, missing, true, {}, {}) == SchemaStatus::Ok);
    REQUIRE(!imports.Vm.Boot(imports.Config) && imports.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(imports.Vfs.Released == 0 && imports.Vfs.Allocations == 0);
}

void ConfigValidationAndPresets()
{
    // The standalone core exposes RuntimeConfig and schema/AST validation.
    // Host policy presets are exercised by the UE bridge tests.
    World invalid;
    invalid.SetEntry("");
    invalid.Config.MaxBufferBytes = 57;
    REQUIRE(!invalid.Vm.Boot(invalid.Config) && invalid.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(invalid.Vfs.Allocations == 0);
    invalid.Config.MaxBufferBytes = 58;
    invalid.Boot();
    invalid.Step();

    World builtinValidator;
    builtinValidator.SetEntry("");
    builtinValidator.Config.DeterministicExecution = true;
    builtinValidator.Boot();
    REQUIRE(builtinValidator.Vm.Step(0.05, 1).Status == StepStatus::Ok);

    World realtime(true);
    realtime.SetEntry("");
    Realtime::RegisterSchema(realtime.Vm.GetSchemaRegistry());
    realtime.EnableDeterministicExecution();
    REQUIRE(!realtime.Vm.Boot(realtime.Config) && realtime.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(realtime.Vfs.Allocations == 0);
}
}
