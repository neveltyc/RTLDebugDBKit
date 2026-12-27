// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// A reference to some bits of one object, and the machinery that turns an
// expression into them.
//
// This is the vocabulary the statement walker and the template builder share:
// every dependency end, every assignment side and every port segment is a Ref,
// and pairing two sides means overlapping their Slots. Ranges use the schema's
// encoding throughout -- LSB-relative offsets into the flattened object, never
// declared indices.
//
// Header-only on purpose. slotsOverlap runs once per (target slot, source slot)
// pair, which is the innermost loop in the whole extractor; keeping the layer
// inline means the split cannot have changed its code generation at all.

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/LoopStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/numeric/ConstantValue.h"
#include "slang/numeric/SVInt.h"

#include "ir/Bits.h"
#include "ir/PositionWalk.h"

namespace designdb::detail {

using namespace slang;
using namespace slang::ast;

/// True for a symbol that is a compile-time constant rather than a net.
///
/// An enum member or a parameter is not something a waveform carries and not
/// something a trace can step to, so it is not connectivity. Leaving them in
/// also swamped the count of genuinely dropped cross-module references.
inline bool isConstantSymbol(const ValueSymbol& sym) {
    switch (sym.kind) {
        case SymbolKind::EnumValue:
        case SymbolKind::Parameter:
        case SymbolKind::Specparam:
            return true;
        case SymbolKind::Variable:
            return sym.as<VariableSymbol>().flags.has(VariableFlags::Const);
        default:
            return false;
    }
}

struct Ref {
    const ValueSymbol* sym = nullptr;
    /// Which bits of the object this reference covers. Unknown until
    /// something computes bounds: a reference nobody has bounded must not
    /// read as one that covers everything.
    BitInterval cover = BitInterval::unknown();
    bool exact = false;
    /// The expression the reference was written as; consulted when the symbol
    /// lives outside the instance (hier_ref text) and for resolution replay.
    const Expression* origin = nullptr;
};

/// The width the schema's bit offsets index into: slang's selectable space,
/// which flattens an unpacked aggregate where getBitWidth -- the PACKED
/// width -- answers zero. Positioning arithmetic must use this one, or a
/// window computed here cannot be compared with a range recorded there.
inline uint64_t flattenedWidth(const Type& type) {
    const Type& ct = type.getCanonicalType();
    // An unpacked aggregate is flattened; everything else is its packed
    // width, and a type with no bits has none. slang's getSelectableWidth
    // answers 1 for that last case so a non-aggregate always has one
    // selectable element -- a count, not a width, and positioning against
    // it puts a void replication operand or an unelaborated port on a bit
    // it does not have.
    if (ct.isUnpackedArray() || ct.isUnpackedStruct() || ct.isUnpackedUnion()) {
        // A queue, a dynamic array and an associative array have no element
        // count until run time, and getSelectableWidth answers 1 for all
        // three -- the same count-not-a-width trap one level up. Reporting
        // it is worse than reporting nothing: 1 is a measurement, and it is
        // false.
        if (ct.isDynamicallySizedArray() || ct.isAssociativeArray())
            return 0;
        return ct.getSelectableWidth();
    }
    return ct.getBitWidth();
}

inline uint64_t bitWidthOf(const ValueSymbol& sym) {
    return flattenedWidth(sym.getType());
}

inline bool hasUnsafeCall(const Expression& expr);

// ValuePath can fold stateful calls in a fresh frame. Walk its static
// prefix towards the root so the last unsafe selector cuts off all
// selections depending on it, even when the full path is already dynamic.
inline const Expression* safePrefix(const ValuePath& path) {
    const Expression* prefix = path.lsp;
    // An out-of-bounds result can make slang discard the prefix entirely.
    auto it = path.lsp ? ValuePath::iterator(path.lsp) : path.begin();
    for (; it != path.end(); ++it) {
        if (it->kind == ExpressionKind::ElementSelect) {
            const auto& sel = it->as<ElementSelectExpression>();
            if (hasUnsafeCall(sel.selector()))
                prefix = &sel.value();
        }
        else if (it->kind == ExpressionKind::RangeSelect) {
            const auto& sel = it->as<RangeSelectExpression>();
            // Only the base of an indexed part-select is evaluated at runtime.
            if (sel.getSelectionKind() != RangeSelectionKind::Simple && hasUnsafeCall(sel.left()))
                prefix = &sel.value();
        }
    }
    return prefix;
}

inline std::optional<Ref> refOf(const ValuePath& original, EvalContext& ctx) {
    const ValueSymbol* sym = original.rootSymbol();
    if (!sym)
        return std::nullopt;
    const auto* prefix = safePrefix(original);
    std::optional<ValuePath> shortened;
    if (prefix != original.lsp)
        shortened.emplace(*prefix, ctx);
    const auto& path = shortened ? *shortened : original;
    Ref r;
    r.sym = sym;
    r.origin = original.fullExpr;
    if (!path.lsp)
        return r;
    // The bounds must span what the reference names. slang computes them by
    // walking the select path, and where that arithmetic and the prefix's
    // own type disagree the bounds describe something other than this
    // reference -- an unpacked-array RANGE select comes back the width of
    // ONE element. Shipping the narrow span as exact says the bits outside
    // it are untouched, which is the one reading that must never be wrong;
    // an unknown cover says what is true, that the reference is somewhere
    // inside the object.
    const uint64_t named =
        path.lsp->type ? flattenedWidth(*path.lsp->type) : 0;
    const uint64_t spanned = path.lspBounds.second - path.lspBounds.first + 1;
    if (named && named != spanned)
        return r;
    r.exact = path.lsp == original.fullExpr;
    r.cover = BitInterval::forBounds(path.lspBounds.first, path.lspBounds.second,
                                     bitWidthOf(*sym));
    return r;
}

/// Constants filtered out of the operands, accumulated across the three
/// collection passes of one assignment so the count is reported once per
/// statement.
inline thread_local int64_t filteredConstants = 0;

inline void collectRefs(const Expression& expr, EvalContext& ctx, std::vector<Ref>& out,
                        bool skipSelectors = false) {
    ValuePath::visitPaths(
        expr, ctx,
        [&](const ValuePath& path) {
            auto r = refOf(path, ctx);
            if (!r)
                return;
            if (isConstantSymbol(*r->sym)) {
                filteredConstants++;
                return;
            }
            out.push_back(*r);
        },
        skipSelectors);
}

/// A reference together with the bits of the *assignment* it occupies, so
/// `{a, b} = {x, y}` pairs its targets and operands by overlapping bits
/// rather than as a cross product.
struct Slot {
    Ref ref;
    /// The window of the enclosing assignment this reference sits in, or
    /// nullopt when the walk could not place it.
    std::optional<BitRange> pos;
    /// True when the reference's own bits map one-to-one onto `pos`.
    bool positional = false;

