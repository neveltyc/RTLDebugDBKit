// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#include "extract/TypeLayout.h"

#include <set>
#include <string>
#include <unordered_map>
#include <utility>

#include "slang/ast/Scope.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/TypePrinter.h"

#include "DesignDb.h"
#include "extract/Ref.h"
#include "extract/SymbolText.h"

namespace designdb::detail {

namespace {

struct ParameterComparison {
    const InstanceBodySymbol& body;
    const InstanceBodySymbol& cached;
    std::set<std::pair<const Type*, const Type*>> compared;

    bool sameShape(const Type& a, const Type& b);
};

// Anonymous system IDs depend on elaboration order. Retain named typedefs.
std::string memberText(const Type& type) {
    TypePrinter printer;
    printer.options.skipTypeDefs = true;
    printer.options.skipScopedTypeNames = true;
    printer.append(type);
    return printer.toString();
}

// slang's instance cache can match a scalar to [0:0]. Declaration shape
// matters here because $dimensions can select a different generate arm.
bool ParameterComparison::sameShape(const Type& a, const Type& b) {
    if (&a == &b)
        return true;
    if (a.kind != b.kind || flattenedWidth(a) != flattenedWidth(b) ||
        a.isSigned() != b.isSigned())
        return false;
    if (a.isArray()) {
        if (a.hasFixedRange() && a.getFixedRange() != b.getFixedRange())
            return false;
        if (a.isQueue() && a.as<QueueType>().maxBound != b.as<QueueType>().maxBound)
            return false;
        if (a.isAssociativeArray()) {
            auto* x = a.getAssociativeIndexType();
            auto* y = b.getAssociativeIndexType();
            if (x != y && (!x || !y || !sameShape(x->getCanonicalType(), y->getCanonicalType())))
                return false;
        }
        return sameShape(a.getArrayElementType()->getCanonicalType(),
                         b.getArrayElementType()->getCanonicalType());
    }
    if (a.isScalar())
        return a.as<ScalarType>().scalarKind == b.as<ScalarType>().scalarKind;
    if (a.isPredefinedInteger())
        return a.as<PredefinedIntegerType>().integerKind ==
               b.as<PredefinedIntegerType>().integerKind;
    if (a.isFloating())
        return a.as<FloatingType>().floatKind == b.as<FloatingType>().floatKind;
    // A declaration repeated inside the two bodies can share a template.
    // For imported types, type(T) can observe distinct enclosing scopes.
    if (a.getSyntax() != b.getSyntax())
        return false;
    auto* leftScope = a.getParentScope();
    auto* rightScope = b.getParentScope();
    if (leftScope != rightScope &&
        (!leftScope || !rightScope || leftScope->getContainingInstance() != &body ||
         rightScope->getContainingInstance() != &cached))
        return false;
    if (a.isEnum())
        return sameShape(a.as<EnumType>().baseType.getCanonicalType(),
                         b.as<EnumType>().baseType.getCanonicalType()) &&
               memberText(a) == memberText(b);
    if (!a.isStruct() && !a.isUnion())
        return a.isMatching(b);
    if (!compared.emplace(&a, &b).second)
        return true;

    auto left = a.as<Scope>().membersOfType<FieldSymbol>();
    auto right = b.as<Scope>().membersOfType<FieldSymbol>();
    auto j = right.begin();
    for (auto& field : left) {
        if (j == right.end() || field.name != j->name || field.bitOffset != j->bitOffset)
            return false;
        auto& x = field.getType();
        auto& y = j->getType();
        if ((&x != &y && memberText(x) != memberText(y)) ||
            !sameShape(x.getCanonicalType(), y.getCanonicalType()))
            return false;
        ++j;
    }
    return j == right.end();
}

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
    // Negative entries are incomplete, zero means validated but not emitted.
    auto [it, inserted] = ids.try_emplace(&t, -1);
    if (!inserted)
        return it->second >= 0;
    const auto& scope = t.as<Scope>();
    for (const auto& field : scope.membersOfType<FieldSymbol>()) {
        // slang can retain both declarations after a redefinition warning.
        if (scope.find(field.name) != &field ||
            !hasFixedLayout(layoutType(field.getType()), ids))
            return false;
    }
    if (!flattenedWidth(t))
        return false;
    ids.at(&t) = 0;
    return true;
}

int64_t internLayout(const Type& t, Writer& writer, LayoutIds& ids) {
    if (t.isScalar())
        return writer.internTypeLayout({"scalar", 1});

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
            const auto* decl = field.getSyntax();
            auto name = decl && decl->getFirstToken().rawText().starts_with('\\')
                            ? "\\" + std::string(field.name) + " "
                            : escapedSegment(field.name);
            row.members.push_back({std::move(name), lo,
                                   lo + int64_t(flattenedWidth(type)) - 1,
                                   writer.internDataType(memberText(type)),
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
        row.elementTypeLayoutId = elem ? internLayout(layoutType(*elem), writer, ids)
                                       : writer.internTypeLayout({"scalar", 1});
    }
    return writer.internTypeLayout(std::move(row));
}

} // namespace

bool sameParameterLayout(const Type& a, const Type& b, const InstanceBodySymbol& body,
                         const InstanceBodySymbol& cached) {
    return ParameterComparison{body, cached, {}}.sameShape(a.getCanonicalType(),
                                                           b.getCanonicalType());
}

int64_t TypeLayouts::intern(const Type& type) {
    const Type& t = layoutType(type);
    if (auto it = ids.find(&t); it != ids.end() && it->second > 0)
        return it->second;
    if (!hasFixedLayout(t, ids))
        return 0;
    const auto id = internLayout(t, writer, ids);
    ids[&t] = id;
    return id;
}

} // namespace designdb::detail
