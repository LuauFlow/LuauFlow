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
from dataclasses import dataclass, field, replace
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
                  "PrefixSize", "MinWireSize", "MaxWireSize", "TryRead", "TryWrite",
                  "TryOpen", "TryMeasure", "ValidatePayload", "VisitHandles", "IsValid"}
MESSAGE_RESERVED = FIELD_RESERVED
MODULE_RESERVED = {"Id", "SchemaHash", "RegisterSchema", "Messages", "Imports",
                   "FlagExtensions", "Deterministic", "ExtendFlags", "Module",
                   "SchemaHashLo", "SchemaHashHi", "Meta", "ExtendsFlags", "MessageNames", "MapFunctions"}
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
class StructDef:
    module: str
    name: str
    fields: tuple[Field, ...]

    @property
    def qualified(self):
        return f"{self.module}.{self.name}"

    @property
    def size(self):
        return sum(member.size for member in self.fields)


@dataclass(frozen=True)
class Field:
    name: str
    primitive: str
    definition: TypeDef | StructDef | None
    count: int | None
    offset: int
    required: bool = False
    branches: tuple[tuple[int, Field], ...] = ()
    key: Field | None = None
    element: Field | None = None
    max_count: int = 0

    @property
    def size(self):
        if self.branches:
            unit = 1 + max(branch.size for _, branch in self.branches)
        elif isinstance(self.definition, StructDef):
            unit = self.definition.size
        elif self.element is not None:
            return 2 + self.max_count * self.stride
        elif self.primitive == "none":
            return 0
        else:
            unit = PRIMITIVES[self.primitive].size
        return unit * (self.count or 1)

    @property
    def stride(self):
        return self.element.size + (self.key.size if self.key else 0)

    def contains(self, types):
        if self.primitive in types:
            return True
        if self.element is not None:
            return self.element.contains(types)
        if self.branches:
            return any(branch.contains(types) for _, branch in self.branches)
        return isinstance(self.definition, StructDef) and any(
            member.contains(types) for member in self.definition.fields)

    @property
    def has_required_handles(self):
        if self.element:
            return self.element.has_required_handles
        if self.branches:
            return any(branch.has_required_handles for _, branch in self.branches)
        if isinstance(self.definition, StructDef):
            return any(field.has_required_handles for field in self.definition.fields)
        return self.required

    @property
    def depth(self):
        if isinstance(self.definition, StructDef):
            return 1 + max(member.depth for member in self.definition.fields)
        return max((branch.depth for _, branch in self.branches), default=0)

    @property
    def wire_type(self):
        if self.branches:
            branches = ",".join(f"{tag}:{branch.name}:{branch.wire_type}" for tag, branch in self.branches)
            return f"oneof<none={int(self.branches[0][0] == 0)};{branches}>"
        if self.element is not None:
            if self.key:
                return f"map<{self.key.wire_type},{self.element.wire_type};max={self.max_count};ascending>"
            return f"repeated<{self.element.wire_type};max={self.max_count}>"
        scalar = self.primitive if self.definition is None else (
            f"{self.definition.qualified}:{self.primitive}")
        if self.primitive == "handle":
            scalar += "!req" if self.required else "!opt"
        return scalar if self.count is None else f"{scalar}[{self.count}]"


@dataclass(frozen=True)
class Message:
    name: str
    id: int
    direction: str
    dispatch: str
    async_token: str
    token_offset: int
    prefix_size: int
    min_size: int
    max_size: int
    fields: tuple[Field, ...]

    @property
    def wire_size(self):
        return self.prefix_size

    @property
    def extended(self):
        return any(member.element is not None or member.contains({"oneof"}) for member in self.fields)

    @property
    def has_handles(self):
        return any(member.contains({"handle"}) for member in self.fields)

    @property
    def has_required_handles(self):
        return any(member.has_required_handles for member in self.fields)

    @property
    def validates_payload(self):
        return self.extended or any(needs_validation(member) for member in self.fields)

    @property
    def visits_handles(self):
        return self.direction == "out" and self.has_handles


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
    struct_declarations: dict
    structs: dict[str, StructDef] = field(default_factory=dict)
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
                            "targets", "output", "enums", "flags", "structs", "extends_flags", "messages"),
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
                    as_list(data["messages"], "messages"), as_map(data.get("structs", {}), "structs"))


def resolve_scalar(name, type_name, protocol, modules, active):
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
            scopes = [protocol.name] if (local_name in protocol.definitions
                                          or local_name in protocol.struct_declarations) else protocol.imports
        matches = [scope for scope in scopes if local_name in modules[scope].definitions
                   or local_name in modules[scope].struct_declarations]
        require(matches, f"unknown type {type_name!r} for {name}")
        require(len(matches) == 1, f"ambiguous imported type {type_name!r}; qualify its module")
        owner = modules[matches[0]]
        definition = owner.definitions.get(local_name)
        if definition is None:
            definition = resolve_struct(local_name, owner, modules, active)
        require(set(protocol.targets) <= set(owner.targets), f"{name}: imported type missing a generation target")
        type_name = definition.underlying if isinstance(definition, TypeDef) else "struct"
    return Field(name, type_name, definition, int(count) if count is not None else None, 0)


def resolve_struct(name, protocol, modules, active=()):
    if name in protocol.structs:
        return protocol.structs[name]
    qualified = f"{protocol.name}.{name}"
    require(qualified not in active, f"cyclic struct reference involving {qualified}")
    require(len(active) < 4, f"{qualified}: maximum struct nesting depth is 4")
    identifier(name, "struct type", reserved=MODULE_RESERVED | FIELD_RESERVED | PRIMITIVES.keys()
               | protocol.definitions.keys() | {protocol.name, f"{protocol.name}Schema", "lf", "std"})
    spec = as_map(protocol.struct_declarations[name], name, ("fields",), ("fields",))
    fields, prefix_size = resolve_fields(spec["fields"], protocol, modules, name, (*active, qualified))
    require(fields and prefix_size, f"{qualified} must have a nonzero width")
    require(prefix_size <= 65535, f"{qualified} payload exceeds 65535 bytes")
    result = StructDef(protocol.name, name, fields)
    require(max(member.depth for member in fields) < 4, f"{qualified}: maximum struct nesting depth is 4")
    if protocol.deterministic:
        require(not any(member.contains(FLOAT_TYPES) for member in fields),
                f"deterministic struct {qualified} cannot use floating-point fields")
    protocol.structs[name] = result
    return result


def apply_required(member, entry):
    if "required" not in entry:
        return member
    required = entry["required"]
    require(type(required) is bool and member.primitive == "handle" and member.count is None,
            f"{member.name}: required is only permitted on a scalar handle")
    return replace(member, required=required)


def resolve_field(entry, protocol, modules, active):
    entry = as_map(entry, "field", ("name", "type", "required", "branches", "max_count"), ("name", "type"))
    name = identifier(entry["name"], "field name", pascal=True, reserved=FIELD_RESERVED)
    spelling = entry["type"]
    require(isinstance(spelling, str), f"invalid type for {name}")
    if spelling == "oneof":
        require("max_count" not in entry and "required" not in entry, f"{name}: invalid oneof attributes")
        branches = {}
        names = set()
        for branch in as_list(entry.get("branches"), f"{name} branches"):
            spec = as_map(branch, "oneof branch", ("name", "tag", "type", "required"), ("name", "tag"))
            branch_name = identifier(spec["name"], "branch name", pascal=True, reserved=FIELD_RESERVED | {"Tag"})
            tag = spec["tag"]
            require(type(tag) is int and 0 <= tag <= 255 and tag not in branches and branch_name not in names,
                    f"{name}: invalid or duplicate branch tag/name")
            require((tag == 0) == (branch_name == "None"), f"{name}: tag 0 is reserved for explicit None")
            if tag == 0:
                require("type" not in spec and "required" not in spec, f"{name}: None has no value")
                member = Field(branch_name, "none", None, None, 0)
            else:
                member = apply_required(resolve_scalar(branch_name, spec.get("type"), protocol, modules, active), spec)
            branches[tag] = member
            names.add(branch_name)
        require(branches, f"{name} needs at least one branch")
        return Field(name, "oneof", None, None, 0, branches=tuple(sorted(branches.items())))
    require("branches" not in entry, f"{name}: branches require oneof")
    repeated = re.fullmatch(r"repeated\s+(.+)", spelling)
    mapping = re.fullmatch(r"map<\s*([^,<>]+?)\s*,\s*([^,<>]+?)\s*>", spelling)
    if repeated or mapping:
        require(not active, f"{name}: nested variable-length type is forbidden")
        count = entry.get("max_count")
        require(type(count) is int and 0 < count <= 65535, f"{name}: max_count must be in [1, 65535]")
        value = resolve_scalar(name, repeated[1] if repeated else mapping[2], protocol, modules, active)
        require(value.size > 0, f"{name}: expected a nonzero-width element")
        key = None
        if mapping:
            require("required" not in entry, f"{name}: required cannot annotate map values")
            require(value.count is None, f"{name}: map values must be scalar or struct")
            key = resolve_scalar(name, mapping[1], protocol, modules, active)
            require(key.count is None and key.primitive in INTEGER_TYPES | {"name"}
                    and not (isinstance(key.definition, TypeDef) and key.definition.is_flags),
                    f"{name}: unsupported map key type")
        else:
            value = apply_required(value, entry)
        return Field(name, "map" if mapping else "repeated", None, None, 0,
                     key=key, element=value, max_count=count)
    require("max_count" not in entry, f"{name}: max_count requires repeated or map")
    return apply_required(resolve_scalar(name, spelling, protocol, modules, active), entry)


