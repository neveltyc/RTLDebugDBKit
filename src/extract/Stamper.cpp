// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)
//
// Pass 2. See extract/Stamper.h for the model; the ordering constraints are
// stated at the points that depend on them.

#include "extract/Stamper.h"

#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "slang/ast/Compilation.h"
#include "slang/ast/Scope.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/types/Type.h"
#include "slang/text/SourceManager.h"

#include "extract/Ref.h"
#include "extract/SymbolText.h"
#include "extract/Template.h"
#include "extract/TypeLayout.h"

using namespace slang;
using namespace slang::ast;

namespace designdb::detail {

namespace {

class Stamper {
public:
    Stamper(Compilation& comp, Writer& w, SourceLocator& loc, Stats& s,
            TemplateSet& ts) :
        compilation(comp), writer(w), locator(loc), stats(s),
        templates(ts.byKey), instanceGroup(ts.groupOf),
        moduleCount(ts.moduleCount) {}

    void run() {
        // Pass 2: stamp the elaborated tree.
        for (auto inst : compilation.getRoot().topInstances) {
            const int64_t nodeId = ++nodeCounter;
            const std::string name = escapedSegment(inst->name);
            noteChild(0, name, nodeId);
            stampOccurrence(*inst, instanceGroup[inst], name,
                            nodeId, /*parentNode=*/0, /*parentInst=*/0,
                            /*ordinal=*/rootOrdinal++, TplLoc{},
                            /*ifaceBind=*/{});
        }

        // Packages after the module tree: their nets must exist before
        // hier_ref resolution binds `pkg::x` references to them.
        stampPackages();

        // Hierarchical references last: an absolute path may land in a
        // subtree stamped after the referring occurrence.
        resolveHierRefs();
    }

private:

    // ----------------------------------------------------------- stamping

    /// Everything one stamped occurrence needs to remember.
    struct Bases {
        int64_t net = 0, term = 0, termMap = 0, proc = 0, stmt = 0, target = 0,
                operand = 0, exprRef = 0, procEvent = 0, dep = 0, hierRef = 0,
                callSite = 0, branch = 0, branchLabel = 0, branchRef = 0;
    };

    struct ReplayJob {
        int64_t rowId = 0;
        int64_t instNode = 0;         // the occurrence the reference is in
        const Template* t = nullptr;
        size_t refIdx = 0;
        Bases base;
        // term index -> the instances bound to it, one per segment: an
        // interface array port binds an element per segment, a scalar
        // one and only one.
        std::vector<std::vector<int64_t>> ifaceBind;
    };

    /// A template-local index as a database id: base + index + 1, with the
    /// null index (-1) as SQL's 0-means-NULL.
    static int64_t stampId(int64_t base, int64_t idx) {
        return idx < 0 ? 0 : base + idx + 1;
    }

    /// One queued cross-instance dependency of one occurrence, written once
    /// the occurrence's references resolve.
    struct CrossJob {
        const Template* t = nullptr;
        size_t idx = 0;
        Bases base;
    };

    void stampOccurrence(const InstanceSymbol& instSym, const std::string& key,
                         const std::string& name, int64_t nodeId,
                         int64_t parentNode, int64_t parentInst,
                         int64_t ordinal, const TplLoc& instLoc,
                         std::vector<std::vector<int64_t>> ifaceBind) {
        (void)instSym;
        Template& t = templates[key];

        TreeNodeRow node;
        node.id = nodeId;
        node.parentNodeId = parentNode;
        node.name = name;
        node.nodeKind = word(parentNode == 0 ? NodeKind::Root : NodeKind::Instance);
        node.ordinal = ordinal;
        writer.addTreeNode(node);

        InstRow inst;
        inst.id = nodeId;
        inst.moduleId = t.moduleId;
        inst.parentInstId = parentInst;
        inst.parameterSignature = t.params;
        inst.fileId = instLoc.fileId;
        inst.line = instLoc.line;
        inst.column = instLoc.column;
        writer.addInst(inst);
        for (size_t pi = 0; pi < t.paramPairs.size(); pi++)
            writer.addInstParam({nodeId, int64_t(pi), t.paramPairs[pi].first,
                                 t.paramPairs[pi].second});
        stats.instances++;

        stampBody(t, nodeId, std::move(ifaceBind));
    }

