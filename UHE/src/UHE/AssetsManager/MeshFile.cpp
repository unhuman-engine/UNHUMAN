#include "uhepch.h"
#include "UHE/AssetsManager/MeshFile.h"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>

namespace UHE::MeshFile
{
namespace
{
bool Fail(std::string& error, const char* where, size_t at, const std::string& message)
{
    error = std::string(where) + " " + std::to_string(at) + ": " + message;
    return false;
}

/// A word from the file for a message: bounded, since the file can hold anything.
std::string Shown(std::string_view word)
{
    constexpr size_t kMaxShown = 32;
    return "'" + std::string(word.substr(0, kMaxShown)) + (word.size() > kMaxShown ? "...'" : "'");
}

constexpr bool IsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

/// Whitespace-separated words, counting lines.
class Words
{
public:
    explicit Words(std::string_view text) : m_Text(text) {}

    /// The next word, or an empty one at the end; Line() is then the line it is on.
    std::string_view Next()
    {
        while (m_At < m_Text.size() && IsSpace(m_Text[m_At]))
            m_Line += m_Text[m_At++] == '\n' ? 1 : 0;
        const size_t start = m_At;
        while (m_At < m_Text.size() && !IsSpace(m_Text[m_At]))
            ++m_At;
        return m_Text.substr(start, m_At - start);
    }

    void SkipLine()
    {
        while (m_At < m_Text.size() && m_Text[m_At] != '\n')
            ++m_At;
    }

    [[nodiscard]] size_t Line() const { return m_Line; }

private:
    std::string_view m_Text;
    size_t m_At = 0;
    size_t m_Line = 1;
};

/// A finite number that fits a float, in C locale whatever the process uses.
bool ParseFloat(std::string_view word, float& out)
{
    const char* at = word.data();
    const char* end = at + word.size();
    if (at != end && *at == '+')
        ++at;
    if (at != end && *at == '-' && at != word.data())
        return false;
    double value = 0.0;
    const auto [next, status] = std::from_chars(at, end, value);
    out = static_cast<float>(value);
    return status == std::errc() && next == end && std::isfinite(out);
}

/// Gives the corners at one position one vertex, so a collider built from the mesh sees which edges triangles share.
class Welder
{
public:
    explicit Welder(Mesh& mesh) : m_Mesh(mesh) {}

    void Add(const glm::vec3& position)
    {
        const glm::vec3 p = position + glm::vec3(0.0f); // -0 + 0 is +0: one position, one key
        const Key key{std::bit_cast<u32>(p.x), std::bit_cast<u32>(p.y), std::bit_cast<u32>(p.z)};
        const auto [entry, added] = m_Vertices.try_emplace(key, static_cast<u32>(m_Mesh.Positions.size()));
        if (added)
            m_Mesh.Positions.push_back(p);
        m_Mesh.Indices.push_back(entry->second);
    }

private:
    struct Key
    {
        u32 X;
        u32 Y;
        u32 Z;
        bool operator==(const Key&) const = default;
    };
    struct Hash
    {
        size_t operator()(const Key& key) const
        {
            const u64 h = (u64{key.X} * 0x9E3779B97F4A7C15ull) ^ (u64{key.Y} * 0xC2B2AE3D27D4EB4Full) ^
                          (u64{key.Z} * 0x165667B19E3779F9ull);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };

