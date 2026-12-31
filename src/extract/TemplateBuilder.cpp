// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// Pass 1: reading one analyzed body -- its declarations, terminals, statements
// and dataflow. What the body wires its children to is TemplateBuilder_Conn.cpp.
//
// See extract/TemplateBuilder.h for what this produces and why the grouping
// key is what it is; extract/TemplateBuilderImpl.h for the class.

#include "extract/TemplateBuilderImpl.h"

// Only buildProcedure drives it, so it stays out of the shared header and out
// of TemplateBuilder_Conn.cpp.
#include "extract/StatementWalker.h"
#include "extract/TypeLayout.h"

namespace designdb::detail {

    /// Groups every instance, writes the module rows, then builds each group's
    /// terminals and finally its full template.
TemplateSet TemplateBuilder::run() {
    for (auto inst : compilation.getRoot().topInstances)
        collect(*inst);

    for (auto& [key, group] : groups) {
        if (!analysis.getAnalyzedScope(*group.body))
            stats.unanalysedBodies++;
    }

    // Module rows: one per source definition, not per parameterisation.
    for (auto& [key, group] : groups)
        internModuleRow(group.body->getDefinition());

    // Terminals first, for every group: a parent's connection templates
    // name its children's terminal indices, and a child's group may be
    // built after the parent's otherwise.
    for (auto& [key, group] : groups)
        buildTerms(templates[key], *group.body);
    // Then the full templates.
    for (auto& [key, group] : groups) {
        auto& t = templates[key];
        t.moduleId = moduleIds.at(group.body->getDefinition().getSyntax());
        t.defName = std::string(group.body->getDefinition().name);
        t.params = group.params;
        t.paramPairs = group.paramPairs;
        buildTemplate(t, *group.body);
    }

    // Moved, never copied: `templates` is every row of every analyzed
    // body in the design.
    return TemplateSet{std::move(templates), std::move(instanceGroup),
                       moduleIds.size()};
}

    /// The body to extract a group's dataflow from: one the analysis manager
    /// actually analysed, else the first seen.
void TemplateBuilder::offer(Group& g, const InstanceBodySymbol& body) {
    if (g.body && analysis.getAnalyzedScope(*g.body))
        return;
    if (!g.body || analysis.getAnalyzedScope(body))
        g.body = &body;
}

    /// The key that decides which occurrences share a template: (definition
    /// identity, parameter values). NOT the definition NAME -- two libraries
    /// may define one name (which is why `module` keys on (name, file,
    /// line), not name), and a name+params string would fold their distinct
    /// bodies into one group, then stamp every occurrence of both from
    /// whichever body was analysed. The source location is the definition's
    /// stable identity; a raw pointer would be unique too but would make the
    /// module-id assignment order (a walk over `groups`, sorted by this key)
    /// depend on the address, and the export must be reproducible. Every
    /// component is length-prefixed, so a string parameter whose value holds
    /// a delimiter cannot alias a different split -- the old bare
    /// `name=value` join could.
std::string TemplateBuilder::groupKey(const InstanceBodySymbol& body) {
    auto& def = body.getDefinition();
    Where w = whereOf(def.location, sourceManager);
    std::string key;
    auto add = [&](std::string_view s) {
        key += std::to_string(s.size());
        key += ':';
        key += s;
    };
    add(def.name);
    add(w.file);
    add(std::to_string(w.line));
    add(std::to_string(w.column));
    for (auto& [name, value] : parameterPairs(body)) {
        add(name);
        add(value);
    }
    // Interface bindings and type parameters can change layout without
    // changing the signature. Number analyzed specializations in walk order.
    // On a fatal hierarchy the repeated signature must still cut recursion.
    if (!compilation.hasFatalErrors() &&
        (body.hierarchyOverrideNode ||
         def.getParentScope()->asSymbol().kind == SymbolKind::InstanceBody ||
         hasSpecializedInterface(body) ||
         std::ranges::any_of(body.getParameters(), [](const ParameterSymbolBase* p) {
             return layoutParameter(*p) != nullptr;
         }))) {
        auto it = specializationIds.try_emplace(&body, specializationIds.size()).first;
        add(std::to_string(it->second));
    }
    return key;
}

    /// Groups one instance and descends into its children.
    ///
    /// The descent stops at an instance whose group is already on the branch
    /// above it -- a module instantiating itself with identical parameters.
    /// That is illegal, and slang says so, but it says so having already
    /// elaborated the instance tree it was walking when it noticed: slang
    /// bounds the *depth* at 128 and nothing else. One self-instantiation per
    /// body is therefore 130-odd instances, and two is 2^128 -- an
    /// elaborated tree this walk cannot finish, ever, on a design whose only
    /// fault is one line of illegal RTL. The guard is a path set rather than
    /// a visited set on purpose: a module legitimately instantiated twice by
    /// one parent is two separate branches and must be collected on both,
    /// and only a repeat *on the way down* is the impossible one.
void TemplateBuilder::collect(const InstanceSymbol& inst) {
    auto& body = canonicalBodyOf(inst);
    auto key = groupKey(body);
    auto& g = groups[key];
    if (g.name.empty()) {
        g.name = std::string(body.getDefinition().name);
        g.paramPairs = parameterPairs(body);
        g.params = parameterText(g.paramPairs);
    }
    offer(g, body);
    instanceGroup[&inst] = key;
    if (&body != &inst.body && instanceGroup.contains(body.parentInstance))
        return;

    // The instance itself is grouped either way -- it is a real occurrence
    // and its body is a real template. Only the descent is cut.
    detail::OnPath guard(onPath, key);
    if (!guard.entered())
        return;
    forEachInstance(body, [&](const InstanceSymbol& child) { collect(child); });
}

    /// The port list of one group, as terminal templates. A MultiPort (a
    /// non-ANSI `.p({hi, lo})` formal) is one terminal; its inside is the
    /// term_map segments built later.
/// Where each port symbol of ONE body sits among that body's terminals.
///
/// Recomputed per body rather than stored once, because what a group's bodies
/// share is the port ORDER, not the port symbols: slang gives identical
/// instances a single canonical body, so a child's `conn->port` belongs to that
/// child's own body while its template was built from the canonical one. A
/// stored symbol-keyed map looks right on a design where nothing shares a body
/// and silently drops every connection of every instance on one where something
/// does.
void TemplateBuilder::collectTermSlots(const InstanceBodySymbol& body,
                                       TermSlotMap& out) {
    int32_t termIdx = 0;
    for (auto* portSym : body.getPortList()) {
        if (!portSym)
            continue;
        auto width = [](const Type& ty) { return int64_t(flattenedWidth(ty)); };
        switch (portSym->kind) {
            case SymbolKind::Port:
                out.emplace(portSym,
                            TermSlot{
                                termIdx, 0,
                                width(portSym->as<PortSymbol>().getType())});
                break;
            case SymbolKind::MultiPort: {
                auto& mp = portSym->as<MultiPortSymbol>();
                out.emplace(portSym,
                            TermSlot{termIdx, 0, width(mp.getType())});
                // Members MSB first, as a concatenation is written, so the
                // cursor counts down to each member's LSB -- the same offsets
                // buildTermMaps lays the inside out with, and the same ones
                // slang's expandMultiPortConn accumulates walking the reverse.
                MsbCursor cursor(0, mp.getType().isIntegral()
                                        ? mp.getType().getBitWidth()
                                        : 0);
                for (auto* member : mp.ports) {
                    if (!member)
                        continue;
                    const uint64_t w = member->getType().isIntegral()
                                           ? member->getType().getBitWidth()
                                           : 0;
                    const auto window = w ? cursor.advance(w) : std::nullopt;
                    out.emplace(member,
                                TermSlot{termIdx,
                                                   window ? window->lo
                                                          : cursor.position(),
                                                   w ? int64_t(w) : -1});
                }
                break;
            }
            case SymbolKind::InterfacePort:
                out.emplace(portSym,
                            TermSlot{termIdx, 0, -1});
                break;
            default:
                continue;   // no terminal, so no index consumed
        }
        termIdx++;
    }
}

void TemplateBuilder::buildTerms(Template& t, const InstanceBodySymbol& body) {
    for (auto* portSym : body.getPortList()) {
        if (!portSym)
            continue;
        TplTerm term;
        term.name = std::string(portSym->name);
        term.loc = locator.locate(portSym->location);
        switch (portSym->kind) {
            case SymbolKind::Port: {
                auto& p = portSym->as<PortSymbol>();
                term.kind = TermKind::Signal;
                term.direction = directionOf(p.direction);
                term.dataTypeId = writer.internDataType(p.getType().toString());
                term.typeLayoutId = layouts.intern(p.getType());
                if (const uint64_t w = flattenedWidth(p.getType()))
                    term.width = static_cast<int64_t>(w);
                break;
            }
            case SymbolKind::MultiPort: {
                auto& mp = portSym->as<MultiPortSymbol>();
                term.kind = TermKind::Signal;
                term.direction = directionOf(mp.direction);
                term.dataTypeId = writer.internDataType(mp.getType().toString());
                term.typeLayoutId = layouts.intern(mp.getType());
                if (const uint64_t w = flattenedWidth(mp.getType()))
                    term.width = static_cast<int64_t>(w);
                break;
            }
            case SymbolKind::InterfacePort: {
                auto& ip = portSym->as<InterfacePortSymbol>();
                term.kind = TermKind::Interface;
                std::string text = ip.interfaceDef
                                       ? std::string(ip.interfaceDef->name)
                                       : std::string("interface");
                term.dataTypeId = writer.internDataType(text);
                if (!ip.modport.empty())
                    term.modport = std::string(ip.modport);
                break;
            }
            default:
                continue;
        }
        if (term.name.empty())
            term.name = "<unnamed>";
        t.terms.push_back(std::move(term));
    }
    collectTermSlots(body, termSlots[&t]);
}

int32_t TemplateBuilder::newStmt(Build& b, StmtKind kind, std::string construct,
                                 AssignKind assignKind, int64_t seq, std::string delay,
                                 int64_t dropped, const TplLoc& loc) {
    TplStmt s;
    s.scope = b.curScope;
    s.proc = b.curProc;
    s.sequence = b.curProc < 0 ? -1 : seq;
    s.kind = kind;
    s.construct = std::move(construct);
    s.assignKind = assignKind;
    s.delay = std::move(delay);
    s.dropped = dropped;
    s.callSite = b.curCallSite;
    s.branch = b.curBranch;
    s.loc = loc;
    const int32_t idx = int32_t(b.t->stmts.size());
    b.t->stmts.push_back(std::move(s));
    b.curStmt = idx;
    return idx;
}

int32_t TemplateBuilder::addExprRef(Build& b, int32_t stmt, const Ref& r, RefRole role,
                                    int32_t netIdx) {
    TplExprRef e;
    e.stmt = stmt;
    e.ordinal = b.t->stmts[size_t(stmt)].nextExpr++;
    e.net = netIdx;
    e.role = role;
    e.r = rangeOf(r);
    const int32_t idx = int32_t(b.t->exprRefs.size());
    b.t->exprRefs.push_back(std::move(e));
    return idx;
}

