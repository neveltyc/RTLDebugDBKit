// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// Pass 1, the boundary half: what a body wires its children to.
//
// Every terminal of every child instantiated here, as written in this parent --
// which nets, which bit windows, and what to do when the expression is not a
// plain reference or the child is a black box slang could not resolve.

#include "extract/TemplateBuilderImpl.h"
#include "slang/syntax/AllSyntax.h"

namespace designdb::detail {

// Binding an instance array or a MultiPort can reduce {a, b} to a single
// operand. Its location still navigates there but cannot span the actual.
static SourceRange connectionRange(const Symbol& port, const Expression& expr) {
    const auto range = expr.sourceRange;
    if (auto* p = port.as_if<PortSymbol>(); p && p->hasInitializer() &&
        p->getInitializer() == &expr)
        return {range.start(), {}};

    const Expression* value = &expr.unwrapImplicitConversions();
    while (!value->syntax && value->sourceRange == range) {
        if (auto* assign = value->as_if<AssignmentExpression>())
            value = &assign->left();
        else if (auto* elem = value->as_if<ElementSelectExpression>())
            value = &elem->value();
        else if (auto* sel = value->as_if<RangeSelectExpression>())
            value = &sel->value();
        else if (value->kind == ExpressionKind::Concatenation)
            return {range.start(), {}};
        else
            break;
    }
    if (value->sourceRange == range && value->syntax && value->syntax->parent &&
        value->syntax->parent->kind == syntax::SyntaxKind::ConcatenationExpression)
        return {range.start(), {}};
    return range;
}

void TemplateBuilder::collectConnRefs(const Expression& expr, EvalContext& ctx,
                                      std::vector<ConnRef>& out, uint64_t base,
                                      bool degraded, bool twoState) {
    const uint64_t width = exprWidthOf(expr);
    auto pushSourceless = [&]() {
        ConnRef cr;
        if (!degraded)
            cr.constValue = constantText(expr, ctx, std::nullopt, twoState);
        if (!degraded && width) {
            cr.winLo = base;
            cr.winHi = base + width - 1;
            cr.windowExact = true;
        }
        out.push_back(std::move(cr));
    };
    auto push = [&](std::vector<Ref>& refs, bool isExpr) {
        if (refs.empty()) {
            pushSourceless();
            return;
        }
        const bool windowed = !degraded && width != 0;
        for (auto& r : refs) {
            ConnRef cr;
            cr.ref = r;
            cr.expression = isExpr;
            if (windowed) {
                cr.winLo = base;
                cr.winHi = base + width - 1;
                cr.windowExact = true;
                cr.positional =
                    !isExpr && refs.size() == 1 &&
                    coverFillsWidth(r.cover, r.exact, width, bitWidthOf(*r.sym));
            }
            out.push_back(std::move(cr));
        }
    };
    switch (expr.kind) {
        case ExpressionKind::NamedValue:
        case ExpressionKind::HierarchicalValue:
        case ExpressionKind::ElementSelect:
        case ExpressionKind::RangeSelect:
        case ExpressionKind::MemberAccess: {
            std::vector<Ref> refs;
            collectRefs(expr, ctx, refs, /*skipSelectors=*/true);
            push(refs, /*isExpr=*/false);
            return;
        }
        case ExpressionKind::Concatenation: {
            if (degraded || width == 0) {
                for (auto* op : expr.as<ConcatenationExpression>().operands())
                    if (op)
                        collectConnRefs(*op, ctx, out, 0, true, twoState);
                return;
            }
            walkElements(
                expr, base, width, exprWidthOf,
                [&](const Expression& op, BitRange window) {
                    collectConnRefs(op, ctx, out, window.lo, false, twoState);
                },
                []() {},
                [&](const Expression& op) {
                    collectConnRefs(op, ctx, out, 0, true, twoState);
                });
            return;
        }
        case ExpressionKind::Replication: {
            // Each copy is its own positionally exact segment.
            auto& rep = expr.as<ReplicationExpression>();
            const uint64_t cw = exprWidthOf(rep.concat());
            if (degraded || width == 0 || cw == 0 || width % cw != 0) {
                collectConnRefs(rep.concat(), ctx, out, 0, true, twoState);
                return;
            }
            // Repeating a constant creates one value, regardless of the
            // number of copies. Only repeated references need per-copy arcs.
            if (evaluateConstant(rep.concat(), ctx)) {
                pushSourceless();
                return;
            }
            uint64_t cursor = base + width;
            for (uint64_t k = 0; k < width / cw; k++) {
                cursor -= cw;
                collectConnRefs(rep.concat(), ctx, out, cursor, degraded, twoState);
            }
            return;
        }
        case ExpressionKind::Conversion: {
            auto& conv = expr.as<ConversionExpression>();
            const uint64_t iw = exprWidthOf(conv.operand());
            const bool integral = expr.type->isIntegral() && conv.operand().type->isIntegral();
            if (!degraded && iw != width && integral && width) {
                // A resized literal concatenation represents one converted value.
                auto value = constantText(expr, ctx, BitRange(0, width - 1), twoState);
                if (!value.empty()) {
                    ConnRef cr;
                    cr.constValue = std::move(value);
                    cr.winLo = base;
                    cr.winHi = base + width - 1;
                    cr.windowExact = true;
                    out.push_back(std::move(cr));
                    return;
                }
            }
            const size_t first = out.size();
            collectConnRefs(conv.operand(), ctx, out, base,
                            degraded || !integral, twoState || !expr.type->isFourState());
            if (degraded)
                return;
            if (!integral) {
                if (out.size() == first + 1 && !out.back().ref.sym)
                    out.back().constValue = constantText(expr, ctx);
                return;
            }
            if (iw == width || !width)
                return;

            // Unsigned widening inserts a zero segment. Signed widening
            // extends the dependency of the segment carrying the sign bit.
            if (width > iw && !signExtends(conv)) {
                ConnRef pad;
                pad.winLo = base + iw;
                pad.winHi = base + width - 1;
                pad.windowExact = true;
                pad.constValue = std::to_string(width - iw) + "'b0";
                out.insert(out.begin() + first, std::move(pad));
            }
            const auto limit = base + width;
            auto begin = out.begin() + first;
            out.erase(std::remove_if(begin, out.end(), [&](ConnRef& cr) {
                if (!cr.windowExact)
                    return false;
                if (cr.winLo >= limit)
                    return true;
                const bool extend = width > iw && cr.winHi + 1 == base + iw &&
                                    signExtends(conv);
                if (cr.winHi >= limit || extend) {
                    if (cr.positional && !extend) {
                        auto slot = Slot::at(cr.ref, BitRange(cr.winLo, cr.winHi), true);
                        cr.ref = narrowed(slot, BitRange(cr.winLo, limit - 1));
                    }
                    cr.winHi = limit - 1;
                    if (!cr.ref.sym)
                        cr.constValue = constantText(expr, ctx,
                            BitRange(cr.winLo - base, width - 1), twoState);
                }
                cr.positional = false;
                return false;
            }), out.end());
            return;
        }
        case ExpressionKind::Assignment:
            // An output connection arrives wrapped in the assignment
            // bindLValue builds around it; the lvalue is the connection.
            collectConnRefs(expr.as<AssignmentExpression>().left(), ctx, out,
                            base, degraded, twoState);
            return;
        default: {
            std::vector<Ref> refs;
            collectRefs(expr, ctx, refs);
            std::set<const ValueSymbol*> have;
            for (auto& r : refs)
                have.insert(r.sym);
            std::vector<const ValueSymbol*> all;
            collectReads(expr, all);
            for (auto* s : all) {
                if (have.insert(s).second) {
                    Ref r;
                    r.sym = s;
                    // collectReads answers with symbols, not paths, so the
                    // whole object is all this reference can name.
                    r.cover = BitInterval::whole();
                    r.exact = true;
                    refs.push_back(r);
                }
            }
            push(refs, /*isExpr=*/true);
            return;
        }
    }
}