    /// Stamps one occurrence's template rows and recurses into its children.
    /// Every module occurrence passes through here -- a top from run(), a
    /// child from stampChildModule -- which is why the unanalysed count is
    /// taken here and not beside either caller.
    void stampBody(Template& t, int64_t instId, std::vector<std::vector<int64_t>> ifaceBind) {
        stats.stampedBodies++;
        stats.checkerInsts += t.checkerInsts;
        if (!t.analysedBody)
            stats.unanalysedInsts++;
        // Scope nodes: index 0 is the instance itself; the rest are
        // generate levels, parents guaranteed to precede children.
        std::vector<int64_t> scopeNode(t.scopes.size(), instId);
        std::vector<int64_t> siblingOrdinal(t.scopes.size(), 0);
        for (size_t i = 1; i < t.scopes.size(); i++) {
            const int64_t id = ++nodeCounter;
            const int32_t parent = t.scopes[i].parent;
            const int64_t parentId = scopeNode[size_t(parent < 0 ? 0 : parent)];
            TreeNodeRow node;
            node.id = id;
            node.parentNodeId = parentId;
            node.name = t.scopes[i].name;
            node.nodeKind = word(NodeKind::Generate);
            node.ordinal = siblingOrdinal[size_t(parent < 0 ? 0 : parent)]++;
            writer.addTreeNode(node);
            noteChild(parentId, node.name, id);
            scopeNode[i] = id;
        }

        Bases base;
        base.net = netCounter;         netCounter += int64_t(t.nets.size());
        base.term = termCounter;       termCounter += int64_t(t.terms.size());
        base.termMap = termMapCounter;
        termMapCounter += int64_t(t.termMaps.size());
        base.proc = procCounter;       procCounter += int64_t(t.procedures.size());
        base.stmt = stmtCounter;       stmtCounter += int64_t(t.stmts.size());
        base.target = targetCounter;   targetCounter += int64_t(t.targets.size());
        base.operand = operandCounter; operandCounter += int64_t(t.operands.size());
        base.exprRef = exprRefCounter; exprRefCounter += int64_t(t.exprRefs.size());
        base.procEvent = procEventCounter;
        procEventCounter += int64_t(t.procEvents.size());
        // Only the all-local rows take ids from the reserved block; a row
        // with an outward end is deferred to the final pass and numbered
        // there, exactly as when the two lifecycles were two vectors.
        const int64_t inlineDeps = int64_t(std::count_if(
            t.deps.begin(), t.deps.end(),
            [](const TplDep& d) { return !d.deferred(); }));
        base.dep = depCounter;         depCounter += inlineDeps;
        base.hierRef = hierRefCounter; hierRefCounter += int64_t(t.hierRefs.size());
        base.callSite = callSiteCounter;
        callSiteCounter += int64_t(t.callSites.size());
        base.branch = branchCounter; branchCounter += int64_t(t.branches.size());
        base.branchLabel = branchLabelCounter;
        branchLabelCounter += int64_t(t.branchLabels.size());
        base.branchRef = branchRefCounter;
        branchRefCounter += int64_t(t.branchRefs.size());

        // Primitives are tree nodes; their ids come from the node counter.
        std::vector<int64_t> primNode(t.prims.size(), 0);
        for (size_t i = 0; i < t.prims.size(); i++) {
            const int64_t id = ++nodeCounter;
            const int64_t parentId = scopeNode[size_t(t.prims[i].scope)];
            TreeNodeRow node;
            node.id = id;
            node.parentNodeId = parentId;
            node.name = t.prims[i].name;
            node.nodeKind = word(NodeKind::Primitive);
            node.ordinal = siblingOrdinal[size_t(t.prims[i].scope)]++;
            writer.addTreeNode(node);
            noteChild(parentId, node.name, id);
            PrimitiveRow p;
            p.id = id;
            p.instId = instId;
            p.primitiveKind = word(t.prims[i].primKind);
            p.definitionName = t.prims[i].defName;
            p.fileId = t.prims[i].loc.fileId;
            p.line = t.prims[i].loc.line;
            p.column = t.prims[i].loc.column;
            writer.addPrimitive(p);
            primNode[i] = id;
        }

        for (size_t i = 0; i < t.nets.size(); i++) {
            auto& n = t.nets[i];
            NetRow row;
            row.id = base.net + int64_t(i) + 1;
            row.instId = instId;
            row.scopeNodeId = scopeNode[size_t(n.scope)];
            row.name = n.name;
            row.declarationKind = n.declKind;
            row.symbolRole = word(n.role);
            row.dataTypeId = n.dataTypeId;
            row.typeLayoutId = n.typeLayoutId;
            row.width = n.width;
            row.isImplicit = n.isImplicit;
            row.fileId = n.loc.fileId;
            row.line = n.loc.line;
            row.column = n.loc.column;
            writer.addNet(row);
        }
        stats.nets += int64_t(t.nets.size());

        for (size_t i = 0; i < t.terms.size(); i++) {
            auto& tm = t.terms[i];
            TermRow row;
            row.id = base.term + int64_t(i) + 1;
            row.instId = instId;
            row.name = tm.name;
            row.terminalKind = word(tm.kind);
            row.direction = word(tm.direction);
            row.dataTypeId = tm.dataTypeId;
            row.typeLayoutId = tm.typeLayoutId;
            row.width = tm.width;
            row.ordinal = int64_t(i);
            row.modport = tm.modport;
            row.fileId = tm.loc.fileId;
            row.line = tm.loc.line;
            row.column = tm.loc.column;
            writer.addTerm(row);
        }
        stats.terms += int64_t(t.terms.size());

        for (size_t i = 0; i < t.termMaps.size(); i++) {
            auto& m = t.termMaps[i];
            TermMapRow row;
            row.id = base.termMap + int64_t(i) + 1;
            row.termId = base.term + m.term + 1;
            row.ordinal = m.ordinal;
            row.netId = base.net + m.net + 1;
            row.termBits = m.termR.bits;
            row.termExact = m.termR.exact;
            row.netBits = m.netR.bits;
            row.netExact = m.netR.exact;
            row.mappingExact = m.mappingExact;
            writer.addTermMap(row);
        }

        for (size_t i = 0; i < t.procedures.size(); i++) {
            auto& p = t.procedures[i];
            ProcedureRow row;
            row.id = base.proc + int64_t(i) + 1;
            row.instId = instId;
            row.scopeNodeId = scopeNode[size_t(p.scope)];
            row.procedureKind = word(p.kind);
            if (p.sensitivity)
                row.sensitivityKind = word(*p.sensitivity);
            row.ordinal = int64_t(i);
            row.fileId = p.loc.fileId;
            row.line = p.loc.line;
            row.column = p.loc.column;
            writer.addProcedure(row);
        }
        stats.procedures += int64_t(t.procedures.size());

        // Branch levels first, for the same reason call sites come before
        // statements: a stmt row names the level it sits in.
        for (size_t i = 0; i < t.branches.size(); i++) {
            auto& br = t.branches[i];
            BranchRow row;
            row.id = base.branch + int64_t(i) + 1;
            row.instId = instId;
            row.parentBranchId = stampId(base.branch, br.parent);
            row.depth = br.depth;
            row.ordinal = br.ordinal;
            row.branchKind = word(br.kind);
            row.sense = word(br.sense);
            row.caseKind = word(br.caseKind);
            row.checkKind = word(br.check);
            row.staticTaken = br.staticTaken;
            row.iterNetId = stampId(base.net, br.iterNet);
            row.procedureId = stampId(base.proc, br.proc);
            row.callSiteId = stampId(base.callSite, br.callSite);
            row.iterCount = br.iterCount;
            row.iterFirst = br.iterFirst;
            row.iterStep = br.iterStep;
            row.hasProgression = br.hasProgression;
            row.fileId = br.loc.fileId;
            row.line = br.loc.line;
            row.column = br.loc.column;
            row.condLine = br.condition.line;
            row.condCol = br.condition.column;
            row.condEndLine = br.condition.endLine;
            row.condEndCol = br.condition.endCol;
            writer.addBranch(row);
        }
        for (size_t i = 0; i < t.branchLabels.size(); i++) {
            auto& lb = t.branchLabels[i];
            BranchLabelRow row;
            row.id = base.branchLabel + int64_t(i) + 1;
            row.branchId = base.branch + lb.branch + 1;
            row.ordinal = lb.ordinal;
            row.value = lb.value;
            row.hasValue = lb.hasValue;
            writer.addBranchLabel(row);
        }
        for (size_t i = 0; i < t.branchRefs.size(); i++) {
            auto& r = t.branchRefs[i];
            BranchRefRow row;
            row.id = base.branchRef + int64_t(i) + 1;
            row.branchId = base.branch + r.branch + 1;
            row.ordinal = r.ordinal;
            row.netId = base.net + r.net + 1;
            row.bits = r.r.bits;
            row.exact = r.r.exact;
            writer.addBranchRef(row);
        }
        // The gating tree's closure, shifted like everything else: it is a
        // fact about the template's own levels, so it is computed once there
        // and moved here, not recomputed per occurrence.
        for (auto& a : t.branchAncestors) {
            BranchAncestorRow row;
            row.branchId = base.branch + a.branch + 1;
            row.ancestorBranchId = base.branch + a.ancestor + 1;
            row.distance = a.distance;
            writer.addBranchAncestor(row);
        }

        // Call sites first: a stmt row names the site it belongs to, so the
        // site ids must be issued before the statements reference them.
        for (size_t i = 0; i < t.callSites.size(); i++) {
            auto& cs = t.callSites[i];
            CallSiteRow row;
            row.id = base.callSite + int64_t(i) + 1;
            row.instId = instId;
            row.callerStmtId = stampId(base.stmt, cs.callerStmt);
            row.parentCallSiteId =
                stampId(base.callSite, cs.parentCallSite);
            row.subroutineName = cs.subName;
            row.depth = cs.depth;
            row.fileId = cs.loc.fileId;
            row.line = cs.loc.line;
            row.column = cs.loc.column;
            row.enclosingBranchId = stampId(base.branch, cs.enclosingBranch);
            writer.addCallSite(row);
        }
        stats.callSites += int64_t(t.callSites.size());

        for (size_t i = 0; i < t.stmts.size(); i++) {
            auto& s = t.stmts[i];
            StmtRow row;
            row.id = base.stmt + int64_t(i) + 1;
            row.instId = instId;
            row.scopeNodeId = scopeNode[size_t(s.scope)];
            row.procedureId = stampId(base.proc, s.proc);
            row.ordinal = int64_t(i);
            row.sequence = s.sequence;
            row.statementKind = word(s.kind);
            row.construct = s.construct;
            row.assignmentKind = word(s.assignKind);
            row.delay = s.delay;
            row.droppedOperandCount = s.dropped;
            row.callSiteId = stampId(base.callSite, s.callSite);
            row.branchId = stampId(base.branch, s.branch);
            row.fileId = s.loc.fileId;
            row.line = s.loc.line;
            row.column = s.loc.column;
            row.endLine = s.loc.endLine;
            row.endCol = s.loc.endCol;
            writer.addStmt(row);
        }
        stats.stmts += int64_t(t.stmts.size());

        for (size_t i = 0; i < t.targets.size(); i++) {
            auto& r = t.targets[i];
            StmtTargetRow row;
            row.id = base.target + int64_t(i) + 1;
            row.stmtId = base.stmt + r.stmt + 1;
            row.ordinal = r.ordinal;
            row.netId = base.net + r.net + 1;
            row.bits = r.r.bits;
            row.exact = r.r.exact;
            writer.addStmtTarget(row);
        }
        for (size_t i = 0; i < t.operands.size(); i++) {
            auto& r = t.operands[i];
            AssignOperandRow row;
            row.id = base.operand + int64_t(i) + 1;
            row.stmtId = base.stmt + r.stmt + 1;
            row.ordinal = r.ordinal;
            row.netId = base.net + r.net + 1;
            row.bits = r.r.bits;
            row.exact = r.r.exact;
            writer.addAssignOperand(row);
        }
        for (size_t i = 0; i < t.exprRefs.size(); i++) {
            auto& r = t.exprRefs[i];
            ExprRefRow row;
            row.id = base.exprRef + int64_t(i) + 1;
            row.stmtId = base.stmt + r.stmt + 1;
            row.ordinal = r.ordinal;
            row.netId = base.net + r.net + 1;
            row.role = word(r.role);
            row.bits = r.r.bits;
            row.exact = r.r.exact;
            writer.addExprRef(row);
        }
        for (size_t i = 0; i < t.procEvents.size(); i++) {
            auto& e = t.procEvents[i];
            ProcEventRow row;
            row.id = base.procEvent + int64_t(i) + 1;
            row.procedureId = base.proc + e.proc + 1;
            row.stmtId = stampId(base.stmt, e.stmt);
            row.netId = stampId(base.net, e.net);
            row.eventKind = word(e.eventKind);
            row.edgeKind = word(e.edgeKind);
            row.fileId = e.loc.fileId;
            row.line = e.loc.line;
            row.column = e.loc.column;
            writer.addProcEvent(row);
        }
        int64_t inlineIdx = 0;
        for (size_t i = 0; i < t.deps.size(); i++) {
            auto& d = t.deps[i];
            if (d.deferred()) {
                crossJobs.push_back(CrossJob{&t, i, base});
                continue;
            }
            NetDepRow row;
            row.id = base.dep + inlineIdx++ + 1;
            row.sourceNetId = stampId(base.net, d.src.net);
            row.targetNetId = base.net + d.tgt.net + 1;
            row.stmtId = stampId(base.stmt, d.stmt);
            row.assignOperandId = stampId(base.operand, d.operandRef);
            row.stmtTargetId = stampId(base.target, d.targetRef);
            row.exprRefId = stampId(base.exprRef, d.exprRef);
            row.branchId = stampId(base.branch, d.branch);
            row.primitiveId = d.prim < 0 ? 0 : primNode[size_t(d.prim)];
            row.dependencyKind = word(d.kind);
            row.sourceBits = d.srcR.bits;
            row.sourceExact = d.src.net < 0 ? -1 : (d.srcR.exact ? 1 : 0);
            row.targetBits = d.tgtR.bits;
            row.targetExact = d.tgtR.exact;
            row.mappingExact = d.mappingExact;
            row.callSiteId = stampId(base.callSite, d.callSite);
            row.constantReprId = d.constantReprId;
            writer.addNetDep(row);
        }
        stats.deps += inlineIdx;

        // Hierarchical reference rows are written in the final pass, once
        // every subtree they may land in exists; ids are fixed now because
        // net_conn rows below may reference them. The queued cross-instance
        // dependencies follow in the same pass, since their endpoints are
        // those references' resolutions.
        for (size_t i = 0; i < t.hierRefs.size(); i++) {
            ReplayJob job;
            job.rowId = base.hierRef + int64_t(i) + 1;
            job.instNode = instId;
            job.t = &t;
            job.refIdx = i;
            job.base = base;
            job.ifaceBind = ifaceBind;
            replayJobs.push_back(std::move(job));
        }
        stats.hierRefs += int64_t(t.hierRefs.size());

        // For hierarchical-reference replay: which template (and net base)
        // this node stamped, so a resolved path can name a net by id.
        nodeTemplate.emplace(instId, std::make_pair(&t, base.net));

        // Children, unless this occurrence is already one of its own
        // ancestors. Pass 1 cuts the elaborated walk at such an instance, but
        // the cut does not reach the templates it left behind: a body that
        // instantiates itself with identical parameters is a group whose
        // child names its own key, and the template graph therefore holds a
        // cycle that this walk would unroll until the stack ran out -- which
        // is what it did, as a segfault, on `module m; m u(); endmodule`.
        //
        // The rows above are already written, so the occurrence keeps its own
        // nets, terminals and the connections its parent made to them, and
        // only its children are missing. That is the whole of what can be
        // said: the recursion has no depth of its own, and the ~130 levels
        // slang elaborated before it noticed are its instantiation-depth
        // limit, not a fact about the design. One level records that the
        // module re-enters itself and where; a hundred and thirty would only
        // dress up the limit as a hierarchy.
        detail::OnPath guard(onPath, &t);
        if (!guard.entered()) {
            stats.recursiveInstances++;
            return;
        }

        // Children: allocate every child's node id first, so an interface
        // binding to a later sibling has an id to point at.
        std::vector<int64_t> childNode(t.children.size(), 0);
        for (size_t i = 0; i < t.children.size(); i++)
            childNode[i] = ++nodeCounter;

        // Each child's incoming interface bindings -- and, per connection,
        // the bound instance id its row carries. Computed here in the parent
        // where the connections are written.
        std::vector<std::vector<std::vector<int64_t>>> childIfaceBind(
            t.children.size());
        std::vector<std::vector<int64_t>> connIfaceId(t.children.size());
        for (size_t i = 0; i < t.children.size(); i++) {
            auto& c = t.children[i];
            if (c.kind != TplChild::Module)
                continue;
            auto& ct = templates[c.groupKey];
            childIfaceBind[i].assign(ct.terms.size(), {});
            connIfaceId[i].assign(c.conns.size(), 0);
            for (size_t k = 0; k < c.conns.size(); k++) {
                auto& conn = c.conns[k];
                if (conn.kind != ConnKind::Interface || conn.childTerm < 0)
                    continue;
                int64_t bound = 0;
                if (conn.ifaceChild >= 0) {
                    bound = childNode[size_t(conn.ifaceChild)];
                }
                else if (conn.ifaceOwnTerm >= 0 &&
                         size_t(conn.ifaceOwnTerm) < ifaceBind.size()) {
                    // The segment of OUR terminal the connection named,
                    // which is not the child's ordinal: a port fed by a
                    // slice of a wider array binds the same instance at two
                    // different positions.
                    auto& own = ifaceBind[size_t(conn.ifaceOwnTerm)];
                    if (size_t(conn.ifaceOwnSeg) < own.size())
                        bound = own[size_t(conn.ifaceOwnSeg)];
                }
                connIfaceId[i][k] = bound;
                if (size_t(conn.childTerm) < childIfaceBind[i].size()) {
                    auto& slot = childIfaceBind[i][size_t(conn.childTerm)];
                    if (size_t(conn.ordinal) >= slot.size())
                        slot.resize(size_t(conn.ordinal) + 1, 0);
                    slot[size_t(conn.ordinal)] = bound;
                }
            }
        }

        // Stamp the children, then their connections (the rows need the
        // child terminal ids, which exist once the child is stamped).
        for (size_t i = 0; i < t.children.size(); i++) {
            auto& c = t.children[i];
            const int64_t parentId = scopeNode[size_t(c.scope)];
            const int64_t ord = siblingOrdinal[size_t(c.scope)]++;
            noteChild(parentId, c.name, childNode[i]);
            if (c.kind == TplChild::Module) {
                const int64_t termBase = termCounter;  // the child's terms start here
                stampChildModule(c, childNode[i], parentId, instId, ord,
                                 std::move(childIfaceBind[i]));
                stampConns(c, /*childTermBase=*/termBase, base, connIfaceId[i]);
            }
            else {
                stampUnresolved(c, childNode[i], parentId, instId, ord, base);
            }
        }
    }