    /// Records one reference that leaves the instance -- and, when slang
    /// resolved it, how to find the target again from any occurrence.
    /// `r` is the reference the dependency uses, which pairing may have
    /// narrowed to the bits one target takes; `asWritten`, when given, is
    /// the reference the source actually spells. The row keeps the latter:
    /// `assign {hi, lo} = u.x;` reads the whole of u.x, and storing the
    /// first pairing's half made the database claim the RTL only ever
    /// named four of its bits. The narrowed ranges live in net_dep, where
    /// they describe a particular dependency rather than the reference.
int32_t TemplateBuilder::addHierRef(Build& b, bool isWrite, const Ref& r,
                                    const TplLoc& at, EvalContext& eval,
                                    std::optional<Access> access,
                                    const Ref* asWritten, int32_t branch) {
    // A condition's reference belongs to its LEVEL, so it is keyed on the
    // level and filed once however many statements that level gates; every
    // other reference belongs to the statement it is written in. The two
    // never share a key: a level's row carries no statement at all.
    const bool ofLevel = branch >= 0;
    auto key = std::make_tuple(r.origin, isWrite, ofLevel ? -1 : b.curStmt,
                               ofLevel ? branch : -1);
    if (auto it = b.hierSeen.find(key); it != b.hierSeen.end())
        return it->second;
    std::string text = canonicalPath(r.origin, [&](const Expression& index) {
        return evaluateConstant(index, eval);
    });
    if (text.empty())
        text = normalizedText(r.origin, sourceManager);
    // The symbol knows its own name, and that is always a usable path.
    //
    // Both spellings above can fail. canonicalPath declines an upward
    // reference, which then falls to normalizedText -- and that recovers
    // text by slicing a source buffer, returning nothing when the
    // reference's ends sit in different buffers, i.e. when any part of the
    // name came from a macro. `q <= `TOP.glob` was therefore dropped where
    // `q <= tb_top.glob` was recorded.
    if (text.empty() && r.sym)
        text = r.sym->getHierarchicalPath();
    // Empty is the only reason to drop one. A $unit-scope object has a bare
    // name -- no '.' or '::' -- and must not be dropped for it: dropping it
    // produces no hier_ref, so the dependency becomes a net_dep with a null
    // source AND a null reference, the exact shape v_driver classifies as a
    // CONSTANT. The database would then say a signal fed by an outward name is
    // tied off, and the gating would go with it, since a control dependency
    // needs one of the two indices to survive.
    if (text.empty()) {
        stats.external++;
        b.hierSeen.emplace(key, -1);
        return -1;
    }
    stats.external++;
    TplHierRef row;
    row.stmt = ofLevel ? -1 : b.curStmt;
    row.branch = branch;
    row.path = std::move(text);
    row.access = access.value_or(isWrite ? Access::Write : Access::Read);
    row.r = rangeOf(asWritten ? *asWritten : r);
    row.loc = at;
    fillResolution(b, row, r);
    const int32_t idx = int32_t(b.t->hierRefs.size());
    if (row.resolvable())
        b.t->hasResolvableRefs = true;
    b.t->hierRefs.push_back(std::move(row));
    b.hierSeen.emplace(key, idx);
    return idx;
}

    /// How to reach the reference's target from an occurrence. Downward
    /// targets replay inside the occurrence's own subtree; absolute ones
    /// replay from the root; a reference through one of this template's own
    /// interface terminals replays from whatever instance the terminal is
    /// bound to in that occurrence; an upward one is searched for above each
    /// occurrence, per fillUpward.
void TemplateBuilder::fillResolution(Build& b, TplHierRef& row, const Ref& r) {
    // The reference expression may be wrapped in selects and
    // conversions; the resolved reference lives on the base value node.
    const HierarchicalValueExpression* hv = hierarchicalRoot(r.origin);

    // A package item -- `pkg::mask`, or a bare `mask` imported from one.
    // slang resolves the `::` at compile time, so this is a NamedValue,
    // not a HierarchicalValue: it is caught here on the symbol's own
    // scope, before the HierarchicalValue gate below. It resolves per
    // occurrence once packages are stamped as pseudo-occurrences; segs[0]
    // carries the package name, netName the member. ($unit compilation-
    // unit items are not stamped yet, so they fall through and stay
    // external -- no worse than before.)
    if (r.sym) {
        if (auto* scope = r.sym->getParentScope()) {
            auto& owner = scope->asSymbol();
            if (owner.kind == SymbolKind::Package && !owner.name.empty() &&
                !r.sym->name.empty()) {
                row.resolve = TplHierRef::Package;
                row.segs = {std::string(owner.name)};
                row.netName = escapedSegment(r.sym->name);
                return;
            }
        }
    }
    // A subroutine declared in an INTERFACE is walked in the caller's
    // template, so the names in its body -- the interface's own variables,
    // and the formals declared beside them -- arrive here as bare
    // NamedValues that netFor cannot place: no hierarchical expression to
    // follow, and no path text saying which interface they belong to. The
    // route is the terminal the interface is bound to, exactly the one
    // `bus.vld` takes; what picks the terminal is the BODY the symbol is
    // declared in, since each interface instance gets its own body and its
    // own copy of the subroutine. Without this the interface's own nets
    // read as undriven while a task plainly wrote them.
    if (!hv && r.sym) {
        if (auto* owner = declaringInstanceBody(*r.sym);
            owner && owner != b.body && b.termOf) {
            const Symbol* only = nullptr;
            int32_t onlyTerm = -1;
            int matches = 0;
            for (auto& [portSym, slot] : *b.termOf) {
                if (!portSym || portSym->kind != SymbolKind::InterfacePort)
                    continue;
                auto [iface, modport] = portSym->as<InterfacePortSymbol>().getConnection();
                if (!iface || iface->kind != SymbolKind::Instance)
                    continue;
                // The occurrence's OWN body, never the canonical one: the
                // subroutine symbol the walk holds belongs to the instance
                // it was reached through, and two instances that share a
                // canonical body still have their own. Comparing canonically
                // matched both ports for one reference and neither for the
                // other.
                if (&iface->as<InstanceSymbol>().body != owner)
                    continue;
                matches++;
                if (!only) {
                    only = iface;
                    onlyTerm = slot.term;
                }
            }
            // Two terminals reaching one interface here says nothing about
            // the next occurrence, which may bind them apart -- and the call
            // does not record which port it went through, so there is no
            // tie-break. `u(.a(i), .b(i))` analysed, `u(.a(i), .b(j))`
            // stamped: the terminal picked here would send the write to j.
            // A NULL is the honest answer, and it keeps the choice off
            // hash-map order.
            if (only && onlyTerm >= 0 && matches == 1) {
                row.resolve = TplHierRef::ViaIfaceTerm;
                row.ifaceTerm = onlyTerm;
                if (!segsFromAncestry(nullptr, only, *r.sym, row))
                    row.resolve = TplHierRef::Failed;
            }
        }
        return;
    }
    if (!hv)
        return;   // nothing hierarchical to walk; NotHierarchical stands
    const Symbol* target = hv->ref.target;
    if (!target || !r.sym) {
        row.resolve = TplHierRef::Failed;
        return;
    }
    // slang's isUpward() is true for two unrelated shapes: a name that
    // climbed OUT of this body (upwardCount > 0), and a name anchored at
    // $root. They replay differently -- the first is searched for above each
    // occurrence, the second descends from the root -- so Absolute is told
    // apart here rather than left unreachable behind isUpward().
    //
    // A top instance heading the path with no climb is a root anchor too:
    // under AllowUseBeforeDeclare slang finds a top-level name among $root's
    // members by plain lookup, so `top.u.x` inside a body below `top`
    // arrives with upwardCount 0 and would otherwise read as downward. The
    // body's own instance matched by its definition name is the one genuine
    // zero-level climb, and stays one.
    const Symbol* head = hv->ref.path.empty() ? nullptr : hv->ref.path.front().symbol.get();
    const bool fromRoot =
        head && (head->kind == SymbolKind::Root ||
                 (hv->ref.upwardCount == 0 && head->kind == SymbolKind::Instance &&
                  head->getParentScope()->asSymbol().kind == SymbolKind::Root &&
                  &head->as<InstanceSymbol>().body != b.body));
    const bool upward = !fromRoot && hv->ref.isUpward();
    // A modport port stands for the net behind it: the reference
    // resolves to that net, not to the modport's own symbol -- whose
    // path carries the modport level (`bus.src.vld`) that the stamped
    // net names do not.
    if (target->kind == SymbolKind::ModportPort) {
        auto& mp = target->as<ModportPortSymbol>();
        const Symbol* inner = mp.internalSymbol;
        // An explicit port (`output .d(data)`) has no internalSymbol; the
        // connection expression says what stands behind it. Only a plain
        // name resolves: through a select or a composition the port's bit
        // geometry is not the net's, and this row's range -- spelled on the
        // port -- replayed onto the net would claim bits the reference
        // does not touch.
        if (!inner) {
            // A plain name resolves; a constant does not. `modport m(input
            // .k(K))` renames a parameter, which has no net row, and taking
            // it as the target resolved the instance while leaving the net
            // NULL -- a half-answer the resolved pair does not allow.
            if (auto* conn = mp.getConnectionExpr();
                conn && conn->kind == ExpressionKind::NamedValue) {
                auto& sym = conn->as<NamedValueExpression>().symbol;
                if (!isConstantSymbol(sym))
                    inner = &sym;
            }
        }
        if (!inner) {
            row.resolve = TplHierRef::Failed;
            return;
        }
        target = inner;
    }
    if (upward) {
        fillUpward(row, *hv, *target);
        return;
    }
    std::string full = target->getHierarchicalPath();
    // The interface-port case: the reference entered through one of this
    // template's own interface terminals.
    if (hv->ref.isViaIfacePort() && !hv->ref.path.empty()) {
        const Symbol* first = hv->ref.path.front().symbol;
        if (first && first->kind == SymbolKind::InterfacePort) {
            auto it = b.termOf->find(first);
            if (it != b.termOf->end()) {
                auto& ip = first->as<InterfacePortSymbol>();
                auto [iface, modport] = ip.getConnection();
                // An interface ARRAY port: the terminal binds an element per
                // segment, so the route needs the element as well. Which one
                // is decided by whose subtree the target sits in, not by the
                // written index -- `bus_arr[k]` in a generate loop spells one
                // thing and lands on a different element each iteration.
                if (iface && iface->kind == SymbolKind::InstanceArray) {
                    std::vector<const Symbol*> elems;
                    flattenIfaceBinding(*iface, elems);
                    for (size_t e = 0; e < elems.size(); e++) {
                        std::string rel;
                        if (!splitBelow(full, elems[e]->getHierarchicalPath(), rel))
                            continue;
                        row.resolve = TplHierRef::ViaIfaceTerm;
                        row.ifaceTerm = it->second.term;
                        row.ifaceElem = int32_t(e);
                        if (!segsFromAncestry(nullptr, elems[e], *target, row))
                            row.resolve = TplHierRef::Failed;
                        return;
                    }
                }
                if (iface) {
                    std::string ifacePrefix = iface->getHierarchicalPath();
                    std::string rel;
                    if (splitBelow(full, ifacePrefix, rel)) {
                        row.resolve = TplHierRef::ViaIfaceTerm;
                        row.ifaceTerm = it->second.term;
                        if (!segsFromAncestry(nullptr, iface, *target, row))
                            row.resolve = TplHierRef::Failed;
                        return;
                    }
                }
            }
        }
        row.resolve = TplHierRef::Failed;
        return;
    }
    // A $root path must not be re-read as a downward one even when it does
    // sit below this body's prefix. The prefix belongs to the ONE body that
    // was analysed; replaying `$root.top.u.x` from each occurrence would
    // answer `top.u.x` for the occurrence that happens to be `top` and
    // `outer.m.u.x` for one instantiated deeper, and only the first is what
    // the source spells.
    std::string rel;
    if (!fromRoot && splitBelow(full, b.decl->bodyPrefix(), rel)) {
        row.resolve = TplHierRef::Downward;
        if (!segsFromAncestry(b.body, nullptr, *target, row))
            row.resolve = TplHierRef::Failed;
        return;
    }
    // getHierarchicalPath() stops at Root (Symbol.cpp:117 walks up only
    // while the parent is neither Root nor CompilationUnit), so `full` is
    // already root-relative and its first segment is a top instance name --
    // which is what Stamper's descend(0, segs) consumes.
    row.resolve = TplHierRef::Absolute;
    if (!segsFromAncestry(nullptr, nullptr, *target, row))
        row.resolve = TplHierRef::Failed;
}

/// The first name component of a written path, or empty when a search cannot
/// key on it: an escaped identifier and a selected component (`u_arr[2].x`
/// seen from above) are spelled one way in the source and another in the
/// tree, so neither spelling is the key.
static std::string firstSegment(const std::string& path) {
    const size_t dot = path.find('.');
    if (dot == 0 || dot == std::string::npos)
        return {};
    std::string first = path.substr(0, dot);
    if (first.find_first_of("\\[:") != std::string::npos)
        return {};
    return first;
}