    Mesh& m_Mesh;
    std::unordered_map<Key, u32, Hash> m_Vertices;
};

u32 ReadU32(std::string_view bytes, size_t at)
{
    u32 value = 0;
    for (size_t i = 4; i-- > 0;)
        value = (value << 8) | static_cast<u8>(bytes[at + i]);
    return value;
}

constexpr size_t kStlHeader = 80;
constexpr size_t kStlFacets = kStlHeader + 4;
constexpr size_t kStlFacet = 50; ///< normal, three corners, attribute bytes

bool ReadBinaryStl(std::string_view bytes, u32 count, Mesh& mesh, std::string& error, const Limits& limits)
{
    if (count == 0)
        return Fail(error, "offset", kStlHeader, "the file holds no triangles");
    if (count > limits.MaxTriangles)
        return Fail(error, "offset", kStlHeader,
                    std::to_string(count) + " triangles; the limit is " + std::to_string(limits.MaxTriangles));
    mesh.Indices.reserve(size_t{3} * count);
    Welder welder(mesh);
    for (size_t facet = 0; facet < count; ++facet)
    {
        // The facet's normal is skipped: the winding gives it, and exporters often write zeros.
        const size_t corners = kStlFacets + facet * kStlFacet + 12;
        for (size_t at = corners; at < corners + 36; at += 12)
        {
            const glm::vec3 p(std::bit_cast<float>(ReadU32(bytes, at)), std::bit_cast<float>(ReadU32(bytes, at + 4)),
                              std::bit_cast<float>(ReadU32(bytes, at + 8)));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                return Fail(error, "offset", at, "a vertex is not a finite number");
            welder.Add(p);
        }
    }
    return true;
}

bool Expect(Words& words, std::string_view expected, std::string& error)
{
    const std::string_view word = words.Next();
    return word == expected ||
           Fail(error, "line", words.Line(),
                "expected '" + std::string(expected) + "', found " + (word.empty() ? "the end" : Shown(word)));
}

bool ReadNumbers(Words& words, glm::vec3& out, std::string& error)
{
    for (int axis = 0; axis < 3; ++axis)
    {
        const std::string_view word = words.Next();
        if (!ParseFloat(word, out[axis]))
            return Fail(error, "line", words.Line(),
                        (word.empty() ? std::string("the end") : Shown(word)) + " is not a finite number");
    }
    return true;
}

bool ReadAsciiStl(std::string_view text, Mesh& mesh, std::string& error, const Limits& limits)
{
    Words words(text);
    Welder welder(mesh);
    u32 triangles = 0;
    for (std::string_view word = words.Next(); !word.empty(); word = words.Next())
    {
        // A file may hold several solids; their names are free text to the end of the line.
        if (word == "solid" || word == "endsolid")
        {
            words.SkipLine();
            continue;
        }
        if (word != "facet")
            return Fail(error, "line", words.Line(), "expected 'facet', found " + Shown(word));
        if (++triangles > limits.MaxTriangles)
            return Fail(error, "line", words.Line(),
                        "more than " + std::to_string(limits.MaxTriangles) + " triangles, the limit");
        glm::vec3 position(0.0f);
        if (!Expect(words, "normal", error) || !ReadNumbers(words, position, error) || !Expect(words, "outer", error) ||
            !Expect(words, "loop", error))
            return false;
        for (int corner = 0; corner < 3; ++corner)
        {
            if (!Expect(words, "vertex", error) || !ReadNumbers(words, position, error))
                return false;
            welder.Add(position);
        }
        if (!Expect(words, "endloop", error) || !Expect(words, "endfacet", error))
            return false;
    }
    return triangles > 0 || Fail(error, "line", words.Line(), "the file holds no triangles");
}

/// One corner of a face, `v`, `v/vt`, `v//vn` or `v/vt/vn`: the vertex it names, of the \p count so far.
bool ReadCorner(std::string_view word, size_t count, u32& vertex, std::string& error, size_t line)
{
    std::array<long long, 3> parts{};
    size_t part = 0;
    const char* at = word.data();
    const char* end = at + word.size();
    for (;; ++part)
    {
        const char* slash = std::find(at, end, '/');
        // Only the texture coordinate may be left out, and only before a normal.
        const bool optional = part == 1 && slash != end;
        if (part > 2 || (at == slash && !optional))
            return Fail(error, "line", line, Shown(word) + " is not a face corner");
        if (at != slash)
        {
            const auto [next, status] = std::from_chars(at, slash, parts[part]);
            if (status != std::errc() || next != slash)
                return Fail(error, "line", line, Shown(word) + " is not a face corner");
        }
        if (slash == end)
            break;
        at = slash + 1;
    }
    const long long index = parts[0];
    // Positive indices count from 1, negative ones back from the last vertex so far.
    const long long resolved = index > 0 ? index - 1 : static_cast<long long>(count) + index;
    if (index == 0 || resolved < 0 || resolved >= static_cast<long long>(count))
        return Fail(error, "line", line,
                    "corner " + Shown(word) + " names a vertex that is not defined (" + std::to_string(count) +
                        " so far)");
    vertex = static_cast<u32>(resolved);
    return true;
}
} // namespace

bool ReadStl(std::string_view bytes, Mesh& mesh, std::string& error, const Limits& limits)
{
    mesh = {};
    if (bytes.size() > limits.MaxBytes)
        return Fail(error, "offset", 0,
                    std::to_string(bytes.size()) + " bytes; the limit is " + std::to_string(limits.MaxBytes));
    const u32 count = bytes.size() >= kStlFacets ? ReadU32(bytes, kStlHeader) : 0;
    if (bytes.size() >= kStlFacets && kStlFacets + u64{count} * kStlFacet == bytes.size())
        return ReadBinaryStl(bytes, count, mesh, error, limits);

    // Text has no NUL; a binary file of a few triangles has one in its count, and most have more in their floats.
    if (Words(bytes).Next() == "solid" && bytes.find('\0') == std::string_view::npos)
        return ReadAsciiStl(bytes, mesh, error, limits);
    if (bytes.size() < kStlFacets)
        return Fail(error, "offset", 0,
                    std::to_string(bytes.size()) + " bytes is too short for a binary STL, and it is not ASCII");
    return Fail(error, "offset", kStlHeader,
                std::to_string(count) + " triangles need " + std::to_string(kStlFacets + u64{count} * kStlFacet) +
                    " bytes, the file has " + std::to_string(bytes.size()) + ", and it is not ASCII");
}

bool ReadObj(std::string_view text, Mesh& mesh, std::string& error, const Limits& limits)
{
    mesh = {};
    if (text.size() > limits.MaxBytes)
        return Fail(error, "line", 1,
                    std::to_string(text.size()) + " bytes; the limit is " + std::to_string(limits.MaxBytes));
    std::vector<glm::vec3> vertices;
    std::vector<u32> corners;
    size_t triangles = 0;
    size_t line = 0;
    for (size_t at = 0; at < text.size(); ++line)
    {
        const size_t newline = std::min(text.find('\n', at), text.size());
        std::string_view statement = text.substr(at, newline - at);
        at = newline + 1;
        statement = statement.substr(0, statement.find('#'));
        Words words(statement);
        const std::string_view keyword = words.Next();
        if (keyword == "v")
        {
            glm::vec3 position(0.0f);
            if (!ReadNumbers(words, position, error))
                return Fail(error, "line", line + 1, "a vertex needs three finite numbers");
            // A w, or the colour some exporters append.
            for (std::string_view word = words.Next(); !word.empty(); word = words.Next())
                if (float extra = 0.0f; !ParseFloat(word, extra))
                    return Fail(error, "line", line + 1, Shown(word) + " is not a number");
            vertices.push_back(position);
        }
        else if (keyword == "f")
        {
            corners.clear();
            for (std::string_view word = words.Next(); !word.empty(); word = words.Next())
                if (!ReadCorner(word, vertices.size(), corners.emplace_back(), error, line + 1))
                    return false;
            if (corners.size() < 3)
                return Fail(error, "line", line + 1, "a face needs three corners");
            triangles += corners.size() - 2;
            if (triangles > limits.MaxTriangles)
                return Fail(error, "line", line + 1,
                            "more than " + std::to_string(limits.MaxTriangles) + " triangles, the limit");
            for (size_t i = 1; i + 1 < corners.size(); ++i)
                mesh.Indices.insert(mesh.Indices.end(), {corners[0], corners[i], corners[i + 1]});
        }
    }
    if (mesh.Indices.empty())
        return Fail(error, "line", std::max<size_t>(line, 1), "the file has no faces");

    // Only the vertices faces use: a stray one would still stretch a convex hull around it.
    constexpr u32 kUnused = std::numeric_limits<u32>::max();
    std::vector<u32> remap(vertices.size(), kUnused);
    for (u32& index : mesh.Indices)
    {
        if (remap[index] == kUnused)
        {
            remap[index] = static_cast<u32>(mesh.Positions.size());
            mesh.Positions.push_back(vertices[index]);
        }
        index = remap[index];
    }
    return true;
}
} // namespace UHE::MeshFile