    static Slot unpositioned(Ref r) { return Slot{std::move(r), std::nullopt, false}; }
    static Slot at(Ref r, BitRange window, bool positional) {
        return Slot{std::move(r), window, positional};
    }
};

/// How many subroutine bodies one module may instantiate across all its
/// procedures.
///
/// Per-call-site expansion is what makes a call's gating and delay its own,
/// but the cycle guard bounds only recursion, not fan-out: a call DAG
/// branching twice per level costs 2^depth, and 21 such levels turned an
/// 88-line file into 3.1 M statements and 1.2 GB. This bounds that.
///
/// The number is set from measurement, not taste: of the designs exported
/// here, the heaviest user of calls is picorv32 with 13 call statements,
/// and tinyriscv and VeeRwolf have none. Four thousand is two orders of
/// magnitude above that, so the regression corpus stays far below it. What
/// it stops is counted and reported, never silently dropped.
constexpr int64_t kCallExpansionBudget = 4000;

/// How many iterations a loop's description will enumerate before giving up
/// on saying how many there are. The enumeration is a constant-fold per
/// iteration and runs ONCE per written loop -- the body is still walked once,
/// so nested loops do not multiply it. Past this the branch row keeps its
/// index and publishes no count, which is the honest answer rather than a
/// slow one.
constexpr size_t kLoopDescribeSteps = 65536;

inline uint64_t exprWidthOf(const Expression& e) {
    return e.type ? flattenedWidth(*e.type) : 0;
}

// A static function may retain its result. A single unconditional full
// write needs only its RHS checked for reads of the previous result.
inline const Expression* singleResultExpr(const SubroutineSymbol& sub) {
    if (!sub.returnValVar)
        return nullptr;
    for (auto* arg : sub.getArguments()) {
        if (arg->direction != ArgumentDirection::In)
            return nullptr;
    }

    const Statement* stmt = &sub.getBody();
    for (;;) {
        if (auto* list = stmt->as_if<StatementList>(); list && list->list.size() == 1)
            stmt = list->list.front();
        else if (auto* block = stmt->as_if<BlockStatement>();
                 block && block->blockKind == StatementBlockKind::Sequential)
            stmt = &block->body;
        else
            break;
    }
    if (auto* ret = stmt->as_if<ReturnStatement>())
        return ret->expr;
    auto* body = stmt->as_if<ExpressionStatement>();
    if (!body)
        return nullptr;
    auto* assign = body->expr.as_if<AssignmentExpression>();
    if (!assign || assign->isCompound() || assign->isNonBlocking() || assign->timingControl)
        return nullptr;
    auto* lhs = assign->left().as_if<NamedValueExpression>();
    return lhs && &lhs->symbol == sub.returnValVar ? &assign->right() : nullptr;
}

// slang evaluates a function in a fresh frame. That can hide state
// retained between runtime calls, including calls in local initializers.
inline bool hasUnsafeCall(const Expression& expr) {
    struct Calls : ASTVisitor<Calls, VisitFlags::AllGood> {
        bool unsafe = false;
        std::set<const SubroutineSymbol*> active, checked;
        const VariableSymbol* staticResult = nullptr;

        void handle(const NamedValueExpression& value) {
            if (&value.symbol == staticResult)
                unsafe = true;
        }

        void handle(const VariableDeclStatement& decl) {
            if (decl.symbol.lifetime == VariableLifetime::Static)
                unsafe = true;
            else if (auto* init = decl.symbol.getInitializer())
                init->visit(*this);
        }

        void handle(const BinaryExpression& expr) {
            expr.left().visit(*this);
            if (unsafe)
                return;
            if (OpInfo::isShortCircuit(expr.op)) {
                const auto* lhs = expr.left().getConstant();
                if (lhs && *lhs && (expr.op == BinaryOperator::LogicalOr
                                       ? lhs->isTrue() : lhs->isFalse()))
                    return;
            }
            expr.right().visit(*this);
        }

        void handle(const ConditionalExpression& cond) {
            if (const auto* side = cond.knownSide()) {
                // The predicate itself can be the unsafe call.
                for (const auto& test : cond.conditions)
                    test.expr->visit(*this);
                side->visit(*this);
            }
            else
                visitDefault(cond);
        }

        void handle(const CallExpression& call) {
            if (unsafe)
                return;
            if (call.isSystemCall()) {
                const auto& sys = *std::get<CallExpression::SystemCallInfo>(call.subroutine).subroutine;
                call.visitExprsNoArgs(*this);
                size_t i = 0;
                for (auto* arg : call.arguments()) {
                    if (!sys.isArgUnevaluated(i) || !arg->type->isFixedSize())
                        arg->visit(*this);
                    ++i;
                }
                return;
            }
            visitDefault(call);
            if (unsafe)
                return;

            auto* sub = std::get<const SubroutineSymbol*>(call.subroutine);
            if (checked.count(sub))
                return;
            if (!sub || !active.insert(sub).second) {
                unsafe = true;
                return;
            }
            if (sub->defaultLifetime == VariableLifetime::Automatic)
                sub->getBody().visit(*this);
            else if (auto* result = singleResultExpr(*sub)) {
                const auto* saved = staticResult;
                staticResult = sub->returnValVar;
                result->visit(*this);
                staticResult = saved;
            }
            else
                unsafe = true;
            active.erase(sub);
            if (!unsafe)
                checked.insert(sub);
        }
    } calls;
    expr.visit(calls);
    return calls.unsafe;
}

inline ConstantValue evaluateConstant(const Expression& expr, EvalContext& ctx) {
    if (hasUnsafeCall(expr))
        return {};
    return expr.eval(ctx);
}

inline bool signExtends(const ConversionExpression& conv) {
    return conv.conversionKind == ConversionKind::Propagated
               ? conv.type->isSigned() : conv.operand().type->isSigned();
}

// Evaluate only the bits that reach this target. Other concatenation
// members may be dynamic, including bits discarded by truncation.
inline ConstantValue evaluateWindow(const Expression& expr, EvalContext& ctx,
                                    BitRange window) {
    if (expr.kind == ExpressionKind::Conversion) {
        const auto& conv = expr.as<ConversionExpression>();
        const auto& operand = conv.operand();
        const auto iw = exprWidthOf(operand);
        if (expr.type->isIntegral() && operand.type->isIntegral() && iw) {
            if (window.lo >= iw && !signExtends(conv))
                return SVInt(bitwidth_t(window.width()), 0, false);
            auto v = evaluateWindow(operand, ctx, BitRange(std::min(window.lo, iw - 1),
                                                           std::min(window.hi, iw - 1)));
            if (v.isInteger() && window.width() > v.integer().getBitWidth())
                v = v.integer().extend(bitwidth_t(window.width()), signExtends(conv));
            if (v.isInteger() && !expr.type->isFourState())
                v.integer().flattenUnknowns();
            return v;
        }
    }
    if (expr.kind == ExpressionKind::Replication && expr.type->isIntegral()) {
        const auto& part = expr.as<ReplicationExpression>().concat();
        const auto width = exprWidthOf(part);
        if (width && window.lo / width == window.hi / width)
            return evaluateWindow(part, ctx, BitRange(window.lo % width, window.hi % width));
    }
    if (expr.kind == ExpressionKind::Concatenation && expr.type->isIntegral()) {
        MsbCursor cursor(0, exprWidthOf(expr));
        std::vector<SVInt> pieces;
        for (auto* op : elementOperands(expr)) {
            if (!op || !exprWidthOf(*op))
                continue;
            auto part = cursor.advance(exprWidthOf(*op));
            if (!part)
                return {};
            if (part->lo > window.hi)
                continue;
            const auto lo = std::max(window.lo, part->lo) - part->lo;
            const auto hi = std::min(window.hi, part->hi) - part->lo;
            auto v = evaluateWindow(*op, ctx, BitRange(lo, hi));
            if (!v.isInteger())
                return {};
            pieces.push_back(std::move(v).integer());
            if (part->lo <= window.lo)
                return SVInt::concat(pieces);
        }
        return {};
    }
    auto v = evaluateConstant(expr, ctx);
    if (!v.isInteger() || window.hi >= v.integer().getBitWidth())
        return {};
    if (window.width() == v.integer().getBitWidth())
        return v;
    return v.integer().slice(int32_t(window.hi), int32_t(window.lo));
}

inline std::string constantText(const Expression& expr, EvalContext& ctx,
                                 std::optional<BitRange> window = std::nullopt,
                                 bool twoState = false) {
    auto value = window && expr.type->isIntegral()
                     ? evaluateWindow(expr, ctx, *window)
                     : evaluateConstant(expr, ctx);
    if (!value)
        return {};
    if (!value.isInteger())
        return "nonintegral";

    auto& bits = value.integer();
    if (twoState)
        bits.flattenUnknowns();
    const auto width = bits.getBitWidth();
    auto text = std::to_string(width);
    // Store uniform fills once; views expand them only on value reads.
    if (bits.hasUnknown()) {
        if (bits.countXs() == width)
            return text + "'x";
        if (bits.countZs() == width)
            return text + "'z";
    }
    else {
        if (!bits.getActiveBits())
            return text + "'b0";
        if (bits.countOnes() == width)
            return text + "'1";
    }
    // Binary output via SVInt::toString shifts the whole value per digit.
    int32_t i = int32_t(bits.getBitWidth()) - 1;
    while (i > 0 && bits[i].toChar() == '0')
        --i;
    // A leading X or Z would otherwise extend through the omitted zeroes.
    if (uint32_t(i + 1) < bits.getBitWidth() && bits[i].isUnknown())
        ++i;
    text += "'b";
    text.reserve(text.size() + size_t(i + 1));
    for (; i >= 0; --i)
        text.push_back(bits[i].toChar());
    return text;
}

/// Whether the expression *is* a reference to storage rather than a
/// computation over one; selects and width-preserving conversions are
/// transparent, everything else answers no.
inline bool isPlainReference(const Expression& e) {
    const Expression* p = &e;
    for (;;) {
        switch (p->kind) {
            case ExpressionKind::NamedValue:
            case ExpressionKind::HierarchicalValue:
                return true;
            case ExpressionKind::ElementSelect:
                p = &p->as<ElementSelectExpression>().value();
                break;
            case ExpressionKind::RangeSelect:
                p = &p->as<RangeSelectExpression>().value();
                break;
            case ExpressionKind::MemberAccess:
                p = &p->as<MemberAccessExpression>().value();
                break;
            case ExpressionKind::Conversion: {
                auto& conv = p->as<ConversionExpression>();
                if (exprWidthOf(conv.operand()) != exprWidthOf(*p))
                    return false;
                p = &conv.operand();
                break;
            }
            default:
                return false;
        }
    }
}

/// The hierarchical value a reference is rooted at, or null when the
/// reference names something in scope. Selects, member accesses and
/// conversions are transparent: `u.mem[3]` is a hierarchical reference to
/// `mem`, spelled through a select.
inline const HierarchicalValueExpression* hierarchicalRoot(const Expression* e) {
    for (;;) {
        if (!e)
            return nullptr;
        switch (e->kind) {
            case ExpressionKind::HierarchicalValue:
                return &e->as<HierarchicalValueExpression>();
            case ExpressionKind::ElementSelect:
                e = &e->as<ElementSelectExpression>().value();
                break;
            case ExpressionKind::RangeSelect:
                e = &e->as<RangeSelectExpression>().value();
                break;
            case ExpressionKind::MemberAccess:
                e = &e->as<MemberAccessExpression>().value();
                break;
            case ExpressionKind::Conversion:
                e = &e->as<ConversionExpression>().operand();
                break;
            default:
                return nullptr;
        }
    }
}

inline const Expression& lowOperand(const ConversionExpression& conv, uint64_t width) {
    const auto& op = conv.operand();
    if (op.kind == ExpressionKind::Replication) {
        const auto& part = op.as<ReplicationExpression>().concat();
        if (width <= exprWidthOf(part))
            return part;
    }
    return op;
}

// Clip inside the conversion before merging into a surrounding concatenation.
// Otherwise discarded high bits can spill into the next sibling's window.
inline void clipSlots(std::vector<Slot>& slots, size_t first, uint64_t limit) {
    slots.erase(std::remove_if(slots.begin() + first, slots.end(), [&](Slot& s) {
        if (!s.pos || s.pos->hi < limit)
            return false;
        if (s.pos->lo >= limit)
            return true;
        s.pos->hi = limit - 1;
        if (s.positional) {
            const auto offset = s.ref.cover.isRange() ? s.ref.cover.lo() : 0;
            s.ref.cover = BitInterval::range(offset, offset + s.pos->width() - 1);
        }
        return false;
    }), slots.end());
}

/// Every reference in `expr`, tagged with the bits of the assignment it
/// occupies. Concatenations and simple assignment patterns are positioned
/// element by element, MSB first; conversions are transparent when width-
/// preserving or truncating and degrade to range-level when widening.
///
/// The element loop, its zero-width rule and its overflow guard live in
/// ir/PositionWalk.h, shared with every other positioned walk. The recovery
/// here: the positional slots this level already emitted are dropped -- a
/// walk that has lost the cursor cannot vouch for them, and appending would
/// leave one reference in `out` twice with two contradictory windows -- and
/// the whole expression rides unpositioned instead. No well-formed
/// expression reaches it (slang wraps width mismatches in Conversions), but
/// the wrap it prevents handed out bit ranges near 2^64 before 728b07b.
inline void collectSlots(const Expression& expr, EvalContext& ctx, uint64_t base,
                         std::vector<Slot>& out, bool skipSelectors = false) {
    const uint64_t width = exprWidthOf(expr);

    if (isElementwise(expr) && width) {
        const size_t mark = out.size();
        walkElements(
            expr, base, width, exprWidthOf,
            [&](const Expression& op, BitRange window) {
                collectSlots(op, ctx, window.lo, out, skipSelectors);
            },
            [&]() {
                out.resize(mark);
                std::vector<Ref> rest;
                collectRefs(expr, ctx, rest, skipSelectors);
                for (auto& r : rest)
                    out.push_back(Slot::unpositioned(r));
            },
            [](const Expression&) { /* the fallback above covered the rest */ });
        return;
    }

    // A streaming concatenation redistributes bits: which of an operand's
    // bits land in which window of the result is a per-bit permutation this
    // model does not compute. Each reference keeps its own window as an
    // UPPER BOUND -- exact stays claimed nowhere, since carrying the
    // operand's exact bits into every pairing said `{<<{a[5:0], b[1:0]}}`
    // feeds a target from bits that never reach it.
    if (expr.kind == ExpressionKind::Streaming) {
        std::vector<Ref> refs;
        collectRefs(expr, ctx, refs, skipSelectors);
        // A stream types as void, so there is no window to sit in either.
        for (auto& r : refs) {
            r.exact = false;
            out.push_back(Slot::unpositioned(r));
        }
        return;
    }

    if (expr.kind == ExpressionKind::Conversion) {
        auto& conv = expr.as<ConversionExpression>();
        const uint64_t iw = exprWidthOf(conv.operand());
        if (conv.operand().kind == ExpressionKind::Streaming ||
            (width && iw >= width)) {
            const auto first = out.size();
            collectSlots(lowOperand(conv, width), ctx, base, out, skipSelectors);
            if (iw > width)
                clipSlots(out, first, base + width);
            return;
        }
    }

    std::vector<Ref> refs;
    collectRefs(expr, ctx, refs, skipSelectors);
    if (!width) {
        for (auto& r : refs)
            out.push_back(Slot::unpositioned(r));
        return;
    }
    const bool positional =
        isPlainReference(expr) && refs.size() == 1 &&
        coverFillsWidth(refs[0].cover, refs[0].exact, width,
                        bitWidthOf(*refs[0].sym));
    for (auto& r : refs)
        out.push_back(Slot::at(r, BitRange(base, base + width - 1), positional));
}

/// Whether two slots of one assignment touch the same bits. False means
/// disjoint; true with a window means exactly that overlap; true with
/// nullopt means either side was never placed, so the overlap is unbounded.
inline bool slotsOverlap(const Slot& a, const Slot& b, std::optional<BitRange>& span) {
    if (!a.pos || !b.pos) {
        span = std::nullopt;
        return true;
    }
    const uint64_t lo = std::max(a.pos->lo, b.pos->lo);
    const uint64_t hi = std::min(a.pos->hi, b.pos->hi);
    if (lo > hi)
        return false;
    span = BitRange(lo, hi);
    return true;
}

/// The reference narrowed to the part of it landing in `span` of the
/// assignment. Only meaningful for a positional slot.
inline Ref narrowed(const Slot& s, const std::optional<BitRange>& span) {
    Ref r = s.ref;
    if (!s.positional || !s.pos || !span || !r.sym)
        return r;
    if (span->lo <= s.pos->lo && span->hi >= s.pos->hi)
        return r;
    // A positional slot's reference is exact -- that is what positional
    // asserts -- so its cover is Whole or Range, never Unknown, and a whole
    // cover starts at bit zero.
    const uint64_t offset = r.cover.isRange() ? r.cover.lo() : 0;
    r.cover = BitInterval::forBounds(offset + (span->lo - s.pos->lo),
                                     offset + (span->hi - s.pos->lo),
                                     bitWidthOf(*r.sym));
    return r;
}

// slang's VariableDeclStatement does not visit its initializer. Only
// automatic locals evaluate it on each call.
template<typename Visitor>
inline void visitLocalInitializer(const VariableDeclStatement& decl, Visitor& visitor) {
    if (decl.symbol.lifetime == VariableLifetime::Automatic) {
        if (auto* init = decl.symbol.getInitializer())
            init->visit(visitor);
    }
}

struct StatementRefCollector : ASTVisitor<StatementRefCollector, VisitFlags::AllGood> {
    std::vector<Ref>& out;
    explicit StatementRefCollector(std::vector<Ref>& out) : out(out) {}
    void handle(const VariableDeclStatement& decl) { visitLocalInitializer(decl, *this); }
    void handle(const NamedValueExpression& e) { addRef(e); }
    void handle(const HierarchicalValueExpression& e) { addRef(e); }
    /// An assignment's target is written, not read. Visiting it as an
    /// ordinary value made a subroutine's *writes* come back as reads of
    /// the call site: `task touch(); freewr = freerd; endtask` reported
    /// freewr as read at the call, though nothing in the design reads it,
    /// and the same database showed it with a single driver -- two rows
    /// contradicting each other. The selectors on the left ARE reads
    /// (`m[i] = x` reads i), so they are still visited.
    void handle(const AssignmentExpression& e) {
        collectLeftSelectorReads(e.left());
        e.right().visit(*this);
    }
    void collectLeftSelectorReads(const Expression& lhs) {
        switch (lhs.kind) {
            case ExpressionKind::ElementSelect: {
                auto& sel = lhs.as<ElementSelectExpression>();
                sel.selector().visit(*this);
                collectLeftSelectorReads(sel.value());
                return;
            }
            case ExpressionKind::RangeSelect: {
                auto& sel = lhs.as<RangeSelectExpression>();
                sel.left().visit(*this);
                sel.right().visit(*this);
                collectLeftSelectorReads(sel.value());
                return;
            }
            case ExpressionKind::MemberAccess:
                collectLeftSelectorReads(lhs.as<MemberAccessExpression>().value());
                return;
            case ExpressionKind::Concatenation:
                for (auto* op : lhs.as<ConcatenationExpression>().operands())
                    collectLeftSelectorReads(*op);
                return;
            default:
                return;
        }
    }
    void addRef(const ValueExpressionBase& e) {
        Ref r;
        r.sym = &e.symbol;
        r.origin = &e;
        // No bounds computed here; unknown() is the default and the honest
        // answer.
        out.push_back(r);
    }
};

template<typename NodeT>
inline void collectStatementRefs(const NodeT& node, std::vector<Ref>& out) {
    StatementRefCollector c(out);
    node.visit(c);
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Ref& r) {
                                 if (!r.sym)
                                     return true;
                                 if (isConstantSymbol(*r.sym)) {
                                     filteredConstants++;
                                     return true;
                                 }
                                 return false;
                             }),
              out.end());
}

