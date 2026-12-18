#pragma once
/**
 * @file Xml.h
 * @brief A small XML reader for robot descriptions and other untrusted files.
 *
 * Reads elements, attributes, character data (CDATA included), comments,
 * processing instructions such as the `<?xml ...?>` prolog, the five
 * predefined entities and numeric character references. A DOCTYPE is skipped,
 * so its internal subset defines nothing: an entity it declares is an error
 * where it is used. Namespaces are not interpreted; a prefixed name is just a
 * name with a colon in it.
 *
 * The input is bounded in size and nesting, because it comes from files a
 * user downloaded, and every error names the line it was found on.
 */
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "UHE/Core/Core.h"

namespace UHE::Xml
{
/// @brief XML's whitespace: space, tab, line feed and carriage return.
[[nodiscard]] constexpr bool IsSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

struct Attribute
{
    std::string Name;
    std::string Value; ///< references decoded, literal tabs and newlines turned into spaces
};

struct Element
{
    std::string Name;
    std::vector<Attribute> Attributes; ///< in document order, no name twice
    std::vector<Element> Children;
    std::string Text; ///< character data directly inside, references decoded, whitespace kept
    u32 Line = 0;     ///< line of the start tag, for messages about what the element holds

    /// @return The attribute's value, or null when the element has none of that name.
    [[nodiscard]] const std::string* FindAttribute(std::string_view name) const;
    /// @return The first child element of that name, or null.
    [[nodiscard]] const Element* FindChild(std::string_view name) const;
};

struct Limits
{
    size_t MaxBytes = size_t{4} << 20;
    u32 MaxDepth = 128; ///< elements nested in the root, the root counting as 1
};

/**
 * @brief Parses one document.
 * @return The root element, or nothing with \p error set to "line N: what went wrong".
 */
UHE_API std::optional<Element> Parse(std::string_view text, std::string& error, const Limits& limits = {});
} // namespace UHE::Xml