def resolve_fields(spec, protocol, modules, owner, active=()):
    fields = {}
    prefix_size = 0
    for entry in as_list(spec, "fields"):
        member = resolve_field(entry, protocol, modules, active)
        require(member.name not in fields and member.name != owner,
                f"{owner} has duplicate or conflicting field name {member.name}")
        if member.element is None:
            member = replace(member, offset=prefix_size)
            prefix_size += member.size
        fields[member.name] = member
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
            require(generated_name not in emitted_names and generated_name != owner,
                    f"{owner} has a generated field collision at {generated_name}")
            emitted_names.add(generated_name)
    return tuple(sorted(fields.values(), key=lambda member: member.element is not None)), prefix_size


def read_message(entry, protocol, modules):
    entry = as_map(entry, "message", ("name", "id", "dir", "doc", "fields",
                                      "dispatch", "async_token_field", "deterministic"), ("name", "id", "dir"))
    name = identifier(entry["name"], "message name", pascal=True,
                      reserved=MODULE_RESERVED | MESSAGE_RESERVED | {protocol.name, f"{protocol.name}Schema"})
    require(name not in protocol.definitions and name not in protocol.structs, f"message {name} conflicts with a type")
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

    members, prefix_size = resolve_fields(entry.get("fields", []), protocol, modules, name)
    fields = {member.name: member for member in members}
    min_size = prefix_size + 2 * sum(member.element is not None for member in members)
    max_size = sum(member.size for member in members)
    require(max_size <= 65535, f"{name} payload exceeds 65535 bytes")
    for member in members:
        require(not deterministic or not member.contains(FLOAT_TYPES),
                f"deterministic message cannot use {member.wire_type} ({member.name})")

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
    message = Message(name, id_, direction, dispatch, async_token, token_offset,
                      prefix_size, min_size, max_size, members)
    if message.extended:
        require(all(member.name != f"{name}Prefix" for member in members if member.element is None),
                f"{name} has a field matching its generated prefix type {name}Prefix")
    return message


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
    for name, definition in sorted((protocol.definitions | protocol.structs).items()):
        if isinstance(definition, StructDef):
            fields = ",".join(f"{member.name}:{member.wire_type}" for member in definition.fields)
            lines.append(f"struct={name}:{fields}")
            continue
        key = "flags" if definition.is_flags else "enum"
        values = ",".join(f"{value}={member}" if definition.is_flags else f"{member}={value}"
                          for member, value in definition.values)
        lines.append(f"{key}={name}:{definition.underlying}:{values}")
    for msg in protocol.messages:
        fields = ",".join(f"{member.name}:{member.wire_type}" for member in msg.fields)
        layout = f"prefix={msg.prefix_size};min={msg.min_size};max={msg.max_size}"
        lines.append(f"msg={msg.name}:0x{msg.id:04x}:{msg.direction}:{msg.dispatch}:{msg.async_token}:{layout}:{fields}")
    return "\n".join(lines) + "\n"


def combined_schema_hash(protocols):
    return fnv1a64("".join(f"{item.name}={item.schema_hash:016X}\n"
                          for item in sorted(protocols, key=lambda protocol: protocol.name)))


def protocol_symbols(protocol, target):
    def record(name, members):
        yield name
        yield from (f"{name}{member.name}Choice" for member in members if member.branches)

    yield from protocol.definitions
    if target == "csharp":
        yield f"{protocol.name}Schema"
    for definition in protocol.structs.values():
        yield from record(definition.name, definition.fields)
    for msg in protocol.messages:
        if not msg.extended:
            yield msg.name
        else:
            yield f"{msg.name}View"
            if msg.prefix_size:
                yield from record(f"{msg.name}Prefix", fixed_fields(msg))
            if target == "csharp":
                yield from (f"{msg.name}{member.name}Element" for member in tail_fields(msg)
                            if member.element.count is not None)
            if target == "cpp":
                yield f"Validate{msg.name}Payload"
        if target == "cpp" and mappable(protocol, msg):
            yield f"{msg.name}MapFields"
        if target == "cpp" and msg.visits_handles:
            yield f"Visit{msg.name}Handles"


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
            for name in sorted(protocol.struct_declarations):
                resolve_struct(name, protocol, modules)
            for declaration in protocol.declaration:
                message = read_message(declaration, protocol, modules)
                require(message.id not in all_ids, f"duplicate id 0x{message.id:04x}: {all_ids.get(message.id)}")
                require(message.name not in all_message_names,
                        f"duplicate message name {message.name}: {all_message_names.get(message.name)}")
                all_ids[message.id] = protocol.name
                all_message_names[message.name] = protocol.name
                protocol.messages.append(message)
            protocol.messages.sort(key=lambda msg: msg.id)
            for target in ("cpp", "csharp"):
                if target not in protocol.targets:
                    continue
                symbols = set()
                for symbol in protocol_symbols(protocol, target):
                    require(symbol not in symbols, f"{target}: duplicate generated symbol {symbol}")
                    symbols.add(symbol)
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


def add_offset(base, delta):
    return f"({base} + {delta})" if delta else base


def fixed_fields(msg):
    return [member for member in msg.fields if member.element is None]


def tail_fields(msg):
    return [member for member in msg.fields if member.element is not None]


def cpp_type(member, owner=""):
    if member.branches:
        return f"{owner}{member.name}Choice"
    if member.definition is not None:
        return f"::lf::gen::{member.definition.module}::{member.definition.name}"
    return PRIMITIVES[member.primitive].cpp


def cpp_element_type(member):
    return f"{member.name}Element" if member.element.count is not None else cpp_type(member.element)


def needs_validation(member):
    return member.has_required_handles or member.contains({"fixed", "fvec3", "oneof"})


def emit_fixed_walk(member, offset, indent, visit, *, depth=0, dialect="cpp", trusted=False):
    if member.count is not None:
        item = replace(member, count=None)
        index = f"item{depth}"
        index_type = "std::size_t" if dialect == "cpp" else "int"
        lines = emit_fixed_walk(item, f"({offset} + {index} * {item.size})", indent + "    ",
                                visit, depth=depth+1, dialect=dialect, trusted=trusted)
        if not lines:
            return []
        return [f"{indent}for ({index_type} {index} = 0; {index} < {member.count}; ++{index})",
                f"{indent}{{", *lines, f"{indent}}}"]
    if isinstance(member.definition, StructDef):
        return [line for field in member.definition.fields
                for line in emit_fixed_walk(field, add_offset(offset, field.offset), indent,
                                            visit, depth=depth+1, dialect=dialect, trusted=trusted)]
    if not member.branches:
        return visit(member, offset, indent)
    if dialect == "cpp":
        padding_test = f"!lf::WireZero(payload + {{offset}}, {{size}})"
    else:
        padding_test = "!global::LuauFlow.Protocol.LfWire.IsZero(payload.Slice({offset}, {size}))"
    cases = []
    for tag, branch in member.branches:
        lines = emit_fixed_walk(branch, add_offset(offset, 1), indent + "    ", visit,
                                depth=depth+1, dialect=dialect, trusted=trusted)
        padding = member.size - 1 - branch.size
        if padding and not trusted:
            condition = padding_test.format(offset=add_offset(offset, 1 + branch.size), size=padding)
            lines.append(f"{indent}    if ({condition}) return false;")
        cases.extend([f"{indent}case {tag}:", *lines, f"{indent}    break;"])
    return [f"{indent}switch (payload[{offset}])", f"{indent}{{", *cases,
            f"{indent}default: {'break;' if trusted else 'return false;'}", f"{indent}}}"]


def cpp_check(member, offset, indent):
    if member.required:
        return [f"{indent}if (lf::WireLoad<lf::Handle>(payload + {offset}).GetEntityId() == 0) return false;"]
    if member.primitive == "fixed":
        return [f"{indent}if (!lf::WireLoad<lf::Fixed>(payload + {offset}).IsInValidRange()) return false;"]
    if member.primitive == "fvec3":
        return [f"{indent}if (!lf::WireLoad<lf::FixedVec3>(payload + {offset}).IsInValidRange()) return false;"]
    return []


def cpp_visit(member, offset, indent):
    if member.primitive != "handle":
        return []
    return [f"{indent}if (!visitor(static_cast<std::uint16_t>({offset}), "
            f"lf::WireLoad<lf::Handle>(payload + {offset}), {str(member.required).lower()}, context)) return false;"]


