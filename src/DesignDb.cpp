// Copyright (c) 2026 neveltyc
// released under the BSD 3-Clause License (see LICENSE)

#include "DesignDb.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include <sqlite3.h>

namespace designdb {

namespace {

// The SQL lives in src/sql/, one file per phase, so the schema, derived graph,
// indexes and views do not bury the writer that streams rows: the writer reads
// without scrolling past all of them. Each file holds one raw string
// literal, so the `#include` has to sit OUTSIDE the literal: the preprocessor
// does not run inside R"SQL(...)SQL", and a directive written in there would be
// stored as SQL text and handed to SQLite verbatim.
//
// The design commentary travels with the SQL it describes rather than staying
// here; phase order is the writer's business, and shape is the schema's.
constexpr const char* kSchema =
#include "sql/Schema.inc"
    ;

constexpr const char* kIndexes =
#include "sql/Indexes.inc"
    ;

constexpr const char* kViews =
#include "sql/Views.inc"
    ;

constexpr const char* kMaterialize =
#include "sql/Materialize.inc"
    ;

// Rows per transaction. Committing per row is orders of magnitude slower;
// never committing means the whole export is one transaction whose rollback
// journal grows without bound.
constexpr int64_t kBatch = 20000;

void bindOptText(sqlite3_stmt* s, int i, const std::string& v) {
    if (v.empty())
        sqlite3_bind_null(s, i);
    else
        sqlite3_bind_text(s, i, v.c_str(), static_cast<int>(v.size()),
                          SQLITE_STATIC);
}

void bindOptId(sqlite3_stmt* s, int i, int64_t id) {
    if (id)
        sqlite3_bind_int64(s, i, id);
    else
        sqlite3_bind_null(s, i);
}

/// -1 spells NULL for the tri-state 0/1 columns (a side that does not exist).
void bindTri(sqlite3_stmt* s, int i, int v) {
    if (v < 0)
        sqlite3_bind_null(s, i);
    else
        sqlite3_bind_int(s, i, v ? 1 : 0);
}

/// A location is three columns bound together: no file, no line, no column.
/// Rows that genuinely have no source (the root instance) carry NULLs, not
/// a 0 a consumer would have to know to exclude.
void bindLoc(sqlite3_stmt* s, int i, int64_t fileId, uint32_t line,
             uint32_t column) {
    if (fileId) {
        sqlite3_bind_int64(s, i, fileId);
        sqlite3_bind_int64(s, i + 1, line);
        sqlite3_bind_int64(s, i + 2, column);
    }
    else {
        sqlite3_bind_null(s, i);
        sqlite3_bind_null(s, i + 1);
        sqlite3_bind_null(s, i + 2);
    }
}

/// lo, hi and exact bound as one range with the bool-exact discipline.
void bindRange(sqlite3_stmt* s, int lo,
               const std::optional<std::pair<uint64_t, uint64_t>>& r,
               bool exact) {
    if (!r) {
        sqlite3_bind_null(s, lo);
        sqlite3_bind_null(s, lo + 1);
    }
    else {
        sqlite3_bind_int64(s, lo, static_cast<int64_t>(r->first));
        sqlite3_bind_int64(s, lo + 1, static_cast<int64_t>(r->second));
    }
    sqlite3_bind_int(s, lo + 2, exact ? 1 : 0);
}

/// The tri-state variant: exact < 0 means the whole end does not exist, so
/// all three columns are NULL regardless of what the range says.
void bindRangeTri(sqlite3_stmt* s, int lo,
                  const std::optional<std::pair<uint64_t, uint64_t>>& r,
                  int exact) {
    if (exact < 0) {
        sqlite3_bind_null(s, lo);
        sqlite3_bind_null(s, lo + 1);
        sqlite3_bind_null(s, lo + 2);
        return;
    }
    bindRange(s, lo, r, exact != 0);
}

void bindOptWidth(sqlite3_stmt* s, int i, int64_t width) {
    if (width >= 0)
        sqlite3_bind_int64(s, i, width);
    else
        sqlite3_bind_null(s, i);
}

} // namespace

Writer::Writer(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
        // sqlite3_open allocates a handle even when it fails, and the
        // destructor does not run for a constructor that throws.
        std::string msg = sqlite3_errmsg(db);
        sqlite3_close(db);
        db = nullptr;
        throw std::runtime_error("cannot create " + path + ": " + msg);
    }
    try {
        // The database is a build artifact: if the process dies it is rebuilt
        // from source, so paying for durability buys nothing and costs a large
        // fraction of the write time.
        //
        // The cache default is 2 MiB, which on a large export meant evicting
        // and re-reading pages continuously while writing, and again while
        // sorting each index. Sorting is also what temp_store decides;
        // leaving it on disk wrote every index's content twice. Together
        // these take about a third off the index build.
        //
        // page_size is deliberately left alone. 16 KiB pages are ~1% faster
        // on a large design and no smaller, while costing 3.6x on a small
        // one -- a minimum-size page is a poor trade for a schema whose
        // usual database has a few thousand rows.
        exec("PRAGMA journal_mode=OFF");
        exec("PRAGMA synchronous=OFF");
        exec("PRAGMA cache_size=-262144");   // 256 MiB, not pages
        exec("PRAGMA temp_store=MEMORY");
        exec("PRAGMA locking_mode=EXCLUSIVE");
        exec(kSchema);

        // Column lists are spelled out so a schema reorder or mid-table
        // insertion surfaces as a prepare error, never a silent transposition
        // of same-typed neighbours the bind indices cannot notice.
        prepare("INSERT INTO module(id, name, def_kind, file_id, line, col)"
                " VALUES(?,?,?,?,?,?)",
                &ins[InsModule]);
        prepare("INSERT INTO tree_node(id, parent_node_id, name, node_kind, ordinal)"
                " VALUES(?,?,?,?,?)",
                &ins[InsTreeNode]);
        prepare("INSERT INTO inst(id, module_id, parent_inst_id, param_signature,"
                " unresolved_def, file_id, line, col)"
                " VALUES(?,?,?,?,?,?,?,?)",
                &ins[InsInst]);
        prepare("INSERT INTO inst_param(inst_id, ordinal, name, value)"
                " VALUES(?,?,?,?)",
                &ins[InsInstParam]);
        prepare("INSERT INTO prim(id, inst_id, prim_kind, def_name, file_id, line, col)"
                " VALUES(?,?,?,?,?,?,?)",
                &ins[InsPrimitive]);
        prepare("INSERT INTO type_layout(id, layout_kind, width, left_index,"
                " right_index, element_width, element_type_layout_id)"
                " VALUES(?,?,?,?,?,?,?)", &ins[InsTypeLayout]);
        prepare("INSERT INTO type_member(type_layout_id, ordinal, name, lo, hi,"
                " data_type_id, member_type_layout_id)"
                " VALUES(?,?,?,?,?,?,?)", &ins[InsTypeMember]);
        prepare("INSERT INTO net(id, inst_id, scope_node_id, name, decl_kind,"
                " data_type_id, width, is_implicit, file_id, line, col, symbol_role, type_layout_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsNet]);
        prepare("INSERT INTO term(id, inst_id, name, term_kind, direction,"
                " data_type_id, width, ordinal, modport, file_id, line, col, type_layout_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsTerm]);
        prepare("INSERT INTO term_map(id, term_id, ordinal, inner_net_id,"
                " term_lo, term_hi, term_exact, inner_lo, inner_hi, inner_exact,"
                " map_exact)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsTermMap]);
        prepare("INSERT INTO net_conn(id, outer_net_id, term_id, ordinal, conn_kind,"
                " outer_lo, outer_hi, outer_exact, term_lo, term_hi, term_exact,"
                " map_exact, outer_intf_inst_id, outer_hier_ref_id, file_id, line, col,"
                " constant_repr_id, end_line, end_col)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsNetConn]);
        prepare("INSERT INTO proc(id, inst_id, scope_node_id, proc_kind,"
                " ordinal, file_id, line, col, sensitivity_kind)"
                " VALUES(?,?,?,?,?,?,?,?,?)",
                &ins[InsProcedure]);
        prepare("INSERT INTO branch(id, inst_id, parent_branch_id, depth,"
                " ordinal, branch_kind, sense, case_kind, check_kind,"
                " static_taken, iter_net_id, iter_first, iter_step,"
                " iter_count, proc_id, call_site_id, file_id, line, col,"
                " cond_line, cond_col, cond_end_line, cond_end_col)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsBranch]);
        prepare("INSERT INTO branch_label(id, branch_id, ordinal, value)"
                " VALUES(?,?,?,?)",
                &ins[InsBranchLabel]);
        prepare("INSERT INTO branch_ref(id, branch_id, ordinal, net_id,"
                " lo, hi, is_exact)"
                " VALUES(?,?,?,?,?,?,?)",
                &ins[InsBranchRef]);
        prepare("INSERT INTO branch_ancestor(branch_id, ancestor_branch_id,"
                " distance) VALUES(?,?,?)",
                &ins[InsBranchAncestor]);
        prepare("INSERT INTO call_site(id, inst_id, caller_stmt_id,"
                " parent_call_site_id, subroutine_name, depth, enclosing_branch_id, file_id, line, col)"
                " VALUES(?,?,?,?,?,?,?,?,?,?)",
                &ins[InsCallSite]);
        prepare("INSERT INTO stmt(id, inst_id, scope_node_id, proc_id, ordinal,"
                " sequence, stmt_kind, construct, assign_kind, delay,"
                " dropped_operand_count, call_site_id, branch_id,"
                " file_id, line, col, end_line, end_col)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsStmt]);
        prepare("INSERT INTO stmt_target(id, stmt_id, ordinal, net_id, lo, hi, is_exact)"
                " VALUES(?,?,?,?,?,?,?)",
                &ins[InsStmtTarget]);
        prepare("INSERT INTO assign_operand(id, stmt_id, ordinal, net_id, lo, hi,"
                " is_exact)"
                " VALUES(?,?,?,?,?,?,?)",
                &ins[InsAssignOperand]);
        prepare("INSERT INTO expr_ref(id, stmt_id, ordinal, net_id, role,"
                " lo, hi, is_exact)"
                " VALUES(?,?,?,?,?,?,?,?)",
                &ins[InsExprRef]);
        prepare("INSERT INTO proc_event(id, proc_id, stmt_id, net_id, event_kind,"
                " edge_kind, file_id, line, col)"
                " VALUES(?,?,?,?,?,?,?,?,?)",
                &ins[InsProcEvent]);
        prepare("INSERT INTO net_dep(id, src_net_id, tgt_net_id, stmt_id,"
                " assign_operand_id, stmt_target_id, expr_ref_id, branch_id,"
                " prim_id, src_hier_ref_id, tgt_hier_ref_id, dep_kind,"
                " src_lo, src_hi, src_exact, tgt_lo, tgt_hi, tgt_exact, map_exact,"
                " call_site_id, constant_repr_id)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsNetDep]);
        prepare("INSERT INTO hier_ref(id, inst_id, stmt_id, branch_id, path,"
                " access, resolved_net_id, lo, hi, is_exact,"
                " file_id, line, col)"
                " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                &ins[InsHierRef]);
        begin();
    }
    catch (...) {
        for (auto* s : ins)
            sqlite3_finalize(s);
        sqlite3_close(db);
        db = nullptr;
        throw;
    }
}

Writer::~Writer() {
    if (db) {
        for (auto* s : ins)
            sqlite3_finalize(s);
        sqlite3_close(db);
    }
}

void Writer::prepare(const char* sql, sqlite3_stmt** out) {
    if (sqlite3_prepare_v2(db, sql, -1, out, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("sqlite: preparing \"") + sql +
                                 "\": " + sqlite3_errmsg(db));
    }
}

/// Runs a statement to completion. An unchecked step is how a table quietly
/// comes out short: SQLITE_FULL or an I/O error mid-export would otherwise be
/// invisible and the truncated database reported as a success.
void Writer::step(sqlite3_stmt* stmt) {
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW)
        throw std::runtime_error(std::string("sqlite: ") + sqlite3_errmsg(db));
}

void Writer::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown error";
        sqlite3_free(err);
        throw std::runtime_error("sqlite: " + msg);
    }
}

void Writer::begin() {
    if (!inTransaction) {
        exec("BEGIN");
        inTransaction = true;
    }
}

void Writer::commit() {
    if (inTransaction) {
        exec("COMMIT");
        inTransaction = false;
    }
    pending = 0;
}

void Writer::bumped() {
    if (++pending >= kBatch) {
        commit();
        begin();
    }
}

void Writer::setDbInfo(const DbInfoRow& r) {
    sqlite3_stmt* s = nullptr;
    prepare("INSERT INTO db_info(id, schema_version, tool, tool_version,"
            " slang_version, producer_revision, top, analysis_status,"
            " error_count, unresolved_count, empty_procedure_count,"
            " duplicate_path_count, recursion_count, truncated_call_count,"
            " checker_inst_count, unanalysed_inst_count, config_digest)"
            " VALUES(1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", &s);
    auto text = [&](int at, const std::string& v) {
        sqlite3_bind_text(s, at, v.data(), static_cast<int>(v.size()), SQLITE_STATIC);
    };
    sqlite3_bind_int64(s, 1, r.schemaVersion);
    text(2, r.tool);
    text(3, r.toolVersion);
    text(4, r.slangVersion);
    text(5, r.producerRevision);
    // The one nullable column: no top elaborated is a fact, and an empty
    // string would be a top whose name is nothing.
    if (r.top.empty())
        sqlite3_bind_null(s, 6);
    else
        text(6, r.top);
    text(7, r.analysisStatus);
    sqlite3_bind_int64(s, 8, r.errorCount);
    sqlite3_bind_int64(s, 9, r.unresolvedCount);
    sqlite3_bind_int64(s, 10, r.emptyProcedureCount);
    sqlite3_bind_int64(s, 11, r.duplicatePathCount);
    sqlite3_bind_int64(s, 12, r.recursionCount);
    sqlite3_bind_int64(s, 13, r.truncatedCallCount);
    sqlite3_bind_int64(s, 14, r.checkerInstCount);
    sqlite3_bind_int64(s, 15, r.unanalysedInstCount);
    text(16, r.configDigest);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(std::string("sqlite: writing db_info: ") +
                                 sqlite3_errmsg(db));
    }
}

void Writer::addSourceFile(const std::string& path, const std::string& digest) {
    sqlite3_stmt* s = nullptr;
    prepare("INSERT OR IGNORE INTO src_file(path,digest) VALUES(?,?)", &s);
    sqlite3_bind_text(s, 1, path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 2, digest.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(std::string("sqlite: recording source file ") + path + ": " +
                                 sqlite3_errmsg(db));
    }
}

void Writer::linkSourceFiles(
    const std::unordered_map<std::string, std::string>& origins) {
    // The id comes from the subquery, not from a map this class maintains
    // alongside the table. The map had to be kept consistent with insert order
    // by hand, and any src_file row inserted without going through
    // addSourceFile would have broken the join silently. A row with no match
    // -- a synthesized buffer, which is not a file and was never hashed --
    // yields NULL, which is what "no origin" already means in this column.
    sqlite3_stmt* s = nullptr;
    prepare("UPDATE file SET src_file_id="
            "(SELECT id FROM src_file WHERE path = ?1) WHERE path = ?2", &s);
    for (auto& [asWritten, full] : origins) {
        sqlite3_reset(s);
        sqlite3_bind_text(s, 1, full.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, asWritten.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(s) != SQLITE_DONE) {
            std::string msg = sqlite3_errmsg(db);
            sqlite3_finalize(s);
            throw std::runtime_error("sqlite: linking file rows: " + msg);
        }
    }
    sqlite3_finalize(s);
}

namespace {
int64_t internInto(sqlite3* db, std::unordered_map<std::string, int64_t>& cache,
                   const char* table, const char* column, const std::string& text) {
    if (text.empty())
        return 0;
    if (auto it = cache.find(text); it != cache.end())
        return it->second;
    std::string sql = std::string("INSERT INTO ") + table + "(" + column + ") VALUES(?)";
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK)
        throw std::runtime_error(std::string("sqlite: ") + sqlite3_errmsg(db));
    // Bound with an explicit length: the -1 form stops at the first NUL, so a
    // string carrying one would be stored truncated and alias another entry.
    sqlite3_bind_text(s, 1, text.data(), static_cast<int>(text.size()),
                      SQLITE_TRANSIENT);
    int rc = sqlite3_step(s);
    sqlite3_finalize(s);
    // Never fall back to last_insert_rowid() on failure. That returns the id of
    // whatever was inserted *before*, so one failed insert would silently make
    // every later reference to this string resolve to a different one.
    if (rc != SQLITE_DONE)
        throw std::runtime_error(std::string("sqlite: interning into ") + table + ": " +
                                 sqlite3_errmsg(db));
    int64_t id = sqlite3_last_insert_rowid(db);
    cache.emplace(text, id);
    return id;
}
} // namespace

int64_t Writer::internDataType(const std::string& text) {
    return internInto(db, dataTypeIds, "data_type", "text", text);
}

int64_t Writer::internTypeLayout(TypeLayoutRow row) {
    // Child layouts are already interned, so equality includes the entire subtree.
    auto [it, added] = layoutIds.try_emplace(std::move(row), int64_t(layoutIds.size()) + 1);
    const auto& [layout, id] = *it;
    if (!added)
        return id;

    auto* s = ins[InsTypeLayout];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, id);
    sqlite3_bind_text(s, 2, layout.layoutKind.c_str(), -1, SQLITE_STATIC);
    sqlite3_bind_int64(s, 3, layout.width);
    if (layout.elementWidth) {
        sqlite3_bind_int64(s, 4, *layout.leftIndex);
        sqlite3_bind_int64(s, 5, *layout.rightIndex);
        sqlite3_bind_int64(s, 6, *layout.elementWidth);
    }
    else {
        sqlite3_bind_null(s, 4);
        sqlite3_bind_null(s, 5);
        sqlite3_bind_null(s, 6);
    }
    bindOptId(s, 7, layout.elementTypeLayoutId);
    step(s);
    bumped();

    s = ins[InsTypeMember];
    int64_t ordinal = 0;
    for (const auto& m : layout.members) {
        sqlite3_reset(s);
        sqlite3_bind_int64(s, 1, id);
        sqlite3_bind_int64(s, 2, ordinal++);
        sqlite3_bind_text(s, 3, m.name.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(s, 4, m.lo);
        sqlite3_bind_int64(s, 5, m.hi);
        sqlite3_bind_int64(s, 6, m.dataTypeId);
        bindOptId(s, 7, m.memberTypeLayoutId);
        step(s);
        bumped();
    }
    return id;
}

int64_t Writer::internConstant(const std::string& text) {
    return internInto(db, constantIds, "constant_repr", "text", text);
}

int64_t Writer::internFile(const std::string& path) {
    return internInto(db, fileIds, "file", "path", path);
}

void Writer::addModule(const ModuleRow& r) {
    auto* s = ins[InsModule];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_text(s, 2, r.name.c_str(), static_cast<int>(r.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 3, r.definitionKind.c_str(), static_cast<int>(r.definitionKind.size()),
                      SQLITE_STATIC);
    bindLoc(s, 4, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addTreeNode(const TreeNodeRow& r) {
    auto* s = ins[InsTreeNode];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    bindOptId(s, 2, r.parentNodeId);
    sqlite3_bind_text(s, 3, r.name.data(), static_cast<int>(r.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 4, r.nodeKind.c_str(), static_cast<int>(r.nodeKind.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(s, 5, r.ordinal);
    step(s);
    bumped();
}

void Writer::addInst(const InstRow& r) {
    auto* s = ins[InsInst];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    bindOptId(s, 2, r.moduleId);
    bindOptId(s, 3, r.parentInstId);
    bindOptText(s, 4, r.parameterSignature);
    bindOptText(s, 5, r.unresolvedDefinition);
    bindLoc(s, 6, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addInstParam(const InstParamRow& r) {
    auto* s = ins[InsInstParam];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.instId);
    sqlite3_bind_int64(s, 2, r.ordinal);
    sqlite3_bind_text(s, 3, r.name.data(), static_cast<int>(r.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 4, r.value.data(), static_cast<int>(r.value.size()),
                      SQLITE_STATIC);
    step(s);
    bumped();
}

void Writer::addPrimitive(const PrimitiveRow& r) {
    auto* s = ins[InsPrimitive];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    sqlite3_bind_text(s, 3, r.primitiveKind.c_str(), static_cast<int>(r.primitiveKind.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 4, r.definitionName.c_str(), static_cast<int>(r.definitionName.size()),
                      SQLITE_STATIC);
    bindLoc(s, 5, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addNet(const NetRow& r) {
    auto* s = ins[InsNet];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    sqlite3_bind_int64(s, 3, r.scopeNodeId);
    sqlite3_bind_text(s, 4, r.name.data(), static_cast<int>(r.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 5, r.declarationKind.c_str(), static_cast<int>(r.declarationKind.size()),
                      SQLITE_STATIC);
    bindOptId(s, 6, r.dataTypeId);
    bindOptWidth(s, 7, r.width);
    sqlite3_bind_int(s, 8, r.isImplicit ? 1 : 0);
    sqlite3_bind_text(s, 12, r.symbolRole, -1, SQLITE_STATIC);
    bindOptId(s, 13, r.typeLayoutId);
    bindLoc(s, 9, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addTerm(const TermRow& r) {
    auto* s = ins[InsTerm];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    sqlite3_bind_text(s, 3, r.name.data(), static_cast<int>(r.name.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 4, r.terminalKind.c_str(), static_cast<int>(r.terminalKind.size()),
                      SQLITE_STATIC);
    bindOptText(s, 5, r.direction);
    bindOptId(s, 6, r.dataTypeId);
    bindOptWidth(s, 7, r.width);
    sqlite3_bind_int64(s, 8, r.ordinal);
    bindOptText(s, 9, r.modport);
    bindLoc(s, 10, r.fileId, r.line, r.column);
    bindOptId(s, 13, r.typeLayoutId);
    step(s);
    bumped();
}

void Writer::addTermMap(const TermMapRow& r) {
    auto* s = ins[InsTermMap];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.termId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    sqlite3_bind_int64(s, 4, r.netId);
    bindRange(s, 5, r.termBits, r.termExact);
    bindRange(s, 8, r.netBits, r.netExact);
    sqlite3_bind_int(s, 11, r.mappingExact ? 1 : 0);
    step(s);
    bumped();
}

void Writer::addNetConn(const NetConnRow& r) {
    auto* s = ins[InsNetConn];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    bindOptId(s, 2, r.netId);
    sqlite3_bind_int64(s, 3, r.termId);
    sqlite3_bind_int64(s, 4, r.ordinal);
    sqlite3_bind_text(s, 5, r.connectionKind.c_str(), static_cast<int>(r.connectionKind.size()),
                      SQLITE_STATIC);
    // A row with no net end has no net range -- the NULL discipline
    // enforced at the one chokepoint every emitter goes through, so a
    // tie-off can never read as "the whole of nothing, exactly". An
    // external tie is the exception for the MAPPING alone: its outer end
    // exists (the hier_ref names it), so the correspondence with the
    // formal is a real fact even though the outer range lives on the
    // reference row rather than here.
    if (r.netId == 0) {
        bindRangeTri(s, 6, std::nullopt, -1);
        bindRangeTri(s, 9, r.termBits, r.termExact);
        if (r.hierRefId == 0)
            sqlite3_bind_null(s, 12);
        else
            bindTri(s, 12, r.mappingExact);
    }
    else {
        bindRangeTri(s, 6, r.netBits, r.netExact);
        bindRangeTri(s, 9, r.termBits, r.termExact);
        bindTri(s, 12, r.mappingExact);
    }
    bindOptId(s, 13, r.interfaceInstId);
    bindOptId(s, 14, r.hierRefId);
    bindLoc(s, 15, r.fileId, r.line, r.column);
    bindOptId(s, 18, r.constantReprId);
    bindOptId(s, 19, r.endLine);
    bindOptId(s, 20, r.endCol);
    step(s);
    bumped();
}

void Writer::addProcedure(const ProcedureRow& r) {
    auto* s = ins[InsProcedure];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    sqlite3_bind_int64(s, 3, r.scopeNodeId);
    sqlite3_bind_text(s, 4, r.procedureKind.c_str(), static_cast<int>(r.procedureKind.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(s, 5, r.ordinal);
    bindLoc(s, 6, r.fileId, r.line, r.column);
    sqlite3_bind_text(s, 9, r.sensitivityKind, -1, SQLITE_STATIC);
    step(s);
    bumped();
}

void Writer::addStmt(const StmtRow& r) {
    auto* s = ins[InsStmt];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    sqlite3_bind_int64(s, 3, r.scopeNodeId);
    bindOptId(s, 4, r.procedureId);
    sqlite3_bind_int64(s, 5, r.ordinal);
    // NULL outside a procedure (a continuous assign has no execution order)
    // and on the procedure-header event_control row, which the walk hands
    // over without a sequence.
    if (r.procedureId == 0 || r.sequence < 0)
        sqlite3_bind_null(s, 6);
    else
        sqlite3_bind_int64(s, 6, r.sequence);
    sqlite3_bind_text(s, 7, r.statementKind.c_str(), static_cast<int>(r.statementKind.size()),
                      SQLITE_STATIC);
    bindOptText(s, 8, r.construct);
    bindOptText(s, 9, r.assignmentKind);
    bindOptText(s, 10, r.delay);
    sqlite3_bind_int64(s, 11, r.droppedOperandCount);
    bindOptId(s, 12, r.callSiteId);
    bindOptId(s, 13, r.branchId);
    bindLoc(s, 14, r.fileId, r.line, r.column);
    bindOptId(s, 17, r.endLine);
    bindOptId(s, 18, r.endCol);
    step(s);
    bumped();
}

void Writer::addBranch(const BranchRow& r) {
    auto* s = ins[InsBranch];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    bindOptId(s, 3, r.parentBranchId);
    sqlite3_bind_int64(s, 4, r.depth);
    if (r.ordinal < 0)
        sqlite3_bind_null(s, 5);
    else
        sqlite3_bind_int64(s, 5, r.ordinal);
    sqlite3_bind_text(s, 6, r.branchKind.c_str(),
                      static_cast<int>(r.branchKind.size()), SQLITE_STATIC);
    bindOptText(s, 7, r.sense);
    bindOptText(s, 8, r.caseKind);
    bindOptText(s, 9, r.checkKind);
    bindTri(s, 10, r.staticTaken);
    bindOptId(s, 11, r.iterNetId);
    // first and step describe the values the index takes and are published
    // together or not at all: without the progression there is nothing for a
    // consumer to substitute into.
    if (r.hasProgression) {
        sqlite3_bind_int64(s, 12, r.iterFirst);
        sqlite3_bind_int64(s, 13, r.iterStep);
    }
    else {
        sqlite3_bind_null(s, 12);
        sqlite3_bind_null(s, 13);
    }
    if (r.iterCount < 0)
        sqlite3_bind_null(s, 14);
    else
        sqlite3_bind_int64(s, 14, r.iterCount);
    bindOptId(s, 15, r.procedureId);
    bindOptId(s, 16, r.callSiteId);
    bindLoc(s, 17, r.fileId, r.line, r.column);
    bindOptId(s, 20, r.condLine);
    bindOptId(s, 21, r.condCol);
    bindOptId(s, 22, r.condEndLine);
    bindOptId(s, 23, r.condEndCol);
    step(s);
    bumped();
}

void Writer::addBranchLabel(const BranchLabelRow& r) {
    auto* s = ins[InsBranchLabel];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.branchId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    // NULL is a label constant evaluation does not reach, which is not the
    // same fact as a label whose value is the empty string.
    if (r.hasValue)
        sqlite3_bind_text(s, 4, r.value.c_str(),
                          static_cast<int>(r.value.size()), SQLITE_STATIC);
    else
        sqlite3_bind_null(s, 4);
    step(s);
    bumped();
}

void Writer::addBranchRef(const BranchRefRow& r) {
    auto* s = ins[InsBranchRef];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.branchId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    sqlite3_bind_int64(s, 4, r.netId);
    bindRange(s, 5, r.bits, r.exact);
    step(s);
    bumped();
}

void Writer::addBranchAncestor(const BranchAncestorRow& r) {
    auto* s = ins[InsBranchAncestor];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.branchId);
    sqlite3_bind_int64(s, 2, r.ancestorBranchId);
    sqlite3_bind_int64(s, 3, r.distance);
    step(s);
    bumped();
}

void Writer::addCallSite(const CallSiteRow& r) {
    auto* s = ins[InsCallSite];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    bindOptId(s, 3, r.callerStmtId);
    bindOptId(s, 4, r.parentCallSiteId);
    sqlite3_bind_text(s, 5, r.subroutineName.c_str(),
                      static_cast<int>(r.subroutineName.size()), SQLITE_STATIC);
    sqlite3_bind_int64(s, 6, r.depth);
    bindOptId(s, 7, r.enclosingBranchId);
    bindLoc(s, 8, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addStmtTarget(const StmtTargetRow& r) {
    auto* s = ins[InsStmtTarget];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.stmtId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    sqlite3_bind_int64(s, 4, r.netId);
    bindRange(s, 5, r.bits, r.exact);
    step(s);
    bumped();
}

void Writer::addAssignOperand(const AssignOperandRow& r) {
    auto* s = ins[InsAssignOperand];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.stmtId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    sqlite3_bind_int64(s, 4, r.netId);
    bindRange(s, 5, r.bits, r.exact);
    step(s);
    bumped();
}

void Writer::addExprRef(const ExprRefRow& r) {
    auto* s = ins[InsExprRef];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.stmtId);
    sqlite3_bind_int64(s, 3, r.ordinal);
    sqlite3_bind_int64(s, 4, r.netId);
    sqlite3_bind_text(s, 5, r.role.c_str(), static_cast<int>(r.role.size()),
                      SQLITE_STATIC);
    bindRange(s, 6, r.bits, r.exact);
    step(s);
    bumped();
}

void Writer::addProcEvent(const ProcEventRow& r) {
    auto* s = ins[InsProcEvent];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.procedureId);
    bindOptId(s, 3, r.stmtId);
    bindOptId(s, 4, r.netId);
    sqlite3_bind_text(s, 5, r.eventKind.c_str(), static_cast<int>(r.eventKind.size()),
                      SQLITE_STATIC);
    bindOptText(s, 6, r.edgeKind);
    bindLoc(s, 7, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::addNetDep(const NetDepRow& r) {
    auto* s = ins[InsNetDep];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    bindOptId(s, 2, r.sourceNetId);
    sqlite3_bind_int64(s, 3, r.targetNetId);
    bindOptId(s, 4, r.stmtId);
    bindOptId(s, 5, r.assignOperandId);
    bindOptId(s, 6, r.stmtTargetId);
    bindOptId(s, 7, r.exprRefId);
    bindOptId(s, 8, r.branchId);
    bindOptId(s, 9, r.primitiveId);
    bindOptId(s, 10, r.sourceHierRefId);
    bindOptId(s, 11, r.targetHierRefId);
    sqlite3_bind_text(s, 12, r.dependencyKind.c_str(), static_cast<int>(r.dependencyKind.size()),
                      SQLITE_STATIC);
    // A row with no source END has no source range to describe, so every
    // column describing one is NULL -- enforced here rather than in every
    // emitter. Before this discipline, `assign q = 1'b0` carried
    // src_exact=1 and map_exact=1: a per-bit mapping onto a driver that
    // does not exist. A source that exists but resolves to no net row (an
    // 'external' reference) keeps its range: the range describes the
    // referenced object's bits, which are real even when unnamed here.
    if (r.sourceNetId == 0 && r.sourceHierRefId == 0) {
        bindRangeTri(s, 13, std::nullopt, -1);
        bindRange(s, 16, r.targetBits, r.targetExact);
        sqlite3_bind_null(s, 19);
    }
    else {
        bindRangeTri(s, 13, r.sourceBits, r.sourceExact);
        bindRange(s, 16, r.targetBits, r.targetExact);
        bindTri(s, 19, r.mappingExact);
    }
    bindOptId(s, 20, r.callSiteId);
    bindOptId(s, 21, r.constantReprId);
    step(s);
    bumped();
}

void Writer::addHierRef(const HierRefRow& r) {
    auto* s = ins[InsHierRef];
    sqlite3_reset(s);
    sqlite3_bind_int64(s, 1, r.id);
    sqlite3_bind_int64(s, 2, r.instId);
    bindOptId(s, 3, r.stmtId);
    bindOptId(s, 4, r.branchId);
    sqlite3_bind_text(s, 5, r.path.data(), static_cast<int>(r.path.size()),
                      SQLITE_STATIC);
    sqlite3_bind_text(s, 6, r.access.c_str(), static_cast<int>(r.access.size()),
                      SQLITE_STATIC);
    bindOptId(s, 7, r.resolvedNetId);
    bindRange(s, 8, r.bits, r.exact);
    bindLoc(s, 11, r.fileId, r.line, r.column);
    step(s);
    bumped();
}

void Writer::finish() {
    commit();
    // Views are stored definitions and expose no intermediate file: the
    // caller publishes the database only after this writer closes it. Defining
    // v_conn_arc here lets the materialization use the same overlap semantics
    // as the compatibility views instead of maintaining a second geometry
    // implementation.
    exec(kViews);
    exec(kMaterialize);
    // Build indexes after every physical row, including the derived arcs.
    exec(kIndexes);
}

// ---------------------------------------------------------------- SHA-256
//
// Self-contained rather than pulled from a dependency: the exporter needs
// exactly one hash of one file at a time, and a crypto library is a large thing
// to add and to license for that.
namespace {

struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint64_t len = 0;
    unsigned char buf[64] = {};
    size_t bufLen = 0;

    static uint32_t ror(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void block(const unsigned char* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
            0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
            0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
            0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
            0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
            0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
            0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
            0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
            0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
                   (uint32_t(p[i * 4 + 2]) << 8) | uint32_t(p[i * 4 + 3]);
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const unsigned char* p, size_t n) {
        len += n;
        while (n) {
            size_t take = std::min(n, size_t(64) - bufLen);
            std::memcpy(buf + bufLen, p, take);
            bufLen += take; p += take; n -= take;
            if (bufLen == 64) { block(buf); bufLen = 0; }
        }
    }

    std::string final() {
        uint64_t bits = len * 8;
        unsigned char pad = 0x80;
        update(&pad, 1);
        unsigned char z = 0;
        while (bufLen != 56)
            update(&z, 1);
        unsigned char tail[8];
        for (int i = 0; i < 8; i++)
            tail[i] = static_cast<unsigned char>(bits >> (56 - i * 8));
        // update() would re-count these into `len`, but `bits` is already fixed.
        std::memcpy(buf + bufLen, tail, 8);
        block(buf);
        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t v : h)
            for (int i = 3; i >= 0; i--) {
                unsigned char byte = static_cast<unsigned char>(v >> (i * 8));
                out += hex[byte >> 4];
                out += hex[byte & 15];
            }
        return out;
    }
};

} // namespace

std::string fileDigest(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    Sha256 s;
    char chunk[65536];
    while (in.read(chunk, sizeof(chunk)) || in.gcount())
        s.update(reinterpret_cast<unsigned char*>(chunk), size_t(in.gcount()));
    return s.final();
}

std::string digest(std::string_view data) {
    Sha256 s;
    s.update(reinterpret_cast<const unsigned char*>(data.data()), data.size());
    return s.final();
}

} // namespace designdb
