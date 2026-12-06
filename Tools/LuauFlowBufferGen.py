# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Generate packed C++, Luau and C# protocols from LuauFlow Buffer IDL."""

from __future__ import annotations

import argparse
import json
import os
import re
import stat
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path


COPYRIGHT = "Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0."
TARGETS = ("cpp", "luau", "csharp")
SUFFIX = {"cpp": "hpp", "luau": "luau", "csharp": "cs"}
OUTPUT_DIR = {
    "cpp": "include/luauflow/generated",
    "luau": "Scripts/Generated",
    "csharp": "csharp/LuauFlow.Protocol/Generated",
}
CORE_RANGES = {
    "Core": (0x0001, 0x00FF),
    "CoreRealtime": (0x0100, 0x01FF),
    "CorePresentation": (0x0200, 0x02FF),
    "CoreDeterminism": (0x0F00, 0x0FFF),
}
EXTENSION_RANGES = ((0x1000, 0x1FFF), (0x2000, 0x2FFF), (0x3000, 0x3FFF),
                    (0x8000, 0xFFFF))
LUAU_KEYWORDS = set("""
    and break do else elseif end false for function if in local nil not or repeat
    return then true until while
""".split())
RESERVED_WORDS = LUAU_KEYWORDS | set("""
    alignas alignof and and_eq asm assert atomic_cancel atomic_commit atomic_noexcept
    auto bitand bitor bool break case catch char char8_t char16_t char32_t class
    compl concept const const_cast consteval constexpr constinit continue co_await
    co_return co_yield decltype default delete do double dynamic_cast else enum
    explicit export extern false float for friend goto if import inline int long
    module mutable namespace new noexcept not not_eq nullptr operator or or_eq private protected
    public reflexpr register reinterpret_cast requires return short signed sizeof
    static static_assert static_cast struct switch synchronized template this
    thread_local throw true try typedef typeid typename union unsigned using
    virtual void volatile wchar_t while xor xor_eq
    abstract as base byte checked decimal delegate event finally fixed foreach implicit in
    interface internal is lock null object out override params readonly ref sbyte
    sealed stackalloc string uint ulong unchecked unsafe ushort
    add alias allows ascending args async await by closed descending dynamic equals extension field
    file from get global group init into join let managed nameof nint notnull nuint
    on orderby partial record remove required safe scoped select set unmanaged value var when
    where with yield
    type typeof
    check verify min max GetObject SendMessage Yield
""".split())
FIELD_RESERVED = {"Id", "MessageId", "WireSize", "Dir", "Size", "Target",
                  "TryRead", "TryWrite"}
MESSAGE_RESERVED = {"MessageId", "WireSize", "Dir", "TryRead", "TryWrite"}
MODULE_RESERVED = {"Id", "SchemaHash", "RegisterSchema", "Messages", "Imports",
                   "FlagExtensions", "Deterministic", "ExtendFlags", "Module",
                   "SchemaHashLo", "SchemaHashHi", "Meta", "ExtendsFlags"}
IDENTIFIER = re.compile(r"[A-Za-z][A-Za-z0-9_]*")
PASCAL = re.compile(r"[A-Z][A-Za-z0-9]*")
INTEGER = re.compile(r"[+-]?(?:0[xX][0-9a-fA-F]+|[0-9]+)")
YAML_NODE_PROPERTY = re.compile(r"[&*]([^\s\[\]{},]+)(?:[ \t]+(.*))?")
YAML_DOCUMENT_MARKERS = ("---", "...")


class SchemaError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise SchemaError(message)


# The IDL uses plain, quoted and block scalars, ordered mappings and sequences,
# flow collections, document markers, anchors and aliases.
def punctuation(text, delimiters, comment=False):
    """Yield top-level punctuation outside quoted strings and flow collections."""
    brackets = []
    quote = None
    index = 0
    while index < len(text):
        char = text[index]
        previous = text[index - 1] if index else ""
        if quote:
            if quote == '"' and char == "\\":
                index += 2
                continue
            if char == quote:
                if quote == "'" and text[index + 1:index + 2] == "'":
                    index += 2
                    continue
                quote = None
        elif char == "#" and (not index or previous.isspace()):
            if comment:
                yield index
                return
        elif char in "\"'" and (not index or previous.isspace() or previous in ":,[{"):
            quote = char
        elif char in "[{":
            brackets.append("]" if char == "[" else "}")
        elif char in "]}" and brackets:
            require(char == brackets.pop(), "mismatched flow delimiters")
        elif not brackets and char in delimiters:
            yield index
        index += 1
    if not comment:
        require(not quote and not brackets, "unclosed quote or flow collection")


def without_comment(text):
    comment_at = next(punctuation(text, "", comment=True), len(text))
    return text[:comment_at].rstrip()


def flow_items(text):
    start = 0
    for end in punctuation(text, ","):
        item = text[start:end].strip()
        require(item, "empty flow item")
        yield item
        start = end + 1
    if text[start:].strip():
        yield text[start:].strip()


def mapping_pair(text):
    anchor = YAML_NODE_PROPERTY.fullmatch(text) if text.startswith("&") else None
    node = (anchor[2] or "") if anchor else text
    if node.startswith(("[", "{")):
        return None
    for colon in punctuation(text, ":"):
        key, value = text[:colon].rstrip(), text[colon + 1:]
        quoted_key = node.startswith(('"', "'")) and key.endswith(('"', "'"))
        if not value or value[0].isspace() or quoted_key:
            return key, value.strip()
    return None


def insert(mapping, key, value):
    require(isinstance(key, str) and key, "mapping key must be a nonempty string")
    require(key not in mapping, f"duplicate key {key!r}")
    mapping[key] = value