    void stampChildModule(const TplChild& c, int64_t nodeId, int64_t parentNode,
                          int64_t parentInst, int64_t ordinal,
                          std::vector<std::vector<int64_t>> ifaceBind) {
        Template& ct = templates[c.groupKey];
        TreeNodeRow node;
        node.id = nodeId;
        node.parentNodeId = parentNode;
        node.name = c.name;
        node.nodeKind = word(NodeKind::Instance);
        node.ordinal = ordinal;
        writer.addTreeNode(node);

        InstRow inst;
        inst.id = nodeId;
        inst.moduleId = ct.moduleId;
        inst.parentInstId = parentInst;
        const auto& params = c.parameterOverrides.empty() ? ct.paramPairs : c.parameterOverrides;
        inst.parameterSignature = c.parameterOverrides.empty() ? ct.params : parameterText(params);
        inst.fileId = c.loc.fileId;
        inst.line = c.loc.line;
        inst.column = c.loc.column;
        writer.addInst(inst);
        for (size_t pi = 0; pi < params.size(); pi++)
            writer.addInstParam({nodeId, int64_t(pi), params[pi].first, params[pi].second});
        stats.instances++;

        stampBody(ct, nodeId, std::move(ifaceBind));
    }

    /// The connection rows of one child, in the parent's id space. The
    /// child's terminal ids are its term base plus the template index --
    /// terminals are stamped first in stampBody, so the base recorded before
    /// recursion is exact.
    void stampConns(const TplChild& c, int64_t childTermBase,
                    const Bases& parentBase, const std::vector<int64_t>& ifaceIds) {
        for (size_t k = 0; k < c.conns.size(); k++) {
            auto& conn = c.conns[k];
            // A connection with no terminal has nowhere to hang. The sibling
            // path in stampUnresolved has always guarded this; here it was
            // merely unreachable, because a lookup failure dropped the whole
            // connection before it became a row. Now that the lookup is by
            // symbol and succeeds, the guard has to be real: -1 would resolve
            // to childTermBase, the last id issued BEFORE this child, and name
            // a terminal of a different instance.
            if (conn.childTerm < 0)
                continue;
            NetConnRow row;
            row.id = ++connCounter;
            row.netId = conn.parentNet < 0 ? 0 : parentBase.net + conn.parentNet + 1;
            row.termId = childTermBase + conn.childTerm + 1;
            row.ordinal = conn.ordinal;
            row.connectionKind = word(conn.kind);
            row.netBits = conn.netR.bits;
            row.netExact = conn.netExact;
            row.termBits = conn.termR.bits;
            row.termExact = conn.termExact;
            row.mappingExact = conn.mappingExact;
            if (conn.kind == ConnKind::Interface && k < ifaceIds.size())
                row.interfaceInstId = ifaceIds[k];
            row.hierRefId = conn.hierRef < 0 ? 0
                                             : parentBase.hierRef + conn.hierRef + 1;
            row.fileId = conn.loc.fileId;
            row.line = conn.loc.line;
            row.column = conn.loc.column;
            row.endLine = conn.loc.endLine;
            row.endCol = conn.loc.endCol;
            row.constantReprId = conn.constantReprId;
            writer.addNetConn(row);
            stats.conns++;
        }
    }