    /// The replay route for a name that climbed out of the analysed body:
    /// the name it is anchored at, and the segments below that anchor.
    ///
    /// Which level the anchor sits at is deliberately not recorded. LRM 23.8
    /// resolves the first component by searching the enclosing hierarchy for
    /// it, and the level that answers belongs to the occurrence rather than
    /// to the one body that was analysed -- `tb_top.dut.x` may name an
    /// instance two levels above one occurrence, four above the next, and
    /// nothing at all above a third. The stamper repeats the search per
    /// occurrence, which is what makes the answer that occurrence's own
    /// instead of this body's guessed onto it.
void TemplateBuilder::fillUpward(TplHierRef& row, const HierarchicalValueExpression& hv,
                                 const Symbol& target) {
    if (hv.ref.path.empty())
        return;
    auto& head = hv.ref.path.front();
    const Symbol* anchor = head.symbol;
    // Only an instance anchors a route: a generate block is a level
    // segsFromAncestry has no stop for, and a selected head is not the name
    // the search would carry.
    if (anchor->kind != SymbolKind::Instance ||
        !std::get_if<std::string_view>(&head.selector))
        return;
    std::string first = firstSegment(row.path);
    if (first.empty())
        return;
    // The key has to be a name the stamper can recognise the anchor by: the
    // instance's own name, or -- the other half of the upward rule -- the
    // definition name of a module the reference stands inside.
    if (anchor->name != first &&
        anchor->as<InstanceSymbol>().getDefinition().name != first)
        return;
    row.anchor = std::move(first);
    row.resolve = TplHierRef::Upward;
    if (!segsFromAncestry(nullptr, anchor, target, row))
        row.resolve = TplHierRef::Failed;
}

bool TemplateBuilder::splitBelow(const std::string& full, const std::string& prefix,
                                 std::string& rel) {
    if (prefix.empty() || full.size() <= prefix.size())
        return false;
    if (full.compare(0, prefix.size(), prefix) != 0 ||
        full[prefix.size()] != '.')
        return false;
    rel = full.substr(prefix.size() + 1);
    return true;
}

    /// Fills the replay route to `target`: the tree segments from the stop
    /// level down to the target's instance, and the scope-relative net name
    /// inside it. Stops at `stopBody` (the analysed body: a Downward route),
    /// at `stopInst` (the instance an interface terminal is bound to), or at
    /// the design root when both are null (an Absolute route).
    ///
    /// The segments come from the target's own ancestry through the same
    /// producers that named the tree -- leafSegment per instance level,
    /// generateSegment per generate level, an array element fused with its
    /// array's name as DeclIndex spells its scope -- because a segment the
    /// stamper cannot find by name is a route to nowhere. Splitting slang's
    /// hierarchical path instead agrees with the tree only where the two
    /// spellings coincide, which an escaped identifier holding a dot and an
    /// unnamed instance both break. The net name IS the slang-path suffix
    /// below the owner, matching how net rows are named (relativePath).
    ///
    /// False means no route: the ancestry never met the stop level, or a
    /// level on the way has no name of its own (a nameless instantiation's
    /// tree segment is synthesised per scope and cannot be respelled here).
bool TemplateBuilder::segsFromAncestry(const InstanceBodySymbol* stopBody,
                                       const Symbol* stopInst,
                                       const Symbol& target, TplHierRef& row) {
    // The nearest enclosing instance of the target decides where the
    // tree walk ends and the net name begins.
    const Scope* s = target.getParentScope();
    const InstanceBodySymbol* owner = nullptr;
    while (s) {
        auto& sym = s->asSymbol();
        if (sym.kind == SymbolKind::InstanceBody) {
            owner = &sym.as<InstanceBodySymbol>();
            break;
        }
        s = sym.getParentScope();
    }
    if (!owner)
        return false;
    std::string netRel;
    if (!splitBelow(target.getHierarchicalPath(), owner->getHierarchicalPath(),
                    netRel))
        return false;

    std::vector<std::string> segs;   // collected leaf to root, then reversed
    const InstanceBodySymbol* body = owner;
    bool reachedRoot = false;
    while (!reachedRoot) {
        if (stopBody && body == stopBody)
            break;
        const InstanceSymbol* inst = body->parentInstance;
        if (!inst) {
            // A body with no instance above it. An Absolute route ends
            // here; any other stop level was never met.
            if (stopBody || stopInst)
                return false;
            break;
        }
        if (stopInst && static_cast<const Symbol*>(inst) == stopInst)
            break;
        std::string seg = leafSegment(*inst);
        if (seg.empty())
            return false;
        segs.push_back(std::move(seg));
        // The generate levels holding this instance inside its parent body,
        // innermost first. An array element and its array are one tree
        // level, spelled base[k], exactly as DeclIndex names the scope.
        const Scope* up = inst->getParentScope();
        for (;;) {
            if (!up)
                return false;
            auto& sym = up->asSymbol();
            if (sym.kind == SymbolKind::InstanceBody) {
                body = &sym.as<InstanceBodySymbol>();
                break;
            }
            // Above a top instance sits the design root, not a body. That
            // is where an Absolute route finishes -- descend(0, segs)
            // starts at a top instance name -- and where any other stop
            // level has been missed.
            if (sym.kind == SymbolKind::Root ||
                sym.kind == SymbolKind::CompilationUnit) {
                if (stopBody || stopInst)
                    return false;
                reachedRoot = true;
                break;
            }
            if (sym.kind == SymbolKind::GenerateBlock) {
                auto& block = sym.as<GenerateBlockSymbol>();
                std::string level = generateSegment(block);
                const Scope* parent = block.getParentScope();
                if (parent && parent->asSymbol().kind ==
                                  SymbolKind::GenerateBlockArray) {
                    auto& arr =
                        parent->asSymbol().as<GenerateBlockArraySymbol>();
                    level = escapedSegment(arr.name.empty()
                                               ? arr.getExternalName()
                                               : arr.name) + level;
                    up = arr.getParentScope();
                }
                else {
                    up = block.getParentScope();
                }
                segs.push_back(std::move(level));
                continue;
            }
            up = sym.getParentScope();
        }
    }
    row.netName = std::move(netRel);
    row.segs.assign(segs.rbegin(), segs.rend());
    return true;
}

void TemplateBuilder::buildTemplate(Template& t, const InstanceBodySymbol& body) {
    // The index first: its constructor establishes scope 0, and nothing
    // below can name a net or a scope until it exists.
    DeclIndex decl(t, body, body.getHierarchicalPath(), locator, writer, layouts);

    // Checkers are not modelled. A CheckerInstanceSymbol is not an
    // InstanceSymbol, so the walk never reaches one and its whole
    // subtree -- ports, assertions, everything -- is absent. Counting
    // them is what keeps that absence readable.
    forEachOfKind<SymbolKind::CheckerInstance, CheckerInstanceSymbol>(
        body, [&](const CheckerInstanceSymbol&) { t.checkerInsts++; });

    Build b;
    b.t = &t;
    b.termOf = &termSlots[&t];
    b.body = &body;
    b.decl = &decl;

    b.decl->collectDeclarations(body, 0);
    buildTermMaps(b, body);

    // Recorded, not just used: a body with no AnalyzedScope yields no
    // procedure here, and the rows it does produce -- nets, terminals,
    // children -- look exactly like a module that has no always block and
    // no continuous assignment. The stamper counts the occurrences that
    // inherit the gap so the export can say so rather than let a consumer
    // read absence as fact.
    if (auto* scope = analysis.getAnalyzedScope(body)) {
        t.analysedBody = true;
        for (auto& proc : scope->procedures)
            buildProcedure(b, *proc.analyzedSymbol, &proc);
    }
    forEachOfKind<SymbolKind::Net, NetSymbol>(body, [&](const NetSymbol& net) {
        if (net.getInitializer())
            buildProcedure(b, net, nullptr);
    });
    buildNetAliases(b, body);
    // Primitives before children: an anonymous gate and an unnamed
    // instantiation in one scope are siblings drawing from one counter, so
    // the order they draw in is what their names are.
    buildPrimitives(b, body);
    buildChildren(b, body);
    stats.truncatedCalls += b.truncatedCalls;
    t.built = true;
}

