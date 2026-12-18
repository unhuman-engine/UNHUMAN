#include "uhepch.h"
#include "UHE/Core/Xml.h"
#include <charconv>
#include <numeric>

namespace UHE::Xml
{
namespace
{
bool IsNameStart(char c)
{
    const auto byte = static_cast<unsigned char>(c);
    // Bytes from 0x80 up are UTF-8 sequences, which XML allows in names.
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_' || byte == ':' || byte >= 0x80;
}

bool IsNameChar(char c)
{
    return IsNameStart(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

/// The code points XML allows in a document (its Char production).
bool IsXmlChar(u32 code)
{
    return code == 0x9 || code == 0xA || code == 0xD || (code >= 0x20 && code <= 0xD7FF) ||
           (code >= 0xE000 && code <= 0xFFFD) || (code >= 0x10000 && code <= 0x10FFFF);
}

void AppendUtf8(std::string& out, u32 code)
{
    if (code < 0x80)
    {
        out += static_cast<char>(code);
    }
    else if (code < 0x800)
    {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
    else if (code < 0x10000)
    {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
    else
    {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

class Parser
{
public:
    Parser(std::string_view text, const Limits& limits) : m_Text(text), m_Limits(limits) {}

    std::optional<Element> Document(std::string& error)
    {
        std::optional<Element> root = ReadDocument();
        if (!root)
            error = std::move(m_Error);
        return root;
    }

private:
    std::optional<Element> ReadDocument()
    {
        if (m_Text.size() > m_Limits.MaxBytes)
        {
            Fail("the document is " + std::to_string(m_Text.size()) + " bytes; the limit is " +
                 std::to_string(m_Limits.MaxBytes));
            return std::nullopt;
        }
        if (StartsWith("\xEF\xBB\xBF"))
            m_Pos = 3;
        if (!SkipMisc(true))
            return std::nullopt;
        if (AtEnd())
        {
            Fail("the document has no root element");
            return std::nullopt;
        }
        if (Peek() != '<')
        {
            Fail("text before the root element");
            return std::nullopt;
        }
        Element root;
        if (!ReadElement(root, 1) || !SkipMisc(false))
            return std::nullopt;
        if (!AtEnd())
        {
            Fail("content after the root element <" + root.Name + ">");
            return std::nullopt;
        }
        return root;
    }

    bool Fail(u32 line, const std::string& message)
    {
        m_Error = "line " + std::to_string(line) + ": " + message;
        return false;
    }
    bool Fail(const std::string& message) { return Fail(m_Line, message); }

    [[nodiscard]] bool AtEnd() const { return m_Pos >= m_Text.size(); }
    [[nodiscard]] char Peek() const { return m_Text[m_Pos]; }
    [[nodiscard]] bool StartsWith(std::string_view prefix) const { return m_Text.substr(m_Pos).starts_with(prefix); }

    void Advance(size_t count)
    {
        const size_t end = std::min(m_Pos + count, m_Text.size());
        m_Line += static_cast<u32>(std::count(m_Text.begin() + static_cast<std::ptrdiff_t>(m_Pos),
                                              m_Text.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
        m_Pos = end;
    }

    /// @return Whether there was any whitespace.
    bool SkipSpace()
    {
        const size_t start = m_Pos;
        while (!AtEnd() && IsSpace(Peek()))
            Advance(1);
        return m_Pos != start;
    }

    /// Moves past \p terminator, which ends a construct of the given kind started here.
    bool SkipPast(std::string_view terminator, const char* what)
    {
        const size_t end = m_Text.find(terminator, m_Pos);
        if (end == std::string_view::npos)
            return Fail(std::string("unterminated ") + what);
        Advance(end + terminator.size() - m_Pos);
        return true;
    }

    /// Whitespace, comments and processing instructions around the root element; a DOCTYPE only before it.
    bool SkipMisc(bool beforeRoot)
    {
        bool doctype = false;
        while (true)
        {
            SkipSpace();
            if (StartsWith("<!--"))
            {
                if (!SkipPast("-->", "comment"))
                    return false;
            }
            else if (StartsWith("<?"))
            {
                if (!SkipPast("?>", "processing instruction"))
                    return false;
            }
            else if (StartsWith("<!DOCTYPE"))
            {
                if (!beforeRoot || doctype)
                    return Fail("a DOCTYPE may only come once, before the root element");
                doctype = true;
                if (!SkipDoctype())
                    return false;
            }
            else
            {
                return true;
            }
        }
    }

    /// Skips the declaration and its internal subset; a '>' inside quotes or the subset does not end it.
    bool SkipDoctype()
    {
        const u32 line = m_Line;
        int depth = 0;
        char quote = 0;
        while (!AtEnd())
        {
            if (quote == 0 && StartsWith("<!--"))
            {
                if (!SkipPast("-->", "comment"))
                    return false;
                continue;
            }
            const char c = Peek();
            Advance(1);
            if (quote != 0)
            {
                if (c == quote)
                    quote = 0;
            }
            else if (c == '"' || c == '\'')
                quote = c;
            else if (c == '[')
                ++depth;
            else if (c == ']')
                --depth;
            else if (c == '>' && depth <= 0)
                return true;
        }
        return Fail(line, "unterminated DOCTYPE");
    }

    bool ReadName(std::string& name)
    {
        if (AtEnd() || !IsNameStart(Peek()))
            return Fail(AtEnd() ? "unexpected end of the document, expected a name" : "expected a name");
        const size_t start = m_Pos;
        while (!AtEnd() && IsNameChar(Peek()))
            ++m_Pos;
        name.assign(m_Text.substr(start, m_Pos - start));
        return true;
    }

    /// Decodes the reference starting at the '&' here.
    bool AppendReference(std::string& out)
    {
        // A reference is short; the bound keeps a stray '&' from scanning the rest of the document for a ';'.
        constexpr size_t kLongest = 16;
        const size_t semicolon = m_Text.substr(m_Pos, kLongest).find(';');
        if (semicolon == std::string_view::npos)
            return Fail("'&' that does not start a reference (write &amp;)");
        const std::string_view name = m_Text.substr(m_Pos + 1, semicolon - 1);
        if (name.starts_with('#'))
        {
            const bool hex = name.size() > 1 && name[1] == 'x';
            const std::string_view digits = name.substr(hex ? 2 : 1);
            u32 code = 0;
            const auto [end, status] =
                std::from_chars(digits.data(), digits.data() + digits.size(), code, hex ? 16 : 10);
            if (digits.empty() || status != std::errc() || end != digits.data() + digits.size() || !IsXmlChar(code))
                return Fail("'&" + std::string(name) + ";' is not a character XML allows");
            AppendUtf8(out, code);
        }
        else if (name == "lt")
            out += '<';
        else if (name == "gt")
            out += '>';
        else if (name == "amp")
            out += '&';
        else if (name == "apos")
            out += '\'';
        else if (name == "quot")
            out += '"';
        else
            return Fail("unknown entity '&" + std::string(name) + ";'");
        Advance(semicolon + 1);
        return true;
    }

    bool ReadAttributeValue(std::string& value)
    {
        if (AtEnd() || (Peek() != '"' && Peek() != '\''))
            return Fail("an attribute value must be in quotes");
        const u32 line = m_Line;
        const char quote = Peek();
        Advance(1);
        while (!AtEnd())
        {
            const char c = Peek();
            if (c == quote)
            {
                Advance(1);
                return true;
            }
            if (c == '<')
                return Fail("'<' in an attribute value (write &lt;)");
            if (c == '&')
            {
                if (!AppendReference(value))
                    return false;
                continue;
            }
            // A CRLF line break is one break, so one space.
            if (c == '\r' && m_Pos + 1 < m_Text.size() && m_Text[m_Pos + 1] == '\n')
            {
                Advance(1);
                continue;
            }
            value += IsSpace(c) ? ' ' : c;
            Advance(1);
        }
        return Fail(line, "unterminated attribute value");
    }

    /// Names are compared once per tag, sorted: a pairwise search is quadratic in a hostile tag of 100k attributes.
    bool CheckUniqueAttributes(const Element& element)
    {
        const std::vector<Attribute>& attributes = element.Attributes;
        if (attributes.size() < 2)
            return true;
        m_AttributeOrder.resize(attributes.size());
        std::iota(m_AttributeOrder.begin(), m_AttributeOrder.end(), size_t{0});
        // Stable, so of two equal names the later one comes second: that is the one reported.
        std::ranges::stable_sort(m_AttributeOrder, {},
                                 [&](size_t index) -> const std::string& { return attributes[index].Name; });
        const auto pair = std::ranges::adjacent_find(m_AttributeOrder, [&](size_t a, size_t b)
                                                     { return attributes[a].Name == attributes[b].Name; });
        if (pair == m_AttributeOrder.end())
            return true;
        const size_t duplicate = *std::next(pair);
        return Fail(m_AttributeLines[duplicate],
                    "the attribute '" + attributes[duplicate].Name + "' appears twice in <" + element.Name + ">");
    }

    /// Reads the element whose '<' is here; \p depth counts the root as 1.
    bool ReadElement(Element& element, u32 depth)
    {
        if (depth > m_Limits.MaxDepth)
            return Fail("elements nested deeper than " + std::to_string(m_Limits.MaxDepth));
        element.Line = m_Line;
        Advance(1);
        if (!ReadName(element.Name))
            return false;

        // The start tag is read before any child, so one scratch list serves every element.
        m_AttributeLines.clear();
        while (true)
        {
            const bool spaced = SkipSpace();
            if (AtEnd())
                return Fail("unexpected end of the document in the start tag of <" + element.Name + ">");
            if (StartsWith("/>"))
            {
                Advance(2);
                return CheckUniqueAttributes(element);
            }
            if (Peek() == '>')
            {
                Advance(1);
                if (!CheckUniqueAttributes(element))
                    return false;
                break;
            }
            if (!spaced)
                return Fail("expected whitespace, '>' or '/>' in the start tag of <" + element.Name + ">");
            m_AttributeLines.push_back(m_Line);
            Attribute attribute;
            if (!ReadName(attribute.Name))
                return false;
            SkipSpace();
            if (AtEnd() || Peek() != '=')
                return Fail("expected '=' after the attribute '" + attribute.Name + "'");
            Advance(1);
            SkipSpace();
            if (!ReadAttributeValue(attribute.Value))
                return false;
            element.Attributes.push_back(std::move(attribute));
        }

        while (true)
        {
            const size_t markup = m_Text.find_first_of("<&", m_Pos);
            if (markup == std::string_view::npos)
            {
                Advance(m_Text.size() - m_Pos);
                return Fail("unexpected end of the document: <" + element.Name + "> from line " +
                            std::to_string(element.Line) + " is not closed");
            }
            element.Text.append(m_Text.substr(m_Pos, markup - m_Pos));
            Advance(markup - m_Pos);

            if (Peek() == '&')
            {
                if (!AppendReference(element.Text))
                    return false;
            }
            else if (StartsWith("</"))
            {
                Advance(2);
                std::string name;
                if (!ReadName(name))
                    return false;
                if (name != element.Name)
                    return Fail("</" + name + "> closes <" + element.Name + "> from line " +
                                std::to_string(element.Line));
                SkipSpace();
                if (AtEnd() || Peek() != '>')
                    return Fail("expected '>' to end </" + name + ">");
                Advance(1);
                return true;
            }
            else if (StartsWith("<!--"))
            {
                if (!SkipPast("-->", "comment"))
                    return false;
            }
            else if (StartsWith("<![CDATA["))
            {
                const size_t start = m_Pos + 9;
                const size_t end = m_Text.find("]]>", start);
                if (end == std::string_view::npos)
                    return Fail("unterminated CDATA section");
                element.Text.append(m_Text.substr(start, end - start));
                Advance(end + 3 - m_Pos);
            }
            else if (StartsWith("<?"))
            {
                if (!SkipPast("?>", "processing instruction"))
                    return false;
            }
            else if (StartsWith("<!"))
            {
                return Fail("a declaration inside <" + element.Name + ">");
            }
            else
            {
                Element child;
                if (!ReadElement(child, depth + 1))
                    return false;
                element.Children.push_back(std::move(child));
            }
        }
    }

    std::string_view m_Text;
    const Limits& m_Limits;
    size_t m_Pos = 0;
    u32 m_Line = 1;
    std::string m_Error;
    std::vector<u32> m_AttributeLines; ///< where each attribute of the current start tag begins
    std::vector<size_t> m_AttributeOrder;
};
} // namespace

const std::string* Element::FindAttribute(std::string_view name) const
{
    for (const Attribute& attribute : Attributes)
        if (attribute.Name == name)
            return &attribute.Value;
    return nullptr;
}

const Element* Element::FindChild(std::string_view name) const
{
    for (const Element& child : Children)
        if (child.Name == name)
            return &child;
    return nullptr;
}

std::optional<Element> Parse(std::string_view text, std::string& error, const Limits& limits)
{
    return Parser(text, limits).Document(error);
}
} // namespace UHE::Xml
