// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#pragma once

#include <cstdint>
#include <unordered_map>

namespace slang::ast {
class Type;
class InstanceBodySymbol;
}

namespace designdb {
class Writer;

namespace detail {

bool sameParameterLayout(const slang::ast::Type& a, const slang::ast::Type& b,
                         const slang::ast::InstanceBodySymbol& body,
                         const slang::ast::InstanceBodySymbol& cached);

class TypeLayouts {
public:
    explicit TypeLayouts(Writer& writer) : writer(writer) {}
    int64_t intern(const slang::ast::Type& type);

private:
    Writer& writer;
    std::unordered_map<const slang::ast::Type*, int64_t> ids;
};

} // namespace detail
} // namespace designdb