    /// The children of one body and their connection templates. Children are
    /// recorded in traversal order -- the stamping invariant -- with their
    /// scope index and ONE path segment each (array elements carry their
    /// `[i]` in the segment, exactly as the tree spells them).
void TemplateBuilder::buildChildren(Build& b, const InstanceBodySymbol& body) {
    std::unordered_map<const Symbol*, int32_t> childOf;
    std::vector<const Symbol*> childSyms;
    registerChildren(b, body, 0, childOf, childSyms);
    // Connections second, template-wide and in child order (the order is
    // part of the template): an interface binding may name a sibling
    // registered after the binder.
    for (size_t i = 0; i < b.t->children.size(); i++) {
        if (b.t->children[i].kind == TplChild::Module && childSyms[i])
            buildInstanceConns(b, childSyms[i]->as<InstanceSymbol>(),
                               b.t->children[i], childOf);
    }
}

void TemplateBuilder::registerChildren(Build& b, const Scope& scope, int32_t scopeIdx,
                                       std::unordered_map<const Symbol*, int32_t>& childOf,
                                       std::vector<const Symbol*>& childSyms) {
    for (auto& member : scope.members()) {
        switch (member.kind) {
            case SymbolKind::Instance: {
                auto& inst = member.as<InstanceSymbol>();
                auto& cbody = canonicalBodyOf(inst);
                TplChild c;
                c.scope = scopeIdx;
                c.name = leafSegment(inst);
                // The LRM makes an instance name mandatory for a module,
                // so an unnamed one is a fragment of a line that did not
                // survive: veerwolf's `\`TEC_RV_ICG rvclkhdr (.*)` with the
                // macro undefined leaves `rvclkhdr (.*)`, an instantiation
                // of rvclkhdr with no name at all. It still elaborates and
                // still has to be reachable, so it gets a segment of its
                // own rather than its parent's name.
                if (c.name.empty()) {
                    c.name = anonSegment(b, scopeIdx,
                                         cbody.getDefinition().name);
                    stats.anonymous++;
                }
                c.kind = TplChild::Module;
                c.groupKey = groupKey(cbody);
                // Two aliases for the same layout can share analysis while
                // retaining the type name passed at each instantiation.
                if (&cbody != &inst.body &&
                    std::ranges::any_of(cbody.getParameters(), [](const auto* p) {
                        return p->symbol.kind == SymbolKind::TypeParameter;
                    })) {
                    auto actual = parameterPairs(inst.body);
                    if (actual != groups.at(c.groupKey).paramPairs)
                        c.parameterOverrides = std::move(actual);
                }
                c.loc = locator.locate(inst.location);
                childOf.emplace(&inst, int32_t(b.t->children.size()));
                childSyms.push_back(&inst);
                b.t->children.push_back(std::move(c));
                break;
            }
            case SymbolKind::UninstantiatedDef: {
                auto& u = member.as<UninstantiatedDefSymbol>();
                TplChild c;
                c.scope = scopeIdx;
                c.name = leafSegment(u);
                // Legitimately nameless here as well as accidentally: an
                // unnamed UDP instance whose primitive this compilation
                // has no source for arrives as one of these.
                if (c.name.empty()) {
                    c.name = anonSegment(b, scopeIdx, u.definitionName);
                    stats.anonymous++;
                }
                c.kind = TplChild::Unresolved;
                c.defName = std::string(u.definitionName);
                c.loc = locator.locate(u.location);
                stats.unresolved++;
                buildUnresolvedConns(b, u, c);
                childSyms.push_back(nullptr);
                b.t->children.push_back(std::move(c));
                break;
            }
            case SymbolKind::GenerateBlock: {
                auto& block = member.as<GenerateBlockSymbol>();
                if (block.isUninstantiated)
                    break;
                registerChildren(b, block, b.decl->scopeIndexOf(block, scopeIdx),
                                 childOf, childSyms);
                break;
            }
            case SymbolKind::GenerateBlockArray:
                for (auto& entry :
                     member.as<GenerateBlockArraySymbol>().entries) {
                    registerChildren(b, *entry,
                                     b.decl->scopeIndexOf(entry->asSymbol(), scopeIdx),
                                     childOf, childSyms);
                }
                break;
            case SymbolKind::InstanceArray:
                registerChildren(b, member.as<InstanceArraySymbol>(), scopeIdx,
                                 childOf, childSyms);
                break;
            default:
                break;
        }
    }
}

