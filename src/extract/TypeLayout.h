// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#pragma once

#include <cstdint>

namespace slang::ast {
class Type;
}

namespace designdb {
class Writer;

namespace detail {

/// Intern the elaborated bit layout. Scalars and types without a complete
/// fixed layout have no row, even when slang gives them a selectable width.
int64_t typeLayoutOf(const slang::ast::Type& type, Writer& writer);

} // namespace detail
} // namespace designdb
