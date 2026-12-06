// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/buffer.hpp"

namespace lf::det::detail
{
inline constexpr std::size_t MaxReplayBlock = 16u * 1024 * 1024;

class Writer
{
public:
    template<class T>
    void Put(T value)
    {
        static_assert(std::is_integral_v<T>);
        const auto offset = Bytes.size();
        Bytes.resize(offset + sizeof(T));
        std::memcpy(Bytes.data() + offset, &value, sizeof(T));
    }

    void Block(std::span<const std::uint8_t> bytes)
    {
        Put(static_cast<std::uint32_t>(bytes.size()));
        if (!bytes.empty())
        {
            const auto offset = Bytes.size();
            Bytes.resize(offset + bytes.size());
            std::memcpy(Bytes.data() + offset, bytes.data(), bytes.size());
        }
    }

    void Text(std::string_view value)
    {
        Block({reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    }

    std::vector<std::uint8_t> Bytes;
};

class Reader
{
public:
    explicit Reader(std::span<const std::uint8_t> bytes) : Rest(bytes) {}

    template<class T>
    bool Get(T& value)
    {
        static_assert(std::is_integral_v<T>);
        if (Rest.size() < sizeof(T))
            return false;
        std::memcpy(&value, Rest.data(), sizeof(T));
        Rest = Rest.subspan(sizeof(T));
        return true;
    }

    bool Block(std::span<const std::uint8_t>& bytes, std::size_t limit = MaxReplayBlock)
    {
        std::uint32_t size = 0;
        if (!Get(size) || size > limit || size > Rest.size())
            return false;
        bytes = Rest.first(size);
        Rest = Rest.subspan(size);
        return true;
    }

    bool Block(std::vector<std::uint8_t>& bytes, std::size_t limit = MaxReplayBlock)
    {
        std::span<const std::uint8_t> view;
        if (!Block(view, limit))
            return false;
        bytes.resize(view.size());
        if (!view.empty())
            std::memcpy(bytes.data(), view.data(), view.size());
        return true;
    }

    bool Text(std::string& value)
    {
        std::span<const std::uint8_t> view;
        if (!Block(view, 4096) || view.empty())
            return false;
        value.assign(reinterpret_cast<const char*>(view.data()), view.size());
        return value.find('\0') == std::string::npos;
    }

    std::span<const std::uint8_t> Rest;
};
}
