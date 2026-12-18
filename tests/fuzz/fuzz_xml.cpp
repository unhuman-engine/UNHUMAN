/**
 * @file fuzz_xml.cpp
 * @brief libFuzzer target: the XML reader robot descriptions go through.
 *
 * A URDF is a file someone downloaded; every byte of it reaches Xml::Parse
 * before the importer looks at anything. A parsed tree must respect the
 * limits it was read with, and a failure must say where.
 */
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include "UHE/Core/Xml.h"

namespace
{
void Check(const UHE::Xml::Element& element, u32 depth, const UHE::Xml::Limits& limits)
{
    if (element.Name.empty() || element.Line == 0 || depth > limits.MaxDepth)
        __builtin_trap();
    for (const UHE::Xml::Element& child : element.Children)
        Check(child, depth + 1, limits);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    const UHE::Xml::Limits limits;
    std::string error;
    const auto root = UHE::Xml::Parse(std::string_view(reinterpret_cast<const char*>(data), size), error, limits);
    if (root)
        Check(*root, 1, limits);
    else if (!error.starts_with("line "))
        __builtin_trap();
    return 0;
}