def cpp_normalize(member, offset, indent):
    if member.primitive == "bool":
        return [f"{indent}payload[{offset}] = static_cast<std::uint8_t>(payload[{offset}] != 0);"]
    return []


def cpp_choice(owner, member):
    name = cpp_type(member, owner)
    slot = member.size - 1
    lines = [f"struct {name}", "{", "    enum class Tag : std::uint8_t", "    {"]
    lines.extend(f"        {branch.name} = {tag}," for tag, branch in member.branches)
    lines += ["    };", "", "    Tag GetTag() const noexcept { return static_cast<Tag>(m_Tag); }"]
    for tag, branch in member.branches:
        if tag == 0:
            lines += [f"    static {name} MakeNone() noexcept {{ return {{}}; }}"]
            continue
        type_name = cpp_type(branch)
        if branch.count is not None:
            lines.append(f"    using {branch.name}Value = {type_name}[{branch.count}];")
            type_name = f"{branch.name}Value"
        lines += [f"    static {name} Make{branch.name}(const {type_name}& value) noexcept", "    {",
                  f"        {name} result{{}};", f"        result.m_Tag = {tag};",
                  f"        std::memcpy(result.m_Value, &value, {branch.size});",
                  "        return result;", "    }",
                  f"    bool TryGet{branch.name}({type_name}& value) const noexcept", "    {",
                  f"        if (GetTag() != Tag::{branch.name}) return false;",
                  f"        std::memcpy(&value, m_Value, {branch.size});", "        return true;", "    }"]
    lines += ["private:", "    std::uint8_t m_Tag = 0;"]
    if slot:
        lines.append(f"    std::uint8_t m_Value[{slot}]{{}};")
    return lines + ["};", f"static_assert(sizeof({name}) == {member.size});", ""]


def cpp_record(name, members, size, constants=()):
    lines = [line for member in members if member.branches for line in cpp_choice(name, member)]
    lines += [f"struct {name}", "{", *constants]
    for member in members:
        array = "" if member.count is None else f"[{member.count}]"
        lines.append(f"    {cpp_type(member, name)} {member.name}{array};")
    lines += ["};", f"static_assert(std::is_trivially_copyable_v<{name}>);",
              f"static_assert(sizeof({name}) == {size or 1});"]
    lines.extend(f"static_assert(offsetof({name}, {member.name}) == {member.offset});" for member in members)
    return lines + [""]


def cpp_tails(msg, visit, *, validating):
    lines = []
    if not tail_fields(msg):
        return lines
    lines.append(f"    std::size_t cursor = {msg.prefix_size};")
    for member in tail_fields(msg):
        lines += ["    {",
                  "        if (size - cursor < 2) return false;",
                  "        const auto count = lf::WireLoad<std::uint16_t>(payload + cursor);",
                  "        cursor += 2;",
                  f"        if (count > {member.max_count} || count > (size - cursor) / {member.stride}) return false;"]
        value_offset = add_offset("entry", member.key.size if member.key else 0)
        checks = emit_fixed_walk(member.element, value_offset, "            ", visit)
        if member.key and validating:
            key = cpp_type(member.key)
            checks = [f"            if (i != 0 && !(lf::WireLoad<{key}>(payload + entry - {member.stride}) <",
                      f"                lf::WireLoad<{key}>(payload + entry))) return false;", *checks]
        if checks:
            lines += ["        for (std::size_t i = 0; i < count; ++i)", "        {",
                      f"            const auto entry = cursor + i * {member.stride};", *checks, "        }"]
        lines += [f"        cursor += std::size_t{{count}} * {member.stride};", "    }"]
    return lines


def cpp_payload_functions(msg):
    name = msg.name
    lines = []
    size_checks = [f"size < {msg.min_size}"] if msg.min_size else []
    size_checks += [f"size > {msg.max_size}"] if msg.min_size != msg.max_size else []
    if msg.min_size == msg.max_size:
        size_checks = [f"size != {msg.min_size}"]
    base = " || ".join(["!payload", *size_checks])
    for prefix, visit in (("Validate", cpp_check), ("Visit", cpp_visit)):
        validating = prefix == "Validate"
        if validating:
            if not msg.validates_payload:
                continue
            args = ""
            fn = f"Validate{name}Payload"
        else:
            if not msg.visits_handles:
                continue
            args = ", lf::HandleVisitorFn visitor, void* context"
            fn = f"Visit{name}Handles"
        lines += [f"inline bool {fn}(const std::uint8_t* payload, std::uint16_t size{args}) noexcept",
                  "{", f"    if ({base}{' || !visitor' if args else ''}) return false;"]
        for member in fixed_fields(msg):
            if validating or member.contains({"handle"}):
                lines.extend(emit_fixed_walk(member, str(member.offset), "    ", visit))
        lines.extend(cpp_tails(msg, visit, validating=validating))
        lines += ["    return cursor == size;" if tail_fields(msg) else "    return true;", "}", ""]
    return lines


def cpp_extended(msg):
    name = msg.name
    prefix = f"{name}Prefix"
    fields = fixed_fields(msg)
    tails = tail_fields(msg)
    lines = [f"class {name}View", "{", "public:"]
    for member in tails:
        if member.element.count is not None:
            lines.append(f"    using {cpp_element_type(member)} = {cpp_type(member.element)}[{member.element.count}];")
    lines += [
             f"    static constexpr std::uint16_t MessageId = Id::{name};",
             f"    static constexpr lf::BufferDir Dir = lf::BufferDir::{'Inbound' if msg.direction == 'in' else 'Outbound'};",
             f"    static constexpr std::uint16_t PrefixSize = {msg.prefix_size};",
             f"    static constexpr std::uint16_t MinWireSize = {msg.min_size};",
             f"    static constexpr std::uint16_t MaxWireSize = {msg.max_size};",
             f"    static bool TryOpen(std::span<const std::uint8_t> payload, {name}View& view) noexcept",
             "    {", "        view = {};",
             f"        if (payload.size() > MaxWireSize || !Validate{name}Payload(payload.data(),",
             "            static_cast<std::uint16_t>(payload.size()))) return false;",
             "        view.m_Payload = payload.data();"]
    if tails:
        lines.append("        std::size_t cursor = PrefixSize;")
    for member in tails:
        field = member.name
        lines += [f"        view.m_{field}Count = lf::WireLoad<std::uint16_t>(payload.data() + cursor);",
                  f"        view.m_{field}Offset = cursor + 2;",
                  f"        cursor += 2 + std::size_t{{view.m_{field}Count}} * {member.stride};"]
    if tails:
        lines.append("        (void)cursor;")
    lines += ["        return true;", "    }"]
    for member in fields:
        field = member.name
        item = replace(member, count=None)
        type_name = cpp_type(item, prefix)
        index = "std::size_t index, " if member.count else ""
        condition = f" || index >= {member.count}" if member.count else ""
        delta = f" + index * {item.size}" if member.count else ""
        lines += [f"    bool TryGet{field}({index}{type_name}& value) const noexcept", "    {",
                  f"        if (!m_Payload{condition}) return false;",
                  f"        std::memcpy(&value, m_Payload + {member.offset}{delta}, {item.size});",
                  "        return true;", "    }"]
    for member in tails:
        field, value = member.name, cpp_element_type(member)
        key = cpp_type(member.key) if member.key else None
        args = f"{key}& key, " if key else ""
        lines += [f"    std::uint16_t {field}Count() const noexcept {{ return m_{field}Count; }}",
                  f"    bool TryGet{field}(std::size_t index, {args}{value}& value) const noexcept",
                  "    {", f"        if (index >= m_{field}Count) return false;",
                  f"        const auto* entry = m_Payload + m_{field}Offset + index * {member.stride};"]
        delta = ""
        if key:
            lines.append(f"        key = lf::WireLoad<{key}>(entry);")
            delta = f" + {member.key.size}"
        lines += [f"        std::memcpy(&value, entry{delta}, {member.element.size});",
                  "        return true;", "    }"]
        if key:
            lines += [f"    bool TryFind{field}({key} key, {value}& value) const noexcept",
                      "    {", f"        std::size_t first = 0, last = {field}Count();",
                      "        while (first < last)", "        {",
                      "            const auto middle = first + (last - first) / 2;",
                      f"            const auto candidate = lf::WireLoad<{key}>(m_Payload + m_{field}Offset + middle * {member.stride});",
                      "            if (candidate < key) first = middle + 1;",
                      "            else if (key < candidate) last = middle;",
                      f"            else {{ {key} found; return TryGet{field}(middle, found, value); }}",
                      "        }", "        return false;", "    }"]

    parameters = [f"const {prefix}& fixed"] if fields else []
    arguments = ["fixed"] if fields else []
    for member in tails:
        field = member.name
        if member.key:
            parameters.append(f"std::span<const {cpp_type(member.key)}> keys{field}")
            arguments.append(f"keys{field}")
        parameters.append(f"std::span<const {cpp_element_type(member)}> values{field}")
        arguments.append(f"values{field}")
    args = ", ".join(parameters)
    call = ", ".join(arguments)
    lines += [f"    static bool TryMeasure({args + ', ' if args else ''}std::uint16_t& size) noexcept",
              "    {", "        size = 0;"]
    checks = [line for member in fields for line in emit_fixed_walk(member, str(member.offset), "        ", cpp_check)]
    if checks:
        lines += ["        {", "            const auto* payload = reinterpret_cast<const std::uint8_t*>(&fixed);",
                  *("    " + line for line in checks), "        }"]
    elif fields:
        lines.append("        (void)fixed;")
    lines.append("        std::size_t bytes = MinWireSize;")
    for member in tails:
        field = f"values{member.name}"
        lines += [f"        if ({field}.size() > {member.max_count}) return false;"]
        if member.key:
            keys = f"keys{member.name}"
            lines += [f"        if ({keys}.size() != {field}.size()) return false;",
                      f"        for (std::size_t i = 1; i < {keys}.size(); ++i)",
                      f"            if (!({keys}[i - 1] < {keys}[i])) return false;"]
        checks = emit_fixed_walk(member.element, "0", "            ", cpp_check)
        if checks:
            lines += [f"        for (const auto& value : {field})", "        {",
                      "            const auto* payload = reinterpret_cast<const std::uint8_t*>(&value);",
                      *checks, "        }"]
        lines.append(f"        bytes += {field}.size() * {member.stride};")
    lines += ["        size = static_cast<std::uint16_t>(bytes);", "        return true;", "    }",
              f"    static bool TryWrite(std::span<std::uint8_t> dst, {args + ', ' if args else ''}std::uint16_t& size) noexcept",
              "    {",
              f"        if (!TryMeasure({call + ', ' if call else ''}size) || dst.size() < size)",
              "        {", "            size = 0;", "            return false;", "        }"]
    if fields:
        lines.append("        std::memcpy(dst.data(), &fixed, PrefixSize);")
        checks = [line for member in fields if member.contains({"bool"})
                  for line in emit_fixed_walk(member, str(member.offset), "            ", cpp_normalize,
                                              trusted=True)]
        if checks:
            lines += ["        {", "            auto* payload = dst.data();", *checks, "        }"]
    if tails:
        lines.append("        auto* cursor = dst.data() + PrefixSize;")
    for member in tails:
        field = f"values{member.name}"
        lines += ["        {", f"            const auto count = static_cast<std::uint16_t>({field}.size());",
                  "            std::memcpy(cursor, &count, sizeof(count));", "            cursor += sizeof(count);",
                  "            for (std::size_t i = 0; i < count; ++i)", "            {"]
        if member.key:
            lines += [f"                std::memcpy(cursor, &keys{member.name}[i], {member.key.size});",
                      f"                cursor += {member.key.size};"]
        lines += [f"                std::memcpy(cursor, &{field}[i], {member.element.size});"]
        if member.element.contains({"bool"}):
            lines += ["                auto* payload = cursor;",
                      *emit_fixed_walk(member.element, "0", "                ", cpp_normalize, trusted=True)]
        lines += [f"                cursor += {member.element.size};", "            }", "        }"]
    lines += ["        return true;", "    }", "", "private:", "    const std::uint8_t* m_Payload = nullptr;"]
    for member in tails:
        lines += [f"    std::size_t m_{member.name}Offset = 0;", f"    std::uint16_t m_{member.name}Count = 0;"]
    return lines + ["};", ""]