    /// The inside of each terminal: which nets it stands for. An ANSI port
    /// maps whole-to-whole onto its internal symbol; a non-ANSI port
    /// expression and a MultiPort produce one segment per element with its
    /// window, through the same machinery the outside uses.
void TemplateBuilder::buildTermMaps(Build& b, const InstanceBodySymbol& body) {
    EvalContext evalCtx(body);
    for (auto* portSym : body.getPortList()) {
        if (!portSym)
            continue;
        auto termIt = b.termOf->find(portSym);
        if (termIt == b.termOf->end())
            continue;
        const int32_t termIdx = termIt->second.term;
        int64_t ordinal = 0;
        auto addSeg = [&](int32_t netIdx, const TplRange& termR,
                         const TplRange& netR, bool mapping) {
            if (netIdx < 0)
                return;
            TplTermMap m;
            m.term = termIdx;
            m.ordinal = ordinal++;
            m.net = netIdx;
            m.termR = termR;
            m.netR = netR;
            m.mappingExact = mapping;
            b.t->termMaps.push_back(std::move(m));
        };
        // The internal expression FIRST, and internalSymbol only as the
        // fallback. The two are not alternatives: slang sets both when the
        // port reference carries a select (`.p(hi[1:0])` gets an
        // Expression::bindSelector into internalExpr and keeps hi as the
        // symbol), so testing the symbol first took a 2-bit formal onto the
        // whole of a 4-bit net and called the mapping exact -- a one-to-one
        // claim across widths that cannot hold.
        auto internalSegs = [&](const Expression& inner, uint64_t base = 0,
                                uint64_t total = 0, bool degraded = false) {
            std::vector<ConnRef> segs;
            collectConnRefs(inner, evalCtx, segs, base, degraded);
            if (!total)
                total = inner.type ? flattenedWidth(*inner.type) : 0;
            for (auto& cn : segs) {
                if (!cn.ref.sym)
                    continue;
                const int32_t netIdx = netOfRef(*b.decl, cn.ref);
                if (netIdx < 0)
                    continue;
                TplRange termR;
                if (cn.windowExact && total &&
                    !(cn.winLo == 0 && cn.winHi + 1 >= total))
                    termR.bits = std::make_pair(cn.winLo, cn.winHi);
                termR.exact = cn.windowExact;
                addSeg(netIdx, termR, rangeOf(cn.ref), cn.positional);
            }
        };
        if (portSym->kind == SymbolKind::Port) {
            auto& p = portSym->as<PortSymbol>();
            if (auto* inner = p.getInternalExpr())
                internalSegs(*inner);
            else if (p.internalSymbol && ValueSymbol::isKind(p.internalSymbol->kind)) {
                const int32_t netIdx =
                    b.decl->netFor(p.internalSymbol->as<ValueSymbol>());
                addSeg(netIdx, TplRange{}, TplRange{}, true);
            }
        }
        else if (portSym->kind == SymbolKind::MultiPort) {
            // Members are declared MSB first, exactly as a concatenation
            // is written; each maps onto its own window.
            auto& mp = portSym->as<MultiPortSymbol>();
            const uint64_t total = mp.getType().isIntegral()
                                       ? mp.getType().getBitWidth()
                                       : 0;
            MsbCursor cursor(0, total);
            for (auto* member : mp.ports) {
                if (!member)
                    continue;
                const uint64_t w = member->getType().isIntegral()
                                       ? member->getType().getBitWidth()
                                       : 0;
                const auto window =
                    (total && w) ? cursor.advance(w) : std::nullopt;
                if (auto* inner = member->getInternalExpr()) {
                    internalSegs(*inner, window ? window->lo : 0, total,
                                 !window);
                    continue;
                }
                if (!member->internalSymbol ||
                    !ValueSymbol::isKind(member->internalSymbol->kind))
                    continue;
                auto& vs = member->internalSymbol->as<ValueSymbol>();
                TplRange termR;
                bool mapping = false;
                if (window) {
                    if (!(window->lo == 0 && w == total))
                        termR.bits = std::make_pair(window->lo, window->hi);
                    termR.exact = true;
                    mapping = true;
                }
                else {
                    termR.exact = false;
                }
                addSeg(b.decl->netFor(vs), termR, TplRange{}, mapping);
            }
        }
        // InterfacePort: no nets behind it, no map rows.
    }
}

// A failed flow analysis leaves the same empty list as a valid initial
// block. Only the None case requires checking the bound body.
struct InvalidProcedure : ASTVisitor<InvalidProcedure, VisitFlags::AllGood | VisitFlags::Bad> {
    bool found = false;
    void handle(const InvalidStatement&) { found = true; }
    void handle(const InvalidExpression&) { found = true; }
    void handle(const InvalidTimingControl&) { found = true; }
    void handle(const VariableDeclStatement& decl) { visitLocalInitializer(decl, *this); }
};

static std::optional<SensitivityKind> sensitivityOf(const AnalyzedProcedure& proc) {
    auto& block = proc.analyzedSymbol->as<ProceduralBlockSymbol>();
    if (block.isFromAssertion)
        return std::nullopt;
    using Kind = SensitivityList::Kind;
    switch (proc.getSensitivityList().kind) {
        case Kind::Implicit: return SensitivityKind::Implicit;
        case Kind::Explicit: return SensitivityKind::Explicit;
        case Kind::Dynamic:  return SensitivityKind::Dynamic;
        case Kind::None:     break;
    }
    if (block.procedureKind == ProceduralBlockKind::AlwaysComb ||
        block.procedureKind == ProceduralBlockKind::AlwaysLatch ||
        (block.procedureKind == ProceduralBlockKind::AlwaysFF && proc.getTimingControls().empty()) ||
        (proc.getInferredClock() && proc.getInferredClock()->bad()))
        return std::nullopt;
    InvalidProcedure invalid;
    block.getBody().visit(invalid);
    if (invalid.found)
        return std::nullopt;
    return SensitivityKind::None;
}

void TemplateBuilder::buildProcedure(Build& b, const Symbol& sym, const AnalyzedProcedure* proc) {
    const bool netInit = sym.kind == SymbolKind::Net;
    const bool isContinuous = netInit || sym.kind == SymbolKind::ContinuousAssign;
    const TplLoc procAt = locator.locate(sym.location);
    EvalContext evalCtx(sym);

    std::string construct;
    if (isContinuous)
        construct = "assign";
    else
        construct = procedureWord(sym);

    int32_t procIdx = -1;
    const TimingControl* timing = nullptr;
    if (!isContinuous) {
        TplProcedure p;
        p.scope = b.decl->scopeForSymbol(sym);
        // A continuous assign gets no procedure row, so the word that
        // distinguishes it never reaches here; every other procedure is
        // classified from the symbol rather than re-read out of the
        // construct word it also produced.
        p.kind = procKindOf(sym);
        p.sensitivity = sensitivityOf(*proc);
        timing = proc->getSensitivityList().timingControl;
        p.loc = procAt;
        procIdx = int32_t(b.t->procedures.size());
        b.t->procedures.push_back(std::move(p));
    }
    b.curProc = procIdx;
    b.curScope = b.decl->scopeForSymbol(sym);
    b.curStmt = -1;

    // Sensitivity rows carry the procedure's location. An event whose
    // expression is not a plain net keeps net NULL and its reads land as
    // expr_ref role='event' on a synthetic event_control statement --
    // one read, one table.
    int32_t sensStmt = -1;
    auto sensReadStmt = [&]() {
        if (sensStmt < 0) {
            sensStmt = newStmt(b, StmtKind::EventControl, "sensitivity",
                               AssignKind::None, -1, std::string(), 0, procAt);
        }
        return sensStmt;
    };
    if (procIdx >= 0) {
        std::vector<std::pair<const Expression*, Edge>> raw;
        std::vector<const Expression*> iffs;
        collectEdgeEvents(timing, raw, &iffs);
        for (auto& [expr, edge] : raw)
            addProcEvent(b, procIdx, -1, expr, edge, EventKind::Sensitivity, procAt,
                         evalCtx, sensReadStmt);
        for (auto* cond : iffs) {
            std::vector<Ref> reads;
            collectRefs(*cond, evalCtx, reads);
            const int32_t s = sensReadStmt();
            for (auto& r : reads)
                recordRead(b, s, r, RefRole::Event, procAt, evalCtx);
        }
        b.curStmt = -1;
    }

    bool reached = false;

    // The walk hands over self-contained nodes and the receiver files them
    // directly. An assignment node owns its targets, so the statement row
    // and its control reads happen once in fileAssignment -- no firstTarget
    // flag, no Build-wide condition vectors. No input-port filter and no
    // null-symbol guard on the way in, because neither could fire: slang
    // builds every driver with DriverFlags::None, and every Ref in a node
    // came from collectRefs or collectSlots, which never emit a null symbol.
    BranchTable branches;
    b.branchBase = int32_t(b.t->branches.size());

    // ---- a statement-level event control (a wait)
    auto onEvent =
        [&](const Expression* e, Edge edge, int64_t seq, SourceRange where) {
            if (procIdx < 0)
                return;
            const TplLoc at = locator.locate(where, procAt);
            const int32_t s = newStmt(b, StmtKind::EventControl, "wait",
                                      AssignKind::None, seq, std::string(), 0,
                                      at);
            addProcEvent(b, procIdx, s, e, edge, EventKind::Wait, at, evalCtx,
                         [&]() { return s; });
        };
    // ---- a statement that reads without writing anything nameable
    auto fileReadLike =
        [&](const std::vector<Ref>& reads,
            const std::vector<Ref>& writes, StmtKind stmtKind, RefRole role,
            bool writesAreReleased, const std::string& construct2,
            int64_t seq, int64_t dropped, SourceRange where) {
            const TplLoc at = locator.locate(where, procAt);
            const int32_t s = newStmt(b, stmtKind, construct2,
                                      AssignKind::None, seq, std::string(),
                                      dropped, at);
            for (auto& r : reads)
                recordRead(b, s, r, role, at, evalCtx);
            // What the task writes. The source is genuinely unknowable
            // -- a file, a plusarg, a format string -- so the row has
            // no source, and v_driver tells it apart from a constant
            // tie-off by the statement it came from.
            for (auto& w : writes) {
                // A system task's write is a write: the procedure that
                // contains one has reached a driver, and counting it as
                // an empty procedure blamed the walk for a construct it
                // now models. A release is the opposite: it names its
                // lvalue and drives nothing, so it gets a target row
                // and deliberately no dependency.
                reached = true;
                if (writesAreReleased)
                    recordReleaseTarget(b, s, w, at, evalCtx);
                else
                    recordSystemWrite(b, s, w, at, evalCtx);
            }
        };

    StatementWalker walker(
        branches,
        [&](Node&& node) {
            std::visit(
                [&](auto&& n) {
                    using T = std::decay_t<decltype(n)>;
                    // Every node but a binding is a statement of its own, so
                    // it carries the gating level its row records; a binding
                    // hangs on the calling statement, which already has one.
                    if constexpr (!std::is_same_v<T, BindNode>)
                        b.curBranch = n.branch < 0 ? -1
                                                   : b.branchBase + n.branch;
                    if constexpr (std::is_same_v<T, AssignmentNode>) {
                        reached = true;
                        fileAssignment(b, n.targets, branches.chain(n.branch),
                                       locator.locate(n.where, procAt),
                                       n.seq, n.blocking, n.dropped,
                                       n.inSubroutine, n.delay, isContinuous,
                                       n.constructWord ? n.constructWord
                                                       : construct,
                                       evalCtx);
                    }
                    else if constexpr (std::is_same_v<T, BindNode>) {
                        reached = true;
                        fileBinding(b, n,
                                    locator.locate(n.where.start(), procAt),
                                    evalCtx);
                    }
                    else if constexpr (std::is_same_v<T, EventNode>) {
                        onEvent(n.expr, n.edge,
                                n.seq, n.where);
                    }
                    else if constexpr (std::is_same_v<T, ReadNode>) {
                        const auto [kind, role] =
                            n.kind == ReadNode::Kind::Assertion
                                ? std::pair{StmtKind::Assertion,
                                            RefRole::Assertion}
                            : n.kind == ReadNode::Kind::Wait
                                ? std::pair{StmtKind::Wait, RefRole::Wait}
                            : n.kind == ReadNode::Kind::Disable
                                ? std::pair{StmtKind::Disable,
                                            RefRole::CallArgument}
                                : std::pair{StmtKind::Call,
                                            RefRole::CallArgument};
                        fileReadLike(n.reads, {}, kind,
                                     role, /*writesAreReleased=*/false,
                                     n.construct, n.seq, n.dropped, n.where);
                    }
                    else if constexpr (std::is_same_v<T, SystemTaskNode>) {
                        fileReadLike(n.reads, n.writes,
                                     StmtKind::SystemTask, RefRole::SystemTask,
                                     /*writesAreReleased=*/false, n.construct,
                                     n.seq, n.dropped, n.where);
                    }
                    else if constexpr (std::is_same_v<T, TriggerNode>) {
                        fileReadLike({}, n.events,
                                     StmtKind::Trigger, RefRole::CallArgument,
                                     /*writesAreReleased=*/false, "trigger",
                                     n.seq, n.dropped, n.where);
                    }
                    else if constexpr (std::is_same_v<T, ReleaseNode>) {
                        fileReadLike({}, n.lvalues,
                                     StmtKind::Release, RefRole::CallArgument,
                                     /*writesAreReleased=*/true,
                                     n.isRelease ? "release" : "deassign",
                                     n.seq, n.dropped, n.where);
                    }
                },
                std::move(node));
        },
        evalCtx);
    walker.sensitivityTiming = timing;
    walker.budget = &b.callBudget;
    walker.truncated = &b.truncatedCalls;
    walker.callSiteSlot = &b.curCallSite;
    walker.stmtSlot = &b.curStmt;
    walker.allocCallSite = [&](const SubroutineSymbol& sub, int64_t depth, bool bindable,
                               BranchId enclosing, SourceLocation where) -> int32_t {
        TplCallSite cs;
        cs.loc = locator.locate(where, procAt);
        cs.enclosingBranch = enclosing < 0 ? -1 : b.branchBase + enclosing;
        // NULL for a call in a control expression (`if (f())`): it has no
        // owning statement, and b.curStmt there is a stale earlier one.
        cs.callerStmt = bindable ? b.curStmt : -1;
        cs.parentCallSite = b.curCallSite; // the enclosing expansion
        cs.subName = std::string(sub.name);
        cs.depth = depth;
        const int32_t idx = int32_t(b.t->callSites.size());
        b.t->callSites.push_back(std::move(cs));
        return idx;
    };
    if (sym.kind == SymbolKind::ContinuousAssign) {
        walker.pendingDelay = delayText(
            sym.as<ContinuousAssignSymbol>().getDelay());
    }

    if (netInit) {
        // A net initializer has no AssignmentExpression. Emit its target
        // before visiting calls so their bindings name the declaration.
        const auto& net = sym.as<NetSymbol>();
        const auto& init = *net.getInitializer();
        Ref dst{&net, BitInterval::whole(), true};
        // The declarator owns the full initializer, including parentheses
        // peeled off the bound expression and excluding any next declarator.
        SourceRange where(sym.location, {});
        if (auto* decl = net.getSyntax(); decl && decl->kind == syntax::SyntaxKind::Declarator)
            where = decl->sourceRange();
        walker.emitAssignmentLike(dst, init, where);
        init.visit(walker);
    }
    else if (sym.kind == SymbolKind::ProceduralBlock)
        sym.as<ProceduralBlockSymbol>().getBody().visit(walker);
    else if (isContinuous)
        sym.as<ContinuousAssignSymbol>().getAssignment().visit(walker);

    // The levels the walk materialised, in the order it made them, so a
    // walk-local id plus branchBase is the template index the rows above
    // already recorded.
    for (size_t i = 0; i < branches.size(); i++) {
        const BranchFrame& f = branches.at(BranchId(i));
        TplBranch row;
        row.parent = f.parent < 0 ? -1 : b.branchBase + f.parent;
        row.depth = f.depth;
        row.ordinal = f.ordinal;
        row.kind = f.kind;
        row.sense = f.sense;
        row.caseKind = f.caseKind;
        row.check = f.check;
        row.staticTaken = f.staticTaken;
        row.iterNet = f.iterVar ? b.decl->netFor(*f.iterVar) : -1;
        row.iterCount = f.iterCount;
        row.iterFirst = f.iterFirst;
        row.iterStep = f.iterStep;
        row.hasProgression = f.hasProgression;
        row.proc = b.curProc;
        row.callSite = f.callSite;
        row.loc = locator.locate(f.where.start(), procAt);
        // A condition in an included file cannot use the branch's file id.
        if (f.condition.start() &&
            sourceManager.getFullyExpandedLoc(f.condition.start()).buffer() ==
                sourceManager.getFullyExpandedLoc(f.where.start()).buffer()) {
            auto cond = locator.locate(f.condition);
            if (cond.fileId == row.loc.fileId && cond.endLine)
                row.condition = cond;
        }
        const int32_t idx = int32_t(b.t->branches.size());
        b.t->branches.push_back(std::move(row));
        // The level's own reads. A level that gated at least one statement
        // already filed its OUTWARD references while that statement was
        // walked -- the dependency's source end needed them -- and
        // addHierRef keys those on the level, so asking again finds the same
        // row rather than making a second. A level that gated nothing has
        // filed nothing, and this is where its condition stops being lost.
        // The level and everything above it, walked once here because the
        // parent chain of this procedure's levels is closed: `row.parent` is
        // always a level this loop has already pushed.
        for (int32_t up = idx, d = 0; up >= 0;
             up = b.t->branches[size_t(up)].parent, d++) {
            b.t->branchAncestors.push_back(TplBranchAncestor{idx, up, d});
        }
        const TplLoc where = locator.locate(f.where.start(), procAt);
        int64_t ordinal = 0;
        for (auto& r : f.refs) {
            if (!r.sym)
                continue;
            const int32_t netIdx = netOfRef(*b.decl, r);
            if (netIdx < 0) {
                addHierRef(b, false, r, where, evalCtx, std::nullopt, nullptr,
                           idx);
                continue;
            }
            TplBranchRef read;
            read.branch = idx;
            read.ordinal = ordinal++;
            read.net = netIdx;
            read.r = rangeOf(r);
            b.t->branchRefs.push_back(std::move(read));
        }
        for (size_t j = 0; j < f.labels.size(); j++) {
            TplBranchLabel label;
            label.branch = idx;
            label.ordinal = int64_t(j);
            label.hasValue = f.labels[j].has_value();
            if (label.hasValue)
                label.value = *f.labels[j];
            b.t->branchLabels.push_back(std::move(label));
        }
    }

    if (!reached && proc && !proc->getDrivers().empty())
        stats.emptyProcedures++;
    b.curProc = -1;
    b.curStmt = -1;
    b.curBranch = -1;
}