    /// One resolved child's connection templates: the outside of each of its
    /// terminals, as written here in the parent.
void TemplateBuilder::buildInstanceConns(Build& b, const InstanceSymbol& child, TplChild& c,
                                         const std::unordered_map<const Symbol*, int32_t>& childOf) {
    Template& childT = templates.at(c.groupKey);
    // The child's OWN body, not the canonical one the template was built from:
    // getPortConnections() hands back port symbols belonging to this instance,
    // and when slang shares a canonical body those are different objects. The
    // terminal INDICES agree -- same definition, same parameters, same port
    // order -- which is what makes the positional lookup sound.
    TermSlotMap childSlots;
    collectTermSlots(child.body, childSlots);
    EvalContext evalCtx(child);
    const TplLoc instAt = locator.locate(child.location);
    bool inArray = false;
    if (auto* ps = child.getParentScope())
        inArray = ps->asSymbol().kind == SymbolKind::InstanceArray;

    std::unordered_map<int32_t, int64_t> segOrdinal;
    for (auto* conn : child.getPortConnections()) {
        if (!conn)
            continue;
        const Expression* connExpr = conn->getExpression();
        const TplLoc at = connExpr
                              ? locator.locate(connectionRange(conn->port, *connExpr), instAt)
                              : instAt;
        // By symbol, never by name. slang's expandMultiPortConn hands back
        // one PortConnection per MEMBER of a MultiPort, so `.p({hi, lo})`
        // arrives as `hi` and `lo` -- names no terminal answers to; and two
        // unnamed ports share the one synthesized name. A by-name match would
        // miss both and drop the connection without a row.
        auto slotIt = childSlots.find(&conn->port);
        if (slotIt == childSlots.end())
            continue;
        const int32_t termIdx = slotIt->second.term;
        // Where this symbol sits inside the terminal, and how wide it is. For
        // an ordinary port both are the terminal's own; for a MultiPort member
        // they are its window, and the connection's bits are relative to it.
        const uint64_t termLsb = slotIt->second.lsb;
        const int64_t slotWidth = slotIt->second.width;
        auto nextOrdinal = [&]() { return segOrdinal[termIdx]++; };

        if (conn->port.kind == SymbolKind::InterfacePort) {
            auto [ifaceSym, modport] = conn->getIfaceConn();
            // Which segment of one of THIS body's own interface terminals an
            // instance arrived on. slang normalises every port's view of an
            // array to that port's own index order, so the element identity
            // is the whole question -- no index arithmetic, and a port fed
            // by a slice of a wider array lands on the right segment.
            auto ownSegmentOf = [&](const Symbol* elem)
                -> std::pair<int32_t, int32_t> {
                for (auto& member : b.body->members()) {
                    if (member.kind != SymbolKind::InterfacePort)
                        continue;
                    auto ownIt = b.termOf->find(&member);
                    if (ownIt == b.termOf->end())
                        continue;
                    auto [ownIface, ownModport] =
                        member.as<InterfacePortSymbol>().getConnection();
                    if (!ownIface)
                        continue;
                    std::vector<const Symbol*> mine;
                    flattenIfaceBinding(*ownIface, mine);
                    for (size_t j = 0; j < mine.size(); j++) {
                        if (mine[j] == elem)
                            return {ownIt->second.term, int32_t(j)};
                    }
                }
                return {-1, -1};
            };
            // An interface ARRAY port binds one element per segment, the
            // shape a concatenated actual already has on an ordinary port:
            // one terminal, a row per piece, in declaration order. Recorded
            // as a single row it named no instance at all, so every member
            // reference through the port stayed text-only while the same
            // element written in the parent (`.b(arr[k])`) resolved.
            if (ifaceSym && ifaceSym->kind == SymbolKind::InstanceArray) {
                std::vector<const Symbol*> elems;
                flattenIfaceBinding(*ifaceSym, elems);
                for (auto* elem : elems) {
                    TplConn tc;
                    tc.kind = ConnKind::Interface;
                    tc.childTerm = termIdx;
                    tc.ordinal = nextOrdinal();
                    tc.loc = at;
                    if (auto it = childOf.find(elem); it != childOf.end()) {
                        tc.ifaceChild = it->second;
                    }
                    else if (auto [ownTerm, ownSeg] = ownSegmentOf(elem);
                             ownTerm >= 0) {
                        tc.ifaceOwnTerm = ownTerm;
                        tc.ifaceOwnSeg = ownSeg;
                    }
                    else {
                        stats.external++;
                    }
                    c.conns.push_back(std::move(tc));
                }
                continue;
            }
            TplConn tc;
            tc.kind = ConnKind::Interface;
            tc.childTerm = termIdx;
            tc.ordinal = nextOrdinal();
            tc.loc = at;
            if (ifaceSym) {
                if (auto it = childOf.find(ifaceSym); it != childOf.end()) {
                    tc.ifaceChild = it->second;
                }
                else if (auto* through =
                             passedThrough(*b.body, ifaceSym)) {
                    auto ownIt = b.termOf->find(through);
                    if (ownIt != b.termOf->end())
                        tc.ifaceOwnTerm = ownIt->second.term;  // one segment
                }
                else {
                    // A synthesized shape with no per-occurrence object to
                    // point at.
                    stats.external++;
                }
            }
            c.conns.push_back(std::move(tc));
            continue;
        }
        // No MultiPort test: expandMultiPortConn means a connection's port is
        // always a plain Port or an InterfacePort, never the MultiPort itself.
        if (conn->port.kind != SymbolKind::Port)
            continue;

        if (!connExpr) {
            TplConn tc;
            tc.kind = ConnKind::Unconnected;
            tc.childTerm = termIdx;
            tc.ordinal = nextOrdinal();
            tc.loc = at;
            c.conns.push_back(std::move(tc));
            continue;
        }

        std::vector<ConnRef> nets;
        collectConnRefs(*connExpr, evalCtx, nets);
        if (nets.empty()) {
            TplConn tc;
            tc.constantReprId = writer.internConstant(constantText(*connExpr, evalCtx));
            tc.kind = tc.constantReprId ? ConnKind::Constant : ConnKind::Unevaluated;
            tc.childTerm = termIdx;
            tc.ordinal = nextOrdinal();
            tc.termExact = 1;   // the whole formal, trivially
            tc.loc = at;
            c.conns.push_back(std::move(tc));
            continue;
        }
        const uint64_t formalWidth =
            (!inArray && connExpr->type) ? flattenedWidth(*connExpr->type) : 0;
        // The connection expression's type is not always the formal's: an
        // output port narrower than the net it drives arrives as a plain
        // assignment with no conversion node to degrade through, so the
        // walk positions elements against the wrong width and claims a
        // one-to-one mapping across a truncation. The declared terminal
        // width is the authority; when the two disagree, every element's
        // position is unstatable without an explicit conversion.
        const int64_t declaredWidth = slotWidth;
        const bool widthMismatch =
            formalWidth && declaredWidth > 0 &&
            uint64_t(declaredWidth) != formalWidth;
        for (auto& cn : nets) {
            TplConn tc;
            tc.childTerm = termIdx;
            tc.ordinal = nextOrdinal();
            tc.loc = at;
            // The formal window, encoded as ranges are everywhere.
            if (!inArray && !widthMismatch && cn.windowExact && formalWidth) {
                // Shifted into the terminal's own coordinates: a MultiPort
                // member's window starts at its LSB within the terminal, and
                // covering the whole member is not covering the whole terminal.
                const bool wholeSlot =
                    cn.winLo == 0 && cn.winHi + 1 >= formalWidth;
                const bool wholeTerm =
                    wholeSlot && termLsb == 0 &&
                    slotWidth == childT.terms[size_t(termIdx)].width;
                if (!wholeTerm)
                    tc.termR.bits = std::make_pair(cn.winLo + termLsb,
                                                   cn.winHi + termLsb);
                tc.termExact = 1;
            }
            else {
                tc.termExact = 0;
            }
            if (!cn.ref.sym) {
                if (!widthMismatch && (!inArray || exprWidthOf(*connExpr) == uint64_t(slotWidth)))
                    tc.constantReprId = writer.internConstant(cn.constValue);
                tc.kind = tc.constantReprId ? ConnKind::Constant : ConnKind::Unevaluated;
                c.conns.push_back(std::move(tc));
                continue;
            }
            const int32_t netIdx = netOfRef(*b.decl, cn.ref);
            if (netIdx < 0) {
                // Tied to something with no name here. The row exists
                // either way; what it is tied to is in hier_ref.
                Ref r = cn.ref;
                // isWrite is false because the direction it would carry is
                // discarded anyway: addHierRef prefers the explicit access,
                // and "connect" is what a port tie is. The flag only feeds the
                // dedup key, where each connection's own expression already
                // separates it. Computing a direction here read as though it
                // reached the row, and it never did.
                const int32_t saved = b.curStmt;
                b.curStmt = -1;
                const int32_t href =
                    addHierRef(b, /*isWrite=*/false, r, at, evalCtx, Access::Connect);
                b.curStmt = saved;
                tc.kind = cn.expression ? ConnKind::ExpressionOperand
                                        : ConnKind::ExternalReference;
                tc.hierRef = href;
                // An external tie has a formal to measure against like
                // any other connection to a resolved child, so it
                // states its mapping by the same rule, so the crossing arc
                // stays traceable bit by bit wherever both windows are exact.
                if (!cn.expression)
                    tc.mappingExact = cn.positional && !inArray &&
                                              !widthMismatch
                                          ? 1
                                          : 0;
                c.conns.push_back(std::move(tc));
                continue;
            }
            tc.parentNet = netIdx;
            tc.kind = cn.expression ? ConnKind::ExpressionOperand
                                    : ConnKind::Signal;
            if (inArray) {
                // An element shares the whole array's connection
                // expression: somewhere in the object, honestly.
                tc.netExact = 0;
            }
            else {
                tc.netR = rangeOf(cn.ref);
                tc.netExact = cn.ref.exact ? 1 : 0;
            }
            tc.mappingExact = tc.kind == ConnKind::ExpressionOperand
                                  ? 0
                                  : (cn.positional && !inArray &&
                                             !widthMismatch
                                         ? 1
                                         : 0);
            c.conns.push_back(std::move(tc));
        }
    }
}