/// Whether `sym` is declared inside `sub` -- a subroutine's own argument,
/// local or block variable, as opposed to something its body samples from
/// the enclosing design.
///
/// By walking the scope chain, not by comparing hierarchical-path strings.
/// The string test asked whether the symbol's path started with the
/// subroutine's path plus a dot, which is two path constructions per symbol
/// per call site and is only as reliable as the paths are injective: a
/// subroutine named `f` and a sibling scope named `f_aux` share a prefix
/// until the dot saves them, and an escaped identifier holding a dot has no
/// such guarantee at all. The chain is exact and stops at the first hit.
inline bool declaredInside(const Symbol& sym, const SubroutineSymbol& sub) {
    for (auto* scope = sym.getParentScope(); scope;
         scope = scope->asSymbol().getParentScope()) {
        auto& owner = scope->asSymbol();
        if (&owner == &sub)
            return true;
        // Statement blocks nest inside the body; anything at or above the
        // enclosing instance is not the subroutine's own.
        if (owner.kind == SymbolKind::InstanceBody ||
            owner.kind == SymbolKind::CompilationUnit)
            return false;
    }
    return false;
}

/// A called subroutine's free reads -- what it samples beyond its arguments.
inline void collectCallReadsInto(const Expression& expr,
                                 std::set<const SubroutineSymbol*>& active,
                                 std::vector<Ref>& out) {
    struct CallFinder : ASTVisitor<CallFinder, VisitFlags::AllGood> {
        std::set<const SubroutineSymbol*>& active;
        std::vector<Ref>& out;
        std::set<const SubroutineSymbol*> visited;
        CallFinder(std::set<const SubroutineSymbol*>& active, std::vector<Ref>& out) :
            active(active), out(out) {}
        void handle(const VariableDeclStatement& decl) { visitLocalInitializer(decl, *this); }
        void handle(const CallExpression& call) {
            visitDefault(call);
            auto sub = std::get_if<const SubroutineSymbol*>(&call.subroutine);
            if (!sub || !*sub)
                return;
            if (active.count(*sub) || !visited.insert(*sub).second)
                return;
            std::vector<Ref> inner;
            collectStatementRefs((*sub)->getBody(), inner);
            for (auto& r : inner) {
                if (!declaredInside(*r.sym, **sub))
                    out.push_back(r);
            }
            // A shared helper's free reads apply once to this expression.
            // Visiting each body once also bounds cycles and branching DAGs.
            (*sub)->getBody().visit(*this);
        }
    };
    CallFinder finder(active, out);
    expr.visit(finder);
}

