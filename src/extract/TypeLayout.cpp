// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#include "extract/TypeLayout.h"

#include <string>
#include <unordered_map>
#include <utility>

#include "slang/ast/Scope.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"

#include "DesignDb.h"
#include "extract/Ref.h"

namespace designdb::detail {

namespace {

const Type& layoutType(const Type& type) {
    const Type* t = &type.getCanonicalType();
    while (t->isEnum())
        t = &t->as<EnumType>().baseType.getCanonicalType();
    return *t;
}

using LayoutIds = std::unordered_map<const Type*, int64_t>;

// An unpacked aggregate can have a positive selectable width even when a
// member is dynamic. Validate the entire shape before interning children.
bool hasFixedLayout(const Type& t, LayoutIds& ids) {
    if (t.isScalar() || t.isPredefinedInteger())
        return true;
    if (t.isPackedArray() || t.kind == SymbolKind::FixedSizeUnpackedArrayType)
        return hasFixedLayout(layoutType(*t.getArrayElementType()), ids);
    if ((!t.isStruct() && !t.isUnion()) || t.isTaggedUnion())
        return false;
    // Multiple union fields can share the same subtree at every level.
    if (!ids.emplace(&t, 0).second)
        return true;
    const auto& scope = t.as<Scope>();
    for (const auto& field : scope.membersOfType<FieldSymbol>()) {
        // slang can retain both declarations after a redefinition warning.
        if (scope.find(field.name) != &field ||
            !hasFixedLayout(layoutType(field.getType()), ids))
            return false;
    }
    return flattenedWidth(t) != 0;
}

int64_t internLayout(const Type& t, Writer& writer, LayoutIds& ids) {
    if (t.isScalar())
        return 0;

    TypeLayoutRow row;
    row.width = int64_t(flattenedWidth(t));
    if (t.isStruct() || t.isUnion()) {
        auto& id = ids.at(&t);
        if (id)
            return id;
        if (t.isStruct())
            row.layoutKind = t.isUnpackedStruct() ? "unpacked_struct" : "packed_struct";
        else
            row.layoutKind = t.isUnpackedUnion() ? "unpacked_union" : "packed_union";
        for (const auto& field : t.as<Scope>().membersOfType<FieldSymbol>()) {
            const auto& type = field.getType();
            const int64_t lo = int64_t(field.bitOffset);
            row.members.push_back({std::string(field.name), lo,
                                   lo + int64_t(flattenedWidth(type)) - 1,
                                   writer.internDataType(type.toString()),
                                   internLayout(layoutType(type), writer, ids)});
        }
        id = writer.internTypeLayout(std::move(row));
        return id;
    }
    else {
        // getFixedRange preserves declared bounds, and gives a predefined
        // integer its conventional [width - 1 : 0] range.
        row.layoutKind = t.isUnpackedArray() ? "unpacked_array" : "packed_array";
        const auto range = t.getFixedRange();
        row.leftIndex = range.left;
        row.rightIndex = range.right;
        const Type* elem = t.getArrayElementType();
        row.elementWidth = elem ? int64_t(flattenedWidth(*elem)) : 1;
        if (elem)
            row.elementTypeLayoutId = internLayout(layoutType(*elem), writer, ids);
    }
    return writer.internTypeLayout(std::move(row));
}

} // namespace

int64_t typeLayoutOf(const Type& type, Writer& writer) {
    const Type& t = layoutType(type);
    LayoutIds ids;
    return hasFixedLayout(t, ids) ? internLayout(t, writer, ids) : 0;
}

} // namespace designdb::detail