    void stampUnresolved(const TplChild& c, int64_t nodeId,
                         int64_t parentNode, int64_t parentInst, int64_t ordinal,
                         const Bases& parentBase) {
        TreeNodeRow node;
        node.id = nodeId;
        node.parentNodeId = parentNode;
        node.name = c.name;
        node.nodeKind = word(NodeKind::Unresolved);
        node.ordinal = ordinal;
        writer.addTreeNode(node);

        InstRow inst;
        inst.id = nodeId;
        inst.parentInstId = parentInst;
        inst.unresolvedDefinition = c.defName;
        inst.fileId = c.loc.fileId;
        inst.line = c.loc.line;
        inst.column = c.loc.column;
        writer.addInst(inst);
        stats.instances++;

        // One terminal per named connection, direction unknown.
        std::vector<int64_t> termIds(c.unresolvedPorts.size(), 0);
        for (size_t i = 0; i < c.unresolvedPorts.size(); i++) {
            TermRow row;
            row.id = ++termCounter;
            row.instId = nodeId;
            row.name = c.unresolvedPorts[i];
            row.terminalKind = word(TermKind::Signal);
            row.ordinal = int64_t(i);
            row.fileId = c.loc.fileId;
            row.line = c.loc.line;
            row.column = c.loc.column;
            writer.addTerm(row);
            termIds[i] = row.id;
        }
        stats.terms += int64_t(c.unresolvedPorts.size());

        for (auto& conn : c.conns) {
            NetConnRow row;
            row.id = ++connCounter;
            row.netId = conn.parentNet < 0 ? 0 : parentBase.net + conn.parentNet + 1;
            row.termId = conn.childTerm >= 0 &&
                                 size_t(conn.childTerm) < termIds.size()
                             ? termIds[size_t(conn.childTerm)]
                             : 0;
            if (row.termId == 0)
                continue;
            row.ordinal = conn.ordinal;
            row.connectionKind = word(conn.kind);
            row.netBits = conn.netR.bits;
            row.netExact = conn.netExact;
            row.termBits = conn.termR.bits;
            row.termExact = conn.termExact;
            row.mappingExact = conn.mappingExact;
            row.hierRefId = conn.hierRef < 0 ? 0
                                             : parentBase.hierRef + conn.hierRef + 1;
            row.fileId = conn.loc.fileId;
            row.line = conn.loc.line;
            row.column = conn.loc.column;
            row.constantReprId = conn.constantReprId;
            writer.addNetConn(row);
            stats.conns++;
        }
    }