    /// The parent's own interface port that `iface` arrived through, if any.
const InterfacePortSymbol* TemplateBuilder::passedThrough(const InstanceBodySymbol& body,
                                                          const Symbol* iface) {
    if (!iface)
        return nullptr;
    for (auto& member : body.members()) {
        if (member.kind != SymbolKind::InterfacePort)
            continue;
        auto& ip = member.as<InterfacePortSymbol>();
        if (ip.getConnection().first == iface)
            return &ip;
    }
    return nullptr;
}

    /// Terminals and connections of a black box: one terminal per named
    /// connection, direction unknown, so `net_conn` has something to bind
    /// and "connected to a black box" stays distinct from "unconnected".
void TemplateBuilder::buildUnresolvedConns(Build& b, const UninstantiatedDefSymbol& u,
                                           TplChild& c) {
    EvalContext evalCtx(*b.body);
    auto names = u.getPortNames();
    auto conns = u.getPortConnections();
    for (size_t i = 0; i < conns.size(); i++) {
        std::string portName = i < names.size() ? std::string(names[i])
                                                : std::string();
        if (portName.empty())
            portName = "<port" + std::to_string(i) + ">";
        const int32_t termSlot = int32_t(c.unresolvedPorts.size());
        c.unresolvedPorts.push_back(portName);
        const AssertionExpr* raw = conns[i];
        const Expression* expr = nullptr;
        if (raw && raw->kind == AssertionExprKind::Simple)
            expr = &raw->as<SimpleAssertionExpr>().expr;
        // The port's type is unknowable, so slang wraps the actual in an
        // InvalidExpression; the expression as written is its child. An
        // empty `.extra()` stays empty.
        while (expr && expr->kind == ExpressionKind::Invalid)
            expr = expr->as<InvalidExpression>().child;
        if (expr && expr->kind == ExpressionKind::EmptyArgument)
            expr = nullptr;
        const TplLoc at = locator.locate(u.location);
        // A connection that is not a simple expression at all.
        // UninstantiatedDefSymbol hands its connections back as AssertionExpr
        // precisely because the construct may be a sequence -- `.p(a ##1 b)`
        // is legal against an unresolved name -- and only the Simple kind was
        // unwrapped above. Everything else fell through with a null expression
        // and was recorded as `unconnected`: an assertion that the parent
        // wired NOTHING, where it plainly wired something, and the nets it
        // named lost their load through that pin. The leaves are recordable
        // even when the shape is not, so they go in as expression operands --
        // which is what a connection whose expression is not a plain reference
        // already is.
        if (!expr && raw && raw->kind != AssertionExprKind::Simple) {
            std::vector<Ref> seqRefs;
            collectStatementRefs(*raw, seqRefs);
            int64_t seqOrdinal = 0;
            for (auto& r : seqRefs) {
                if (!r.sym)
                    continue;
                TplConn tc;
                tc.kind = ConnKind::ExpressionOperand;
                tc.childTerm = termSlot;
                tc.ordinal = seqOrdinal++;
                tc.loc = at;
                const int32_t netIdx = netOfRef(*b.decl, r);
                if (netIdx < 0) {
                    const int32_t saved = b.curStmt;
                    b.curStmt = -1;
                    tc.hierRef = addHierRef(b, false, r, at, evalCtx, Access::Connect);
                    b.curStmt = saved;
                }
                else {
                    tc.parentNet = netIdx;
                    tc.netR = rangeOf(r);
                    tc.netExact = r.exact ? 1 : 0;
                    tc.mappingExact = 0;
                }
                c.conns.push_back(std::move(tc));
            }
            if (seqOrdinal > 0)
                continue;
        }
        if (!expr) {
            TplConn tc;
            tc.kind = ConnKind::Unconnected;
            tc.childTerm = termSlot;
            tc.loc = at;
            c.conns.push_back(std::move(tc));
            continue;
        }
        std::vector<ConnRef> nets;
        collectConnRefs(*expr, evalCtx, nets);
        if (nets.empty()) {
            TplConn tc;
            tc.constantReprId = writer.internConstant(constantText(*expr, evalCtx));
            tc.kind = tc.constantReprId ? ConnKind::Constant : ConnKind::Unevaluated;
            tc.childTerm = termSlot;
            tc.loc = at;
            c.conns.push_back(std::move(tc));
            continue;
        }
        int64_t ordinal = 0;
        for (auto& cn : nets) {
            TplConn tc;
            tc.childTerm = termSlot;
            tc.ordinal = ordinal++;
            tc.loc = at;
            // No formal knowledge: the terminal side stays NULL.
            if (!cn.ref.sym) {
                tc.constantReprId = writer.internConstant(cn.constValue);
                tc.kind = tc.constantReprId ? ConnKind::Constant : ConnKind::Unevaluated;
                c.conns.push_back(std::move(tc));
                continue;
            }
            const int32_t netIdx = netOfRef(*b.decl, cn.ref);
            if (netIdx < 0) {
                const int32_t saved = b.curStmt;
                b.curStmt = -1;
                const int32_t href = addHierRef(b, false, cn.ref, at,
                                                evalCtx, Access::Connect);
                b.curStmt = saved;
                tc.kind = cn.expression ? ConnKind::ExpressionOperand
                                        : ConnKind::ExternalReference;
                tc.hierRef = href;
                c.conns.push_back(std::move(tc));
                continue;
            }
            tc.parentNet = netIdx;
            tc.kind = cn.expression ? ConnKind::ExpressionOperand
                                    : ConnKind::Signal;
            tc.netR = rangeOf(cn.ref);
            tc.netExact = cn.ref.exact ? 1 : 0;
            tc.mappingExact = tc.kind == ConnKind::ExpressionOperand ? 0 : -1;
            c.conns.push_back(std::move(tc));
        }
    }
}

} // namespace designdb::detail