/// The value symbols an expression reads, subroutine free reads included.
struct ReadCollector : public ASTVisitor<ReadCollector, VisitFlags::AllGood> {
    std::vector<const ValueSymbol*>& out;
    std::set<const SubroutineSymbol*>& active;
    explicit ReadCollector(std::vector<const ValueSymbol*>& out,
                           std::set<const SubroutineSymbol*>& active) :
        out(out), active(active) {}

    void handle(const VariableDeclStatement& decl) { visitLocalInitializer(decl, *this); }
    void handle(const NamedValueExpression& e) {
        if (!isConstantSymbol(e.symbol))
            out.push_back(&e.symbol);
    }
    void handle(const HierarchicalValueExpression& e) {
        if (!isConstantSymbol(e.symbol))
            out.push_back(&e.symbol);
    }
    void handle(const CallExpression& e) {
        visitDefault(e);
        auto sub = std::get_if<const SubroutineSymbol*>(&e.subroutine);
        if (!sub || !*sub)
            return;
        if (!active.insert(*sub).second)
            return;
        std::vector<const ValueSymbol*> inner;
        ReadCollector c(inner, active);
        (*sub)->getBody().visit(c);
        for (auto* sym : inner) {
            if (!declaredInside(*sym, **sub))
                out.push_back(sym);
        }
        active.erase(*sub);
    }
};

inline void collectReads(const Expression& expr, std::vector<const ValueSymbol*>& out) {
    std::set<const SubroutineSymbol*> active;
    ReadCollector c(out, active);
    expr.visit(c);
}

/// One operand paired with the part of the target its bits actually reach.
///
/// Both ends are narrowed to the overlap, not just the source. Keeping the
/// target whole while narrowing the source is what made
/// `assign swap = {c[3:0], c[7:4]}` export two dependencies each claiming
/// all eight bits of swap with map_exact=1 -- a four-bit source cannot
/// map one-to-one onto an eight-bit target, so the row was not merely
/// coarse but impossible, and it said the bytes were not swapped.
struct PairedSrc {
    Ref src;
    Ref tgt;
    bool mapExact = false;
    /// The source as the RTL spells it, before pairing narrowed it to this
    /// target's bits. Only a hier_ref row wants this: it describes the
    /// reference, not one dependency through it.
    Ref srcAsWritten;
};

} // namespace designdb::detail