    /// The lvalue a release/deassign lets go of: a real stmt_target row
    /// -- or a hier_ref with access='write' for a name outside this
    /// instance -- and deliberately NO dependency. Nothing is driven; the
    /// row answers "where does the force end", never "who drives this".
void TemplateBuilder::recordReleaseTarget(Build& b, int32_t stmt, const Ref& r,
                                          const TplLoc& at, EvalContext& evalCtx) {
    if (!r.sym)
        return;
    const int32_t netIdx = netOfRef(*b.decl, r);
    if (netIdx < 0) {
        const int32_t saved = b.curStmt;
        b.curStmt = stmt;
        addHierRef(b, true, r, at, evalCtx);
        b.curStmt = saved;
        return;
    }
    TplStmtRef tr;
    tr.stmt = stmt;
    tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
    tr.net = netIdx;
    tr.r = rangeOf(r);
    b.t->targets.push_back(std::move(tr));
}

    /// The target of a system task's write: a real stmt_target plus a
    /// source-less dependency, so the argument has a driver and the
    /// procedure is not mistaken for one that wrote nothing. A target
    /// outside this instance is a hier_ref with access='write', as
    /// everywhere else.
void TemplateBuilder::recordSystemWrite(Build& b, int32_t stmt, const Ref& r,
                                        const TplLoc& at, EvalContext& evalCtx) {
    if (!r.sym)
        return;
    const int32_t netIdx = netOfRef(*b.decl, r);
    if (netIdx < 0) {
        // `$readmemh("f.hex", u.mem)` -- the task drives a memory in
        // another instance. Recording only the reference left that
        // memory with no driver at all, so a trace back from whatever
        // reads it stopped dead one step later.
        const int32_t saved = b.curStmt;
        b.curStmt = stmt;
        const int32_t href = addHierRef(b, true, r, at, evalCtx);
        b.curStmt = saved;
        if (href < 0)
            return;
        TplDep d;
        d.kind = DepKind::Data;
        d.sourceless = true;
        d.stmt = stmt;
        d.tgt.href = href;
        d.tgtR = rangeOf(r);
        d.callSite = b.curCallSite;
        b.t->deps.push_back(std::move(d));
        return;
    }
    TplStmtRef tr;
    tr.stmt = stmt;
    // Per statement, like every other target site. This one used the template
    // vector's size, which is a global index leaked into a column the doc
    // defines as "position in a declaration or extraction list".
    tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
    tr.net = netIdx;
    tr.r = rangeOf(r);
    const int32_t targetIdx = int32_t(b.t->targets.size());
    b.t->targets.push_back(std::move(tr));
    TplDep d;
    d.src.net = -1;
    d.tgt.net = netIdx;
    d.stmt = stmt;
    d.targetRef = targetIdx;
    d.kind = DepKind::Data;
    d.tgtR = rangeOf(r);
    d.callSite = b.curCallSite;
    b.t->deps.push_back(std::move(d));
}