class YamlSubset:
    def __init__(self, text):
        self.lines = text.split("\n")
        self.index = 0
        self.anchors = {}

    def peek(self):
        while self.index < len(self.lines):
            line = self.lines[self.index]
            stripped = line.lstrip(" ")
            if not stripped or stripped.startswith("#"):
                self.index += 1
                continue
            require(not stripped.startswith("\t"), "use spaces for YAML indentation")
            return len(line) - len(stripped), without_comment(stripped)
        return -1, ""

    @staticmethod
    def sequence_item(text):
        return text == "-" or text.startswith("- ")

    def anchored(self, text, read_content):
        if not text.startswith("&"):
            return read_content(text)
        match = YAML_NODE_PROPERTY.fullmatch(text)
        require(match is not None, "invalid YAML anchor")
        name, content = match.groups()
        content = content or ""
        require(not content.startswith(("&", "*")), "invalid YAML anchor content")
        # Bind before reading descendants so a nested anchor of the same name takes precedence.
        binding = []
        self.anchors[name] = binding
        value = read_content(content)
        binding.append(value)
        return value

    def inline_value(self, text):
        return self.anchored(text, self.inline_content)

    def inline_content(self, text):
        if text.startswith("*"):
            match = YAML_NODE_PROPERTY.fullmatch(text)
            require(match is not None and match[2] is None, "invalid YAML alias")
            name = match[1]
            require(name in self.anchors, f"undefined YAML alias {name!r}")
            binding = self.anchors[name]
            require(binding, f"recursive YAML alias {name!r} is not supported in Buffer IDL")
            return binding[0]
        if text.startswith("["):
            require(text.endswith("]"), "unclosed flow sequence")
            return [self.inline_value(item) for item in flow_items(text[1:-1])]
        if text.startswith("{"):
            require(text.endswith("}"), "unclosed flow mapping")
            result = {}
            for item in flow_items(text[1:-1]):
                pair = mapping_pair(item)
                require(pair is not None and pair[1], "expected key and value in flow mapping")
                insert(result, self.inline_value(pair[0]), self.inline_value(pair[1]))
            return result
        if text.startswith('"'):
            try:
                return json.loads(text)
            except ValueError as error:
                raise SchemaError(f"invalid double-quoted scalar: {error}") from error
        if text.startswith("'"):
            require(re.fullmatch(r"'(?:[^']|'')*'", text), "invalid single-quoted scalar")
            return text[1:-1].replace("''", "'")
        if INTEGER.fullmatch(text):
            try:
                return int(text, 16 if "x" in text.lower() else 10)
            except ValueError as error:
                raise SchemaError("integer literal exceeds the supported size") from error
        if text.lower() in ("true", "false"):
            return text.lower() == "true"
        if text.lower() in ("", "null", "~"):
            return None
        require(not text.startswith("!"), "YAML tags are unsupported")
        return text

    def scalar(self, text, indent):
        if text in ("|", "|-", "|+", ">", ">-", ">+"):
            return self.block_scalar(text, indent)
        if text.startswith(("[", "{")):
            while True:
                try:
                    list(punctuation(text, ""))
                except SchemaError as error:
                    if str(error) != "unclosed quote or flow collection":
                        raise
                    next_indent, rest = self.peek()
                    require(next_indent >= indent and rest, str(error))
                    text += " " + rest
                    self.index += 1
                else:
                    break
        return self.inline_content(text)

    def block_scalar(self, style, indent):
        lines = []
        content_indent = None
        while self.index < len(self.lines):
            line = self.lines[self.index]
            if line.strip():
                width = len(line) - len(line.lstrip(" "))
                if width <= indent:
                    break
                if content_indent is None:
                    content_indent = width
                require(width >= content_indent, "invalid block scalar indentation")
            lines.append(line[content_indent or 0:] if line.strip() else "")
            self.index += 1
        if self.index == len(self.lines) and lines and not self.lines[-1]:
            lines.pop()  # split() exposes the final newline as an extra empty element.
        chunks = []
        for index, line in enumerate(lines):
            following = lines[index + 1] if index + 1 < len(lines) else ""
            fold = style.startswith(">") and line and following and not (
                line.startswith(" ") or following.startswith(" "))
            chunks.append(line + (" " if fold else "\n"))
        result = "".join(chunks)
        if style.endswith("-"):
            return result.rstrip("\n")
        if not style.endswith("+") and result:
            return result.rstrip("\n") + "\n"
        return result

    def block_value(self, text, indent, *, indentless_sequence=False):
        if text:
            return self.scalar(text, indent)
        next_indent, following = self.peek()
        if next_indent > indent or (indentless_sequence and next_indent == indent
                                    and self.sequence_item(following)):
            return self.block(next_indent)
        return None

    def mapping(self, indent, first=None):
        result = {}
        while True:
            if first is not None:
                content, first = first, None
            else:
                width, content = self.peek()
                if (width != indent or self.sequence_item(content)
                        or (width == 0 and content in YAML_DOCUMENT_MARKERS)):
                    break
                self.index += 1
            # Stop scanning at the key separator, before parsing a possibly
            # multiline flow value.
            pair = mapping_pair(content)
            require(pair is not None, "expected a YAML mapping entry")
            key, value = pair
            key = self.inline_value(key)
            value = self.anchored(value, lambda text: self.block_value(text, indent, indentless_sequence=True))
            insert(result, key, value)
        return result

    def block(self, indent, inline=None):
        if inline is None:
            _, text = self.peek()
            if self.sequence_item(text):
                return self.sequence(indent)
            if mapping_pair(text) is not None:
                return self.mapping(indent)
            self.index += 1
        else:
            text = inline

        def read_content(body):
            if body:
                return self.scalar(body, indent)
            width, following = self.peek()
            if width < indent or (width == 0 and following in YAML_DOCUMENT_MARKERS):
                return None
            return self.block(width)

        return self.anchored(text, read_content)

    def sequence(self, indent):
        result = []
        while True:
            width, content = self.peek()
            if width != indent or not self.sequence_item(content):
                break
            self.index += 1
            body = content[1:].lstrip()
            body_indent = indent + len(content) - len(body)
            if mapping_pair(body) is not None:
                result.append(self.mapping(body_indent, body))
            else:
                result.append(self.anchored(body, lambda text: self.block_value(text, indent)))
        return result

    def parse(self):
        indent, text = self.peek()
        require(indent == 0, "expected a YAML document at indentation 0")
        if text == "---" or text.startswith(("--- ", "---\t")):
            self.index += 1
            result = self.block(0, text[3:].lstrip())
        else:
            result = self.block(0)
        if self.peek() == (0, "..."):
            self.index += 1
        require(self.peek()[0] == -1, "unexpected YAML indentation or trailing data")
        return result


@dataclass(frozen=True)
class Primitive:
    size: int
    cpp: str
    csharp: str
    signed: bool = False


PRIMITIVES = {
    "bool": Primitive(1, "std::uint8_t", "byte"),
    "i8": Primitive(1, "std::int8_t", "sbyte", True),
    "u8": Primitive(1, "std::uint8_t", "byte"),
    "i16": Primitive(2, "std::int16_t", "short", True),
    "u16": Primitive(2, "std::uint16_t", "ushort"),
    "i32": Primitive(4, "std::int32_t", "int", True),
    "u32": Primitive(4, "std::uint32_t", "uint"),
    "f32": Primitive(4, "float", "float"),
    "f64": Primitive(8, "double", "double"),
    "fixed": Primitive(8, "lf::Fixed", "global::LuauFlow.Protocol.LfFixed"),
    "vec3": Primitive(12, "lf::Vec3f", "global::LuauFlow.Protocol.LfVec3f"),
    "fvec3": Primitive(24, "lf::FixedVec3", "global::LuauFlow.Protocol.LfFixedVec3"),
    "handle": Primitive(8, "lf::Handle", "global::LuauFlow.Protocol.LfHandle"),
    "name": Primitive(4, "lf::NameId", "global::LuauFlow.Protocol.LfNameId"),
}
INTEGER_TYPES = {"i8", "u8", "i16", "u16", "i32", "u32"}
FLOAT_TYPES = {"f32", "f64", "vec3"}


@dataclass(frozen=True)
class TypeDef:
    module: str
    name: str
    underlying: str
    values: tuple[tuple[str, int], ...]
    is_flags: bool

    @property
    def qualified(self):
        return f"{self.module}.{self.name}"


@dataclass(frozen=True)
class Field:
    name: str
    primitive: str
    definition: TypeDef | None
    count: int | None
    offset: int

    @property
    def wire_type(self):
        scalar = self.primitive if self.definition is None else (
            f"{self.definition.qualified}:{self.primitive}")
        return scalar if self.count is None else f"{scalar}[{self.count}]"


@dataclass(frozen=True)
class Message:
    name: str
    id: int
    direction: str
    dispatch: str
    async_token: str
    token_offset: int
    wire_size: int
    fields: tuple[Field, ...]


