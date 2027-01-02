// The stable query interface comprises twenty-one views. v_conn_arc and
// v_constant_repr are internal.
// Their existence, column sets and order, column semantics, NULL rules and
// row granularity are what a consumer may rely on; changing any of those --
// adding a column included, since the version integer is the only capability
// signal a consumer has -- bumps the schema version, changing only how one is
// computed does not.
// verify-designdb.py asserts all of it on every export.
//
// Ground rules for the instance-level model:
//
//   * A FACT view's row is one base-table row -- v_tree_node, v_net,
//     v_term, v_term_map, v_net_conn, v_net_dep,
//     v_stmt, v_stmt_target, v_stmt_operand, v_proc, v_proc_event, v_branch, v_call_site,
//     v_hier_ref -- and the verifier checks count(view) == count(base). Every
//     internal join is against a primary key, so nothing fans out;
//     v_branch.labels is a scalar subquery, which likewise cannot.
//   * v_trace_edge is the GRAPH projection: net_dep UNION ALL conn_arc, one
//     row per source row with normalized range and mapping semantics.
//   * v_driver and v_load are COMPOSITE: UNION ALL branches discriminated by
//     driver_kind/load_kind, each branch's row count reconcilable against
//     its base tables by a formula the verifier evaluates. These compatibility
//     views still project the shared crossing composition; graph consumers use
//     the physical conn_arc rows through v_trace_edge.
//   * v_conn_arc is scaffolding for connection composition, NOT part of the
//     contract: consumers must not query it, and it may change or vanish
//     without a version bump. It feeds the physical conn_arc build and four
//     compatibility-view branches from one overlap implementation.
//   * Explicit column lists, never SELECT *. No transitive closure -- a
//     fan-in cone is the consumer's recursive query over v_trace_edge, one
//     step per row here.
//   * Plain CREATE VIEW, not IF NOT EXISTS: the writer only ever creates a
//     fresh database, so a name collision is a bug to fail on.
//
// SQLite resolves a view's column references when the view is *queried*, not
// when it is created -- the verifier's row-count checks query every view,
// which is what makes a stale view a caught error rather than a consumer's
// surprise.
R"SQL(
-- The seal. `db_info` is already one typed row, so this is a projection: the
-- contract publishes v_ names, and a consumer should not have to know the
-- table is keyed on a constant id.
CREATE VIEW v_db_info AS
SELECT
    schema_version, tool, tool_version, slang_version, producer_revision,
    top, analysis_status, error_count, unresolved_count,
    empty_procedure_count, duplicate_path_count, recursion_count,
    truncated_call_count, checker_inst_count, unanalysed_inst_count,
    config_digest
FROM db_info;

-- One row per tree_node. The subtype columns are NULL by node_kind, and that
-- is the contract: root/instance/unresolved have inst_id (and module_id
-- unless unresolved); primitive and generate have inst_id NULL. For a
-- primitive, parent_inst_id is the instance whose body wrote it and
-- def_name is the gate/UDP name; for an unresolved node,
-- def_name is the unresolvable spelling. Location is the
-- instantiation site; the root and generate levels have none.
CREATE VIEW v_tree_node AS
SELECT
    n.id                                   AS node_id,
    n.parent_node_id                       AS parent_node_id,
    n.name                                 AS node_name,
    n.node_kind                            AS node_kind,
    n.ordinal                              AS ordinal,
    i.id                                   AS inst_id,
    COALESCE(i.parent_inst_id, p.inst_id)  AS parent_inst_id,
    i.module_id                            AS module_id,
    m.name                                 AS module_name,
    m.def_kind                             AS def_kind,
    i.param_signature                      AS param_signature,
    COALESCE(p.def_name, i.unresolved_def) AS def_name,
    f.path                                 AS file_path,
    sf.path                                AS src_path,
    COALESCE(i.line, p.line)               AS src_line,
    COALESCE(i.col, p.col)                 AS src_col
FROM tree_node n
LEFT JOIN inst i         ON i.id = n.id
LEFT JOIN prim p    ON p.id = n.id
LEFT JOIN module m       ON m.id = i.module_id
LEFT JOIN file f         ON f.id = COALESCE(i.file_id, p.file_id)
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per tree node: the dotted path from its root down to it. The
-- tree stores one segment per node and no path strings, so this is the
-- assembly rule published once rather than rewritten per consumer, where the
-- obvious hand-assemblies get it wrong. It anchors on the node's OWN root, so a
-- package (parentless, like a root, but not one) contributes its own name
-- and nothing else; the elaborated-tree paths are the rows whose node is
-- not a package.
--
-- Two properties a consumer has to plan around. The walk is the whole tree
-- however few paths are wanted -- no value pushes into a recursive CTE --
-- so this is a scan to take once and keep, never a per-row lookup. And the
-- result does not round-trip: an escaped identifier may hold a `.`
-- (`\g.1 `), so a path is assembled here and matched whole, never split
-- back into segments.
CREATE VIEW v_node_path AS
WITH RECURSIVE up(node_id, cur, path) AS (
    SELECT id, parent_node_id, name FROM tree_node
  UNION ALL
    SELECT u.node_id, p.parent_node_id, p.name || '.' || u.path
    FROM up u JOIN tree_node p ON p.id = u.cur)
SELECT
    node_id AS node_id,
    path    AS node_path
FROM up WHERE cur IS NULL;

-- One row per net: a connectable object of one concrete instance. No
-- direction column -- direction belongs to terminals, and a net's port-ness
-- is one v_term_map join away. file_path is the spelling as written in
-- the filelist, src_path the absolute path it resolved to; they answer
-- different questions and neither substitutes for the other.
CREATE VIEW v_net AS
SELECT
    nt.id             AS net_id,
    nt.inst_id        AS inst_id,
    i.module_id       AS module_id,
    m.name            AS module_name,
    i.param_signature AS param_signature,
    nt.scope_node_id  AS scope_node_id,
    nt.name           AS net_name,
    nt.decl_kind      AS decl_kind,
    dt.text           AS data_type,
    nt.width          AS width,
    nt.is_implicit    AS is_implicit,
    f.path            AS file_path,
    sf.path           AS src_path,
    nt.line           AS src_line,
    nt.col            AS src_col,
    nt.symbol_role    AS symbol_role,
    nt.type_layout_id AS type_layout_id
FROM net nt
JOIN inst i              ON i.id = nt.inst_id
LEFT JOIN module m       ON m.id = i.module_id
LEFT JOIN data_type dt   ON dt.id = nt.data_type_id
LEFT JOIN file f         ON f.id = nt.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per terminal. direction NULL is an interface terminal or a
-- terminal of an unresolved instance -- term_kind and the owning
-- instance's node_kind say which.
CREATE VIEW v_term AS
SELECT
    t.id        AS term_id,
    t.inst_id   AS inst_id,
    i.module_id AS module_id,
    m.name      AS module_name,
    t.name      AS term_name,
    t.term_kind AS term_kind,
    t.direction AS direction,
    dt.text     AS data_type,
    t.width     AS width,
    t.ordinal   AS ordinal,
    t.modport   AS modport,
    f.path      AS file_path,
    sf.path     AS src_path,
    t.line      AS src_line,
    t.col       AS src_col,
    t.type_layout_id AS type_layout_id
FROM term t
JOIN inst i              ON i.id = t.inst_id
LEFT JOIN module m       ON m.id = i.module_id
LEFT JOIN data_type dt   ON dt.id = t.data_type_id
LEFT JOIN file f         ON f.id = t.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per term_map segment: the inside of a terminal.
CREATE VIEW v_term_map AS
SELECT
    mp.id           AS term_map_id,
    mp.term_id      AS term_id,
    t.inst_id       AS term_inst_id,
    t.name          AS term_name,
    mp.ordinal      AS map_ordinal,
    mp.inner_net_id AS inner_net_id,
    n.name          AS inner_net_name,
    mp.term_lo      AS term_lo,
    mp.term_hi      AS term_hi,
    mp.term_exact   AS term_exact,
    mp.inner_lo     AS inner_lo,
    mp.inner_hi     AS inner_hi,
    mp.inner_exact  AS inner_exact,
    mp.map_exact    AS map_exact
FROM term_map mp
JOIN term t ON t.id = mp.term_id
JOIN net n  ON n.id = mp.inner_net_id;

