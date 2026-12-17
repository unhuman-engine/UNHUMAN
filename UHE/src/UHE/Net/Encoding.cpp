#include "uhepch.h"
#include "UHE/Net/Encoding.h"
#include <bit>
#include <cstring>

namespace UHE::Net
{
namespace
{
constexpr std::string_view kBase64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void Sha1Block(std::array<u32, 5>& state, const u8* block)
{
    std::array<u32, 80> w{};
    for (size_t i = 0; i < 16; ++i)
        w[i] = (static_cast<u32>(block[i * 4]) << 24) | (static_cast<u32>(block[i * 4 + 1]) << 16) |
               (static_cast<u32>(block[i * 4 + 2]) << 8) | static_cast<u32>(block[i * 4 + 3]);
    for (size_t i = 16; i < 80; ++i)
        w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    u32 a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (size_t i = 0; i < 80; ++i)
    {
        u32 f = 0;
        u32 k = 0;
        if (i < 20)
        {
            f = (b & c) | (~b & d);
            k = 0x5A827999;
        }
        else if (i < 40)
        {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        }
        else if (i < 60)
        {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        }
        else
        {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        const u32 next = std::rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = std::rotl(b, 30);
        b = a;
        a = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

int Base64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}
} // namespace

Sha1Digest Sha1(std::span<const u8> bytes)
{
    std::array<u32, 5> state = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    const size_t whole = bytes.size() / 64;
    for (size_t i = 0; i < whole; ++i)
        Sha1Block(state, bytes.data() + i * 64);

    // The rest, the 0x80 terminator and the bit length fill one block, or two
    // when fewer than 9 bytes are left for the terminator and the length.
    std::array<u8, 128> tail{};
    const size_t rest = bytes.size() - whole * 64;
    if (rest > 0)
        std::memcpy(tail.data(), bytes.data() + whole * 64, rest);
    tail[rest] = 0x80;
    const size_t tailSize = rest < 56 ? 64 : 128;
    const u64 bits = static_cast<u64>(bytes.size()) * 8;
    for (size_t i = 0; i < 8; ++i)
        tail[tailSize - 1 - i] = static_cast<u8>(bits >> (i * 8));
    for (size_t at = 0; at < tailSize; at += 64)
        Sha1Block(state, tail.data() + at);

    Sha1Digest digest{};
    for (size_t i = 0; i < 5; ++i)
        for (size_t j = 0; j < 4; ++j)
            digest[i * 4 + j] = static_cast<u8>(state[i] >> (24 - j * 8));
    return digest;
}

Sha1Digest Sha1(std::string_view text)
{
    return Sha1(std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

std::string Base64Encode(std::span<const u8> bytes)
{
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3)
    {
        const u32 group = (static_cast<u32>(bytes[i]) << 16) | (static_cast<u32>(bytes[i + 1]) << 8) | bytes[i + 2];
        out += kBase64Alphabet[(group >> 18) & 63];
        out += kBase64Alphabet[(group >> 12) & 63];
        out += kBase64Alphabet[(group >> 6) & 63];
        out += kBase64Alphabet[group & 63];
    }
    const size_t rest = bytes.size() - i;
    if (rest > 0)
    {
        const u32 group = (static_cast<u32>(bytes[i]) << 16) | (rest == 2 ? static_cast<u32>(bytes[i + 1]) << 8 : 0);
        out += kBase64Alphabet[(group >> 18) & 63];
        out += kBase64Alphabet[(group >> 12) & 63];
        out += rest == 2 ? kBase64Alphabet[(group >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::optional<std::vector<u8>> Base64Decode(std::string_view text)
{
    if (text.size() % 4 != 0)
        return std::nullopt;
    size_t padding = 0;
    if (!text.empty() && text.back() == '=')
        padding = text[text.size() - 2] == '=' ? 2 : 1;

    std::vector<u8> out;
    out.reserve(text.size() / 4 * 3 - padding);
    for (size_t i = 0; i < text.size(); i += 4)
    {
        const bool last = i + 4 == text.size();
        u32 group = 0;
        for (size_t j = 0; j < 4; ++j)
        {
            const bool pad = last && j >= 4 - padding;
            const int value = pad ? 0 : Base64Value(text[i + j]);
            if (value < 0)
                return std::nullopt;
            group = (group << 6) | static_cast<u32>(value);
        }
        out.push_back(static_cast<u8>(group >> 16));
        if (!last || padding < 2)
            out.push_back(static_cast<u8>(group >> 8));
        if (!last || padding < 1)
            out.push_back(static_cast<u8>(group));
    }
    return out;
}

bool IsValidUtf8(std::span<const u8> bytes)
{
    size_t i = 0;
    while (i < bytes.size())
    {
        const u8 lead = bytes[i];
        if (lead < 0x80)
        {
            ++i;
            continue;
        }
        size_t length = 0;
        u32 codePoint = 0;
        u32 smallest = 0;
        if ((lead & 0xE0) == 0xC0)
        {
            length = 2;
            codePoint = lead & 0x1F;
            smallest = 0x80;
        }
        else if ((lead & 0xF0) == 0xE0)
        {
            length = 3;
            codePoint = lead & 0x0F;
            smallest = 0x800;
        }
        else if ((lead & 0xF8) == 0xF0)
        {
            length = 4;
            codePoint = lead & 0x07;
            smallest = 0x10000;
        }
        else
            return false;
        if (bytes.size() - i < length)
            return false;
        for (size_t k = 1; k < length; ++k)
        {
            const u8 next = bytes[i + k];
            if ((next & 0xC0) != 0x80)
                return false;
            codePoint = (codePoint << 6) | (next & 0x3F);
        }
        if (codePoint < smallest || codePoint > 0x10FFFF || (codePoint >= 0xD800 && codePoint <= 0xDFFF))
            return false;
        i += length;
    }
    return true;
}

} // namespace UHE::Net