    // ------------------------------------------------- hier_ref resolution

    /// Registers a stamped node under its parent for path descent, and
    /// counts the collision when the name is already taken -- a design that
    /// did not fully elaborate can produce two siblings of one name, and a
    /// path lookup in it is then ambiguous. The second node keeps its rows;
    /// only the by-name map keeps the first.
    void noteChild(int64_t parent, const std::string& name, int64_t id) {
        parentOf[id] = parent;
        if (!childByName[parent].emplace(name, id).second)
            stats.duplicatePaths++;
    }

    /// Packages as pseudo-occurrences: each becomes a tree_node/inst above
    /// the roots (node_kind/def_kind 'package'), and its variables become net
    /// rows, so a `pkg::x` reference resolves to a real object instead of
    /// leaving the model as an 'external' driver. No dataflow is walked here
    /// -- a package variable's initializer is not a driver, and its
    /// readers/writers are the modules that reference it, whose cross-refs
    /// resolve onto these nets. Package module ids follow the definition
    /// modules; nodes and nets draw from the same counters as everything else.
    void stampPackages() {
        TypeLayouts layouts(writer);
        int64_t nextModuleId = int64_t(moduleCount);
        const PackageSymbol* stdPkg = &compilation.getStdPackage();
        for (auto* pkg : compilation.getPackages()) {
            if (!pkg || pkg == stdPkg || pkg->name.empty())
                continue;
            const TplLoc at = locator.locate(pkg->location);
            ModuleRow mrow;
            mrow.id = ++nextModuleId;
            mrow.name = std::string(pkg->name);
            mrow.definitionKind = word(DefKind::Package);
            mrow.fileId = at.fileId;
            mrow.line = at.line;
            mrow.column = at.column;
            writer.addModule(mrow);
            stats.modules++;

            const int64_t nodeId = ++nodeCounter;
            TreeNodeRow node;
            node.id = nodeId;
            node.parentNodeId = 0;   // a pseudo-occurrence above the roots
            node.name = escapedSegment(pkg->name);
            node.nodeKind = word(NodeKind::Package);
            node.ordinal = rootOrdinal++;
            writer.addTreeNode(node);

            InstRow inst;
            inst.id = nodeId;
            inst.moduleId = mrow.id;
            inst.parentInstId = 0;
            inst.fileId = at.fileId;
            inst.line = at.line;
            inst.column = at.column;
            writer.addInst(inst);
            stats.instances++;

            PackageInfo info;
            info.nodeId = nodeId;
            for (auto& member : pkg->members()) {
                if (member.kind != SymbolKind::Variable &&
                    member.kind != SymbolKind::Net)
                    continue;
                if (member.name.empty())
                    continue;
                auto& vs = member.as<ValueSymbol>();
                NetRow nrow;
                nrow.id = ++netCounter;
                nrow.instId = nodeId;
                nrow.scopeNodeId = nodeId;
                nrow.name = escapedSegment(vs.name);
                nrow.declarationKind = declarationKindOf(vs);
                nrow.dataTypeId = writer.internDataType(typeOf(vs));
                nrow.typeLayoutId = layouts.intern(vs.getType());
                if (const uint64_t w = bitWidthOf(vs))
                    nrow.width = static_cast<int64_t>(w);
                nrow.isImplicit = vs.kind == SymbolKind::Net &&
                                  vs.as<NetSymbol>().isImplicit;
                const TplLoc nloc = locator.locate(vs.location);
                nrow.fileId = nloc.fileId;
                nrow.line = nloc.line;
                nrow.column = nloc.column;
                writer.addNet(nrow);
                stats.nets++;
                info.netByName.emplace(nrow.name, nrow.id);
            }
            packageByName.emplace(std::string(pkg->name), std::move(info));
        }
    }