-- Internal decoder. Only value queries expand compact fill patterns.
CREATE VIEW v_constant_repr AS
SELECT id,
    CASE WHEN text = 'nonintegral' THEN NULL
         WHEN substr(text,-2,1) = ''''
         THEN printf('%d''b%.*c', CAST(text AS INTEGER), CAST(text AS INTEGER), substr(text,-1))
         ELSE text END AS const_value
FROM constant_repr;

-- One row per net_conn segment: the outside of a terminal, exactly as
-- written in the parent. Deliberately NOT composed with term_map -- this
-- view is the fact, v_driver/v_load are the composition.
CREATE VIEW v_net_conn AS
SELECT
    c.id                 AS conn_id,
    c.outer_net_id       AS outer_net_id,
    pn.inst_id           AS outer_inst_id,
    pn.name              AS outer_net_name,
    c.term_id            AS term_id,
    t.inst_id            AS term_inst_id,
    t.name               AS term_name,
    t.direction          AS direction,
    c.conn_kind          AS conn_kind,
    c.ordinal            AS ordinal,
    c.outer_lo           AS outer_lo,
    c.outer_hi           AS outer_hi,
    c.outer_exact        AS outer_exact,
    c.term_lo            AS term_lo,
    c.term_hi            AS term_hi,
    c.term_exact         AS term_exact,
    c.map_exact          AS map_exact,
    c.outer_intf_inst_id AS outer_intf_inst_id,
    c.outer_hier_ref_id  AS outer_hier_ref_id,
    f.path               AS file_path,
    sf.path              AS src_path,
    c.line               AS src_line,
    c.col                AS src_col,
    cv.const_value       AS const_value,
    c.end_line           AS src_end_line,
    c.end_col            AS src_end_col
FROM net_conn c
LEFT JOIN v_constant_repr cv ON cv.id=c.constant_repr_id
JOIN term t              ON t.id = c.term_id
LEFT JOIN net pn         ON pn.id = c.outer_net_id
LEFT JOIN file f         ON f.id = c.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per net_dep: a statement- or primitive-level dependency
-- occurrence, not deduplicated across statements. Location is the
-- statement's, or the primitive's for a primitive arc.
CREATE VIEW v_net_dep AS
SELECT
    d.id                     AS dep_id,
    d.src_net_id             AS src_net_id,
    sn.inst_id               AS src_inst_id,
    sn.name                  AS src_name,
    d.src_lo                 AS src_lo,
    d.src_hi                 AS src_hi,
    d.src_exact              AS src_exact,
    d.tgt_net_id             AS tgt_net_id,
    tn.inst_id               AS tgt_inst_id,
    tn.name                  AS tgt_name,
    d.tgt_lo                 AS tgt_lo,
    d.tgt_hi                 AS tgt_hi,
    d.tgt_exact              AS tgt_exact,
    d.stmt_id                AS stmt_id,
    d.assign_operand_id      AS assign_operand_id,
    d.stmt_target_id       AS stmt_target_id,
    d.expr_ref_id            AS expr_ref_id,
    d.branch_id              AS branch_id,
    d.prim_id                AS prim_id,
    d.src_hier_ref_id        AS src_hier_ref_id,
    d.tgt_hier_ref_id        AS tgt_hier_ref_id,
    d.dep_kind               AS dep_kind,
    d.map_exact              AS map_exact,
    d.call_site_id           AS call_site_id,
    f.path                   AS file_path,
    sf.path                  AS src_path,
    COALESCE(s.line, p.line, cs.line) AS src_line,
    COALESCE(s.col, p.col, cs.col)    AS src_col,
    cv.const_value           AS const_value
FROM net_dep d
LEFT JOIN v_constant_repr cv ON cv.id=d.constant_repr_id
JOIN net tn              ON tn.id = d.tgt_net_id
LEFT JOIN net sn         ON sn.id = d.src_net_id
LEFT JOIN stmt s         ON s.id = d.stmt_id
LEFT JOIN prim p    ON p.id = d.prim_id
LEFT JOIN call_site cs ON cs.id = d.call_site_id AND d.stmt_id IS NULL
LEFT JOIN file f ON f.id = COALESCE(s.file_id, p.file_id, cs.file_id)
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- NOT part of the stable contract. The composition conn_arc, v_driver and
-- v_load project: one row per overlapping (net_conn segment, term_map segment)
-- pair -- a terminal's outside met with its inside. Windows are intersected
-- on the terminal; a side's net range is narrowed through the overlap when
-- every link of that side's chain is exact, passed through untouched when
-- the other side does not narrow it, and degraded to exact=0 otherwise --
-- the range is then an upper bound, which is what exact=0 means everywhere.
-- outer_ref rides along for the outer end that was named hierarchically
-- (`.p(u.g[7:4])`): the join that resolves such a tie to its net is already
-- here, and both composite views want the spelling beside the net.
CREATE VIEW v_conn_arc AS
-- The outer end is either the connection's own net or, for a tie whose
-- reference resolved, the net that reference landed on. Deriving it with
-- COALESCE across the two tables read well and cost every consumer dearly:
-- a value that may come from either table can be pushed down to neither, so
-- `WHERE signal_net_id = ?` scanned all of net_conn instead of seeking
-- net_conn_by_net. On a design whose clock reaches a few thousand nets, a
-- trace walks one such query per hop.
--
-- The two cases are disjoint on `c.outer_net_id IS NULL` -- which is exactly what
-- COALESCE tests -- so splitting there leaves outer_net_id a plain column
-- reference in each branch and the indexes usable again. The second branch
-- keeps the LEFT JOIN: a constant tie-off has neither a net nor a
-- reference, and must still appear with a NULL outer end, since it drives
-- the inner net.
WITH seg AS (
    SELECT
        c.id                                   AS conn_id,
        mp.id                                  AS term_map_id,
        c.conn_kind                            AS conn_kind,
        c.outer_net_id                         AS outer_net_id,
        -- Always NULL in practice: this branch is the connection's OWN net,
        -- and the exporter writes outer_net_id and outer_hier_ref_id
        -- exclusively. Spelled as the column rather than a literal NULL on
        -- purpose -- a constant here stops SQLite flattening the compound
        -- subquery, and `WHERE signal_net_id = ?` on v_driver goes from a
        -- seek to a scan of seg. The verifier's plan check catches it, but
        -- the reason belongs where the temptation is.
        hr.path                                AS outer_ref,
        c.outer_lo                             AS c_net_lo,
        c.outer_hi                             AS c_net_hi,
        c.outer_exact                          AS c_net_exact,
        c.term_lo                              AS c_lo,
        c.term_hi                              AS c_hi,
        c.term_exact                           AS c_term_exact,
        c.map_exact                            AS c_map,
        c.file_id                              AS file_id,
        c.line                                 AS line,
        c.col                                  AS col,
        t.id                                   AS term_id,
        t.inst_id                              AS term_inst_id,
        t.direction                            AS direction,
        mp.inner_net_id                        AS inner_net_id,
        mp.term_lo                             AS m_lo,
        mp.term_hi                             AS m_hi,
        mp.term_exact                          AS m_term_exact,
        mp.inner_lo                            AS m_net_lo,
        mp.inner_hi                            AS m_net_hi,
        mp.inner_exact                         AS m_net_exact,
        mp.map_exact                           AS m_map
    FROM net_conn c
    JOIN term t      ON t.id = c.term_id
    JOIN term_map mp ON mp.term_id = c.term_id
    LEFT JOIN hier_ref hr ON hr.id = c.outer_hier_ref_id
    WHERE c.conn_kind IN ('signal', 'expression_operand', 'constant', 'unevaluated',
                                'external_reference')
      AND (c.conn_kind != 'external_reference'
           OR hr.resolved_net_id IS NOT NULL)
      AND (c.conn_kind != 'expression_operand'
           OR c.outer_net_id IS NOT NULL OR hr.resolved_net_id IS NOT NULL)
      AND (c.term_lo IS NULL OR mp.term_hi IS NULL OR c.term_lo <= mp.term_hi)
      AND (mp.term_lo IS NULL OR c.term_hi IS NULL OR mp.term_lo <= c.term_hi)
      AND c.outer_net_id IS NOT NULL
    UNION ALL
    SELECT
        c.id                                   AS conn_id,
        mp.id                                  AS term_map_id,
        c.conn_kind                            AS conn_kind,
        hr.resolved_net_id                     AS outer_net_id,
        hr.path                                AS outer_ref,
        hr.lo                                  AS c_net_lo,
        hr.hi                                  AS c_net_hi,
        hr.is_exact                            AS c_net_exact,
        c.term_lo                              AS c_lo,
        c.term_hi                              AS c_hi,
        c.term_exact                           AS c_term_exact,
        c.map_exact                            AS c_map,
        c.file_id                              AS file_id,
        c.line                                 AS line,
        c.col                                  AS col,
        t.id                                   AS term_id,
        t.inst_id                              AS term_inst_id,
        t.direction                            AS direction,
        mp.inner_net_id                        AS inner_net_id,
        mp.term_lo                             AS m_lo,
        mp.term_hi                             AS m_hi,
        mp.term_exact                          AS m_term_exact,
        mp.inner_lo                            AS m_net_lo,
        mp.inner_hi                            AS m_net_hi,
        mp.inner_exact                         AS m_net_exact,
        mp.map_exact                           AS m_map
    FROM net_conn c
    JOIN term t      ON t.id = c.term_id
    JOIN term_map mp ON mp.term_id = c.term_id
    LEFT JOIN hier_ref hr ON hr.id = c.outer_hier_ref_id
    WHERE c.conn_kind IN ('signal', 'expression_operand', 'constant', 'unevaluated',
                                'external_reference')
      AND (c.conn_kind != 'external_reference'
           OR hr.resolved_net_id IS NOT NULL)
      AND (c.conn_kind != 'expression_operand'
           OR c.outer_net_id IS NOT NULL OR hr.resolved_net_id IS NOT NULL)
      AND (c.term_lo IS NULL OR mp.term_hi IS NULL OR c.term_lo <= mp.term_hi)
      AND (mp.term_lo IS NULL OR c.term_hi IS NULL OR mp.term_lo <= c.term_hi)
      AND (hr.resolved_net_id IS NULL OR hr.resolved_net_id != mp.inner_net_id)
      AND c.outer_net_id IS NULL
),
arc AS (
    SELECT seg.*,
        CASE WHEN c_lo IS NULL THEN m_lo
             WHEN m_lo IS NULL THEN c_lo
             ELSE MAX(c_lo, m_lo) END AS ilo,
        CASE WHEN c_hi IS NULL THEN m_hi
             WHEN m_hi IS NULL THEN c_hi
             ELSE MIN(c_hi, m_hi) END AS ihi,
        (COALESCE(c_map, 0) = 1 AND COALESCE(c_term_exact, 0) = 1
             AND m_term_exact = 1)    AS outer_chain,
        (m_map = 1 AND COALESCE(c_term_exact, 0) = 1
             AND m_term_exact = 1)    AS inner_chain,
        (m_lo IS NOT NULL OR m_hi IS NOT NULL) AS m_narrows,
        (c_lo IS NOT NULL OR c_hi IS NOT NULL) AS c_narrows
    FROM seg
)
SELECT
    conn_id, term_map_id, conn_kind, term_id, term_inst_id, direction,
    outer_net_id, inner_net_id, outer_ref,
    CASE WHEN outer_net_id IS NULL THEN NULL
         WHEN outer_chain AND c_net_exact = 1 AND ilo IS NOT NULL
              THEN COALESCE(c_net_lo, 0) + ilo - COALESCE(c_lo, 0)
         ELSE c_net_lo END          AS outer_lo,
    CASE WHEN outer_net_id IS NULL THEN NULL
         WHEN outer_chain AND c_net_exact = 1 AND ihi IS NOT NULL
              THEN COALESCE(c_net_lo, 0) + ihi - COALESCE(c_lo, 0)
         ELSE c_net_hi END          AS outer_hi,
    CASE WHEN outer_net_id IS NULL THEN NULL
         WHEN outer_chain OR NOT m_narrows THEN c_net_exact
         ELSE 0 END                 AS outer_exact,
    CASE WHEN inner_chain AND m_net_exact = 1 AND ilo IS NOT NULL
              THEN COALESCE(m_net_lo, 0) + ilo - COALESCE(m_lo, 0)
         ELSE m_net_lo END          AS inner_lo,
    CASE WHEN inner_chain AND m_net_exact = 1 AND ihi IS NOT NULL
              THEN COALESCE(m_net_lo, 0) + ihi - COALESCE(m_lo, 0)
         ELSE m_net_hi END          AS inner_hi,
    CASE WHEN inner_chain OR NOT c_narrows THEN m_net_exact
         ELSE 0 END                 AS inner_exact,
    CASE WHEN outer_net_id IS NULL THEN NULL
         WHEN conn_kind = 'expression_operand'
              THEN 0
         ELSE (c_map AND m_map) END AS map_exact,
    file_id, line, col
FROM arc;

-- One directed dependency edge. This is the graph contract: fact-layer
-- exactness flags are normalized into a mapping precision independent of the
-- RTL semantic kind. Whole exact ends become explicit [0,width-1] ranges, so
-- every exact edge has two concrete, equal-width windows. Inexact edges keep
-- any conservative range the producer knows; NULL means that side cannot be
-- narrowed further statically, not that the dependency is absent.
CREATE VIEW v_trace_edge AS
WITH dep_normalized AS (
    SELECT
        d.id,
        d.src_net_id,
        d.tgt_net_id,
        d.stmt_id,
        d.assign_operand_id,
        d.stmt_target_id,
        d.expr_ref_id,
        d.branch_id,
        d.call_site_id,
        d.prim_id,
        d.dep_kind,
        d.src_exact,
        d.tgt_exact,
        d.map_exact,
        CASE WHEN d.src_lo IS NOT NULL THEN d.src_lo
             WHEN d.src_net_id IS NOT NULL AND d.src_exact = 1
                  AND sn.width > 0 THEN 0 END AS norm_src_lo,
        CASE WHEN d.src_hi IS NOT NULL THEN d.src_hi
             WHEN d.src_net_id IS NOT NULL AND d.src_exact = 1
                  AND sn.width > 0 THEN sn.width - 1 END AS norm_src_hi,
        CASE WHEN d.tgt_lo IS NOT NULL THEN d.tgt_lo
             WHEN d.tgt_exact = 1 AND tn.width > 0 THEN 0 END AS norm_dst_lo,
        CASE WHEN d.tgt_hi IS NOT NULL THEN d.tgt_hi
             WHEN d.tgt_exact = 1 AND tn.width > 0 THEN tn.width - 1 END AS norm_dst_hi,
        COALESCE(s.file_id, cs.file_id) AS stmt_file_id,
        COALESCE(s.line, cs.line) AS stmt_line,
        COALESCE(s.col, cs.col) AS stmt_col,
        p.file_id AS prim_file_id,
        p.line AS prim_line,
        p.col AS prim_col
    FROM net_dep d
    JOIN net tn ON tn.id = d.tgt_net_id
    LEFT JOIN net sn ON sn.id = d.src_net_id
    LEFT JOIN stmt s ON s.id = d.stmt_id
    LEFT JOIN prim p ON p.id = d.prim_id
    LEFT JOIN call_site cs ON cs.id = d.call_site_id AND d.stmt_id IS NULL
)
SELECT
    d.id                     AS edge_id,
    'net_dep'                AS edge_source,
    d.src_net_id             AS src_net_id,
    d.tgt_net_id             AS dst_net_id,
    d.norm_src_lo            AS src_lo,
    d.norm_src_hi            AS src_hi,
    d.norm_dst_lo            AS dst_lo,
    d.norm_dst_hi            AS dst_hi,
    CASE WHEN d.src_net_id IS NOT NULL
                   AND d.map_exact = 1
                   AND d.src_exact = 1 AND d.tgt_exact = 1
                   AND d.norm_src_lo IS NOT NULL AND d.norm_src_hi IS NOT NULL
                   AND d.norm_dst_lo IS NOT NULL AND d.norm_dst_hi IS NOT NULL
                   AND d.norm_src_hi - d.norm_src_lo =
                       d.norm_dst_hi - d.norm_dst_lo
         THEN 'exact' ELSE 'inexact' END AS map_kind,
    d.dep_kind               AS edge_kind,
    d.id                     AS dep_id,
    NULL                     AS conn_arc_id,
    d.stmt_id                AS stmt_id,
    d.assign_operand_id      AS assign_operand_id,
    d.stmt_target_id         AS stmt_target_id,
    d.expr_ref_id            AS expr_ref_id,
    d.branch_id              AS branch_id,
    d.call_site_id           AS call_site_id,
    d.prim_id                AS prim_id,
    f.path                   AS file_path,
    COALESCE(d.stmt_line, d.prim_line) AS src_line,
    COALESCE(d.stmt_col, d.prim_col)   AS src_col
FROM dep_normalized d
LEFT JOIN file f ON f.id = COALESCE(d.stmt_file_id, d.prim_file_id)

UNION ALL

SELECT
    a.id                     AS edge_id,
    'conn_arc'               AS edge_source,
    a.src_net_id             AS src_net_id,
    a.dst_net_id             AS dst_net_id,
    a.src_lo                 AS src_lo,
    a.src_hi                 AS src_hi,
    a.dst_lo                 AS dst_lo,
    a.dst_hi                 AS dst_hi,
    a.map_kind               AS map_kind,
    CASE WHEN c.conn_kind = 'expression_operand'
         THEN 'connection_expression' ELSE 'connection' END AS edge_kind,
    NULL                     AS dep_id,
    a.id                     AS conn_arc_id,
    NULL                     AS stmt_id,
    NULL                     AS assign_operand_id,
    NULL                     AS stmt_target_id,
    NULL                     AS expr_ref_id,
    NULL                     AS branch_id,
    NULL                     AS call_site_id,
    NULL                     AS prim_id,
    f.path                   AS file_path,
    c.line                   AS src_line,
    c.col                    AS src_col
FROM conn_arc a
JOIN net_conn c ON c.id = a.conn_id
LEFT JOIN file f ON f.id = c.file_id;

-- Every direct driving arc of signal_net, one row each. Branches, told
-- apart by driver_kind:
--
--   data / control / primitive / procedure   a net_dep row, kind carried
--                       through for named sources.
--   connection          the hierarchy crossing: for input/inout/ref, the
--                       parent-side net drives the child's internal net;
--                       for output/inout/ref, the internal net drives the
--                       parent's. inout and ref arc both ways, one row
--                       each. An external tie whose reference resolved
--                       crosses the same way, its far net as the outer
--                       end. Interface bindings do not arc.
--   connection_expression  the actual is an expression; each net it reads
--                       drives the internal net at range granularity.
--   unevaluated         an expression without a net or proven integral value.
--   constant            a tie-off or a constant RHS: driver_net_id NULL,
--                       and every driver_* column NULL with it.
--   external            the source is a reference this export has no net
--                       row for -- a `$unit` item, an upward name whose
--                       search declined. The signal IS driven; driver_net_id
--                       is NULL because the driver has no row, not because
--                       it does not exist, and src_hier_ref_id on the
--                       dependency names the reference (path, location,
--                       resolution NULL). The driver window survives: the
--                       referenced object's bits are real even when
--                       unnamed here. Kept apart from 'constant' so
--                       "tied off" and "driven from outside the model"
--                       stay different answers -- the silence this kind
--                       replaces reported such targets as undriven.
--   alias               an alias statement binds the two nets into one
--                       object. It has no direction, so both nets appear
--                       as each other's driver and each other's load; the
--                       kind is what keeps it out of a multiple-driver
--                       count, where it would otherwise look like a second
--                       assignment.
--   system_task         a system task wrote the argument: $readmemh into a
--                       memory, $sscanf or $value$plusargs into a variable,
--                       $cast into its destination. The signal IS driven --
--                       reporting no driver said the design never wrote it
--                       -- but the source is a file or a plusarg, outside
--                       anything this schema names, so driver_net_id is
--                       NULL like a constant's and the kind keeps the two
--                       apart. stmt_id names the call.
--   terminal            the design boundary: a root input/inout/ref
--                       terminal drives the net it stands for. No driver
--                       net exists -- the world outside is the driver --
--                       and term_id names the pin, so "undriven" and
--                       "reaches the boundary" stay distinct answers.
--                       Every driver_* column is NULL, map_exact with
--                       them: there is no end to describe or correspond
--                       with, and the whole point of the null-source
--                       discipline is that a range beside a driver that
--                       does not exist is a claim about nothing. The
--                       terminal's own window is in v_term_map.
--
-- An unconnected terminal contributes no row.
--
-- driver_ref is how the driving end was SPELLED when it was reached by a
-- hierarchical name, and NULL when it was not -- one meaning wherever the
-- far end has a spelling. On a dependency it is that dependency's
-- src_hier_ref_id path: for a resolved reference (`assign q = u.x`) beside
-- the net it landed on, and for an 'external' one instead of a net, where
-- it is the ONLY name there is and the row was not self-sufficient without
-- it -- the path lived on a hier_ref the consumer had to reach through
-- dep_id, outside the views that were the whole contract. On a crossing
-- whose tie resolved (`.p(u.g[7:4])`) it is what the instantiation wrote,
-- and only on the arc whose DRIVER is that resolved net: the other
-- direction of the same tie names it as the signal, not the driver.
-- v_hier_ref holds the rest of the reference -- access, resolution, window,
-- location -- for the questions one denormalised column should not answer.
CREATE VIEW v_driver AS
SELECT
    d.tgt_net_id             AS signal_net_id,
    tn.inst_id               AS signal_inst_id,
    tn.name                  AS signal_name,
    th.path                  AS signal_ref,
    d.tgt_lo                 AS signal_lo,
    d.tgt_hi                 AS signal_hi,
    d.tgt_exact              AS signal_exact,
    d.src_net_id             AS driver_net_id,
    sn.inst_id               AS driver_inst_id,
    sn.name                  AS driver_name,
    sh.path                  AS driver_ref,
    d.src_lo                 AS driver_lo,
    d.src_hi                 AS driver_hi,
    d.src_exact              AS driver_exact,
    -- An expression without a net source can still be dynamic.
    CASE WHEN d.src_net_id IS NOT NULL THEN d.dep_kind
         WHEN d.src_hier_ref_id IS NOT NULL THEN 'external'
         WHEN s.stmt_kind = 'system_task' AND d.call_site_id IS s.call_site_id
              THEN 'system_task'
         -- `-> ev` names what it triggers and nothing that feeds it:
         -- the cause is control reaching the statement, which is no
         -- net. Calling that a tie-off would say the event is held at
         -- a constant, the opposite of what a trigger does.
         WHEN s.stmt_kind = 'trigger' AND d.call_site_id IS s.call_site_id
              THEN 'trigger'
         WHEN d.dep_kind != 'data' THEN d.dep_kind
         WHEN d.constant_repr_id IS NOT NULL THEN 'constant'
         ELSE 'unevaluated' END AS driver_kind,
    d.id                     AS dep_id,
    NULL                     AS conn_id,
    d.stmt_id                AS stmt_id,
    d.prim_id                AS prim_id,
    NULL                     AS term_id,
    d.map_exact              AS map_exact,
    -- The normalized precision v_trace_edge publishes, from the same three
    -- facts: a whole exact end counts as its net's width, so an exact
    -- whole-to-whole map is exact rather than the widened bound a consumer
    -- reaches by trusting map_exact alone. The verifier holds this equal to
    -- v_trace_edge for the same net_dep.
    CASE WHEN d.src_net_id IS NOT NULL AND d.map_exact = 1
              AND d.src_exact = 1 AND d.tgt_exact = 1
              AND COALESCE(d.src_hi - d.src_lo + 1, sn.width) > 0
              AND COALESCE(d.src_hi - d.src_lo + 1, sn.width)
                  = COALESCE(d.tgt_hi - d.tgt_lo + 1, tn.width)
         THEN 'exact' ELSE 'inexact' END AS map_kind,
    d.call_site_id           AS call_site_id,
    f.path                   AS file_path,
    sf.path                  AS src_path,
    COALESCE(s.line, p.line, cs.line) AS src_line,
    COALESCE(s.col, p.col, cs.col)    AS src_col
FROM net_dep d
JOIN net tn              ON tn.id = d.tgt_net_id
LEFT JOIN net sn         ON sn.id = d.src_net_id
LEFT JOIN hier_ref sh    ON sh.id = d.src_hier_ref_id
LEFT JOIN hier_ref th    ON th.id = d.tgt_hier_ref_id
LEFT JOIN stmt s         ON s.id = d.stmt_id
LEFT JOIN prim p    ON p.id = d.prim_id
LEFT JOIN call_site cs ON cs.id = d.call_site_id AND d.stmt_id IS NULL
LEFT JOIN file f ON f.id = COALESCE(s.file_id, p.file_id, cs.file_id)
LEFT JOIN src_file sf ON sf.id = f.src_file_id
UNION ALL
SELECT
    a.inner_net_id, innet.inst_id, innet.name, NULL,
    a.inner_lo, a.inner_hi, a.inner_exact,
    a.outer_net_id, outnet.inst_id, outnet.name, a.outer_ref,
    a.outer_lo, a.outer_hi, a.outer_exact,
    CASE a.conn_kind
         WHEN 'expression_operand' THEN 'connection_expression'
         WHEN 'constant'           THEN 'constant'
         WHEN 'unevaluated'        THEN 'unevaluated'
         ELSE 'connection' END,
    NULL, a.conn_id, NULL, NULL, NULL,
    -- The physical arc carries the normalized precision; the driver of this
    -- crossing is the outer end, so the arc runs outer -> inner. A constant
    -- tie-off has no arc and stays inexact.
    a.map_exact, COALESCE(ca.map_kind, 'inexact'), NULL,
    f.path, sf.path, a.line, a.col
FROM v_conn_arc a
JOIN net innet           ON innet.id = a.inner_net_id
LEFT JOIN net outnet     ON outnet.id = a.outer_net_id
LEFT JOIN conn_arc ca    ON ca.conn_id = a.conn_id AND ca.term_map_id = a.term_map_id
                        AND ca.src_net_id = a.outer_net_id
                        AND ca.dst_net_id = a.inner_net_id
LEFT JOIN file f         ON f.id = a.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE a.direction IN ('input', 'inout', 'ref')
UNION ALL
SELECT
    a.outer_net_id, outnet.inst_id, outnet.name, a.outer_ref,
    a.outer_lo, a.outer_hi, a.outer_exact,
    a.inner_net_id, innet.inst_id, innet.name, NULL,
    a.inner_lo, a.inner_hi, a.inner_exact,
    'connection',
    NULL, a.conn_id, NULL, NULL, NULL,
    -- Output-like crossing: the inner end drives, so the arc runs
    -- inner -> outer.
    a.map_exact, COALESCE(ca.map_kind, 'inexact'), NULL,
    f.path, sf.path, a.line, a.col
FROM v_conn_arc a
JOIN net innet           ON innet.id = a.inner_net_id
JOIN net outnet          ON outnet.id = a.outer_net_id
LEFT JOIN conn_arc ca    ON ca.conn_id = a.conn_id AND ca.term_map_id = a.term_map_id
                        AND ca.src_net_id = a.inner_net_id
                        AND ca.dst_net_id = a.outer_net_id
LEFT JOIN file f         ON f.id = a.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE a.direction IN ('output', 'inout', 'ref')
  AND a.conn_kind IN ('signal', 'external_reference')
UNION ALL
SELECT
    m.inner_net_id, n.inst_id, n.name, NULL,
    m.inner_lo, m.inner_hi, m.inner_exact,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    'terminal',
    NULL, NULL, NULL, NULL, t.id,
    NULL, 'inexact', NULL,
    f.path, sf.path, t.line, t.col
FROM term_map m
JOIN term t              ON t.id = m.term_id
JOIN tree_node r         ON r.id = t.inst_id AND r.node_kind = 'root'
JOIN net n               ON n.id = m.inner_net_id
LEFT JOIN file f         ON f.id = t.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE t.direction IN ('input', 'inout', 'ref');

-- Every recorded read of signal_net, one row each -- in-module reads and
-- the boundary crossing alike. load_kind:
--
--   dataflow      a net_dep row: the signal feeds a target. dep_kind carries
--                 which of data/control/primitive/procedure/alias, so the
--                 fold into 'dataflow' costs no rejoin.
--   connection    the crossing reads it: a parent net feeding an
--                 input/inout/ref terminal, an internal net feeding an
--                 output/inout/ref one, or a resolved external tie either
--                 way. load_net is the far side.
--   sensitivity   a procedure triggers on it (proc_event, or an expr_ref
--                 with role='event' when the expression was not plain).
--   wait          a procedure suspends on it (proc_event, or role='wait').
--   statement     a statement reads it and writes nothing this instance
--                 names: an assertion, a $display or a call argument whose
--                 statement has no local target.
--                 load_* are all NULL -- a real reader, no nameable target.
--   condition     a level reads it and gates nothing this instance names.
--                 The read belongs to the level, so stmt_id is NULL and
--                 branch_id names it -- `if (c) ;` is the whole of this
--                 case.
--   terminal      the design boundary: a root output/inout/ref terminal
--                 reads the net it stands for. load_* are NULL and
--                 term_id names the pin, so "unused" and "reaches the
--                 boundary" stay distinct answers.
--
-- One read, one row: an expr_ref or assign_operand that a net_dep row
-- already carries into 'dataflow' is not repeated as 'statement' -- the
-- NOT EXISTS guards are that rule, and the verifier re-derives the counts.
--
-- call_site_id identifies the body expansion that produced the read.
-- Condition rows take it from branch; statement reads take it from stmt.
-- Crossing and terminal rows keep NULL.
--
-- load_ref is v_driver's driver_ref with the ends exchanged: how the LOAD
-- end was spelled when it was reached by a hierarchical name, NULL when it
-- was not. A dataflow row takes it from the dependency's target reference
-- (`tb.glob = sig` reads sig into a name this instance does not own), a
-- crossing from the resolved tie on whichever side is the load. The
-- 'statement' branch never carries one: a read whose statement writes
-- outward has as many outward targets as the statement has, and pairing the
-- read with them is the cross product that would cost this view its one
-- row per read.
CREATE VIEW v_load AS
SELECT
    d.src_net_id             AS signal_net_id,
    sn.inst_id               AS signal_inst_id,
    sn.name                  AS signal_name,
    sh.path                  AS signal_ref,
    d.src_lo                 AS signal_lo,
    d.src_hi                 AS signal_hi,
    d.src_exact              AS signal_exact,
    d.tgt_net_id             AS load_net_id,
    tn.inst_id               AS load_inst_id,
    tn.name                  AS load_name,
    th.path                  AS load_ref,
    d.tgt_lo                 AS load_lo,
    d.tgt_hi                 AS load_hi,
    d.tgt_exact              AS load_exact,
    CASE WHEN d.dep_kind = 'alias' THEN 'alias'
         ELSE 'dataflow' END AS load_kind,
    -- The dependency's own semantic kind, which load_kind folds into
    -- 'dataflow'. A consumer distinguishes a data read from a control read
    -- here instead of rejoining net_dep on dep_id. NULL on every branch that
    -- is not a net_dep row.
    d.dep_kind               AS dep_kind,
    d.id                     AS dep_id,
    NULL                     AS conn_id,
    d.stmt_id                AS stmt_id,
    s.proc_id                AS proc_id,
    NULL                     AS term_id,
    d.map_exact              AS map_exact,
    -- Same normalized precision as v_driver and v_trace_edge for this dep.
    CASE WHEN d.src_net_id IS NOT NULL AND d.map_exact = 1
              AND d.src_exact = 1 AND d.tgt_exact = 1
              AND COALESCE(d.src_hi - d.src_lo + 1, sn.width) > 0
              AND COALESCE(d.src_hi - d.src_lo + 1, sn.width)
                  = COALESCE(d.tgt_hi - d.tgt_lo + 1, tn.width)
         THEN 'exact' ELSE 'inexact' END AS map_kind,
    d.call_site_id           AS call_site_id,
    d.branch_id              AS branch_id,
    f.path                   AS file_path,
    sf.path                  AS src_path,
    COALESCE(s.line, p.line, cs.line) AS src_line,
    COALESCE(s.col, p.col, cs.col)    AS src_col
FROM net_dep d
JOIN net sn              ON sn.id = d.src_net_id
JOIN net tn              ON tn.id = d.tgt_net_id
LEFT JOIN hier_ref th    ON th.id = d.tgt_hier_ref_id
LEFT JOIN hier_ref sh    ON sh.id = d.src_hier_ref_id
LEFT JOIN stmt s         ON s.id = d.stmt_id
LEFT JOIN prim p    ON p.id = d.prim_id
LEFT JOIN call_site cs ON cs.id = d.call_site_id AND d.stmt_id IS NULL
LEFT JOIN file f ON f.id = COALESCE(s.file_id, p.file_id, cs.file_id)
LEFT JOIN src_file sf ON sf.id = f.src_file_id
UNION ALL
SELECT
    a.outer_net_id, outnet.inst_id, outnet.name, a.outer_ref,
    a.outer_lo, a.outer_hi, a.outer_exact,
    a.inner_net_id, innet.inst_id, innet.name, NULL,
    a.inner_lo, a.inner_hi, a.inner_exact,
    'connection',
    NULL,
    NULL, a.conn_id, NULL, NULL, NULL,
    a.map_exact, COALESCE(ca.map_kind, 'inexact'), NULL,
    NULL,
    f.path, sf.path, a.line, a.col
FROM v_conn_arc a
JOIN net outnet          ON outnet.id = a.outer_net_id
JOIN net innet           ON innet.id = a.inner_net_id
LEFT JOIN conn_arc ca    ON ca.conn_id = a.conn_id AND ca.term_map_id = a.term_map_id
                        AND ca.src_net_id = a.outer_net_id
                        AND ca.dst_net_id = a.inner_net_id
LEFT JOIN file f         ON f.id = a.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE a.direction IN ('input', 'inout', 'ref')
UNION ALL
SELECT
    a.inner_net_id, innet.inst_id, innet.name, NULL,
    a.inner_lo, a.inner_hi, a.inner_exact,
    a.outer_net_id, outnet.inst_id, outnet.name, a.outer_ref,
    a.outer_lo, a.outer_hi, a.outer_exact,
    'connection',
    NULL,
    NULL, a.conn_id, NULL, NULL, NULL,
    a.map_exact, COALESCE(ca.map_kind, 'inexact'), NULL,
    NULL,
    f.path, sf.path, a.line, a.col
FROM v_conn_arc a
JOIN net innet           ON innet.id = a.inner_net_id
JOIN net outnet          ON outnet.id = a.outer_net_id
LEFT JOIN conn_arc ca    ON ca.conn_id = a.conn_id AND ca.term_map_id = a.term_map_id
                        AND ca.src_net_id = a.inner_net_id
                        AND ca.dst_net_id = a.outer_net_id
LEFT JOIN file f         ON f.id = a.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE a.direction IN ('output', 'inout', 'ref')
  AND a.conn_kind IN ('signal', 'external_reference')
UNION ALL
SELECT
    pe.net_id, n.inst_id, n.name, NULL,
    NULL, NULL, 1,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    pe.event_kind,
    NULL,
    NULL, NULL, pe.stmt_id, pe.proc_id, NULL, NULL, 'inexact', s.call_site_id,
    NULL,
    f.path, sf.path, pe.line, pe.col
FROM proc_event pe
JOIN net n               ON n.id = pe.net_id
LEFT JOIN stmt s         ON s.id = pe.stmt_id
LEFT JOIN file f         ON f.id = pe.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
UNION ALL
SELECT
    e.net_id, n.inst_id, n.name, NULL,
    e.lo, e.hi, e.is_exact,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    CASE e.role WHEN 'wait' THEN 'wait'
                WHEN 'event' THEN 'sensitivity'
                ELSE 'statement' END,
    NULL,
    NULL, NULL, e.stmt_id, s.proc_id, NULL, NULL, 'inexact', s.call_site_id,
    NULL,
    f.path, sf.path, s.line, s.col
FROM expr_ref e
JOIN net n               ON n.id = e.net_id
JOIN stmt s              ON s.id = e.stmt_id
LEFT JOIN file f         ON f.id = s.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE e.role IN ('assertion', 'wait', 'event', 'system_task')
   OR NOT EXISTS (SELECT 1 FROM net_dep d WHERE d.expr_ref_id = e.id)
UNION ALL
-- A condition that gates nothing this instance names. The dependency rows
-- carry the rest into 'dataflow', so the guard is the same one the reads
-- above use: a level's read of a net is repeated here only when no
-- dependency came out of that pair.
SELECT
    r.net_id, n.inst_id, n.name, NULL,
    r.lo, r.hi, r.is_exact,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    'condition',
    NULL,
    NULL, NULL, NULL, b.proc_id, NULL, NULL, 'inexact', b.call_site_id,
    r.branch_id,
    f.path, sf.path, b.line, b.col
FROM branch_ref r
JOIN net n               ON n.id = r.net_id
JOIN branch b            ON b.id = r.branch_id
LEFT JOIN file f         ON f.id = b.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE NOT EXISTS (SELECT 1 FROM net_dep d
                  WHERE d.branch_id = r.branch_id AND d.src_net_id = r.net_id)
UNION ALL
SELECT
    o.net_id, n.inst_id, n.name, NULL,
    o.lo, o.hi, o.is_exact,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    'statement',
    NULL,
    NULL, NULL, o.stmt_id, s.proc_id, NULL, NULL, 'inexact', s.call_site_id,
    NULL,
    f.path, sf.path, s.line, s.col
FROM assign_operand o
JOIN net n               ON n.id = o.net_id
JOIN stmt s              ON s.id = o.stmt_id
LEFT JOIN file f         ON f.id = s.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE NOT EXISTS (SELECT 1 FROM net_dep d WHERE d.assign_operand_id = o.id)
UNION ALL
SELECT
    m.inner_net_id, n.inst_id, n.name, NULL,
    m.inner_lo, m.inner_hi, m.inner_exact,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    'terminal',
    NULL,
    NULL, NULL, NULL, NULL, t.id, NULL, 'inexact', NULL,
    NULL,
    f.path, sf.path, t.line, t.col
FROM term_map m
JOIN term t              ON t.id = m.term_id
JOIN tree_node r         ON r.id = t.inst_id AND r.node_kind = 'root'
JOIN net n               ON n.id = m.inner_net_id
LEFT JOIN file f         ON f.id = t.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
WHERE t.direction IN ('output', 'inout', 'ref');

-- One row per stmt: the statement object. Targets and operands are
-- v_stmt_target / v_stmt_operand rows keyed on stmt_id --
-- one statement is ONE row here no matter how many targets it writes.
--
-- call_site_id is the body expansion this statement was walked for, the
-- same tag v_net_dep and the two directional views carry, so the documented
-- context-sensitive recipe -- "follow only the rows of one call's site" --
-- is executable for a walk that starts at a statement rather than at a
-- dependency.
CREATE VIEW v_stmt AS
SELECT
    s.id                    AS stmt_id,
    s.inst_id               AS inst_id,
    i.module_id             AS module_id,
    m.name                  AS module_name,
    s.scope_node_id         AS scope_node_id,
    s.proc_id               AS proc_id,
    s.ordinal               AS ordinal,
    s.sequence              AS sequence,
    s.stmt_kind             AS stmt_kind,
    s.construct             AS construct,
    s.assign_kind           AS assign_kind,
    s.delay                 AS delay,
    s.dropped_operand_count AS dropped_operand_count,
    s.call_site_id          AS call_site_id,
    s.branch_id             AS branch_id,
    f.path                  AS file_path,
    sf.path                 AS src_path,
    s.line                  AS src_line,
    s.col                   AS src_col,
    s.end_line              AS src_end_line,
    s.end_col               AS src_end_col
FROM stmt s
JOIN inst i              ON i.id = s.inst_id
LEFT JOIN module m       ON m.id = i.module_id
LEFT JOIN file f         ON f.id = s.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per stmt_target -- an lvalue, which is not the same thing as a
-- write. target_kind says which, in the vocabulary v_net_attachment already
-- contracts for the same three storage cases:
--
--   written_by       an assignment, a system task, or a subroutine call
--                    writing its output or inout actual writes the net.
--   release_target   a `release`/`deassign` names its lvalue and drives
--                    NOTHING; the extractor gives it a target row and
--                    deliberately no dependency, so this table is the only
--                    place it appears -- and, without this column, the only
--                    way to mistake it for a driver.
--   alias_binding    an `alias` statement binds the net into one object
--                    with another. Same storage, no write; v_driver keeps
--                    it out of a driver count by kind, and this does the
--                    same for a consumer starting from the statement side.
--
-- The CASE is v_net_attachment's, expression for expression; the verifier
-- holds the two equal per target row, so the repetition cannot drift. It
-- costs a join against stmt's primary key and no fan-out. v_stmt_operand
-- has no counterpart: a read is a read whatever statement makes it.
--
-- call_site_id is the statement's, carried here so the row answers on its
-- own which expansion wrote this net. The statement layer is where the
-- question bites hardest -- one body walked for N calls is N sets of these
-- rows over one set of formal nets.
CREATE VIEW v_stmt_target AS
SELECT
    a.id       AS target_id,
    a.stmt_id  AS stmt_id,
    a.ordinal  AS ordinal,
    a.net_id   AS net_id,
    n.name     AS net_name,
    CASE WHEN s.stmt_kind = 'release' THEN 'release_target'
         WHEN s.stmt_kind = 'alias'   THEN 'alias_binding'
         ELSE 'written_by' END AS target_kind,
    a.lo       AS lo,
    a.hi       AS hi,
    a.is_exact AS is_exact,
    s.call_site_id AS call_site_id
FROM stmt_target a
JOIN net n ON n.id = a.net_id
JOIN stmt s ON s.id = a.stmt_id;

-- One row per assign_operand. call_site_id is its statement's, for the
-- reason v_stmt carries one: a body called from N sites is N sets of these
-- rows over one set of formal nets, and without the tag on the row itself a
-- consumer starting here cannot tell the sets apart -- it would have to
-- rejoin v_stmt for a column that statement already knows.
CREATE VIEW v_stmt_operand AS
SELECT
    o.id       AS operand_id,
    o.stmt_id  AS stmt_id,
    o.ordinal  AS ordinal,
    o.net_id   AS net_id,
    n.name     AS net_name,
    o.lo       AS lo,
    o.hi       AS hi,
    o.is_exact AS is_exact,
    s.call_site_id AS call_site_id
FROM assign_operand o
JOIN net n ON n.id = o.net_id
JOIN stmt s ON s.id = o.stmt_id;

-- Only explicit header events classify a procedure. An expression event
-- counts even without a single net; a wait in the body never does.
CREATE VIEW v_proc AS
SELECT
    p.id               AS proc_id,
    p.inst_id          AS inst_id,
    p.scope_node_id    AS scope_node_id,
    p.proc_kind        AS proc_kind,
    p.ordinal          AS ordinal,
    p.sensitivity_kind AS sensitivity_kind,
    CASE WHEN p.sensitivity_kind = 'explicit' THEN
        CASE WHEN EXISTS (SELECT 1 FROM proc_event e
                          WHERE e.proc_id = p.id AND e.event_kind = 'sensitivity'
                            AND e.edge_kind IS NOT NULL)
             THEN CASE WHEN EXISTS (SELECT 1 FROM proc_event e
                                    WHERE e.proc_id = p.id AND e.event_kind = 'sensitivity'
                                      AND e.edge_kind IS NULL)
                       THEN 'mixed' ELSE 'edge' END
             WHEN EXISTS (SELECT 1 FROM proc_event e
                          WHERE e.proc_id = p.id AND e.event_kind = 'sensitivity'
                            AND e.edge_kind IS NULL)
             THEN 'level' END
    END                AS trigger_kind,
    f.path             AS file_path,
    sf.path            AS src_path,
    p.line             AS src_line,
    p.col              AS src_col
FROM proc p
LEFT JOIN file f      ON f.id = p.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One direct assignment target per occurrence. Its data dependency belongs
-- to the statement's own expansion (both NULL outside a call). A constant
-- argument also has a data row, but in the callee's expansion. Copy-back
-- has a procedure row or, for two outward ends, only a reference.
CREATE VIEW v_proc_write AS
SELECT
    t.id           AS target_id,
    CAST(NULL AS INTEGER) AS hier_ref_id,
    t.stmt_id      AS stmt_id,
    t.net_id       AS net_id,
    t.lo           AS lo,
    t.hi           AS hi,
    t.is_exact     AS is_exact,
    s.proc_id      AS proc_id,
    p.proc_kind    AS proc_kind,
    p.trigger_kind AS trigger_kind,
    s.assign_kind  AS assign_kind,
    s.construct    AS construct,
    s.branch_id    AS branch_id,
    s.call_site_id AS call_site_id,
    p.inst_id      AS inst_id,
    n.inst_id      AS net_inst_id,
    n.name         AS net_name
FROM stmt_target t
JOIN stmt s   ON s.id = t.stmt_id
JOIN v_proc p ON p.proc_id = s.proc_id
JOIN net n    ON n.id = t.net_id
WHERE s.stmt_kind = 'assignment'
  AND EXISTS (SELECT 1 FROM net_dep d
              WHERE d.stmt_target_id = t.id AND d.dep_kind = 'data'
                AND d.call_site_id IS s.call_site_id)
UNION ALL
SELECT
    CAST(NULL AS INTEGER), h.id, h.stmt_id, h.resolved_net_id, h.lo, h.hi, h.is_exact,
    s.proc_id, p.proc_kind, p.trigger_kind, s.assign_kind, s.construct,
    s.branch_id, s.call_site_id, p.inst_id, n.inst_id, n.name
FROM hier_ref h
JOIN stmt s   ON s.id = h.stmt_id
JOIN v_proc p ON p.proc_id = s.proc_id
JOIN net n    ON n.id = h.resolved_net_id
WHERE s.stmt_kind = 'assignment'
  AND h.access = 'write' AND h.resolved_net_id IS NOT NULL
  AND EXISTS (SELECT 1 FROM net_dep d
              WHERE d.tgt_hier_ref_id = h.id AND d.dep_kind = 'data'
                AND d.call_site_id IS s.call_site_id);

-- Header events have no statement. Waits belong to statements in the body.
-- edge_kind is NULL for a level-sensitive event written explicitly;
-- net_id is NULL when the event expression is not a plain net.
CREATE VIEW v_proc_event AS
SELECT
    e.id          AS proc_event_id,
    e.proc_id     AS proc_id,
    p.inst_id     AS inst_id,
    p.proc_kind   AS proc_kind,
    e.stmt_id     AS stmt_id,
    e.net_id      AS net_id,
    n.name        AS net_name,
    e.event_kind  AS event_kind,
    e.edge_kind   AS edge_kind,
    f.path        AS file_path,
    sf.path       AS src_path,
    e.line        AS src_line,
    e.col         AS src_col
FROM proc_event e
JOIN proc p              ON p.id = e.proc_id
LEFT JOIN net n          ON n.id = e.net_id
LEFT JOIN file f         ON f.id = e.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- Everything touching one net, one row per attachment: the structural
-- adjacency that v_driver/v_load answer directionally, answered flatly --
-- "what hangs off this net". attachment_kind names the relation, and
-- exactly ONE of the typed id columns points at that relation's own
-- row -- the same exclusive-arc shape net_dep uses, rather than one
-- polymorphic id whose meaning a consumer had to reconstruct from the
-- kind. The typed column each kind fills:
--
--   terminal_inside     term_map_id  term_map: the net stands behind a
--                                    terminal of its own instance.
--   actual_outside      conn_id      net_conn: the net is wired to a
--                                    child's terminal, named directly
--                                    (outer_net_id) or through a resolved
--                                    external tie (`.p(u.g[7:4])`). One
--                                    terminal takes several segments --
--                                    `.q({2{r}})` tiles it twice -- so the
--                                    terminal is not the row, the
--                                    connection is.
--   written_by          stmt_target_id   stmt_target of an assignment, a
--                                    system-task write, or a call writing
--                                    its output actual.
--   release_target      stmt_target_id   stmt_target of a
--                                    `release`/`deassign`. Same storage,
--                                    but the statement drives NOTHING --
--                                    a separate kind so "what writes this
--                                    net" excludes it, as no net_dep does.
--   read_by             assign_operand_id
--   condition           branch_ref_id  a level's own read of its
--                                    condition. stmt_id is NULL: the read
--                                    belongs to the level, not to the
--                                    statements under it.
--   statement_read      expr_ref_id  an expr_ref, whatever its role.
--   event               proc_event_id  proc_event: a procedure triggers
--                                    or waits on it. One procedure takes
--                                    several events on one net, so the
--                                    procedure is not the row either.
--   dep_in / dep_out    dep_id       net_dep, by end.
--   named_from_outside  hier_ref_id  a resolved hier_ref lands on it.
--
-- lo/hi/exact are THIS net's window in the attachment (whole, exact, for
-- an event); stmt_id is set where a statement exists. Each branch is one
-- base selection, reconcilable by count; a point query by net_id seeks on
-- every branch; and the verifier holds that exactly one typed id is
-- non-null per row and is the one attachment_kind implies.
CREATE VIEW v_net_attachment AS
SELECT m.inner_net_id AS net_id, n.inst_id AS inst_id, n.name AS net_name,
       'terminal_inside' AS attachment_kind,
       m.inner_lo AS lo, m.inner_hi AS hi, m.inner_exact AS is_exact,
       NULL AS stmt_id,
       m.id AS term_map_id, NULL AS conn_id, NULL AS stmt_target_id,
       NULL AS assign_operand_id,
       NULL AS expr_ref_id, NULL AS proc_event_id, NULL AS dep_id,
       NULL AS hier_ref_id, NULL AS branch_ref_id
FROM term_map m JOIN net n ON n.id = m.inner_net_id
UNION ALL
SELECT c.outer_net_id, n.inst_id, n.name, 'actual_outside',
       c.outer_lo, c.outer_hi, c.outer_exact, NULL,
       NULL, c.id, NULL, NULL, NULL, NULL, NULL, NULL, NULL
FROM net_conn c JOIN net n ON n.id = c.outer_net_id
WHERE c.outer_net_id IS NOT NULL
UNION ALL
-- The far side of a resolved external tie: the same wiring fact as a plain
-- signal connection, but the net lives in another instance and the window
-- lives on the hier_ref. Without this branch the crossing a `.p(u.g[7:4])`
-- makes would show up only as named_from_outside, and "which child pin does
-- this net feed" would answer nothing for a resolved external tie.
SELECT h.resolved_net_id, n.inst_id, n.name, 'actual_outside',
       h.lo, h.hi, h.is_exact, NULL,
       NULL, c.id, NULL, NULL, NULL, NULL, NULL, NULL, NULL
FROM net_conn c
JOIN hier_ref h ON h.id = c.outer_hier_ref_id
JOIN net n ON n.id = h.resolved_net_id
WHERE h.resolved_net_id IS NOT NULL
UNION ALL
-- `alias_binding` is its own kind for the reason `release_target` is: the
-- storage is a stmt_target row, and the statement does not WRITE the net.
-- An alias has no direction and no driver -- v_driver keeps it out of the
-- driver count by giving it driver_kind='alias', and the doc's rule that
-- "kinds keep counts right" only held on that side. Here every alias side
-- was reported as written, so the same database answered "who writes this
-- net" two ways, and named nets that no assignment in the design touches.
SELECT a.net_id, n.inst_id, n.name,
       CASE WHEN s.stmt_kind = 'release' THEN 'release_target'
            WHEN s.stmt_kind = 'alias'   THEN 'alias_binding'
            ELSE 'written_by' END,
       a.lo, a.hi, a.is_exact, a.stmt_id,
       NULL, NULL, a.id, NULL, NULL, NULL, NULL, NULL, NULL
FROM stmt_target a JOIN net n ON n.id = a.net_id
JOIN stmt s ON s.id = a.stmt_id
UNION ALL
SELECT o.net_id, n.inst_id, n.name, 'read_by',
       o.lo, o.hi, o.is_exact, o.stmt_id,
       NULL, NULL, NULL, o.id, NULL, NULL, NULL, NULL, NULL
FROM assign_operand o JOIN net n ON n.id = o.net_id
UNION ALL
SELECT e.net_id, n.inst_id, n.name, 'statement_read',
       e.lo, e.hi, e.is_exact, e.stmt_id,
       NULL, NULL, NULL, NULL, e.id, NULL, NULL, NULL, NULL
FROM expr_ref e JOIN net n ON n.id = e.net_id
UNION ALL
SELECT r.net_id, n.inst_id, n.name, 'condition',
       r.lo, r.hi, r.is_exact, NULL,
       NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, r.id
FROM branch_ref r JOIN net n ON n.id = r.net_id
UNION ALL
SELECT pe.net_id, n.inst_id, n.name, 'event',
       NULL, NULL, 1, pe.stmt_id,
       NULL, NULL, NULL, NULL, NULL, pe.id, NULL, NULL, NULL
FROM proc_event pe JOIN net n ON n.id = pe.net_id
WHERE pe.net_id IS NOT NULL
UNION ALL
SELECT d.tgt_net_id, n.inst_id, n.name, 'dep_in',
       d.tgt_lo, d.tgt_hi, d.tgt_exact, d.stmt_id,
       NULL, NULL, NULL, NULL, NULL, NULL, d.id, NULL, NULL
FROM net_dep d JOIN net n ON n.id = d.tgt_net_id
UNION ALL
SELECT d.src_net_id, n.inst_id, n.name, 'dep_out',
       d.src_lo, d.src_hi, d.src_exact, d.stmt_id,
       NULL, NULL, NULL, NULL, NULL, NULL, d.id, NULL, NULL
FROM net_dep d JOIN net n ON n.id = d.src_net_id
WHERE d.src_net_id IS NOT NULL
UNION ALL
SELECT h.resolved_net_id, n.inst_id, n.name, 'named_from_outside',
       h.lo, h.hi, h.is_exact, h.stmt_id,
       NULL, NULL, NULL, NULL, NULL, NULL, NULL, h.id, NULL
FROM hier_ref h JOIN net n ON n.id = h.resolved_net_id
WHERE h.resolved_net_id IS NOT NULL;

-- One row per branch: a gating level with its file resolved and its labels
-- gathered. The chain outward is `parent_branch_id`, one step per row --
-- the transitive walk is the consumer's recursive query, as it is for
-- net_dep and call_site.
--
-- labels is the item's evaluated label values in written order, comma
-- separated, for the common read; `branch_label` is the row-per-label form
-- and the only one that tells a NULL value from an absent label. `ordinal`
-- is the arm's position under its case point, NULL on every other level.
CREATE VIEW v_branch AS
SELECT
    b.id               AS branch_id,
    b.inst_id          AS inst_id,
    i.module_id        AS module_id,
    m.name             AS module_name,
    b.parent_branch_id AS parent_branch_id,
    b.depth            AS depth,
    b.ordinal          AS ordinal,
    b.branch_kind      AS branch_kind,
    b.sense            AS sense,
    b.case_kind        AS case_kind,
    b.check_kind       AS check_kind,
    b.static_taken     AS static_taken,
    b.iter_net_id      AS iter_net_id,
    itn.name           AS iter_name,
    b.iter_first       AS iter_first,
    b.iter_step        AS iter_step,
    b.iter_count       AS iter_count,
    b.proc_id          AS proc_id,
    b.call_site_id     AS call_site_id,
    (SELECT group_concat(v, ',') FROM
        (SELECT l.value AS v FROM branch_label l
          WHERE l.branch_id = b.id ORDER BY l.ordinal)) AS labels,
    f.path             AS file_path,
    sf.path            AS src_path,
    b.line             AS src_line,
    b.col              AS src_col,
    b.cond_line        AS cond_line,
    b.cond_col         AS cond_col,
    b.cond_end_line    AS cond_end_line,
    b.cond_end_col     AS cond_end_col,
    EXISTS (SELECT 1 FROM branch_ancestor a
            JOIN branch parent ON parent.id = a.ancestor_branch_id
            WHERE a.branch_id = b.id AND parent.static_taken = 0) AS is_unreachable
FROM branch b
JOIN inst i           ON i.id = b.inst_id
LEFT JOIN module m    ON m.id = i.module_id
LEFT JOIN net itn     ON itn.id = b.iter_net_id
LEFT JOIN file f      ON f.id = b.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;

-- One row per call_site: a subroutine-body expansion, the context a
-- net_dep or stmt names in its call_site_id. Walk parent_call_site_id to
-- recover the call string; caller_stmt_id is the statement that made the
-- call. depth is 1 at the outermost call. Nested expansions have distinct
-- ids; traces must track context across the parent/child calls.
CREATE VIEW v_call_site AS
SELECT
    cs.id                  AS call_site_id,
    cs.inst_id             AS inst_id,
    i.module_id            AS module_id,
    m.name                 AS module_name,
    cs.caller_stmt_id      AS caller_stmt_id,
    cs.parent_call_site_id AS parent_call_site_id,
    cs.subroutine_name     AS subroutine_name,
    cs.depth               AS depth,
    cs.enclosing_branch_id AS enclosing_branch_id,
    f.path                 AS file_path,
    sf.path                AS src_path,
    cs.line                AS src_line,
    cs.col                 AS src_col
FROM call_site cs
LEFT JOIN file f ON f.id = cs.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id
JOIN inst i        ON i.id = cs.inst_id
LEFT JOIN module m ON m.id = i.module_id;

-- One row per hier_ref: a reference that leaves its instance, as written
-- and -- where slang could settle it and the target is in this export --
-- as resolved.
--
-- The contract handed consumers four pointers at this table before it
-- handed them a way to follow one: v_net_dep's src_hier_ref_id and
-- tgt_hier_ref_id, v_net_conn's outer_hier_ref_id, v_net_attachment's
-- hier_ref_id. A published foreign key with nothing to resolve it against
-- is a dangling reference in the contract itself, and the consumer that
-- needed the path read the base table -- correctly, and outside every
-- promise this schema makes.
--
-- driver_ref/load_ref answer the common case in one row, so a walk over
-- either directional view never needs this. What is here is the rest of the
-- reference, which no denormalised column should carry: access, where it
-- landed, its window, its location.
--
-- ref_path rather than path: this view spells three different things
-- 'path' -- the reference, the file as the filelist wrote it, and the file
-- slang read -- and only prefixes keep them apart.
CREATE VIEW v_hier_ref AS
SELECT
    h.id                AS hier_ref_id,
    h.inst_id           AS inst_id,
    i.module_id         AS module_id,
    m.name              AS module_name,
    h.stmt_id           AS stmt_id,
    h.branch_id         AS branch_id,
    h.path              AS ref_path,
    h.access            AS access,
    rn.inst_id          AS resolved_inst_id,
    h.resolved_net_id   AS resolved_net_id,
    rn.name             AS resolved_net_name,
    h.lo                AS lo,
    h.hi                AS hi,
    h.is_exact          AS is_exact,
    f.path              AS file_path,
    sf.path             AS src_path,
    h.line              AS src_line,
    h.col               AS src_col
FROM hier_ref h
JOIN inst i           ON i.id = h.inst_id
LEFT JOIN module m    ON m.id = i.module_id
LEFT JOIN net rn      ON rn.id = h.resolved_net_id
LEFT JOIN file f      ON f.id = h.file_id
LEFT JOIN src_file sf ON sf.id = f.src_file_id;
)SQL"