    /// One read of a statement, wherever it lands: an expr_ref for a net of
    /// this instance, a hier_ref for anything outside it.
void TemplateBuilder::recordRead(Build& b, int32_t stmt, const Ref& r, RefRole role,
                                 const TplLoc& at, EvalContext& evalCtx) {
    if (!r.sym)
        return;
    const int32_t netIdx = netOfRef(*b.decl, r);
    if (netIdx < 0) {
        const int32_t saved = b.curStmt;
        b.curStmt = stmt;
        addHierRef(b, false, r, at, evalCtx);
        b.curStmt = saved;
        return;
    }
    addExprRef(b, stmt, r, role, netIdx);
}

void TemplateBuilder::addProcEvent(Build& b, int32_t procIdx, int32_t stmtIdx,
                                   const Expression* expr, Edge edge,
                                   EventKind eventKind, const TplLoc& at,
                                   EvalContext& evalCtx,
                                   const std::function<int32_t()>& readStmt) {
    int32_t netIdx = -1;
    if (expr && (expr->kind == ExpressionKind::NamedValue ||
                 expr->kind == ExpressionKind::HierarchicalValue)) {
        auto& vs = expr->as<ValueExpressionBase>().symbol;
        netIdx = b.decl->netFor(vs);
        if (netIdx < 0) {
            Ref r;
            r.sym = &vs;
            r.origin = expr;
            r.cover = BitInterval::whole();
            r.exact = true;
            const int32_t saved = b.curStmt;
            b.curStmt = stmtIdx;
            addHierRef(b, false, r, at, evalCtx);
            b.curStmt = saved;
        }
    }
    else if (expr) {
        // Not a plain reference (`@(posedge clks[2])`): net stays NULL
        // and the reads are expr_ref rows on the owning statement.
        std::vector<Ref> reads;
        collectRefs(*expr, evalCtx, reads);
        const int32_t s = readStmt();
        const RefRole role =
            eventKind == EventKind::Wait ? RefRole::Wait : RefRole::Event;
        for (auto& r : reads)
            recordRead(b, s, r, role, at, evalCtx);
    }
    TplProcEvent e;
    e.proc = procIdx;
    e.stmt = stmtIdx;
    e.net = netIdx;
    e.eventKind = eventKind;
    e.edgeKind = edge;
    e.loc = at;
    b.t->procEvents.push_back(std::move(e));
}

