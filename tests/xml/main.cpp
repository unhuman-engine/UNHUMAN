// XML reader harness: what a URDF holds (elements, attributes, text, comments,
// the prolog, a DOCTYPE, entities and character references), and how it
// fails: every error names its line, and the size and depth limits hold on
// input built to break them.

#include <chrono>
#include <iostream>
#include <string>
#include "UHE/Core/Xml.h"

using namespace UHE;

namespace
{
int g_failures = 0;

void check(bool condition, const std::string& what)
{
    std::cout << (condition ? "  ok   - " : "  FAIL - ") << what << '\n';
    g_failures += condition ? 0 : 1;
}

void section(const char* name)
{
    std::cout << "\n[ " << name << " ]\n";
}

/// The error a document fails with, or "" when it parses.
std::string ErrorOf(std::string_view text, const Xml::Limits& limits = {})
{
    std::string error;
    return Xml::Parse(text, error, limits) ? std::string() : error;
}

void TestDocument()
{
    section("a document");
    const std::string text = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE robot [ <!ENTITY name "ignored"> <!-- a '>' here does not end it --> ]>
<!-- a comment before the root -->
<robot name='two "quoted" words'>
  <link name="base"><!-- inside --><inertial/></link>
  <joint name="j" type="fixed">
    <parent link="base"/>
  </joint>
  <?processing instruction?>
</robot>
<!-- and after -->
)";
    std::string error;
    const auto root = Xml::Parse(text, error);
    check(root.has_value(), "a URDF-shaped document parses: " + error);
    if (!root)
        return;
    check(root->Name == "robot" && root->Line == 4, "the root is <robot>, on line 4");
    const std::string* name = root->FindAttribute("name");
    check(name != nullptr && *name == "two \"quoted\" words", "a single-quoted value keeps its double quotes");
    check(root->Children.size() == 2, "comments and processing instructions are not children");
    const Xml::Element* link = root->FindChild("link");
    check(link != nullptr && link->Line == 5 && link->Children.size() == 1 && link->Children[0].Name == "inertial",
          "children are found by name, with their line");
    const Xml::Element* joint = root->FindChild("joint");
    check(joint != nullptr && joint->FindChild("parent") != nullptr && joint->FindAttribute("type") != nullptr &&
              *joint->FindAttribute("type") == "fixed" && joint->FindAttribute("missing") == nullptr,
          "attributes are found by name; a missing one is null");
}

void TestText()
{
    section("text, entities and character references");
    std::string error;
    const auto root = Xml::Parse("<a v='&lt;&gt;&amp;&apos;&quot;&#65;&#x42;&#xe9;&#x1F600;'>x &amp; y<![CDATA[<&>]]>"
                                 "<b/> z</a>",
                                 error);
    check(root.has_value(), "entities and references parse: " + error);
    if (!root)
        return;
    check(*root->FindAttribute("v") == "<>&'\"AB\xC3\xA9\xF0\x9F\x98\x80",
          "the five entities and decimal and hex references decode, to UTF-8 above ASCII");
    check(root->Text == "x & y<&> z", "text keeps its spaces, decodes entities and takes CDATA as it is");

    const auto spaced = Xml::Parse("<a v=\"1\t2\n3\r\n4\r5\"/>", error);
    check(spaced && *spaced->FindAttribute("v") == "1 2 3 4 5",
          "tabs and line breaks in an attribute value become spaces, one for a CRLF");

    check(ErrorOf("<a>&nbsp;</a>") == "line 1: unknown entity '&nbsp;'",
          "an entity a DOCTYPE would declare is unknown");
    check(!ErrorOf("<a>&#0;</a>").empty() && !ErrorOf("<a>&#xD800;</a>").empty() &&
              !ErrorOf("<a>&#x110000;</a>").empty() && !ErrorOf("<a>&#x;</a>").empty() &&
              !ErrorOf("<a>&#12a;</a>").empty(),
          "references to NUL, a surrogate, past U+10FFFF, empty or malformed are rejected");
    check(!ErrorOf("<a>fish & chips</a>").empty(), "a bare '&' is an error");
    check(!ErrorOf("<a v='a<b'/>").empty(), "a '<' in an attribute value is an error");
}