    /// Writes every hier_ref row, resolving the ones whose replay lands on a
    /// stamped object -- then materialises the queued cross-instance
    /// dependencies whose endpoints those resolutions are. The tree walk is
    /// by name against childByName; the net by name against the target
    /// group's template index -- both spellings the stamping itself
    /// produced.
    void resolveHierRefs() {
        std::unordered_map<int64_t, int64_t> resolvedNet;  // hier_ref id -> net id
        for (auto& job : replayJobs) {
            const TplHierRef& ref = job.t->hierRefs[job.refIdx];
            HierRefRow row;
            row.id = job.rowId;
            row.instId = job.instNode;
            row.stmtId = stampId(job.base.stmt, ref.stmt);
            row.branchId = stampId(job.base.branch, ref.branch);
            row.path = ref.path;
            row.access = word(ref.access);
            row.bits = ref.r.bits;
            row.exact = ref.r.exact;
            row.fileId = ref.loc.fileId;
            row.line = ref.loc.line;
            row.column = ref.loc.column;

            int64_t node = 0;
            switch (ref.resolve) {
                case TplHierRef::Downward:
                    node = descend(job.instNode, ref.segs);
                    break;
                case TplHierRef::Upward:
                    node = searchUpward(job.instNode, ref.anchor, ref.segs,
                                        ref.netName);
                    break;
                case TplHierRef::Absolute:
                    node = descend(0, ref.segs);
                    break;
                case TplHierRef::ViaIfaceTerm:
                    if (ref.ifaceTerm >= 0 &&
                        size_t(ref.ifaceTerm) < job.ifaceBind.size()) {
                        auto& bound = job.ifaceBind[size_t(ref.ifaceTerm)];
                        if (size_t(ref.ifaceElem) < bound.size() &&
                            bound[size_t(ref.ifaceElem)] != 0)
                            node = descend(bound[size_t(ref.ifaceElem)],
                                           ref.segs);
                    }
                    break;
                case TplHierRef::Package: {
                    // Not a tree descent -- a package is not under a normal
                    // parent, and its path uses `::`. Look it up directly and
                    // resolve the member against its own net map; node stays
                    // 0 so the generic block below is skipped, and the
                    // member has to be there for the row to resolve at all.
                    if (ref.segs.empty())
                        break;
                    auto pit = packageByName.find(ref.segs.front());
                    if (pit == packageByName.end())
                        break;
                    auto nit = pit->second.netByName.find(ref.netName);
                    if (nit == pit->second.netByName.end())
                        break;
                    row.resolvedNetId = nit->second;
                    resolvedNet.emplace(row.id, row.resolvedNetId);
                    break;
                }
                default:
                    break;
            }
            // A route answers with the net it reached or with nothing. The
            // instance is the net's own (`net.inst_id`), so a route that
            // reaches an occurrence of a DIFFERENT module -- whose nets do
            // not include the one wanted -- says nothing rather than naming
            // where it landed without saying what it landed on.
            if (const int64_t net = netAt(node, ref.netName)) {
                row.resolvedNetId = net;
                resolvedNet.emplace(row.id, net);
            }
            writer.addHierRef(row);
        }

        // The cross-instance dependencies. An endpoint is a local net (base
        // plus index) or a reference's resolution. The TARGET must resolve:
        // tgt_net_id is NOT NULL, and guessing a written object would be
        // a wrong fact. The SOURCE may not: a `$unit` item is a real driver
        // this export has no net row for. Keep a NULL source net and the
        // reference on the source end; v_driver reports it as 'external'.
        for (auto& job : crossJobs) {
            const TplDep& d = job.t->deps[job.idx];
            NetDepRow row;
            row.id = 0;   // assigned below once the row is known writable
            if (d.src.net >= 0) {
                row.sourceNetId = job.base.net + d.src.net + 1;
            }
            else if (d.src.href >= 0) {
                row.sourceHierRefId = job.base.hierRef + d.src.href + 1;
                auto it = resolvedNet.find(row.sourceHierRefId);
                if (it != resolvedNet.end())
                    row.sourceNetId = it->second;
            }
            else if (!d.sourceless) {
                continue;
            }
            if (d.tgt.net >= 0) {
                row.targetNetId = job.base.net + d.tgt.net + 1;
            }
            else if (d.tgt.href >= 0) {
                row.targetHierRefId = job.base.hierRef + d.tgt.href + 1;
                auto it = resolvedNet.find(row.targetHierRefId);
                if (it == resolvedNet.end())
                    continue;
                row.targetNetId = it->second;
            }
            else {
                continue;
            }
            row.id = ++depCounter;
            row.stmtId = stampId(job.base.stmt, d.stmt);
            row.assignOperandId =
                stampId(job.base.operand, d.operandRef);
            row.stmtTargetId =
                stampId(job.base.target, d.targetRef);
            row.exprRefId = stampId(job.base.exprRef, d.exprRef);
            row.branchId = stampId(job.base.branch, d.branch);
            row.dependencyKind = word(d.kind);
            row.sourceBits = d.srcR.bits;
            row.sourceExact = d.srcR.exact ? 1 : 0;
            row.targetBits = d.tgtR.bits;
            row.targetExact = d.tgtR.exact;
            row.mappingExact = d.mappingExact;
            row.callSiteId =
                stampId(job.base.callSite, d.callSite);
            row.constantReprId = d.constantReprId;
            writer.addNetDep(row);
            stats.deps++;
        }
    }