    /// One target of one assignment statement, with its statement row on the
    /// first target, its operand rows, and the dependencies that pair them.
void TemplateBuilder::fileAssignment(Build& b, const std::vector<TargetRecord>& targets,
                                     const std::vector<GateRef>& gate, const TplLoc& at,
                                     int64_t seq, bool blocking, int64_t dropped,
                                     bool inSubroutine, const std::string& delay,
                                     bool isContinuous, const std::string& construct,
                                     EvalContext& evalCtx) {
    if (targets.empty())
        return;
    const bool continuous = isContinuous && !inSubroutine;
    const int32_t stmt = newStmt(b, StmtKind::Assignment, construct,
                                 continuous  ? AssignKind::Continuous
                                 : blocking  ? AssignKind::Blocking
                                             : AssignKind::Nonblocking,
                                 seq, delay, dropped, at);
    // The control reads gate every target of the statement; recorded once,
    // reused by each target's control dependencies. An outward condition is
    // a hier_ref; its dependency onto each target is paired here and
    // materialised when the reference resolves. One record per condition --
    // the three Build-wide vectors this replaces were indexed in lockstep
    // by a per-target callback and cleared as a trio in newStmt.
    struct ControlRec {
        int32_t level = -1;
        int32_t net = -1;
        int32_t href = -1;
        Ref src;
    };
    std::vector<ControlRec> controls;
    for (auto& g : gate) {
        if (!g.ref.sym)
            continue;
        ControlRec c;
        c.src = g.ref;
        c.level = b.branchBase + g.branch;
        c.net = netOfRef(*b.decl, g.ref);
        // One level reading one net over one window gates a target once,
        // however many times the condition spells it: `if (x == 1 || x == 2)`
        // is two reads of x -- two branch_ref rows, which is what the source
        // says -- and one gating. The dependency names the level, not the
        // read, so a second row here would be identical to the first in every
        // column but its id.
        const TplRange window = rangeOf(g.ref);
        bool seen = false;
        for (auto& prev : controls) {
            seen = prev.level == c.level && prev.net == c.net &&
                   rangeOf(prev.src).bits == window.bits &&
                   rangeOf(prev.src).exact == window.exact &&
                   (c.net >= 0 || prev.src.origin == g.ref.origin);
            if (seen)
                break;
        }
        if (seen)
            continue;
        // The read itself belongs to the level and is filed once, with the
        // level's own rows -- a condition is written once and evaluated once
        // however many statements sit under it. What the statement gets is
        // the DEPENDENCY, which is per target and names the level it came
        // from. An outward condition still needs its reference here, because
        // the dependency's source end is that reference: a control row with
        // neither a source net nor a source reference is the shape v_driver
        // reads as a constant.
        if (c.net < 0) {
            c.href = addHierRef(b, false, g.ref,
                                locator.locate(g.where.start(), at), evalCtx,
                                std::nullopt, nullptr, c.level);
        }
        controls.push_back(std::move(c));
    }

    for (auto& rec : targets) {
    const Ref& dst = rec.dst;
    const std::vector<PairedSrc>& pairs = rec.pairs;

    // The target row, or the outward write.
    int32_t targetIdx = -1;
    int32_t tgtHref = -1;
    int32_t dstNet = netOfRef(*b.decl, dst);
    if (dstNet < 0) {
        tgtHref = addHierRef(b, true, dst, at, evalCtx);
    }
    else {
        TplStmtRef tr;
        tr.stmt = stmt;
        tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
        tr.net = dstNet;
        tr.r = rangeOf(dst);
        targetIdx = int32_t(b.t->targets.size());
        b.t->targets.push_back(std::move(tr));
    }
    const bool haveTarget = targetIdx >= 0 || tgtHref >= 0;

    // Operands and data dependencies, paired -- never crossed. An end
    // outside the instance keeps the pairing: the dependency is queued
    // against the hier_ref and becomes a real cross-instance row once
    // the reference resolves. Unresolvable stays a hier_ref alone --
    // the honest record, never a fabricated edge.
    bool anySource = false;
    for (auto& p : pairs) {
        if (!p.src.sym)
            continue;
        const int32_t srcNet = netOfRef(*b.decl, p.src);
        int32_t operandIdx = -1;
        int32_t srcHref = -1;
        if (srcNet >= 0) {
            TplStmtRef orow;
            orow.stmt = stmt;
            orow.ordinal = b.t->stmts[size_t(stmt)].nextOperand++;
            orow.net = srcNet;
            orow.r = rangeOf(p.src);
            operandIdx = int32_t(b.t->operands.size());
            b.t->operands.push_back(std::move(orow));
        }
        else {
            srcHref = addHierRef(b, false, p.src, at, evalCtx,
                                 std::nullopt, &p.srcAsWritten);
        }
        if (!haveTarget)
            continue;
        anySource = anySource || srcNet >= 0 || srcHref >= 0;
        if (srcNet >= 0 && targetIdx >= 0) {
            TplDep d;
            d.src.net = srcNet;
            d.tgt.net = dstNet;
            d.stmt = stmt;
            d.operandRef = operandIdx;
            d.targetRef = targetIdx;
            d.kind = DepKind::Data;
            d.srcR = rangeOf(p.src);
            // The bits of the target THIS operand reaches, not the
            // whole target: the `stmt_target` row above still spans
            // everything the statement writes.
            d.tgtR = rangeOf(p.tgt);
            d.mappingExact = p.mapExact ? 1 : 0;
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
        else if (srcNet >= 0 || srcHref >= 0) {
            TplDep d;
            d.kind = DepKind::Data;
            d.stmt = stmt;
            d.src.net = srcNet;
            d.src.href = srcHref;
            d.tgt.net = dstNet;
            d.tgt.href = tgtHref;
            d.operandRef = operandIdx;
            d.targetRef = targetIdx;
            d.srcR = rangeOf(p.src);
            d.tgtR = rangeOf(p.tgt);
            d.mappingExact = p.mapExact ? 1 : 0;
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
    }
    // `q <= 8'h0`: nothing at all reaches the target, and the
    // null-source row records the driving statement. A target whose
    // sources are all OUTWARD is not that -- its drivers are the
    // cross-instance rows above, and claiming a constant here was a
    // wrong fact, not a conservative one.
    if (haveTarget && !anySource) {
        if (targetIdx >= 0) {
            TplDep d;
            d.constantReprId = writer.internConstant(rec.constValue);
            d.src.net = -1;
            d.tgt.net = dstNet;
            d.stmt = stmt;
            d.targetRef = targetIdx;
            d.kind = DepKind::Data;
            d.tgtR = rangeOf(dst);
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
        else {
            // The target is in another instance: `assign u.x = 8'h5A;`.
            // Gating the constant row on a LOCAL target left every
            // outward constant write with no driver whatsoever, so a
            // trace back from the far net said nothing wrote it.
            TplDep d;
            d.kind = DepKind::Data;
            d.constantReprId = writer.internConstant(rec.constValue);
            d.sourceless = true;
            d.stmt = stmt;
            d.tgt.href = tgtHref;
            d.tgtR = rangeOf(dst);
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
    }
    // Control dependencies: each recorded condition read reaches this
    // target through its branch, whichever side of the boundary either
    // end lives on.
    if (haveTarget) {
        for (auto& c : controls) {
            auto& src = c.src;
            if (c.net < 0 && c.href < 0)
                continue;
            if (c.net >= 0 && targetIdx >= 0) {
                TplDep d;
                d.src.net = c.net;
                d.tgt.net = dstNet;
                d.stmt = stmt;
                d.branch = c.level;
                d.targetRef = targetIdx;
                d.kind = DepKind::Control;
                d.srcR = rangeOf(src);
                d.tgtR = rangeOf(dst);
                d.mappingExact = 0;
                d.callSite = b.curCallSite;
                b.t->deps.push_back(std::move(d));
            }
            else {
                TplDep d;
                d.kind = DepKind::Control;
                d.stmt = stmt;
                d.src.net = c.net;
                d.src.href = c.href;
                d.tgt.net = dstNet;
                d.tgt.href = tgtHref;
                d.branch = c.level;
                d.targetRef = targetIdx;
                d.srcR = rangeOf(src);
                d.tgtR = rangeOf(dst);
                d.mappingExact = 0;
                d.callSite = b.curCallSite;
                b.t->deps.push_back(std::move(d));
            }
        }
    }
    }
}

    /// One call binding: the actual and the formal coupled by argument
    /// direction. The formal is a subroutine-scope net (`bump.v`); the
    /// body's own statements belong to the calling procedure, and are
    /// walked once per call site so each carries its caller's gating.
void TemplateBuilder::fileBinding(Build& b, const BindNode& n, const TplLoc& at,
                                  EvalContext& evalCtx) {
    const Ref& actual = n.pair.src;      // the actual, narrowed to this window
    const Ref& formalWindow = n.pair.tgt; // the formal's bits it reaches
    const bool reads = n.reads;
    const bool writes = n.writes;
    const int mapExact = n.pair.mapExact ? 1 : 0;
    if (!n.formal)
        return;
    const int32_t stmt = n.bindable ? b.curStmt : -1;
    const int32_t formalNet = b.decl->netFor(*n.formal);
    if (!actual.sym) {
        if (formalNet < 0)
            return;
        TplDep d;
        d.tgt.net = formalNet;
        d.stmt = stmt;
        const auto width = bitWidthOf(*n.formal);
        d.constantReprId = writer.internConstant(constantText(
            *n.actualOrigin, evalCtx, width ? std::optional(BitRange(0, width - 1)) : std::nullopt,
            !n.formal->getType().isFourState()));
        // A guard has a call site but no statement to own a target.
        if (stmt >= 0) {
            TplStmtRef tr;
            tr.stmt = stmt;
            tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
            tr.net = formalNet;
            tr.r = rangeOf(n.pair.tgt);
            d.targetRef = int32_t(b.t->targets.size());
            b.t->targets.push_back(std::move(tr));
        }
        d.kind = DepKind::Data;
        d.tgtR = rangeOf(n.pair.tgt);
        d.callSite = b.curCallSite;
        b.t->deps.push_back(std::move(d));
        return;
    }
    if (formalNet < 0) {
        // The formal is not a net of THIS body, which is what a subroutine
        // declared in a package, an interface or $unit looks like from here.
        // Dropping the binding took the actual with it -- and the actual is
        // usually a perfectly good local net, so a task that plainly writes
        // its argument left that argument with no driver at all.
        //
        // Only the actual's half is recorded. The formal cannot be: at a
        // call site it is a symbol with no expression of its own, so there
        // is no reference text to file a hier_ref under -- the node carries
        // the two halves apart precisely so nobody resolves the formal
        // against the actual's spelling again.
        const int32_t actualIdx = netOfRef(*b.decl, actual);
        if (actualIdx < 0) {
            // Neither end is a net of this instance -- a package task fed a
            // $unit item. No dependency can be made, but the reference is
            // still what the statement names, and dropping it leaves the
            // statement naming nothing at all.
            const int32_t saved = b.curStmt;
            b.curStmt = stmt;
            addHierRef(b, writes, actual, at, evalCtx);
            b.curStmt = saved;
            return;
        }
        if (reads && stmt >= 0)
            addExprRef(b, stmt, actual, RefRole::CallArgument, actualIdx);
        if (writes) {
            // The target row AND a source-less `procedure` dependency, the
            // shape v_driver documents: "`procedure` with a NULL driver_net_id
            // is a call into a subroutine declared outside this instance, whose
            // formal is no net here". Without the dependency, v_net_attachment
            // and v_stmt_target would say this statement writes the net and
            // v_driver would say nothing does -- a package task that plainly
            // writes its output actual reading as undriven.
            //
            // A call written inside a CONDITION belongs to no statement this
            // schema records, so there is no stmt_target to hang the write
            // on -- stmt_target.stmt_id is NOT NULL, and rightly, since a
            // target is a position within a statement. The dependency still
            // goes out: `if (chk(a, y))` writes y, and without the row the
            // database said nothing did, which is the answer this whole
            // branch exists to stop giving.
            int32_t targetIdx = -1;
            if (stmt >= 0) {
                TplStmtRef tr;
                tr.stmt = stmt;
                tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
                tr.net = actualIdx;
                tr.r = rangeOf(actual);
                targetIdx = int32_t(b.t->targets.size());
                b.t->targets.push_back(std::move(tr));
            }
            TplDep d;
            d.src.net = -1;
            d.tgt.net = actualIdx;
            d.stmt = stmt;
            d.targetRef = targetIdx;
            d.kind = DepKind::Procedure;
            d.tgtR = rangeOf(actual);
            // mappingExact stays NULL: there is no source end to correspond
            // with, and a correspondence beside a driver that does not exist
            // is a claim about nothing.
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
        return;
    }
    const int32_t actualNet = netOfRef(*b.decl, actual);
    if (actualNet < 0) {
        // An outward actual still binds: the dependency pairs here and
        // materialises when the reference resolves.
        const int32_t saved = b.curStmt;
        b.curStmt = stmt;
        const int32_t href = addHierRef(b, writes, actual, at, evalCtx);
        b.curStmt = saved;
        if (href < 0)
            return;
        if (reads) {
            TplDep d;
            d.kind = DepKind::Procedure;
            d.stmt = stmt;
            d.src.href = href;
            d.tgt.net = formalNet;
            d.srcR = rangeOf(actual);
            d.tgtR = rangeOf(formalWindow);
            d.mappingExact = mapExact;
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
        if (writes) {
            TplDep d;
            d.kind = DepKind::Procedure;
            d.stmt = stmt;
            d.src.net = formalNet;
            d.srcR = rangeOf(formalWindow);
            d.tgt.href = href;
            d.tgtR = rangeOf(actual);
            d.mappingExact = mapExact;
            d.callSite = b.curCallSite;
            b.t->deps.push_back(std::move(d));
        }
        return;
    }
    if (reads) {
        int32_t exprIdx = -1;
        if (stmt >= 0)
            exprIdx = addExprRef(b, stmt, actual, RefRole::CallArgument, actualNet);
        TplDep d;
        d.src.net = actualNet;
        d.tgt.net = formalNet;
        d.stmt = stmt;
        d.exprRef = exprIdx;
        d.kind = DepKind::Procedure;
        d.srcR = rangeOf(actual);
        d.tgtR = rangeOf(formalWindow);
        d.mappingExact = mapExact;
        d.callSite = b.curCallSite;
        b.t->deps.push_back(std::move(d));
    }
    if (writes) {
        // The calling statement writes the actual, so it is a target of that
        // statement -- the same row an assignment to it would make. Without
        // it v_driver reports the write and v_stmt_target reports nothing.
        int32_t targetIdx = -1;
        if (stmt >= 0) {
            TplStmtRef tr;
            tr.stmt = stmt;
            tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
            tr.net = actualNet;
            tr.r = rangeOf(actual);
            targetIdx = int32_t(b.t->targets.size());
            b.t->targets.push_back(std::move(tr));
        }
        TplDep d;
        d.src.net = formalNet;
        d.srcR = rangeOf(formalWindow);
        d.tgt.net = actualNet;
        d.stmt = stmt;
        d.targetRef = targetIdx;
        d.kind = DepKind::Procedure;
        d.tgtR = rangeOf(actual);
        d.mappingExact = mapExact;
        d.callSite = b.curCallSite;
        b.t->deps.push_back(std::move(d));
    }
}

    /// `alias a = b;` binds nets into one object.
    ///
    /// It is not an assignment and has no direction: neither side drives
    /// the other, they ARE each other. So every reference is recorded as
    /// both a target and an operand, and every ordered pair gets a
    /// dependency -- which is what makes each side appear as the other's
    /// driver and the other's load. An N-way `alias a = b = c;` is N
    /// references and N*(N-1) dependencies, since the LRM binds all of
    /// them mutually rather than in a chain.
    ///
    /// The kind is its own. Exporting a pair of continuous assignments
    /// would have answered the connectivity questions correctly and made
    /// every multiple-driver query wrong, since an alias contributes no
    /// driver at all.
void TemplateBuilder::buildNetAliases(Build& b, const InstanceBodySymbol& body) {
    EvalContext evalCtx(body);
    b.curProc = -1;
    forEachOfKind<SymbolKind::NetAlias, NetAliasSymbol>(
        body, [&](const NetAliasSymbol& al) {
        auto refs = al.getNetReferences();
        if (refs.size() < 2)
            return;
        const auto* syntax = al.getSyntax();
        const TplLoc at = locator.locate(SourceRange(al.location,
            syntax ? syntax->sourceRange().end() : SourceLocation{}));
        b.curScope = b.decl->scopeForSymbol(al);
        const int32_t stmt = newStmt(b, StmtKind::Alias, "alias",
                                     AssignKind::None, /*seq=*/-1,
                                     std::string(), 0, at);
        if (stmt < 0)
            return;

        // One target and one operand per reference, in written order.
        // `group` is which written side the reference came from. An alias
        // binds the SIDES to each other, so two references of one
        // concatenation are not aliases of each other -- `alias {a, b} = c`
        // makes a and b different bits of c, not copies of one another.
        struct Side { int32_t target = -1; int32_t operand = -1;
                      int32_t net = -1; int32_t group = -1; Ref ref; };
        std::vector<Side> sides;
        // A side that is a concatenation is N references, not one. LRM 10.11
        // allows `alias {a, b} = c;` and getNetReferences hands the
        // concatenation back as a single expression yielding several refs --
        // requiring exactly one dropped the whole side, so a and b were
        // aliased to nothing and the statement carried no dependency at all.
        // Each ref becomes its own side; what is lost is only which bits of
        // the other side it meets, and that shows as a coarse mapping rather
        // than a missing one.
        bool anyMultiRef = false;
        int32_t group = 0;
        for (auto* e : refs) {
            if (!e)
                continue;
            const int32_t thisGroup = group++;
            std::vector<Ref> got;
            collectRefs(*e, evalCtx, got, /*skipSelectors=*/true);
            anyMultiRef = anyMultiRef || got.size() > 1;
            for (auto& one : got) {
            if (!one.sym)
                continue;
            Side sd;
            sd.group = thisGroup;
            sd.ref = one;
            sd.net = netOfRef(*b.decl, sd.ref);
            if (sd.net < 0) {
                // Nothing in this instance to bind; the reference is
                // the record, as everywhere else.
                const int32_t saved = b.curStmt;
                b.curStmt = stmt;
                addHierRef(b, true, sd.ref, at, evalCtx);
                b.curStmt = saved;
                continue;
            }
            sides.push_back(std::move(sd));
            }
        }

        auto pairsWith = [&](size_t i, size_t j) {
            if (i == j || sides[i].group == sides[j].group)
                return false;
            const TplRange srcR = rangeOf(sides[i].ref);
            const TplRange tgtR = rangeOf(sides[j].ref);
            return !(sides[i].net == sides[j].net && srcR.exact && tgtR.exact &&
                     srcR.bits == tgtR.bits);
        };
        for (size_t i = 0; i < sides.size(); i++) {
            bool active = false;
            for (size_t j = 0; j < sides.size() && !active; j++)
                active = pairsWith(i, j);
            if (!active)
                continue;
            TplStmtRef tr;
            tr.stmt = stmt;
            tr.ordinal = b.t->stmts[size_t(stmt)].nextTarget++;
            tr.net = sides[i].net;
            tr.r = rangeOf(sides[i].ref);
            sides[i].target = int32_t(b.t->targets.size());
            b.t->targets.push_back(std::move(tr));

            TplStmtRef orow;
            orow.stmt = stmt;
            orow.ordinal = b.t->stmts[size_t(stmt)].nextOperand++;
            orow.net = sides[i].net;
            orow.r = rangeOf(sides[i].ref);
            sides[i].operand = int32_t(b.t->operands.size());
            b.t->operands.push_back(std::move(orow));
        }

        for (size_t i = 0; i < sides.size(); i++) {
            for (size_t j = 0; j < sides.size(); j++) {
                if (!pairsWith(i, j))
                    continue;
                TplDep d;
                d.src.net = sides[i].net;
                d.tgt.net = sides[j].net;
                d.stmt = stmt;
                d.operandRef = sides[i].operand;
                d.targetRef = sides[j].target;
                d.kind = DepKind::Alias;
                d.srcR = rangeOf(sides[i].ref);
                d.tgtR = rangeOf(sides[j].ref);
                // An alias is bit for bit by definition; it is only
                // coarse if a side could not be narrowed.
                d.mappingExact = (!anyMultiRef && sides[i].ref.exact &&
                                  sides[j].ref.exact)
                                     ? 1
                                     : 0;
                d.callSite = b.curCallSite;
                b.t->deps.push_back(std::move(d));
            }
        }
        b.curStmt = -1;
    });
}

std::string TemplateBuilder::anonSegment(Build& b, int32_t scopeIdx,
                                         std::string_view defName) {
    // A definition name that is not a plain identifier may hold a '.', and a
    // tree node name holding one is a path with two segments -- the very
    // thing an escaped name is written `\name ` to avoid. The name is
    // decoration here: '$' and the counter are what make the segment unique
    // and unspellable, so a dotted definition simply contributes nothing.
    std::string_view label =
        defName.find('.') == std::string_view::npos ? defName : std::string_view();
    return "$" + std::string(label) + "$" +
           std::to_string(b.anonSeq[scopeIdx]++);
}

    /// Gate, switch and UDP instances: a tree node, a primitive row, and one
    /// dependency per LRM (input, output) pairing.
void TemplateBuilder::buildPrimitives(Build& b, const InstanceBodySymbol& body) {
    EvalContext evalCtx(body);
    forEachOfKind<SymbolKind::PrimitiveInstance, PrimitiveInstanceSymbol>(
        body, [&](const PrimitiveInstanceSymbol& prim) {
        auto conns = prim.getPortConnections();
        auto& def = prim.primitiveType;
        TplPrim p;
        p.scope = b.decl->scopeForSymbol(prim);
        // A gate may be written without an instance name -- `buf (y, a);`
        // is legal and usual in cell models. Such a symbol has no name of
        // its own, so its hierarchical path ends at its PARENT, and
        // taking the last segment gave every anonymous gate the name of
        // the instance holding it: four gates in one cell became four
        // siblings called after the cell, and resolving that path
        // segment returned all of them plus the instance itself.
        //
        // Anonymous gates get a synthesised segment instead, counted per
        // scope so siblings differ, and prefixed with '$' so it cannot
        // collide with an identifier the source could have written.
        //
        // Through leafSegment, like every other child: taking `prim.name`
        // raw skipped both of the things that function exists for. An array
        // element's own name is the bare array name, so `buf u[2:1]` gave
        // one scope two nodes called `u` -- and, once the empty-name branch
        // below was reached instead, two called `$buf$n`, which `top.u[1]`
        // cannot find either. And a name needing escaping arrived unescaped,
        // so `buf \my.gate ()` wrote a node name with a dot in it: two path
        // segments where the tree contracts one.
        std::string name = leafSegment(prim);
        if (name.empty())
            name = anonSegment(b, p.scope, def.name);
        p.name = name;
        // slang labels only tran/tranif* as BiDiSwitch; the resistive
        // variants and the whole MOS family register as Fixed like any
        // gate, so prim_kind='switch' silently missed rtran and nmos.
        // The LRM's own switch list (28.7-28.8) decides instead.
        static const std::set<std::string_view> kSwitches = {
            "nmos", "pmos", "rnmos", "rpmos", "cmos", "rcmos",
            "tran", "rtran", "tranif0", "tranif1", "rtranif0", "rtranif1"};
        p.primKind = def.primitiveKind == PrimitiveSymbol::UserDefined
                         ? PrimKind::Udp
                         : kSwitches.count(def.name) ? PrimKind::Switch
                                                     : PrimKind::Gate;
        p.defName = std::string(def.name);
        p.loc = locator.locate(prim.location);
        const int32_t primIdx = int32_t(b.t->prims.size());
        b.t->prims.push_back(std::move(p));
        if (conns.empty())
            return;

        // Terminal directions: the built-in gates are variadic, so the
        // LRM fixes their shape; switches and UDPs declare per-port.
        const size_t n = conns.size();
        auto dirOf = [&](size_t i) {
            switch (def.primitiveKind) {
                case PrimitiveSymbol::NInput:
                    return i == 0 ? PrimitivePortDirection::Out
                                  : PrimitivePortDirection::In;
                case PrimitiveSymbol::NOutput:
                    return i + 1 == n ? PrimitivePortDirection::In
                                      : PrimitivePortDirection::Out;
                default:
                    return i < def.ports.size() ? def.ports[i]->direction
                                                : PrimitivePortDirection::In;
            }
        };

        struct PrimTerm {
            Ref ref;
            size_t terminal;
        };
        b.curStmt = -1;
        std::vector<PrimTerm> reads, writes;
        auto take = [&](size_t i, std::vector<PrimTerm>& into,
                        bool skipSelectors) {
            std::vector<Ref> refs;
            collectRefs(*conns[i], evalCtx, refs, skipSelectors);
            for (auto& r : refs)
                into.push_back(PrimTerm{r, i});
        };
        for (size_t i = 0; i < n; i++) {
            if (!conns[i])
                continue;
            switch (dirOf(i)) {
                case PrimitivePortDirection::In:
                    take(i, reads, /*skipSelectors=*/false);
                    break;
                case PrimitivePortDirection::InOut:
                    take(i, reads, /*skipSelectors=*/true);
                    take(i, writes, /*skipSelectors=*/true);
                    break;
                default:
                    take(i, writes, /*skipSelectors=*/true);
                    break;
            }
        }

        for (auto& dstTerm : writes) {
            const Ref& dst = dstTerm.ref;
            const int32_t dstNet = dst.sym ? netOfRef(*b.decl, dst) : -1;
            if (dstNet < 0) {
                if (dst.sym)
                    addHierRef(b, true, dst, b.t->prims.back().loc, evalCtx);
                for (auto& srcTerm : reads) {
                    if (srcTerm.terminal != dstTerm.terminal && srcTerm.ref.sym)
                        addHierRefIfOutward(b, srcTerm.ref, evalCtx);
                }
                continue;
            }
            bool anyInput = false;
            for (auto& srcTerm : reads) {
                // One terminal does not feed itself: a tran's two ends
                // are both read and driven, and pairing an end with
                // itself would fabricate dataflow out of a single wire.
                if (srcTerm.terminal == dstTerm.terminal)
                    continue;
                const Ref& src = srcTerm.ref;
                const int32_t srcNet = src.sym ? netOfRef(*b.decl, src) : -1;
                if (srcNet < 0) {
                    if (src.sym)
                        addHierRefIfOutward(b, src, evalCtx);
                    continue;
                }
                TplDep d;
                d.src.net = srcNet;
                d.tgt.net = dstNet;
                d.prim = primIdx;
                d.kind = DepKind::Primitive;
                d.srcR = rangeOf(src);
                d.tgtR = rangeOf(dst);
                const bool oneBit =
                    src.exact && dst.exact &&
                    (src.cover.isRange() ? src.cover.bounds().width() == 1
                                         : bitWidthOf(*src.sym) == 1) &&
                    (dst.cover.isRange() ? dst.cover.bounds().width() == 1
                                         : bitWidthOf(*dst.sym) == 1);
                d.mappingExact = oneBit ? 1 : 0;
                d.callSite = b.curCallSite;
                b.t->deps.push_back(std::move(d));
                anyInput = true;
            }
            // pullup(y) has no input terminal; the null-source row names
            // the gate as the driver, as `q <= 8'h0` is named.
            if (!anyInput) {
                TplDep d;
                d.src.net = -1;
                d.tgt.net = dstNet;
                d.prim = primIdx;
                d.kind = DepKind::Primitive;
                d.tgtR = rangeOf(dst);
                d.callSite = b.curCallSite;
                b.t->deps.push_back(std::move(d));
            }
        }
    });
}

void TemplateBuilder::addHierRefIfOutward(Build& b, const Ref& r, EvalContext& evalCtx) {
    std::string rel;
    if (r.sym && !relativePath(*r.sym, b.decl->bodyPrefix(), rel))
        addHierRef(b, false, r, TplLoc{}, evalCtx);
}

void TemplateBuilder::internModuleRow(const DefinitionSymbol& def) {
    // A nested definition has one syntax node and a symbol per enclosing scope.
    if (moduleIds.count(def.getSyntax()))
        return;
    ModuleRow row;
    row.id = int64_t(moduleIds.size()) + 1;
    row.name = std::string(def.name);
    switch (def.definitionKind) {
        case DefinitionKind::Interface:
            row.definitionKind = word(DefKind::Interface);
            break;
        case DefinitionKind::Program:
            row.definitionKind = word(DefKind::Program);
            break;
        default:
            row.definitionKind = word(DefKind::Module);
            break;
    }
    const TplLoc at = locator.locate(def.location);
    row.fileId = at.fileId;
    row.line = at.line;
    row.column = at.column;
    moduleIds.emplace(def.getSyntax(), row.id);
    writer.addModule(row);
    stats.modules++;
}

// The interface extract/TemplateBuilder.h declares.
TemplateSet buildTemplates(Compilation& compilation, AnalysisManager& analysis,
                           Writer& writer, SourceLocator& locator, Stats& stats) {
    TemplateBuilder builder(compilation, analysis, writer, locator, stats);
    return builder.run();
}

} // namespace designdb::detail