def batch_layout(message):
    """Unambiguous structural equality, independent of message and field names."""
    if message.extended or message.async_token != "-" or not message.fields:
        return ""

    def field_layout(member):
        if isinstance(member.definition, StructDef):
            kind = "{" + ",".join(map(field_layout, member.definition.fields)) + "}"
        elif isinstance(member.definition, TypeDef):
            kind = member.definition.qualified + "/" + member.definition.underlying
        else:
            kind = member.primitive
        count = f"[{member.count}]" if member.count is not None else ""
        required = "!" if member.required else ""
        return f"{member.offset}:{kind}{count}{required}:{member.size}"

    return "v1/" + ",".join(map(field_layout, message.fields))


def mappable(protocol, message):
    if protocol.name == "Core" and message.name in {
            "EntitySpawned", "EntityDespawned", "HostMigrated", "ActionDone", "CancelAction",
            "RequestDespawn", "DebugLog", "DebugStateChanged"}:
        return False
    return (bool(batch_layout(message)) and
            all(field.definition is None and field.count is None and
                field.primitive not in {"vec3", "fvec3", "none"} for field in message.fields))


def render_cpp(protocol, modules):
    lines = [
        f"// {COPYRIGHT}",
        generated_header(protocol),
        "#pragma once",
        "",
        "#include <array>",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <cstring>",
        "#include <span>",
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
    for definition in protocol.structs.values():
        lines.extend(cpp_record(definition.name, definition.fields, definition.size))
    for msg in protocol.messages:
        direction = "Inbound" if msg.direction == "in" else "Outbound"
        if msg.extended:
            if msg.prefix_size:
                lines.extend(cpp_record(f"{msg.name}Prefix", fixed_fields(msg), msg.prefix_size))
        else:
            lines.extend(cpp_record(msg.name, msg.fields, msg.wire_size, (
                f"    static constexpr std::uint16_t MessageId = Id::{msg.name};",
                f"    static constexpr lf::BufferDir Dir = lf::BufferDir::{direction};",
                f"    static constexpr std::uint16_t WireSize = {msg.wire_size};")))
    lines += ["#pragma pack(pop)", ""]
    for msg in protocol.messages:
        lines.extend(cpp_payload_functions(msg))
        if msg.extended:
            lines.extend(cpp_extended(msg))

    for msg in protocol.messages:
        if mappable(protocol, msg):
            lines.append(f"inline constexpr std::array<lf::MapField, {len(msg.fields)}> {msg.name}MapFields{{{{")
            for field in msg.fields:
                lines.append(f'    {{"{field.name}", "{field.primitive}", {field.offset}, {field.size}, '
                             f'{str(field.required).lower()}}},')
            lines.append("}};")
    imports = ", ".join(f'"{name}"' for name in protocol.imports)
    lines += ["", f"inline constexpr std::array<std::string_view, {len(protocol.imports)}> Imports{{{imports}}};",
              f"inline constexpr std::array<lf::MessageMeta, {len(protocol.messages)}> Messages{{{{"]
    for msg in protocol.messages:
        dispatch = {"-": "None", "range": "Range", "host_executor": "HostExecutor"}[msg.dispatch]
        async_literal = str(msg.async_token != "-").lower()
        name = msg.name + ("View" if msg.extended else "")
        validator = f"Validate{msg.name}Payload" if msg.validates_payload else "nullptr"
        visitor = f"Visit{msg.name}Handles" if msg.visits_handles else "nullptr"
        required = str(msg.has_required_handles).lower()
        layout = batch_layout(msg)
        suffix = f', "{layout}"' if layout else ""
        if mappable(protocol, msg):
            suffix += f", {msg.name}MapFields"
        lines.append(f"    {{{name}::MessageId, {name}::Dir, {msg.prefix_size}, {msg.min_size}, {msg.max_size}, "
                     f"{async_literal}, {msg.token_offset}, lf::DispatchMode::{dispatch}, {validator}, {visitor}, {required}{suffix}}},")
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


def luau_layout(fields):
    return "table.freeze({" + ", ".join(
        luau_descriptor(member, name, offset, primitive)
        for member in fields for name, primitive, offset in luau_components(member)) + "} :: { Shape.Field })"


def luau_descriptor(member, name=None, delta=0, primitive=None):
    kind = primitive or member.primitive
    if isinstance(member.definition, TypeDef) and member.definition.is_flags:
        kind = "u" + kind[1:]
    if member.count is not None:
        item = replace(member, count=None, offset=0)
        value = luau_descriptor(item, "", 0, kind)
        kind, width = "array", member.size
        extra = f"Count = {member.count}, Stride = {item.size}, Element = {value},"
    else:
        width = PRIMITIVES[kind].size if kind in PRIMITIVES else member.size
        extra = ""
        if isinstance(member.definition, StructDef):
            extra = f"Fields = {luau_layout(member.definition.fields)},"
        elif member.branches:
            branches = ", ".join(f"[{tag}] = {luau_descriptor(branch)}" for tag, branch in member.branches)
            extra = f"Branches = table.freeze({{{branches}}} :: {{ [number]: Shape.Field }}),"
        elif member.element is not None:
            extra = f"Count = {member.max_count}, Stride = {member.stride}, Element = {luau_descriptor(member.element)},"
            if member.key:
                extra += f" Key = {luau_descriptor(member.key)},"
    if member.required:
        extra += " Required = true,"
    return (f'table.freeze({{Name = "{member.name if name is None else name}", Kind = "{kind}", '
            f'Offset = {member.offset + delta}, Width = {width}, {extra}}} :: Shape.Field)')


def luau_argument(name):
    candidate = name[0].lower() + name[1:]
    reserved = LUAU_KEYWORDS | {"w", "b", "o", "target", "payload", "buffer", "index", "fieldOffset",
                                "vector", "continue", "Wire", "grown", "offset", "math", "type"}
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


def luau_prevalidated(msg, metadata):
    """Specialize fixed offsets only. Keep nested containers on the shape reader."""
    fallback = f"        Shape.readValidated({metadata}, b, o, payload)"

    def simple(fields):
        return all(f.count is None and (not isinstance(f.definition, StructDef)
                   or simple(f.definition.fields)) for f in fields)

    if msg.extended or not simple(msg.fields):
        return [fallback]

    def emit(fields, target, base, indent):
        for member in fields:
            offset = base + member.offset
            if isinstance(member.definition, StructDef):
                nested = f'{target}["{member.name}"]'
                yield f"{indent}if not {nested} then {nested} = {{}} end"
                yield from emit(member.definition.fields, nested, offset, indent)
            else:
                for name, primitive, delta in luau_components(member):
                    if isinstance(member.definition, TypeDef) and member.definition.is_flags:
                        primitive = "u" + primitive[1:]
                    location = luau_location("o", offset + delta)
                    if primitive == "handle":
                        high = luau_location("o", offset + delta + 4)
                        value = f"buffer.readu32(b, {location}) + buffer.readu16(b, {high}) * 4294967296"
                    else:
                        value = luau_read(primitive, location)
                    yield f'{indent}{target}["{name}"] = {value}'

    return ["        if Wire.deterministic then", "    " + fallback, "        else",
            *emit(msg.fields, "payload", 0, "            "), "        end"]


def render_luau_message(msg):
    components = [(member, name, primitive, offset) for member in msg.fields
                  for name, primitive, offset in luau_components(member)]
    inbound = msg.direction == "in"
    # Luau has a register limit. Group wide messages into an existing payload
    # table so their writers can still reserve and commit as one message.
    compound = msg.extended or any(isinstance(member.definition, StructDef) for member in msg.fields)
    use_payload = inbound or compound or len(components) > 64
    metadata = f"M.Meta[M.Id.{msg.name}]"
    lines = [f"function M.validate_{msg.name}(b: buffer, o: number, payloadSize: number): boolean",
             f"    return Shape.validate({metadata}, b, o, payloadSize)", "end", ""]
    if inbound or compound:
        lines += [f"function M.new_{msg.name}(): Shape.Payload",
                  f"    return Shape.newPayload({metadata}.Fields)", "end", "",
                  f"function M.copy_{msg.name}(dst: Shape.Payload, src: Shape.Payload)",
                  f"    Shape.copy({metadata}.Fields, dst, src)", "end", "",
                  f"function M.open_{msg.name}(b: buffer, o: number, payloadSize: number, payload: Shape.Payload): boolean",
                  f"    return Shape.open({metadata}, b, o, payloadSize, payload)", "end", "",
                  f"function M.read_{msg.name}(b: buffer, o: number, payloadSize: number, payload: Shape.Payload, prevalidated: boolean?): boolean",
                  "    if prevalidated then",
                  *luau_prevalidated(msg, metadata),
                  "        return true",
                  "    end",
                  f"    return M.open_{msg.name}(b, o, payloadSize, payload)", "end", ""]
    if inbound:
        lines += [f"export type {msg.name}Payload = Shape.Payload", ""]
        return lines
    if compound:
        lines += [f"export type {msg.name}Payload = Shape.Payload", "",
                  f"function M.write_{msg.name}(w: Wire.Writer, target: number, payload: {msg.name}Payload): boolean",
                  f"    return Shape.write({metadata}, w, target, payload)", "end", ""]
        return lines
    if use_payload:
        lines.append(f"export type {msg.name}Payload = {{")
        for member, name, primitive, _ in components:
            lines.append(f"    {name}: {luau_type(primitive, member.count is not None)},")
        lines += ["}", ""]
    args = ["w: Wire.Writer", "target: number"]
    if use_payload:
        args.append(f"payload: {msg.name}Payload")
    else:
        args.extend(f"{luau_argument(name)}: {luau_type(primitive, member.count is not None)}"
                    for member, name, primitive, _ in components)
        require(len(args) == len({arg.split(":")[0] for arg in args}),
                f"{msg.name} has colliding Luau writer parameter names")
    result = "b, o" if components else "b"
    lines += [f"function M.write_{msg.name}({', '.join(args)}): boolean"]
    if use_payload:
        lines.append('    if type(payload) ~= "table" then return false end')
    for member, name, primitive, _ in components:
        value = f'rawget(payload, "{name}")' if use_payload else luau_argument(name)
        if member.count is not None:
            if isinstance(member.definition, TypeDef) and member.definition.is_flags:
                primitive = "u" + primitive[1:]
            required = ", true" if member.required else ""
            lines.append(f'    if not Wire.validArray({value}, {member.count}, "{primitive}"{required}) then return false end')
        elif member.required or primitive in ("fixed", "handle"):
            valid = "validHandle" if primitive == "handle" else "validFixed"
            required = f" or {value} == 0" if member.required else ""
            if primitive == "handle" and not use_payload:
                lines.append(f'    if type({value}) ~= "number" or {value} < 0 or {value} > 281474976710655'
                             f' or {value} ~= math.floor({value}){required} then return false end')
            else:
                lines.append(f"    if not Wire.{valid}({value}){required} then return false end")
    inline = bool(components) and not use_payload and not any(f.count for f in msg.fields)
    if inline:
        lines += ["    local o = w.cursor + 12",
                  "    local b = w.buf",
                  f"    if o + {msg.wire_size} > w.cap then",
                  f"        local grown, offset = Wire.reserve(w, M.Id.{msg.name}, {msg.wire_size}, target)",
                  "        if not grown then return false end",
                  "        b, o = grown, offset",
                  "    else",
                  '        if type(target) ~= "number" or target < 0 or target > 281474976710655'
                  ' or target ~= math.floor(target) then return false end',
                  f"        buffer.writeu32(b, o - 12, {msg.id + msg.wire_size * 65536})",
                  "        if target < 4294967296 then",
                  "            buffer.writeu32(b, o - 8, target)",
                  "            buffer.writeu32(b, o - 4, 0)",
                  "        else",
                  "            Wire.writeValidatedHandle(b, o - 8, target)",
                  "        end",
                  "    end"]
    else:
        lines += [f"    local {result} = Wire.reserve(w, M.Id.{msg.name}, {msg.wire_size}, target)",
                  "    if not b then return false end"]
    for member in msg.fields:
        array = member.count is not None
        stride = PRIMITIVES[member.primitive].size
        base = "fieldOffset" if array else "o"
        indent = "        " if array else "    "
        if array:
            lines += [f"    for index = 1, {member.count} do",
                      f"        local fieldOffset = {luau_location('o', member.offset)} + (index - 1) * {stride}"]
        for name, primitive, offset in luau_components(member):
            loc = luau_location(base, offset if array else member.offset + offset)
            value = f'rawget(payload, "{name}")' if use_payload else luau_argument(name)
            if array:
                value = f"rawget({value}, index)"
            if member.definition is not None and member.definition.is_flags:
                primitive = "u" + primitive[1:]
            if primitive == "handle" and not array and not use_payload:
                # Only immutable scalar arguments remain valid across a potential grow callback.
                lines += [f"    if {value} < 4294967296 then",
                          f"        buffer.writeu32(b, {loc}, {value})",
                          f"        buffer.writeu32(b, {loc} + 4, 0)",
                          "    else",
                          f"        Wire.writeValidatedHandle(b, {loc}, {value})",
                          "    end"]
            else:
                lines.extend(indent + line for line in luau_write(primitive, loc, value))
        if array:
            lines.append("    end")
    if inline:
        lines += [f"    w.cursor = o + {msg.wire_size}", "    w.count += 1"]
    else:
        lines.append(f"    Wire.commit(w, {msg.wire_size})")
    return lines + ["    return true", "end", ""]


def luau_imports(protocol):
    return "table.freeze({ " + ", ".join(f'"{name}"' for name in protocol.imports) + " })"


def render_luau(protocol):
    lines = ["--!strict", f"-- {COPYRIGHT}", "--!native", generated_header(protocol, "--")]
    if protocol.messages:
        lines.append('local Wire = require("@luauflow/wire")')
    lines += ['local Shape = require("@luauflow/wire_shape")', ""]
    lines += ["local M = {}", f'M.Module = "{protocol.name}"',
              f"M.SchemaHashLo = 0x{protocol.schema_hash & 0xFFFFFFFF:08X}",
              f"M.SchemaHashHi = 0x{protocol.schema_hash >> 32:08X}",
              f"M.Deterministic = {str(protocol.deterministic).lower()}",
              f"M.Imports = {luau_imports(protocol)}",
              "M.MessageNames = table.freeze({"]
    lines += [f'    "{msg.name}",' for msg in protocol.messages]
    lines += ["} :: { string })", "M.Id = table.freeze({"]
    lines += [f"    {msg.name} = 0x{msg.id:04X}," for msg in protocol.messages]
    lines += ["})", "M.Meta = table.freeze({"]
    for msg in protocol.messages:
        lines += [f"    [M.Id.{msg.name}] = table.freeze({{",
                  f'        MessageId = M.Id.{msg.name}, Dir = "{msg.direction}", PrefixSize = {msg.prefix_size},',
                  f'        MinWireSize = {msg.min_size}, MaxWireSize = {msg.max_size},',
                  f'        HasAsyncToken = {str(msg.async_token != "-").lower()}, TokenOffset = {msg.token_offset}, '
                  f'DispatchMode = "{msg.dispatch}", Extended = {str(msg.extended).lower()},',
                  f'        Fields = {luau_layout(msg.fields)},', "    }),"]
    lines += ["} :: { [number]: Shape.Meta })", ""]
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
    # Keep the original function identities. Custom wrappers retain row semantics.
    lines.append("M.MapFunctions = table.freeze({")
    for msg in protocol.messages:
        if mappable(protocol, msg):
            fn = "read" if msg.direction == "in" else "write"
            lines.append(f"    [M.Id.{msg.name}] = M.{fn}_{msg.name},")
    lines.append("} :: { [number]: any })")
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


def cs_field_type(member, modules, owner=""):
    if member.branches:
        return f"{owner}{member.name}Choice"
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
    if isinstance(member.definition, StructDef) or member.branches:
        size = replace(member, count=None).size
        return [f"{indent}if (!{type_name}.TryRead(payload.Slice({offset}, {size}), out var nested{member.name})) return false;",
                f"{indent}{value} = nested{member.name};"]
    primitive = member.primitive
    lines = []
    parts = []
    for axis, component, delta in cs_components(primitive):
        expression = cs_read(component, cs_offset(offset, delta))
        if component == "fixed":
            number = f"raw{member.name}{axis}"
            lines += [f"{indent}long {number} = {expression};",
                      f"{indent}if ({number} < -(1L << 53) || {number} > (1L << 53)) return false;"]
            expression = f"new {PRIMITIVES['fixed'].csharp} {{ Raw = {number} }}"
        parts.append(f"{axis} = {expression}" if axis else expression)
    expression = parts[0] if len(parts) == 1 else f"new {type_name} {{ {', '.join(parts)} }}"
    if member.definition is not None:
        expression = f"({type_name}){expression}"
    lines.append(f"{indent}{value} = {expression};")
    if member.required:
        lines.append(f"{indent}if ({value}.EntityId == 0) return false;")
    return lines


def cs_write_member(member, offset, indent, validate):
    base = f"this.{member.name}" + ("[index]" if member.count is not None else "")
    lines = []
    if isinstance(member.definition, StructDef) or member.branches:
        size = replace(member, count=None).size
        if validate:
            return [f"{indent}if (!{base}.IsValid()) return false;"]
        return [f"{indent}{base}.TryWrite(dst.Slice({offset}, {size}));"]
    if validate and member.required:
        return [f"{indent}if ({base}.EntityId == 0) return false;"]
    for axis, primitive, delta in cs_components(member.primitive):
        value = f"{base}.{axis}" if axis else base
        if validate:
                lines.append(f"{indent}if (!{value}.IsInValidRange()) return false;")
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
                stride = replace(member, count=None).size
                lines.append(f"                int offset = {member.offset} + index * {stride};")
            lines.extend(emit(member, "offset", "                "))
            lines.append("            }")
    return lines


def cs_check_value(member, value):
    if isinstance(member.definition, StructDef) or member.branches:
        return f"{value}.IsValid()"
    if member.required:
        return f"{value}.EntityId != 0"
    if member.primitive == "fixed":
        return f"{value}.IsInValidRange()"
    if member.primitive == "fvec3":
        return " && ".join(f"{value}.{axis}.IsInValidRange()" for axis in "XYZ")
    return "true"


def cs_decode_value(member, location, value, modules, indent, *, assign=False):
    if isinstance(member.definition, StructDef) or member.branches:
        type_name = cs_field_type(member, modules)
        declaration = "" if assign else f"{type_name} "
        return [f"{indent}if (!{type_name}.TryRead({location}, out {declaration}{value})) return false;"]
    type_name = cs_field_type(member, modules)
    primitive = member.primitive
    declaration = "" if assign else f"{type_name} "
    if primitive in ("fixed", "fvec3"):
        method = "ReadFixed" if primitive == "fixed" else "ReadFixedVec3"
        return [f"{indent}if (!{CS_WIRE}.{method}({location}, out {declaration}{value})) return false;"]
    method = "Vec3" if primitive == "vec3" else primitive.capitalize()
    cast = f"({type_name})" if isinstance(member.definition, TypeDef) else ""
    lines = [f"{indent}{declaration}{value} = {cast}{CS_WIRE}.Read{method}({location});"]
    if member.required:
        lines.append(f"{indent}if ({value}.EntityId == 0) return false;")
    return lines


def cs_encode_value(member, location, value):
    if isinstance(member.definition, StructDef) or member.branches:
        return f"{value}.TryWrite({location});"
    primitive = member.primitive
    method = {"vec3": "Vec3", "fvec3": "FixedVec3"}.get(primitive, primitive.capitalize())
    if isinstance(member.definition, TypeDef):
        value = f"({PRIMITIVES[primitive].csharp}){value}"
    return f"{CS_WIRE}.Write{method}({location}, {value});"


def cs_choice(owner, member, modules):
    name = cs_field_type(member, modules, owner)
    lines = [f"    [global::System.Runtime.InteropServices.StructLayout(global::System.Runtime.InteropServices.LayoutKind.Explicit, Size = {member.size})]",
             f"    public struct {name}", "    {", "        public enum Tag : byte", "        {"]
    lines.extend(f"            {branch.name} = {tag}," for tag, branch in member.branches)
    lines += ["        }", "",
              "        [global::System.Runtime.InteropServices.FieldOffset(0)] private byte _tag;",
              "        public readonly Tag ActiveTag => (Tag)_tag;"]
    for tag, branch in member.branches:
        field_name = branch.name
        if tag == 0:
            lines.append(f"        public static {name} MakeNone() => default;")
            continue
        value_type = cs_field_type(branch, modules)
        if branch.count is not None:
            lines.extend(render_cs_array(branch, value_type))
            value_type = f"{field_name}Array"
        lines += [f"        [global::System.Runtime.InteropServices.FieldOffset(1)] private {value_type} _{field_name};",
                  f"        public static {name} Make{field_name}({value_type} value) =>",
                  f"            new {name} {{ _tag = {tag}, _{field_name} = value }};",
                  f"        public readonly bool TryGet{field_name}(out {value_type} value)",
                  "        {", f"            value = ActiveTag == Tag.{field_name} ? _{field_name} : default;",
                  f"            return ActiveTag == Tag.{field_name};", "        }"]
    lines += ["", "        public bool IsValid()", "        {", "            switch (ActiveTag)", "            {"]
    for tag, branch in member.branches:
        lines.append(f"                case Tag.{branch.name}:")
        if tag == 0:
            lines.append("                    return true;")
        elif branch.count is None:
            lines.append(f"                    return {cs_check_value(branch, '_' + branch.name)};")
        else:
            check = cs_check_value(branch, f"_{branch.name}[index]")
            if check != "true":
                lines += [f"                    for (int index = 0; index < {branch.count}; ++index)",
                          f"                        if (!({check})) return false;"]
            lines.append("                    return true;")
    lines += ["                default: return false;", "            }", "        }", "",
              f"        public static bool TryRead(global::System.ReadOnlySpan<byte> payload, out {name} value)",
              "        {", "            value = default;",
              f"            if (payload.Length != {member.size}) return false;",
              f"            {name} decoded = default;",
              "            decoded._tag = payload[0];", "            switch (decoded.ActiveTag)", "            {"]
    for tag, branch in member.branches:
        lines += [f"                case Tag.{branch.name}:", "                {"]
        padding = member.size - 1 - branch.size
        if padding:
            lines.append(f"                    if (!{CS_WIRE}.IsZero(payload.Slice({1 + branch.size}, {padding}))) return false;")
        if tag != 0:
            value = f"decoded._{branch.name}"
            if branch.count is None:
                lines.extend(cs_decode_value(branch, f"payload.Slice(1, {branch.size})", value,
                                             modules, "                    ", assign=True))
            else:
                item = replace(branch, count=None)
                lines += [f"                    for (int index = 0; index < {branch.count}; ++index)", "                    {"]
                lines.extend(cs_decode_value(item, f"payload.Slice(1 + index * {item.size}, {item.size})",
                                             "item", modules, "                        "))
                lines += [f"                        {value}[index] = item;", "                    }"]
        lines += ["                    break;", "                }"]
    lines += ["                default: return false;", "            }", "            value = decoded;",
              "            return true;", "        }", "",
              "        public bool TryWrite(global::System.Span<byte> dst)", "        {",
              f"            if (dst.Length < {member.size} || !IsValid()) return false;",
              f"            dst.Slice(0, {member.size}).Clear();", "            dst[0] = _tag;"]
    has_values = any(tag != 0 for tag, _ in member.branches)
    if has_values:
        lines += ["            switch (ActiveTag)", "            {"]
    for tag, branch in member.branches:
        if tag == 0:
            continue
        lines.append(f"                case Tag.{branch.name}:")
        value = f"_{branch.name}"
        if branch.count is None:
            lines.append("                    " + cs_encode_value(branch, f"dst.Slice(1, {branch.size})", value))
        else:
            item = replace(branch, count=None)
            lines.extend([f"                    for (int index = 0; index < {branch.count}; ++index)",
                          "                        " + cs_encode_value(item,
                          f"dst.Slice(1 + index * {item.size}, {item.size})", f"{value}[index]")])
        lines.append("                    break;")
    if has_values:
        lines += ["            }"]
    return lines + ["            return true;", "        }", "    }", ""]


def cs_record(name, members, size, modules, constants=()):
    lines = [line for member in members if member.branches for line in cs_choice(name, member, modules)]
    lines += [f"    {CS_PACK}", f"    public struct {name}", "    {", *constants,
              f"        public const ushort WireSize = {size};", ""]
    for member in members:
        type_name = cs_field_type(member, modules, name)
        if member.count is not None:
            lines.extend(render_cs_array(member, type_name))
            type_name = f"{member.name}Array"
        lines.append(f"        public {type_name} {member.name};")
        if member.primitive == "bool" and member.count is None:
            lines += [f"        public bool {member.name}Value", "        {",
                      f"            readonly get => {member.name} != 0;",
                      f"            set => {member.name} = (byte)(value ? 1 : 0);", "        }"]

    checked_members = [member for member in members if needs_validation(member)]
    lines += ["", f"        public static bool TryRead(global::System.ReadOnlySpan<byte> payload, out {name} msg)",
              "        {", "            msg = default;",
              "            if (payload.Length != WireSize) return false;"]
    if members:
        lines.append(f"            {name} decoded = default;")
        lines.extend(cs_visit_members(members, lambda member, offset, indent:
                                      cs_read_member(member, cs_field_type(member, modules, name), offset, indent)))
        lines.append("            msg = decoded;")
    modifier = "" if any(member.count is not None or member.branches or isinstance(member.definition, StructDef)
                         for member in members) else "readonly "
    lines += ["            return true;", "        }", "",
              f"        public {modifier}bool IsValid()", "        {"]
    lines.extend(cs_visit_members(checked_members, lambda member, offset, indent:
                                  cs_write_member(member, offset, indent, validate=True), needs_offset=False))
    # A struct may have no special scalar fields, but valid nested structs still use the same entry point.
    lines += ["            return true;", "        }", "",
              f"        public {modifier}bool TryWrite(global::System.Span<byte> dst)", "        {",
              "            if (dst.Length < WireSize || !IsValid()) return false;"]
    lines.extend(cs_visit_members(members, lambda member, offset, indent:
                                  cs_write_member(member, offset, indent, validate=False)))
    lines += ["            return true;", "        }"]
    if constants and checked_members:
        lines += ["", "        public static bool ValidatePayload(global::System.ReadOnlySpan<byte> payload)",
                  "        {", "            if (payload.Length != WireSize) return false;"]
        for member in checked_members:
            lines.extend(emit_fixed_walk(member, str(member.offset), "            ", cs_wire_check,
                                         dialect="cs"))
        lines += ["            return true;", "        }"]
    return lines + ["    }", ""]


def cs_key_value(member, expression):
    if member.primitive == "name":
        return expression + ".Raw"
    if member.definition is not None:
        return f"({PRIMITIVES[member.primitive].csharp}){expression}"
    return expression


def cs_wire_check(member, offset, indent):
    if member.required:
        return [f"{indent}if ({CS_WIRE}.ReadHandle(payload.Slice({offset}, 8)).EntityId == 0) return false;"]
    if member.primitive == "fixed":
        return [f"{indent}if (!{CS_WIRE}.ReadFixed(payload.Slice({offset}, 8), out _)) return false;"]
    if member.primitive == "fvec3":
        return [f"{indent}if (!{CS_WIRE}.ReadFixedVec3(payload.Slice({offset}, 24), out _)) return false;"]
    return []


def cs_extended(protocol, msg, modules):
    name = msg.name
    view = f"{name}View"
    fields, tails = fixed_fields(msg), tail_fields(msg)
    prefix = f"{name}Prefix"
    lines = cs_record(prefix, fields, msg.prefix_size, modules) if fields else []
    for index, member in enumerate(tails):
        if member.element.count is not None:
            element_name = f"{name}{member.name}Element"
            members = (replace(member.element, name="Items"),)
            definition = StructDef(protocol.name, element_name, members)
            element = Field(member.name, "struct", definition, None, 0)
            tails[index] = replace(member, element=element)
            lines.extend(cs_record(element_name, members, element.size, modules))
    lines += [f"    public readonly ref struct {view}", "    {",
              f"        public const ushort MessageId = {protocol.name}Schema.Id_{name};",
              f"        public const ushort PrefixSize = {msg.prefix_size};",
              f"        public const ushort MinWireSize = {msg.min_size};",
              f"        public const ushort MaxWireSize = {msg.max_size};",
              "        private readonly global::System.ReadOnlySpan<byte> _payload;"]
    for member in tails:
        lines += [f"        private readonly int _{member.name}Offset;", f"        public int {member.name}Count {{ get; }}"]
    lines += ["", f"        private {view}(global::System.ReadOnlySpan<byte> payload)", "        {",
              "            _payload = payload;"]
    if tails:
        lines.append("            int cursor = PrefixSize;")
    for member in tails:
        field = member.name
        lines += [f"            {field}Count = {CS_WIRE}.ReadU16(payload.Slice(cursor, 2));",
                  f"            _{field}Offset = cursor + 2;",
                  f"            cursor += 2 + {field}Count * {member.stride};"]
    lines += ["        }", "",
              f"        public static bool TryOpen(global::System.ReadOnlySpan<byte> payload, out {view} view)",
              "        {", "            view = default;", "            if (!ValidatePayload(payload)) return false;",
              f"            view = new {view}(payload);", "            return true;", "        }", "",
              "        public static bool ValidatePayload(global::System.ReadOnlySpan<byte> payload)", "        {"]
    length = "payload.Length != MinWireSize" if msg.min_size == msg.max_size else (
        "payload.Length < MinWireSize || payload.Length > MaxWireSize")
    lines.append(f"            if ({length}) return false;")
    for member in fields:
        lines.extend(emit_fixed_walk(member, str(member.offset), "            ", cs_wire_check, dialect="cs"))
    if tails:
        lines.append("            int cursor = PrefixSize;")
    for member in tails:
        lines += ["            {", "                if (payload.Length - cursor < 2) return false;",
                  f"                int count = {CS_WIRE}.ReadU16(payload.Slice(cursor, 2));",
                  "                cursor += 2;",
                  f"                if (count > {member.max_count} || count > (payload.Length - cursor) / {member.stride}) return false;"]
        checks = emit_fixed_walk(member.element, add_offset("entry", member.key.size if member.key else 0),
                                 "                    ", cs_wire_check, dialect="cs")
        if member.key:
            key = member.key
            lines.insert(len(lines), f"                {cs_field_type(key, modules)} previous = default;")
            key_checks = cs_decode_value(key, f"payload.Slice(entry, {key.size})", "key", modules, "                    ")
            key_checks += [f"                    if (i != 0 && {cs_key_value(key, 'key')} <= {cs_key_value(key, 'previous')}) return false;",
                           "                    previous = key;"]
            checks = key_checks + checks
        if checks:
            lines += ["                for (int i = 0; i < count; ++i)", "                {",
                      f"                    int entry = cursor + i * {member.stride};", *checks, "                }"]
        lines += [f"                cursor += count * {member.stride};", "            }"]
    lines += ["            return cursor == payload.Length;" if tails else "            return true;", "        }", ""]
    for member in fields:
        field = member.name
        item = replace(member, count=None)
        type_name = cs_field_type(item, modules, prefix)
        index = "int index, " if member.count else ""
        condition = f" || (uint)index >= {member.count}" if member.count else ""
        delta = f" + index * {item.size}" if member.count else ""
        lines += [f"        public bool TryGet{field}({index}out {type_name} value)", "        {",
                  "            value = default;", f"            if (_payload.IsEmpty{condition}) return false;"]
        location = f"_payload.Slice({member.offset}{delta}, {item.size})"
        if member.branches:
            lines.append(f"            return {type_name}.TryRead({location}, out value);")
        else:
            lines.extend(cs_decode_value(item, location, "value", modules, "            ", assign=True))
            lines.append("            return true;")
        lines += ["        }", ""]
    for member in tails:
        field, element = member.name, member.element
        type_name = cs_field_type(element, modules)
        key = member.key
        key_type = cs_field_type(key, modules) if key else ""
        lines += [f"        public bool TryGet{field}(int index, {'out ' + key_type + ' key, ' if key else ''}out {type_name} value)",
                  "        {", "            value = default;"]
        if key:
            lines.append("            key = default;")
        lines += [f"            if ((uint)index >= (uint){field}Count) return false;",
                  f"            int entry = _{field}Offset + index * {member.stride};"]
        if key:
            lines.extend(cs_decode_value(key, f"_payload.Slice(entry, {key.size})", "key", modules, "            ", assign=True))
        at = add_offset("entry", key.size if key else 0)
        lines.extend(cs_decode_value(element, f"_payload.Slice({at}, {element.size})", "value", modules, "            ", assign=True))
        lines += ["            return true;", "        }", ""]
        if key:
            lines += [f"        public bool TryFind{field}({key_type} key, out {type_name} value)", "        {",
                      "            value = default;", f"            int first = 0, last = {field}Count;",
                      "            while (first < last)", "            {",
                      "                int middle = first + (last - first) / 2;"]
            location = f"_payload.Slice(_{field}Offset + middle * {member.stride}, {key.size})"
            lines.extend(cs_decode_value(key, location, "candidate", modules, "                "))
            lines += [f"                if ({cs_key_value(key, 'candidate')} < {cs_key_value(key, 'key')}) first = middle + 1;",
                      f"                else if ({cs_key_value(key, 'key')} < {cs_key_value(key, 'candidate')}) last = middle;",
                      f"                else return TryGet{field}(middle, out _, out value);",
                      "            }", "            return false;", "        }", ""]

    args = [f"{prefix} prefix"] if fields else []
    call = ["prefix"] if fields else []
    for member in tails:
        field = member.name
        if member.key:
            args.append(f"global::System.ReadOnlySpan<{cs_field_type(member.key, modules)}> keys{field}")
            call.append(f"keys{field}")
        args.append(f"global::System.ReadOnlySpan<{cs_field_type(member.element, modules)}> values{field}")
        call.append(f"values{field}")
    arguments = ", ".join([*args, "out int size"])
    lines += [f"        public static bool TryMeasure({arguments})", "        {", "            size = 0;"]
    if fields:
        lines.append("            if (!prefix.IsValid()) return false;")
    lines.append("            int bytes = MinWireSize;")
    for member in tails:
        field = f"values{member.name}"
        lines += [f"            if ({field}.Length > {member.max_count}) return false;"]
        if member.key:
            keys = f"keys{member.name}"
            prev = cs_key_value(member.key, f"{keys}[i - 1]")
            next_ = cs_key_value(member.key, f"{keys}[i]")
            lines += [f"            if ({keys}.Length != {field}.Length) return false;",
                      f"            for (int i = 1; i < {keys}.Length; ++i)",
                      f"                if ({prev} >= {next_}) return false;"]
        check = cs_check_value(member.element, "value")
        if check != "true":
            lines += [f"            foreach (var value in {field})", f"                if (!({check})) return false;"]
        lines.append(f"            bytes += {field}.Length * {member.stride};")
    lines += ["            size = bytes;", "            return true;", "        }", "",
              f"        public static bool TryWrite(global::System.Span<byte> dst, {arguments})", "        {",
              f"            if (!TryMeasure({', '.join([*call, 'out size'])}) || dst.Length < size)",
              "            {", "                size = 0;", "                return false;", "            }"]
    if fields:
        lines.append("            prefix.TryWrite(dst.Slice(0, PrefixSize));")
    if tails:
        lines.append("            int cursor = PrefixSize;")
    for member in tails:
        field, element = f"values{member.name}", member.element
        lines += [f"            {CS_WIRE}.WriteU16(dst.Slice(cursor, 2), (ushort){field}.Length);",
                  "            cursor += 2;", f"            for (int i = 0; i < {field}.Length; ++i)", "            {"]
        if member.key:
            lines += ["                " + cs_encode_value(member.key, f"dst.Slice(cursor, {member.key.size})", f"keys{member.name}[i]"),
                      f"                cursor += {member.key.size};"]
        lines += ["                " + cs_encode_value(element, f"dst.Slice(cursor, {element.size})", f"{field}[i]"),
                  f"                cursor += {element.size};", "            }"]
    return lines + ["            return true;", "        }", "    }", ""]


def cs_visit(member, offset, indent):
    if member.primitive != "handle":
        return []
    return [f"{indent}if (!visitor((ushort)({offset}), {cs_read('handle', offset)}, "
            f"{str(member.required).lower()}, ref state)) return false;"]


def cs_handle_function(msg, validator):
    # Complete validation first, so a malformed suffix cannot cause partial callbacks.
    invalid = f"!{validator}(payload)" if validator != "null" else f"payload.Length != {msg.wire_size}"
    lines = ["", f"        public static bool Visit{msg.name}Handles(global::System.ReadOnlySpan<byte> payload,",
             "            global::LuauFlow.Protocol.LfHandleVisitor visitor, ref ulong state)",
             "        {", f"            if (visitor == null || {invalid}) return false;"]
    for field in fixed_fields(msg):
        if field.contains({"handle"}):
            lines.extend(emit_fixed_walk(field, str(field.offset), "            ", cs_visit,
                                         dialect="cs", trusted=True))
    tails = tail_fields(msg)
    if tails:
        lines.append(f"            int cursor = {msg.prefix_size};")
    for member in tails:
        lines += ["            {",
                  "                if (payload.Length - cursor < 2) return false;",
                  f"                int count = {CS_WIRE}.ReadU16(payload.Slice(cursor, 2));",
                  "                cursor += 2;",
                  f"                if (count > {member.max_count} || count > (payload.Length - cursor) / {member.stride}) return false;"]
        if member.element.contains({"handle"}):
            offset = add_offset("entry", member.key.size if member.key else 0)
            lines += ["                for (int i = 0; i < count; ++i)", "                {",
                      f"                    int entry = cursor + i * {member.stride};"]
            lines.extend(emit_fixed_walk(member.element, offset, "                    ", cs_visit,
                                         dialect="cs", trusted=True))
            lines.append("                }")
        lines += [f"                cursor += count * {member.stride};", "            }"]
    return lines + ["            return cursor == payload.Length;" if tails else "            return true;", "        }"]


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
              "        private static readonly global::LuauFlow.Protocol.LfMessageMeta[] MessageMetadata =", "        {"]
    visitors = []
    for msg in protocol.messages:
        direction = "Inbound" if msg.direction == "in" else "Outbound"
        dispatch = {"-": "None", "range": "Range", "host_executor": "HostExecutor"}[msg.dispatch]
        qualified = f"global::{protocol.csharp_namespace}.{msg.name}"
        if msg.extended:
            validator = f"{qualified}View.ValidatePayload"
        elif msg.validates_payload:
            validator = f"{qualified}.ValidatePayload"
        else:
            validator = "null"
        traversal = ""
        if msg.has_handles:
            traversal = f", Visit{msg.name}Handles"
            visitors.extend(cs_handle_function(msg, validator))
        lines.append(f"            new global::LuauFlow.Protocol.LfMessageMeta(Id_{msg.name}, "
                     f"global::LuauFlow.Protocol.LfBufferDir.{direction}, {msg.prefix_size}, {msg.min_size}, {msg.max_size}, "
                     f"{str(msg.async_token != '-').lower()}, {msg.token_offset}, "
                     f"global::LuauFlow.Protocol.LfDispatchMode.{dispatch}, {validator}{traversal}),")
    lines += ["        };",
              "        public static global::System.ReadOnlySpan<global::LuauFlow.Protocol.LfMessageMeta> Messages => MessageMetadata;",
              *visitors, "    }", ""]
    for name, definition in sorted(protocol.definitions.items()):
        if definition.is_flags:
            lines.append("    [global::System.Flags]")
        lines += [f"    public enum {name} : {PRIMITIVES[definition.underlying].csharp}", "    {"]
        lines += [f"        {member} = {value}," for member, value in definition_values(definition)]
        lines += ["    }", ""]
    for definition in protocol.structs.values():
        lines.extend(cs_record(definition.name, definition.fields, definition.size, modules))
    for msg in protocol.messages:
        if msg.extended:
            lines.extend(cs_extended(protocol, msg, modules))
        else:
            schema = f"global::{protocol.csharp_namespace}.{protocol.name}Schema"
            lines.extend(cs_record(msg.name, msg.fields, msg.wire_size, modules,
                                   (f"        public const ushort MessageId = {schema}.Id_{msg.name};",)))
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
                for name in protocol_symbols(protocol, target):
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
                bounds = (f"PrefixSize={msg.prefix_size} MinWireSize={msg.min_size} MaxWireSize={msg.max_size}"
                          if msg.extended else f"WireSize={msg.wire_size}")
                print(f"0x{id_:04X} {name}.{msg.name} {msg.direction} {bounds} TokenOffset={token}")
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