    /// The net `name` names inside a stamped occurrence, or 0 when the node
    /// is not one -- a generate level, a primitive -- or holds no such net.
    /// Every route ends here, which is what keeps the two resolved columns
    /// moving together.
    int64_t netAt(int64_t node, const std::string& name) const {
        if (node == 0 || name.empty())
            return 0;
        auto tplIt = nodeTemplate.find(node);
        if (tplIt == nodeTemplate.end())
            return 0;
        auto& index = tplIt->second.first->netIndex;
        auto nIt = index.find(name);
        if (nIt == index.end())
            return 0;
        return tplIt->second.second + nIt->second + 1;
    }

    /// The upward lookup of LRM 23.8, repeated against the stamped tree:
    /// from the occurrence outward, each level is asked for a child named
    /// `anchor` and each instance level for the definition it is an instance
    /// of, and the first level that carries the WHOLE of the rest -- the
    /// segments and the net at the end of them -- answers. Searching rather
    /// than climbing a recorded number of levels is the point: the level that
    /// answers is a fact about the occurrence, and two occurrences of one
    /// body can sit at different depths, under different surroundings, or
    /// under none that answers at all.
    ///
    /// A level whose name matches but whose subtree does not carry the rest
    /// is passed over rather than answered with, which is what the elaborator
    /// does (Lookup.cpp, lookupUpward: a downward walk that finds nothing is
    /// not a failure, it is a reason to keep climbing). Answering with it
    /// would leave an instance and no net.
    int64_t searchUpward(int64_t from, const std::string& anchor,
                         const std::vector<std::string>& segs,
                         const std::string& netName) {
        if (anchor.empty())
            return 0;
        for (int64_t level = from;;) {
            auto pIt = childByName.find(level);
            if (pIt != childByName.end()) {
                auto cIt = pIt->second.find(anchor);
                if (cIt != pIt->second.end()) {
                    const int64_t node = descend(cIt->second, segs);
                    if (netAt(node, netName))
                        return node;
                }
            }
            auto tIt = nodeTemplate.find(level);
            if (tIt != nodeTemplate.end() &&
                tIt->second.first->defName == anchor) {
                const int64_t node = descend(level, segs);
                if (netAt(node, netName))
                    return node;
            }
            if (level == 0)
                return 0;
            auto up = parentOf.find(level);
            level = up == parentOf.end() ? 0 : up->second;
        }
    }