void TestErrors()
{
    section("errors name their line");
    check(ErrorOf("<a>\n<b>\n</c>\n</a>") == "line 3: </c> closes <b> from line 2", "a mismatched end tag");
    check(ErrorOf("<a>\n\n<b x='1' x='2'/></a>") == "line 3: the attribute 'x' appears twice in <b>",
          "a duplicate attribute");
    check(ErrorOf("<a\n x=1/>") == "line 2: an attribute value must be in quotes", "an unquoted value");
    check(ErrorOf("<a x='1'y='2'/>").starts_with("line 1: expected whitespace"), "attributes without space between");
    check(ErrorOf("<a/>\n<b/>") == "line 2: content after the root element <a>", "two roots");
    check(ErrorOf("  \n<!-- only a comment -->\n") == "line 3: the document has no root element", "no root");
    check(ErrorOf("text<a/>") == "line 1: text before the root element", "text before the root");
    check(ErrorOf("<a/><!DOCTYPE a>").starts_with("line 1: a DOCTYPE may only come"), "a DOCTYPE after the root");
    check(ErrorOf("<a>\n<!-- open") == "line 2: unterminated comment",
          "an unterminated comment, on the line it starts");
}

void TestTruncated()
{
    section("truncated input");
    const std::string full = "<?xml version='1.0'?><robot name=\"r\"><link name=\"a\"><visual><geometry>"
                             "<box size=\"1 2 3\"/></geometry></visual></link><!-- c --><![CDATA[x]]></robot>";
    check(ErrorOf(full).empty(), "the whole document parses");
    bool everyPrefixFails = true;
    for (size_t length = 0; length < full.size(); ++length)
    {
        const std::string error = ErrorOf(std::string_view(full).substr(0, length));
        everyPrefixFails &= error.starts_with("line ");
    }
    check(everyPrefixFails, "every prefix of it fails with a line number instead of reading past the end");
    check(ErrorOf("<a><b>") == "line 1: unexpected end of the document: <b> from line 1 is not closed",
          "an unclosed element says which");
}

void TestLimits()
{
    section("limits");
    Xml::Limits limits;
    limits.MaxDepth = 4;
    check(ErrorOf("<a><a><a><a/></a></a></a>", limits).empty(), "nesting at the limit parses");
    check(ErrorOf("<a><a><a><a><a/></a></a></a></a>", limits) == "line 1: elements nested deeper than 4",
          "one deeper is an error");

    // Deeper than any stack would survive without the limit.
    std::string deep;
    for (int i = 0; i < 200000; ++i)
        deep += "<a>";
    check(ErrorOf(deep) == "line 1: elements nested deeper than 128", "a hostile depth stops at the default limit");

    // Duplicates are found by sorting the names once, not by comparing every pair: 200k attributes
    // pairwise would take minutes.
    std::string wide = "<a";
    for (int i = 0; i < 200000; ++i)
        wide += " a" + std::to_string(i) + "=''";
    const auto start = std::chrono::steady_clock::now();
    const bool wideParses = ErrorOf(wide + "/>").empty();
    const std::string duplicate = ErrorOf(wide + "\n a5='again'/>");
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::cout << "  two tags of 200k attributes in " << seconds << " s\n";
    check(wideParses && seconds < 5.0, "a tag with 200k attributes parses quickly");
    check(duplicate == "line 2: the attribute 'a5' appears twice in <a>",
          "a duplicate among them is still reported, on its own line");

    limits = {};
    limits.MaxBytes = 16;
    check(!ErrorOf("<a>0123456789</a>", limits).empty(), "a document over the size limit is rejected");
    check(ErrorOf("<a>012345678</a>", limits).empty(), "one at the limit parses");
    check(ErrorOf(std::string(Xml::Limits{}.MaxBytes + 1, ' ')).starts_with("line 1: the document is"),
          "the default limit holds too");
}
} // namespace

int main()
{
    TestDocument();
    TestText();
    TestErrors();
    TestTruncated();
    TestLimits();

    std::cout << (g_failures == 0 ? "\nALL CHECKS PASSED\n" : "\nFAILURES PRESENT\n");
    return g_failures == 0 ? 0 : 1;
}