@dataclass
class Protocol:
    name: str
    source: Path
    root: Path
    id_range: tuple[int, int]
    deterministic: bool
    imports: tuple[str, ...]
    targets: tuple[str, ...]
    directories: dict[str, Path]
    csharp_namespace: str
    definitions: dict[str, TypeDef]
    extends_flags: str | None
    declaration: list
    messages: list[Message] = field(default_factory=list)
    extension_mask: int = 0
    canonical: str = ""
    schema_hash: int = 0

    def output(self, target):
        return self.directories[target] / f"{self.name}.buffer.gen.{SUFFIX[target]}"


def as_map(value, label, keys=None, required=()):
    require(isinstance(value, dict), f"{label} must be a mapping")
    if keys is not None:
        unknown = value.keys() - set(keys)
        require(not unknown, f"{label} has unknown keys: {', '.join(sorted(unknown))}")
    missing = set(required) - value.keys()
    require(not missing, f"{label} is missing: {', '.join(sorted(missing))}")
    return value


def as_list(value, label):
    require(isinstance(value, list), f"{label} must be a sequence")
    return value


def identifier(value, label, *, pascal=False, reserved=()):
    require(isinstance(value, str), f"invalid {label}: {value!r}")
    require(value not in RESERVED_WORDS and value not in reserved, f"reserved {label}: {value!r}")
    pattern = PASCAL if pascal else IDENTIFIER
    require(pattern.fullmatch(value), f"invalid {label}: {value!r}")
    return value


def string_list(value, label):
    names = as_list(value, label)
    require(all(isinstance(name, str) for name in names), f"{label} must contain strings")
    require(len(names) == len(set(names)), f"{label} contains duplicates")
    return tuple(sorted(names))


def read_definitions(data, module):
    definitions = {}
    for key in ("enums", "flags"):
        is_flags = key == "flags"
        for name, entry in as_map(data.get(key, {}), key).items():
            identifier(name, "type name", reserved=MODULE_RESERVED | PRIMITIVES.keys()
                       | {module, f"{module}Schema", "lf", "std"})
            spec = as_map(entry, name, ("type", "values", "bits") if is_flags else ("type", "values"),
                          ("type",))
            underlying = spec["type"]
            require(isinstance(underlying, str) and underlying in INTEGER_TYPES,
                    f"{name} must use an integer underlying type")
            require(("values" in spec) != ("bits" in spec), f"{name} needs exactly one values/bits entry")
            entries = spec.get("values", spec.get("bits"))
            if not is_flags and isinstance(entries, list):
                entries = {identifier(item, "enum member"): number for number, item in enumerate(entries)}
                require(len(entries) == len(spec["values"]), f"{name} has duplicate enum members")
            entries = as_map(entries, f"{name} values")
            require(entries, f"{name} must declare at least one value")
            primitive = PRIMITIVES[underlying]
            bit_count = primitive.size * 8
            min_value = -(1 << (bit_count - 1)) if primitive.signed else 0
            max_value = (1 << (bit_count - int(primitive.signed))) - 1
            if is_flags:
                min_value, max_value = 0, bit_count - 1
            for member, value in entries.items():
                identifier(member, "flag member" if is_flags else "enum member",
                           reserved={name, "value__"})
                require(type(value) is int and min_value <= value <= max_value,
                        f"{name}.{member} is outside the {underlying} range")
            require(len(set(entries.values())) == len(entries),
                    f"{name} has duplicate {'bit indices' if is_flags else 'enum values'}")
            require(name not in definitions, f"duplicate type {name}")
            definitions[name] = TypeDef(module, name, underlying, tuple(
                sorted(entries.items(), key=lambda item: item[1])), is_flags)
    return definitions


def read_protocol(source, root):
    parser = YamlSubset(source.read_text(encoding="utf-8-sig"))
    try:
        data = parser.parse()
    except (SchemaError, RecursionError) as error:
        raise SchemaError(f"YAML near line {min(parser.index + 1, len(parser.lines))}: {error}") from error
    as_map(data, "schema", ("schema", "module", "id_range", "deterministic", "imports",
                            "targets", "output", "enums", "flags", "extends_flags", "messages"),
           ("schema", "module", "id_range", "deterministic", "targets", "messages"))
    require(type(data["schema"]) is int and data["schema"] == 1, "schema version must be 1")
    module = identifier(data["module"], "module", reserved={"lf", "std"})
    require(source.name == f"{module}.buffer.yaml", f"expected filename {module}.buffer.yaml")
    id_range = as_list(data["id_range"], "id_range")
    require(len(id_range) == 2 and all(type(value) is int for value in id_range)
            and 1 <= id_range[0] <= id_range[1] <= 0xFFFF, "invalid id_range")
    segments = EXTENSION_RANGES
    if module in CORE_RANGES:
        segments = (CORE_RANGES[module],)
    elif module.startswith("Core"):
        segments = ((0x0300, 0x0EFF),)
    require(any(lo <= id_range[0] <= id_range[1] <= hi for lo, hi in segments),
            f"id_range is outside the allocated segment for {module}")
    deterministic = data["deterministic"]
    require(type(deterministic) is bool, "deterministic must be a boolean")
    imports = string_list(data.get("imports", []), "imports")
    for name in imports:
        identifier(name, "import")
    targets = string_list(data["targets"], "targets")
    require(targets and set(targets) <= set(TARGETS), "targets must contain cpp, luau and/or csharp")
    output = as_map(data.get("output", {}), "output",
                    (*(f"{target}_dir" for target in TARGETS), "csharp_namespace"))
    directories = {}
    for target, default in OUTPUT_DIR.items():
        value = output.get(f"{target}_dir", default)
        require(isinstance(value, str) and value, f"output.{target}_dir must be a path")
        relative = Path(value)
        require(not relative.anchor and ".." not in relative.parts,
                f"output.{target}_dir must stay within the project or plugin root")
        directory = (root / relative).resolve()
        require(directory.is_relative_to(root), f"output.{target}_dir resolves outside the root")
        directories[target] = directory
    namespace = output.get("csharp_namespace", f"LuauFlow.Protocol.{module}")
    require(isinstance(namespace, str), "csharp_namespace must be a dotted identifier")
    for part in namespace.split("."):
        identifier(part, "C# namespace segment")
    extends_flags = data.get("extends_flags")
    if "extends_flags" in data:
        require(isinstance(extends_flags, str) and len(extends_flags.split(".")) == 2,
                "extends_flags must name ImportedModule.Flags")
    return Protocol(module, source, root, tuple(id_range), deterministic, imports, targets,
                    directories, namespace, read_definitions(data, module), extends_flags,
                    as_list(data["messages"], "messages"))


def resolve_field(entry, protocol, modules, offset):
    entry = as_map(entry, "field", ("name", "type"), ("name", "type"))
    name = identifier(entry["name"], "field name", pascal=True, reserved=FIELD_RESERVED)
    type_name = entry["type"]
    pattern = r"([A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)?)(?:\[([1-9][0-9]{0,4})\])?"
    match = re.fullmatch(pattern, type_name) if isinstance(type_name, str) else None
    require(match is not None, f"invalid fixed-width type for {name}: {type_name!r}")
    type_name, count = match.groups()
    definition = None
    if type_name not in PRIMITIVES:
        if "." in type_name:
            owner, local_name = type_name.split(".")
            scopes = [owner] if owner in (protocol.name, *protocol.imports) else []
        else:
            local_name = type_name
            scopes = [protocol.name] if local_name in protocol.definitions else protocol.imports
        matches = [modules[scope].definitions[local_name] for scope in scopes
                   if local_name in modules[scope].definitions]
        require(matches, f"unknown type {type_name!r} for {name}")
        require(len(matches) == 1, f"ambiguous imported type {type_name!r}; qualify its module")
        definition = matches[0]
        type_name = definition.underlying
    return Field(name, type_name, definition, int(count) if count is not None else None, offset)