    int64_t descend(int64_t from, const std::vector<std::string>& segs) {
        int64_t node = from;
        for (auto& seg : segs) {
            auto pIt = childByName.find(node);
            if (pIt == childByName.end())
                return 0;
            auto cIt = pIt->second.find(seg);
            if (cIt == pIt->second.end())
                return 0;
            node = cIt->second;
        }
        return node == from && from == 0 ? 0 : node;
    }
    // ------------------------------------------------------------ members

    Compilation& compilation;
    Writer& writer;
    SourceLocator& locator;
    Stats& stats;
    /// Pass 1's output, by reference. Copying it would duplicate every row of
    /// every analyzed body in the design.
    std::map<std::string, Template>& templates;
    std::unordered_map<const InstanceSymbol*, std::string>& instanceGroup;
    /// Module rows pass 1 issued; package pseudo-modules number from here.
    std::size_t moduleCount = 0;

    // Global id counters; every table's ids are dense and process-issued.
    int64_t nodeCounter = 0;
    int64_t netCounter = 0;
    int64_t termCounter = 0;
    int64_t termMapCounter = 0;
    int64_t procCounter = 0;
    int64_t stmtCounter = 0;
    int64_t targetCounter = 0;
    int64_t operandCounter = 0;
    int64_t exprRefCounter = 0;
    int64_t procEventCounter = 0;
    int64_t depCounter = 0;
    int64_t connCounter = 0;
    int64_t hierRefCounter = 0;
    int64_t callSiteCounter = 0;
    int64_t branchCounter = 0;
    int64_t branchLabelCounter = 0;
    int64_t branchRefCounter = 0;
    int64_t rootOrdinal = 0;

    /// The templates on the branch of the tree `stampBody` is currently
    /// inside. A path set, not a visited set: one parent may legitimately
    /// instantiate one module twice, and those are two branches, not a cycle.
    std::unordered_set<const Template*> onPath;

    std::unordered_map<int64_t, std::unordered_map<std::string, int64_t>> childByName;
    /// Every stamped node's parent, for the outward half of an upward
    /// reference's search. The tree rows carry it too, but they are written
    /// out, not kept.
    std::unordered_map<int64_t, int64_t> parentOf;
    std::vector<ReplayJob> replayJobs;
    std::vector<CrossJob> crossJobs;
    /// node id -> (template, net id base) for net-name resolution at replay.
    std::unordered_map<int64_t, std::pair<const Template*, int64_t>> nodeTemplate;
    /// A stamped package pseudo-occurrence: its node id and member->net id.
    /// Kept apart from childByName because a package path uses `::`, not `.`,
    /// and a top instance could legally be named like a package.
    struct PackageInfo {
        int64_t nodeId = 0;
        std::unordered_map<std::string, int64_t> netByName;
    };
    std::unordered_map<std::string, PackageInfo> packageByName;

};

} // namespace

void stampDesign(Compilation& compilation, Writer& writer, SourceLocator& locator,
                 Stats& stats, TemplateSet& templates) {
    Stamper stamper(compilation, writer, locator, stats, templates);
    stamper.run();
}

} // namespace designdb::detail