def read_message(entry, protocol, modules):
    entry = as_map(entry, "message", ("name", "id", "dir", "doc", "fields",
                                      "dispatch", "async_token_field", "deterministic"), ("name", "id", "dir"))
    name = identifier(entry["name"], "message name", pascal=True,
                      reserved=MODULE_RESERVED | MESSAGE_RESERVED | {protocol.name, f"{protocol.name}Schema"})
    require(name not in protocol.definitions, f"message {name} conflicts with a type")
    id_ = entry["id"]
    require(type(id_) is int and protocol.id_range[0] <= id_ <= protocol.id_range[1],
            f"{name} id is outside id_range")
    direction = entry["dir"]
    require(direction in ("in", "out"), f"{name} dir must be in or out")
    luau_function = "read_" if direction == "in" else "write_"
    require(luau_function + name not in protocol.definitions,
            f"Luau function {luau_function}{name} conflicts with a type")
    if protocol.name in CORE_RANGES:
        expected = "out" if id_ & 0x80 else "in"
        require(direction == expected, f"{name} (0x{id_:04x}) must have dir {expected}")
    default_dispatch = "host_executor" if protocol.name.startswith("Core") else "range"
    if direction == "in":
        dispatch = entry.get("dispatch", "-")
        require(dispatch == "-", f"{name}: inbound dispatch must be '-'")
    else:
        dispatch = entry.get("dispatch", default_dispatch)
        require(dispatch in ("host_executor", "range"), f"{name}: invalid outbound dispatch")
    require("doc" not in entry or isinstance(entry["doc"], str), f"{name} doc must be a string")
    message_deterministic = entry.get("deterministic", False)
    require(type(message_deterministic) is bool, f"{name}: deterministic must be a boolean")
    deterministic = protocol.deterministic or message_deterministic

    fields = {}
    wire_size = 0
    for spec in as_list(entry.get("fields", []), f"{name} fields"):
        member = resolve_field(spec, protocol, modules, wire_size)
        require(not deterministic or member.primitive not in FLOAT_TYPES,
                f"deterministic message cannot use {member.wire_type} ({member.name})")
        require(member.name not in fields and member.name != name,
                f"{name} has duplicate or conflicting field name {member.name}")
        fields[member.name] = member
        wire_size += PRIMITIVES[member.primitive].size * (member.count or 1)
        require(wire_size <= 65535, f"{name} payload exceeds 65535 bytes")
    emitted_names = set(fields)
    for member in fields.values():
        names = []
        if member.primitive == "fvec3":
            names.extend(f"{member.name}{axis}" for axis in "XYZ")
        if member.count is not None:
            names.append(f"{member.name}Array")
        elif member.primitive == "bool":
            names.append(f"{member.name}Value")
        for generated_name in names:
            require(generated_name not in emitted_names and generated_name != name,
                    f"{name} has a generated field collision at {generated_name}")
            emitted_names.add(generated_name)

    async_token = "-"
    token_offset = 0
    if "async_token_field" in entry:
        async_token = entry["async_token_field"]
        require(direction == "out", f"{name}: async_token_field is outbound only")
        require(isinstance(async_token, str) and async_token in fields,
                f"{name}: async_token_field must identify an existing field")
        token = fields[async_token]
        require(token.wire_type == "u32", f"{name}: async_token_field must be a scalar u32")
        token_offset = token.offset
    return Message(name, id_, direction, dispatch, async_token, token_offset,
                   wire_size, tuple(fields.values()))


def import_order(modules):
    """Visit dependencies before their importers, reporting cycles by name."""
    complete = set()
    active = set()
    ordered = []

    def visit(name):
        if name in complete:
            return
        require(name not in active, f"cyclic imports involving {name}")
        active.add(name)
        protocol = modules[name]
        for imported in protocol.imports:
            require(imported in modules, f"{name} imports unknown module {imported}")
            visit(imported)
        active.remove(name)
        complete.add(name)
        ordered.append(protocol)

    for name in sorted(modules):
        visit(name)
    return ordered


def check_flag_extension(protocol, modules, claimed):
    target = protocol.extends_flags
    if target is None:
        return
    owner, name = target.split(".")
    require(owner in protocol.imports, f"{protocol.name}: extends_flags target must be imported")
    base = modules[owner].definitions.get(name)
    require(base is not None and base.is_flags, f"{protocol.name}: unknown flags target {target}")
    additions = [entry for entry in protocol.definitions.values() if entry.is_flags]
    extension = protocol.definitions.get(name)
    if extension is None and len(additions) == 1:
        extension = additions[0]
    require(extension is not None and extension.is_flags and extension.underlying == base.underlying,
            f"{protocol.name}: define matching flags of type {base.underlying} to extend {target}")
    occupied = claimed.setdefault(target, {bit: owner for _, bit in base.values})
    for _, bit in extension.values:
        require(bit not in occupied,
                f"{protocol.name}: extends_flags bit {bit} for {target} conflicts with {occupied.get(bit)}")
        occupied[bit] = protocol.name
        protocol.extension_mask |= 1 << bit


def fnv1a64(text):
    result = 0xCBF29CE484222325
    for byte in text.encode("utf-8"):
        result = ((result ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return result


def canonical_text(protocol, modules):
    lines = [f"module={protocol.name}"]
    lines.extend(f"import={name}:{modules[name].schema_hash:016X}" for name in protocol.imports)
    for name, definition in sorted(protocol.definitions.items()):
        key = "flags" if definition.is_flags else "enum"
        values = ",".join(f"{value}={member}" if definition.is_flags else f"{member}={value}"
                          for member, value in definition.values)
        lines.append(f"{key}={name}:{definition.underlying}:{values}")
    for msg in protocol.messages:
        fields = ",".join(f"{member.name}:{member.wire_type}" for member in msg.fields)
        lines.append(f"msg={msg.name}:0x{msg.id:04x}:{msg.direction}:{msg.dispatch}:{msg.async_token}:{fields}")
    return "\n".join(lines) + "\n"


def combined_schema_hash(protocols):
    return fnv1a64("".join(f"{item.name}={item.schema_hash:016X}\n"
                          for item in sorted(protocols, key=lambda protocol: protocol.name)))


def load_protocols(roots):
    sources = {}
    for directory in roots:
        directory = directory.resolve(strict=True)
        if not directory.is_dir():
            raise NotADirectoryError(directory)
        def walk_error(error):
            raise error
        for parent, _, files in os.walk(directory, onerror=walk_error):
            for filename in files:
                if filename.endswith(".buffer.yaml"):
                    source = Path(parent, filename).resolve()
                    project = next((ancestor.parent for ancestor in source.parents
                                    if ancestor.name == "Protocols"), source.parent)
                    sources[source] = project
    modules = {}
    for source, project in sorted(sources.items()):
        try:
            protocol = read_protocol(source, project)
            require(protocol.name not in modules, f"duplicate module {protocol.name}")
        except (SchemaError, UnicodeError) as error:
            raise SchemaError(f"{source}: {error}") from error
        modules[protocol.name] = protocol

    all_ids = {}
    all_message_names = {}
    claimed_bits = {}
    for protocol in import_order(modules):
        try:
            check_flag_extension(protocol, modules, claimed_bits)
            for declaration in protocol.declaration:
                message = read_message(declaration, protocol, modules)
                require(message.id not in all_ids, f"duplicate id 0x{message.id:04x}: {all_ids.get(message.id)}")
                require(message.name not in all_message_names,
                        f"duplicate message name {message.name}: {all_message_names.get(message.name)}")
                all_ids[message.id] = protocol.name
                all_message_names[message.name] = protocol.name
                protocol.messages.append(message)
            protocol.messages.sort(key=lambda msg: msg.id)
            protocol.canonical = canonical_text(protocol, modules)
            protocol.schema_hash = fnv1a64(protocol.canonical)
        except SchemaError as error:
            raise SchemaError(f"{protocol.source}: {error}") from error
    return modules


def generated_header(protocol, prefix="//"):
    return f"{prefix} AUTO-GENERATED by LuauFlowBufferGen.py from {protocol.source.name}. DO NOT EDIT."


def cpp_include(dependency, protocol):
    path = dependency.output("cpp")
    include_root = dependency.root / "include"
    if path.is_relative_to(include_root):
        return path.relative_to(include_root).as_posix()
    if dependency.root == protocol.root:
        return Path(os.path.relpath(path, protocol.directories["cpp"])).as_posix()
    return path.name  # Custom output directory must be on the consumer's include path.


def definition_values(definition):
    primitive = PRIMITIVES[definition.underlying]
    for name, value in definition.values:
        if definition.is_flags:
            value = 1 << value
            if primitive.signed and value == 1 << (primitive.size * 8 - 1):
                value = -value
        yield name, value


def render_cpp(protocol, modules):
    lines = [
        f"// {COPYRIGHT}",
        generated_header(protocol),
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <string_view>",
        "#include <type_traits>",
        '#include "luauflow/types.hpp"',
        '#include "luauflow/schema.hpp"',
    ]
    for imported in protocol.imports:
        if "cpp" in modules[imported].targets:
            lines.append(f'#include "{cpp_include(modules[imported], protocol)}"')
    lines += ["", f"namespace lf::gen::{protocol.name}", "{",
              f"inline constexpr std::uint64_t SchemaHash = 0x{protocol.schema_hash:016X}ull;", ""]
    for name, definition in sorted(protocol.definitions.items()):
        underlying = PRIMITIVES[definition.underlying].cpp
        lines += [f"enum class {name} : {underlying}", "{"]
        lines += [f"    {member} = {value}," for member, value in definition_values(definition)]
        lines += ["};", ""]
        if definition.is_flags:
            for op in ("|", "&", "^", "~"):
                args = f"{name} lhs" if op == "~" else f"{name} lhs, {name} rhs"
                left = f"static_cast<{underlying}>(lhs)"
                expression = f"~{left}" if op == "~" else (
                    f"{left} {op} static_cast<{underlying}>(rhs)")
                lines += [f"constexpr {name} operator{op}({args}) noexcept", "{",
                          f"    return static_cast<{name}>(static_cast<{underlying}>({expression}));",
                          "}", ""]

    lines += ["namespace Id", "{"]
    for msg in protocol.messages:
        lines.append(f"inline constexpr std::uint16_t {msg.name} = 0x{msg.id:04X};")
    lines += ["}", "", "#pragma pack(push, 1)"]
    for msg in protocol.messages:
        direction = "Inbound" if msg.direction == "in" else "Outbound"
        lines += [f"struct {msg.name}", "{",
                  f"    static constexpr std::uint16_t MessageId = Id::{msg.name};",
                  f"    static constexpr lf::BufferDir Dir = lf::BufferDir::{direction};",
                  f"    static constexpr std::uint16_t WireSize = {msg.wire_size};"]
        for member in msg.fields:
            type_name = PRIMITIVES[member.primitive].cpp
            if member.definition is not None:
                type_name = f"::lf::gen::{member.definition.module}::{member.definition.name}"
            array = "" if member.count is None else f"[{member.count}]"
            lines.append(f"    {type_name} {member.name}{array};")
        lines += ["};", ""]
    lines.append("#pragma pack(pop)")
    for msg in protocol.messages:
        lines += ["", f"static_assert(std::is_trivially_copyable_v<{msg.name}>);"]
        if msg.wire_size:
            lines.append(f"static_assert(sizeof({msg.name}) == {msg.name}::WireSize);")
        else:
            lines.append(f"static_assert(sizeof({msg.name}) == 1 && {msg.name}::WireSize == 0);")
        for member in msg.fields:
            lines.append(f"static_assert(offsetof({msg.name}, {member.name}) == {member.offset});")

    imports = ", ".join(f'"{name}"' for name in protocol.imports)
    lines += ["", f"inline constexpr std::array<std::string_view, {len(protocol.imports)}> Imports{{{imports}}};",
              f"inline constexpr std::array<lf::MessageMeta, {len(protocol.messages)}> Messages{{{{"]
    for msg in protocol.messages:
        dispatch = {"-": "None", "range": "Range", "host_executor": "HostExecutor"}[msg.dispatch]
        async_literal = str(msg.async_token != "-").lower()
        lines.append(f"    {{{msg.name}::MessageId, {msg.name}::Dir, {msg.name}::WireSize, "
                     f"{async_literal}, {msg.token_offset}, lf::DispatchMode::{dispatch}}},")
    lines += ["}};"]
    if protocol.extends_flags is None:
        lines.append("inline constexpr std::array<lf::FlagExtension, 0> FlagExtensions{};")
    else:
        owner, name = protocol.extends_flags.split(".")
        lines += ["inline constexpr std::array<lf::FlagExtension, 1> FlagExtensions{{",
                  f'    {{"{owner}", "{name}", 0x{protocol.extension_mask:08X}u}},', "}};"]
    lines += ["", "inline void RegisterSchema(lf::SchemaRegistry& registry)", "{",
              f'    registry.Register("{protocol.name}", SchemaHash, Imports, '
              f'{str(protocol.deterministic).lower()}, Messages, FlagExtensions);', "}", "}"]
    return "\n".join(lines) + "\n"


def luau_components(member):
    if member.primitive == "fvec3":
        return [(f"{member.name}{axis}", "fixed", step * 8) for step, axis in enumerate("XYZ")]
    return [(member.name, member.primitive, 0)]


def luau_argument(name):
    candidate = name[0].lower() + name[1:]
    reserved = LUAU_KEYWORDS | {"w", "b", "o", "target", "payload", "buffer", "index", "fieldOffset",
                                "vector", "continue"}
    return f"_arg{name}" if candidate in reserved else candidate


def luau_type(primitive, array):
    name = {"bool": "boolean", "vec3": "vector"}.get(primitive, "number")
    return "{ " + name + " }" if array else name


def luau_location(base, offset):
    return base if offset == 0 else f"{base} + {offset}"


def luau_read(primitive, location):
    if primitive == "vec3":
        args = ", ".join(f"buffer.readf32(b, {location}{delta})" for delta in ("", " + 4", " + 8"))
        return f"vector.create({args})"
    if primitive in ("fixed", "handle"):
        return f"Wire.read{primitive.capitalize()}(b, {location})"
    wire_type = {"bool": "u8", "name": "u32"}.get(primitive, primitive)
    return f"buffer.read{wire_type}(b, {location})" + (" ~= 0" if primitive == "bool" else "")


def luau_write(primitive, location, value):
    if primitive == "vec3":
        return [f"buffer.writef32(b, {location}{delta}, {value}.{axis})"
                for delta, axis in zip(("", " + 4", " + 8"), "xyz")]
    if primitive in ("fixed", "handle"):
        return [f"Wire.write{primitive.capitalize()}(b, {location}, {value})"]
    wire_type = {"bool": "u8", "name": "u32"}.get(primitive, primitive)
    if primitive == "bool":
        value = f"if {value} then 1 else 0"
    return [f"buffer.write{wire_type}(b, {location}, {value})"]


def render_luau_message(msg):
    components = [(member, name, primitive, offset) for member in msg.fields
                  for name, primitive, offset in luau_components(member)]
    inbound = msg.direction == "in"
    # Luau has a register limit. Group wide messages into an existing payload
    # table so their writers can still reserve and commit as one message.
    use_payload = inbound or len(components) > 64
    lines = []
    if use_payload:
        lines.append(f"export type {msg.name}Payload = {{")
        for member, name, primitive, _ in components:
            lines.append(f"    {name}: {luau_type(primitive, member.count is not None)},")
        lines += ["}", ""]
    if inbound:
        payload = "payload" if components else "_payload"
        lines += [f"function M.read_{msg.name}(b: buffer, o: number, payloadSize: number, "
                  f"{payload}: {msg.name}Payload): boolean",
                  f"    if payloadSize ~= {msg.wire_size} or o < 0 or o % 1 ~= 0 "
                  "or o > buffer.len(b) - payloadSize then",
                  "        return false", "    end"]
    else:
        args = ["w: Wire.Writer", "target: number"]
        if use_payload:
            args.append(f"payload: {msg.name}Payload")
        else:
            args.extend(f"{luau_argument(name)}: {luau_type(primitive, member.count is not None)}"
                        for member, name, primitive, _ in components)
            require(len(args) == len({arg.split(":")[0] for arg in args}),
                    f"{msg.name} has colliding Luau writer parameter names")
        result = "b, o" if components else "b"
        lines += [f"function M.write_{msg.name}({', '.join(args)}): boolean",
                  f"    local {result} = Wire.reserve(w, M.Id.{msg.name}, {msg.wire_size}, target)",
                  "    if not b then return false end"]
    for member in msg.fields:
        array = member.count is not None
        stride = PRIMITIVES[member.primitive].size
        base = "fieldOffset" if array else "o"
        indent = "        " if array else "    "
        if inbound and array:
            # Scope the array locals to one field to keep wide messages within Luau's register limit.
            lines.append("    do")
            for name, _, _ in luau_components(member):
                lines += [f"        local arr{name} = payload.{name}",
                          f"        if arr{name} == nil then",
                          f"            arr{name} = table.create({member.count})",
                          f"            payload.{name} = arr{name}",
                          "        end"]
            lines += [f"        for index = 1, {member.count} do",
                      f"            local fieldOffset = {luau_location('o', member.offset)} + (index - 1) * {stride}"]
            indent = "            "
        elif array:
            lines += [f"    for index = 1, {member.count} do",
                      f"        local fieldOffset = {luau_location('o', member.offset)} + (index - 1) * {stride}"]
        for name, primitive, offset in luau_components(member):
            loc = luau_location(base, offset if array else member.offset + offset)
            value = f"payload.{name}" if use_payload else luau_argument(name)
            if array:
                value = f"arr{name}[index]" if inbound else f"{value}[index]"
            if member.definition is not None and member.definition.is_flags:
                primitive = "u" + primitive[1:]
            if inbound:
                lines.append(f"{indent}{value} = {luau_read(primitive, loc)}")
            else:
                lines.extend(indent + line for line in luau_write(primitive, loc, value))
        if inbound and array:
            lines += ["        end", "    end"]
        elif array:
            lines.append("    end")
    if not inbound:
        lines.append(f"    Wire.commit(w, {msg.wire_size})")
    return lines + ["    return true", "end", ""]


def luau_imports(protocol):
    return "table.freeze({ " + ", ".join(f'"{name}"' for name in protocol.imports) + " })"


def render_luau(protocol):
    lines = ["--!strict", f"-- {COPYRIGHT}", "--!native", generated_header(protocol, "--")]
    if any(msg.direction == "out" or any(member.primitive in ("fixed", "fvec3", "handle")
                                         for member in msg.fields) for msg in protocol.messages):
        lines += ['local Wire = require("@luauflow/wire")', ""]
    lines += ["local M = {}", f'M.Module = "{protocol.name}"',
              f"M.SchemaHashLo = 0x{protocol.schema_hash & 0xFFFFFFFF:08X}",
              f"M.SchemaHashHi = 0x{protocol.schema_hash >> 32:08X}",
              f"M.Deterministic = {str(protocol.deterministic).lower()}",
              f"M.Imports = {luau_imports(protocol)}",
              "M.Id = table.freeze({"]
    lines += [f"    {msg.name} = 0x{msg.id:04X}," for msg in protocol.messages]
    lines += ["})", "M.Meta = table.freeze({"]
    for msg in protocol.messages:
        lines += [f"    [M.Id.{msg.name}] = table.freeze({{",
                  f'        MessageId = M.Id.{msg.name}, Dir = "{msg.direction}", WireSize = {msg.wire_size},',
                  f'        HasAsyncToken = {str(msg.async_token != "-").lower()}, TokenOffset = {msg.token_offset}, '
                  f'DispatchMode = "{msg.dispatch}",', "    }),"]
    lines += ["})", ""]
    for name, definition in sorted(protocol.definitions.items()):
        lines.append(f"M.{name} = table.freeze({{")
        for member, value in definition.values:
            lines.append(f"    {member} = {1 << value if definition.is_flags else value},")
        lines += ["})", ""]
    if protocol.extends_flags is not None:
        lines += ["M.ExtendsFlags = table.freeze({",
                  f'    Target = "{protocol.extends_flags}", Mask = 0x{protocol.extension_mask:08X},',
                  "})", ""]
    for msg in protocol.messages:
        lines.extend(render_luau_message(msg))
    return "\n".join(lines + ["return table.freeze(M)", ""])


def render_manifest(protocols):
    lines = ["--!strict", f"-- {COPYRIGHT}", "--!native",
             "-- AUTO-GENERATED by LuauFlowBufferGen.py. DO NOT EDIT.",
             "-- Paths are relative to this manifest. Load only the enabled modules.",
             "return table.freeze({"]
    for protocol in sorted(protocols, key=lambda item: item.name):
        lines += [f"    {protocol.name} = table.freeze({{",
                  f'        Path = "./{protocol.name}.buffer.gen",',
                  f"        SchemaHashLo = 0x{protocol.schema_hash & 0xFFFFFFFF:08X},",
                  f"        SchemaHashHi = 0x{protocol.schema_hash >> 32:08X},",
                  f"        Deterministic = {str(protocol.deterministic).lower()},",
                  f"        Imports = {luau_imports(protocol)},", "    }),"]
    return "\n".join(lines + ["})", ""])


CS_BINARY = "global::System.Buffers.Binary.BinaryPrimitives"
CS_WIRE = "global::LuauFlow.Protocol.LfWire"
CS_TYPES = {
    "i16": "Int16", "u16": "UInt16", "i32": "Int32", "u32": "UInt32",
}
CS_PACK = "[global::System.Runtime.InteropServices.StructLayout(global::System.Runtime.InteropServices.LayoutKind.Sequential, Pack = 1)]"


def cs_field_type(member, modules):
    if member.definition is not None:
        namespace = modules[member.definition.module].csharp_namespace
        return f"global::{namespace}.{member.definition.name}"
    return PRIMITIVES[member.primitive].csharp


def cs_slice(span, offset, size):
    return f"{span}.Slice({offset}, {size})"


def cs_read(primitive, offset):
    location = cs_slice("payload", offset, PRIMITIVES[primitive].size)
    if primitive == "bool":
        return f"(byte)(payload[{offset}] != 0 ? 1 : 0)"
    if primitive == "u8":
        return f"payload[{offset}]"
    if primitive == "i8":
        return f"unchecked((sbyte)payload[{offset}])"
    if primitive in ("handle", "name", "f32", "f64"):
        return f"{CS_WIRE}.Read{primitive.capitalize()}({location})"
    if primitive == "fixed":
        return f"{CS_BINARY}.ReadInt64LittleEndian({location})"
    return f"{CS_BINARY}.Read{CS_TYPES[primitive]}LittleEndian({location})"


def cs_write(primitive, offset, value):
    location = cs_slice("dst", offset, PRIMITIVES[primitive].size)
    if primitive in ("bool", "u8", "i8"):
        byte = {"bool": f"(byte)({value} != 0 ? 1 : 0)",
                "u8": value, "i8": f"unchecked((byte){value})"}[primitive]
        return f"dst[{offset}] = {byte};"
    if primitive in ("handle", "name", "f32", "f64"):
        return f"{CS_WIRE}.Write{primitive.capitalize()}({location}, {value});"
    if primitive == "fixed":
        return f"{CS_BINARY}.WriteInt64LittleEndian({location}, {value}.Raw);"
    return f"{CS_BINARY}.Write{CS_TYPES[primitive]}LittleEndian({location}, {value});"


def cs_components(primitive):
    if primitive in ("fvec3", "vec3"):
        scalar = "fixed" if primitive == "fvec3" else "f32"
        return [(axis, scalar, step * PRIMITIVES[scalar].size) for step, axis in enumerate("XYZ")]
    return [("", primitive, 0)]


def cs_offset(base, delta):
    if isinstance(base, int):
        return base + delta
    return f"{base} + {delta}" if delta else base


def render_cs_array(member, type_name):
    lines = [f"        {CS_PACK}", f"        public struct {member.name}Array", "        {",
             f"            public const int Count = {member.count};"]
    lines.extend(f"            private {type_name} _item{index};" for index in range(member.count))
    span = "global::System.Runtime.InteropServices.MemoryMarshal.CreateSpan(ref _item0, Count)"
    lines += ["", "            // The packed slots are contiguous and all have the same type.",
              f"            public {type_name} this[int index]", "            {",
              f"                get => {span}[index];",
              f"                set => {span}[index] = value;", "            }", "        }", ""]
    return lines


def cs_read_member(member, type_name, offset, indent):
    value = f"decoded.{member.name}" + ("[index]" if member.count is not None else "")
    primitive = member.primitive
    lines = []
    parts = []
    for axis, component, delta in cs_components(primitive):
        expression = cs_read(component, cs_offset(offset, delta))
        if component == "fixed":
            number = f"raw{member.name}{axis}"
            lines += [f"{indent}long {number} = {expression};",
                      f"{indent}if (!_IsValidFixed({number})) return false;"]
            expression = f"new {PRIMITIVES['fixed'].csharp} {{ Raw = {number} }}"
        parts.append(f"{axis} = {expression}" if axis else expression)
    expression = parts[0] if len(parts) == 1 else f"new {type_name} {{ {', '.join(parts)} }}"
    if member.definition is not None:
        expression = f"({type_name}){expression}"
    return lines + [f"{indent}{value} = {expression};"]


def cs_write_member(member, offset, indent, validate):
    base = f"this.{member.name}" + ("[index]" if member.count is not None else "")
    lines = []
    for axis, primitive, delta in cs_components(member.primitive):
        value = f"{base}.{axis}" if axis else base
        if validate:
            lines.append(f"{indent}if (!_IsValidFixed({value}.Raw)) return false;")
        else:
            if member.definition is not None:
                value = f"({PRIMITIVES[primitive].csharp}){value}"
            lines.append(indent + cs_write(primitive, cs_offset(offset, delta), value))
    return lines


def cs_visit_members(members, emit, *, needs_offset=True):
    lines = []
    for member in members:
        if member.count is None:
            lines.extend(emit(member, member.offset, "            "))
        else:
            lines += [f"            for (int index = 0; index < {member.count}; ++index)",
                      "            {"]
            if needs_offset:
                stride = PRIMITIVES[member.primitive].size
                lines.append(f"                int offset = {member.offset} + index * {stride};")
            lines.extend(emit(member, "offset", "                "))
            lines.append("            }")
    return lines


def render_cs_message(protocol, msg, modules):
    schema = f"global::{protocol.csharp_namespace}.{protocol.name}Schema"
    lines = [f"    {CS_PACK}", f"    public struct {msg.name}", "    {",
             f"        public const ushort MessageId = {schema}.Id_{msg.name};",
             f"        public const ushort WireSize = {msg.wire_size};", ""]
    for member in msg.fields:
        type_name = cs_field_type(member, modules)
        if member.count is not None:
            lines.extend(render_cs_array(member, type_name))
            type_name = f"{member.name}Array"
        lines.append(f"        public {type_name} {member.name};")
        if member.primitive == "bool" and member.count is None:
            lines += [f"        public bool {member.name}Value", "        {",
                      f"            readonly get => {member.name} != 0;",
                      f"            set => {member.name} = (byte)(value ? 1 : 0);", "        }"]

    fixed_members = [member for member in msg.fields if member.primitive in ("fixed", "fvec3")]
    lines += ["", f"        public static bool TryRead(global::System.ReadOnlySpan<byte> payload, out {msg.name} msg)",
              "        {", "            msg = default;",
              "            if (payload.Length != WireSize) return false;"]
    if msg.fields:
        lines.append(f"            {msg.name} decoded = default;")
        lines.extend(cs_visit_members(msg.fields, lambda member, offset, indent:
                                      cs_read_member(member, cs_field_type(member, modules), offset, indent)))
        lines.append("            msg = decoded;")
    modifier = "" if any(member.count is not None for member in msg.fields) else "readonly "
    lines += ["            return true;", "        }", "",
              f"        public {modifier}bool TryWrite(global::System.Span<byte> dst)", "        {",
              "            if (dst.Length < WireSize) return false;"]
    lines.extend(cs_visit_members(fixed_members, lambda member, offset, indent:
                                  cs_write_member(member, offset, indent, validate=True), needs_offset=False))
    lines.extend(cs_visit_members(msg.fields, lambda member, offset, indent:
                                  cs_write_member(member, offset, indent, validate=False)))
    lines += ["            return true;", "        }"]
    if fixed_members:
        lines += ["", "        private static bool _IsValidFixed(long raw) =>",
                  "            raw >= -(1L << 53) && raw <= (1L << 53);"]
    return lines + ["    }", ""]


def render_cs(protocol, modules):
    lines = [f"// {COPYRIGHT}", generated_header(protocol), "#nullable enable", "",
             f"namespace {protocol.csharp_namespace}", "{",
             f"    public static class {protocol.name}Schema", "    {",
             f'        public const string ModuleName = "{protocol.name}";',
             f"        public const ulong SchemaHash = 0x{protocol.schema_hash:016X}UL;",
             f"        public const bool Deterministic = {str(protocol.deterministic).lower()};"]
    for msg in protocol.messages:
        lines.append(f"        public const ushort Id_{msg.name} = 0x{msg.id:04X};")
    if protocol.extends_flags is not None:
        lines += [f'        public const string ExtendsFlags = "{protocol.extends_flags}";',
                  f"        public const uint ExtensionMask = 0x{protocol.extension_mask:08X}U;"]
    imports = ", ".join(f'"{name}"' for name in protocol.imports)
    lines += ["", f"        private static readonly string[] ImportedModules = {{ {imports} }};",
              "        public static global::System.ReadOnlySpan<string> Imports => ImportedModules;", "",
              "        public readonly struct MessageMeta", "        {",
              "            public readonly ushort MessageId;",
              "            public readonly string Dir;",
              "            public readonly ushort WireSize;",
              "            public readonly bool HasAsyncToken;",
              "            public readonly ushort TokenOffset;",
              "            public readonly string DispatchMode;", "",
              "            public MessageMeta(ushort id, string dir, ushort wireSize, bool hasAsyncToken,",
              "                ushort tokenOffset, string dispatchMode)", "            {",
              "                MessageId = id;", "                Dir = dir;", "                WireSize = wireSize;",
              "                HasAsyncToken = hasAsyncToken;", "                TokenOffset = tokenOffset;",
              "                DispatchMode = dispatchMode;", "            }", "        }", "",
              "        private static readonly MessageMeta[] MessageMetadata =", "        {"]
    for msg in protocol.messages:
        qualified = f"global::{protocol.csharp_namespace}.{msg.name}"
        lines.append(f'            new MessageMeta(Id_{msg.name}, "{msg.direction}", {qualified}.WireSize, '
                     f'{str(msg.async_token != "-").lower()}, {msg.token_offset}, "{msg.dispatch}"),')
    lines += ["        };", "        public static global::System.ReadOnlySpan<MessageMeta> Messages => MessageMetadata;",
              "    }", ""]
    for name, definition in sorted(protocol.definitions.items()):
        if definition.is_flags:
            lines.append("    [global::System.Flags]")
        lines += [f"    public enum {name} : {PRIMITIVES[definition.underlying].csharp}", "    {"]
        lines += [f"        {member} = {value}," for member, value in definition_values(definition)]
        lines += ["    }", ""]
    for msg in protocol.messages:
        lines.extend(render_cs_message(protocol, msg, modules))
    return "\n".join(lines[:-1] + ["}", ""])


def render_outputs(modules, targets):
    outputs = {}
    manifests = {}
    cs_symbols = set()
    for protocol in modules.values():
        for target in TARGETS:
            if target not in targets or target not in protocol.targets:
                continue
            if target != "luau":
                for msg in protocol.messages:
                    for member in msg.fields:
                        if member.definition:
                            owner = modules[member.definition.module]
                            require(target in owner.targets,
                                    f"{protocol.name}.{msg.name}: {owner.name} must target {target}")
            if target == "cpp":
                content = render_cpp(protocol, modules)
            elif target == "luau":
                content = render_luau(protocol)
                manifests.setdefault(protocol.directories[target], []).append(protocol)
            else:
                names = [f"{protocol.name}Schema", *protocol.definitions, *(msg.name for msg in protocol.messages)]
                for name in names:
                    qualified = f"{protocol.csharp_namespace}.{name}"
                    require(qualified not in cs_symbols, f"duplicate generated C# type {qualified}")
                    cs_symbols.add(qualified)
                content = render_cs(protocol, modules)
            path = protocol.output(target)
            require(path not in outputs, f"duplicate output path {path}")
            outputs[path] = content
    for directory, protocols in manifests.items():
        outputs[directory / "_manifest.gen.luau"] = render_manifest(protocols)
    return outputs


def update_output(path, content, check, verbose):
    data = content.encode("utf-8")
    try:
        if path.read_bytes() == data:
            if verbose:
                print(f"up to date: {path}")
            return False
        mode = stat.S_IMODE(path.stat().st_mode)
    except FileNotFoundError:
        mode = None
    if check:
        print(f"out of date: {path}", file=sys.stderr)
        return True

    path.parent.mkdir(parents=True, exist_ok=True)
    # Replace only after the complete file has been written in the same directory.
    temporary = tempfile.NamedTemporaryFile(dir=path.parent, prefix=f".{path.name}.", delete=False)
    temp_path = Path(temporary.name)
    try:
        with temporary:
            temporary.write(data)
        if mode is not None:
            temp_path.chmod(mode)
        temp_path.replace(path)
    finally:
        temp_path.unlink(missing_ok=True)
    if verbose:
        print(f"generated: {path}")
    return True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scan", type=Path, action="append", help="recursively scan a protocol directory")
    parser.add_argument("--targets", help="limit generation to comma-separated declared targets")
    parser.add_argument("--check", action="store_true", help="check for stale output without writing")
    parser.add_argument("--list-ids", action="store_true", help="list allocated message IDs without writing")
    parser.add_argument("--verbose", action="store_true", help="show schema hashes and output paths")
    args = parser.parse_args(argv)
    targets = TARGETS if args.targets is None else tuple(part.strip() for part in args.targets.split(","))
    try:
        require(len(set(targets)) == len(targets) and set(targets) <= set(TARGETS),
                "--targets must be a comma-separated subset of cpp, luau, csharp")
        modules = load_protocols(args.scan or [Path(__file__).resolve().parents[1] / "Protocols"])
        if args.verbose:
            for protocol in sorted(modules.values(), key=lambda item: item.name):
                print(f"{protocol.name}: SchemaHash=0x{protocol.schema_hash:016X}")
            print(f"scanned combination: 0x{combined_schema_hash(modules.values()):016X}")
        if args.list_ids:
            rows = sorted((msg.id, protocol.name, msg) for protocol in modules.values()
                          for msg in protocol.messages)
            for id_, name, msg in rows:
                token = str(msg.token_offset) if msg.async_token != "-" else "-"
                print(f"0x{id_:04X} {name}.{msg.name} {msg.direction} WireSize={msg.wire_size} TokenOffset={token}")
            if not args.check:
                return 0
        changed = False
        for path, content in render_outputs(modules, targets).items():
            changed |= update_output(path, content, args.check, args.verbose)
        return int(args.check and changed)
    except (SchemaError, RecursionError) as error:
        print(f"schema error: {error}", file=sys.stderr)
        return 2
    except OSError as error:
        print(f"IO error: {error}", file=sys.stderr)
        return 3


if __name__ == "__main__":
    sys.exit(main())
