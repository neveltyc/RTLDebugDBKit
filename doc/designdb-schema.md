# design.db — the field reference

Schema version 24. The version is the *consumption contract*, not the DDL: a
reader that does not know the number must refuse the file rather than read it
as though the layout held. One rule: **any change to the contract bumps it.**
The contract is the view set, each view's columns and their order, every
column's meaning, value domain and NULL rules, each view's row granularity,
the tables this document names, and every column of `db_info`. Adding a column
is included — the version integer is the only capability signal a consumer
has, and a silent addition leaves the reader that wants it probing the file
to find out. What does not bump: a new base table or index this document does
not name, and changing how a view is computed while its contract holds.

No database is upgraded in place: a version bump means re-exporting the RTL.

## What it answers

* *Where am I?* `v_tree_node`: one node per level, one path segment per
  node, resolved one indexed lookup per segment.
* *What is here?* `v_net`, `v_term`: every declaration of this
  occurrence, implicit nets flagged, directions on the terminals that have
  them.
* *Who drives it / who reads it?* `v_driver`, `v_load`: every recorded arc,
  in-module and across the boundary, discriminated by kind.
* *What is the traversable one-hop graph?* `v_trace_edge`: normalized
  net-to-net dependencies with semantic kind, conservative ranges, mapping
  precision and provenance.
* *Which statement did that?* `v_stmt` and its target/operand views;
  a binding without a statement names its call site.
* *What leaves this instance?* `hier_ref`, as written and — where possible
  — resolved.

## Tables

Thirty tables in six groups. Every relationship is a foreign key: a
column named `<x>_id` holds the primary key of another table, and nowhere
else does `_id` appear. The map (arrow points from the table that carries
the key to the table it references; `╌╌` marks the two same-id subtype
links, where `inst.id` and `prim.id` ARE a `tree_node.id`):

```mermaid
flowchart LR
  subgraph provenance
    src_file[src_file]
    file[file]
    data_type[data_type]
    constant_repr[constant_repr]
    db_info[db_info]
  end
  subgraph hierarchy
    module[module]
    tree_node[tree_node]
    inst[inst]
    inst_param[inst_param]
    prim[prim]
  end
  subgraph objects
    type_layout[type_layout]
    type_member[type_member]
    net[net]
    term[term]
    term_map[term_map]
    net_conn[net_conn]
  end
  subgraph statements
    proc[proc]
    call_site[call_site]
    branch[branch]
    branch_label[branch_label]
    branch_ref[branch_ref]
    branch_ancestor[branch_ancestor]
    stmt[stmt]
    stmt_target[stmt_target]
    assign_operand[assign_operand]
    expr_ref[expr_ref]
    proc_event[proc_event]
  end
  net_dep[net_dep]
  conn_arc[conn_arc]
  hier_ref[hier_ref]

  file --> src_file
  module --> file
  tree_node --> tree_node
  inst -.->|module_id| module
  inst -->|parent_inst_id| inst
  inst_param --> inst
  inst ==>|id| tree_node
  prim ==>|id| tree_node
  prim --> inst

  net --> inst
  net -.->|data_type_id| data_type
  term -.->|data_type_id| data_type
  net -.-> type_layout
  term -.-> type_layout
  type_layout -.->|element| type_layout
  type_member -->|owner| type_layout
  type_member -.->|member| type_layout
  type_member --> data_type
  term --> inst
  term_map -->|term_id| term
  term_map -->|inner_net_id| net
  net_conn -.-> constant_repr
  net_dep -.-> constant_repr
  net_conn -->|term_id| term
  net_conn -->|outer_net_id| net
  net_conn -.->|outer_hier_ref_id| hier_ref

  proc --> inst
  stmt -->|inst_id| inst
  stmt -.->|proc_id| proc
  stmt -.->|call_site_id| call_site
  stmt -.->|branch_id| branch
  branch -->|inst_id| inst
  branch -.->|parent| branch
  branch -.->|iter_net_id| net
  branch_label --> branch
  branch_ref --> branch
  branch_ancestor --> branch
  branch_ref -->|net_id| net
  call_site -->|inst_id| inst
  call_site -.-> file
  call_site -.->|caller_stmt_id| stmt
  call_site -.->|enclosing_branch_id| branch
  call_site -.->|parent| call_site
  stmt_target -->|stmt_id| stmt
  stmt_target -->|net_id| net
  assign_operand --> stmt
  expr_ref -->|stmt_id| stmt
  proc_event -->|proc_id| proc
  proc_event -.->|net_id| net

  net_dep -->|src/tgt_net_id| net
  net_dep -.->|stmt_id| stmt
  net_dep -.->|prim_id| prim
  net_dep -.->|call_site_id| call_site
  net_dep -.->|src/tgt_hier_ref_id| hier_ref
  conn_arc -->|src/dst_net_id| net
  conn_arc -->|conn_id| net_conn
  conn_arc -->|term_map_id| term_map
  hier_ref -->|inst_id| inst
  hier_ref -.->|branch_id| branch
  hier_ref -.->|resolved_net_id| net
```

`net_dep` also carries the provenance columns `assign_operand_id`,
`stmt_target_id` and `expr_ref_id` (the local reference each end came from);
`hier_ref` carries `resolved_net_id`, and the instance a resolved reference
landed in is that net's (`net.inst_id`), published on `v_hier_ref`. Dashed
edges are nullable references (the key is absent for rows the relationship
does not apply to); solid edges are always present.

| Group | Table | One row is | Foreign keys (`col → table`) |
|---|---|---|---|
| provenance | `db_info` | the seal — exactly one row per database | — |
| | `src_file` | one file slang read, with its SHA-256 | — |
| | `file` | one working-dir-relative path rows carry | `src_file_id → src_file` |
| | `data_type` | one interned type text | — |
| | `constant_repr` | one shared representation of a constant | — |
| hierarchy | `module` | one source definition | `file_id → file` |
| | `tree_node` | one level of the elaborated tree | `parent_node_id → tree_node` |
| | `inst` | one module/interface/program instance occurrence | `id → tree_node`, `module_id → module`, `parent_inst_id → inst` |
| | `inst_param` | one elaborated parameter value of one occurrence | `inst_id → inst` |
| | `prim` | one gate, switch or UDP instance | `id → tree_node`, `inst_id → inst` |
| objects | `net` | one connectable object of one occurrence | `inst_id → inst`, `scope_node_id → tree_node`, `data_type_id → data_type`, `type_layout_id → type_layout` |
| | `term` | one terminal on one occurrence's boundary | `inst_id → inst`, `data_type_id → data_type`, `type_layout_id → type_layout` |
| | `type_layout` | a scalar leaf, array dimension or aggregate layout | `element_type_layout_id → type_layout` |
| | `type_member` | one named struct or union field | `type_layout_id`/`member_type_layout_id → type_layout`, `data_type_id → data_type` |
| | `term_map` | one segment of a terminal's inside | `term_id → term`, `inner_net_id → net` |
| | `net_conn` | one segment of a terminal's outside | `term_id → term`, `outer_net_id → net`, `outer_intf_inst_id → inst`, `outer_hier_ref_id → hier_ref`, `constant_repr_id → constant_repr` |
| statements | `proc` | one always/initial/final block | `inst_id → inst`, `scope_node_id → tree_node` |
| | `call_site` | one subroutine-body expansion (a call) | `inst_id → inst`, `caller_stmt_id → stmt`, `parent_call_site_id → call_site`, `enclosing_branch_id → branch`, `file_id → file` |
| | `branch` | one gating level | `inst_id → inst`, `parent_branch_id → branch`, `proc_id → proc`, `call_site_id → call_site`, `iter_net_id → net` |
| | `branch_label` | one label of a case item, evaluated | `branch_id → branch` |
| | `branch_ref` | one read of a level's condition | `branch_id → branch`, `net_id → net` |
| | `branch_ancestor` | one (level, ancestor) pair, the level included | `branch_id`/`ancestor_branch_id → branch` |
| | `stmt` | one statement or statement-level construct | `inst_id → inst`, `scope_node_id → tree_node`, `proc_id → proc`, `call_site_id → call_site`, `branch_id → branch` |
| | `stmt_target` | one statement's target reference (LHS, release, system write) | `stmt_id → stmt`, `net_id → net` |
| | `assign_operand` | one assignment right-hand-side reference | `stmt_id → stmt`, `net_id → net` |
| | `expr_ref` | one non-operand read of a statement, classified by role | `stmt_id → stmt`, `net_id → net` |
| | `proc_event` | one edge event triggered or waited on | `proc_id → proc`, `stmt_id → stmt`, `net_id → net` |
| dataflow | `net_dep` | one net-to-net dependency occurrence | `src_net_id`/`tgt_net_id → net`, `stmt_id → stmt`, `branch_id → branch`, `prim_id → prim`, `call_site_id → call_site`, `assign_operand_id`, `stmt_target_id`, `expr_ref_id`, `src_hier_ref_id`/`tgt_hier_ref_id → hier_ref`, `constant_repr_id → constant_repr` |
| | `conn_arc` | one directed, traversable terminal crossing | `src_net_id`/`dst_net_id → net`, `conn_id → net_conn`, `term_map_id → term_map` |
| boundary | `hier_ref` | one reference that leaves its instance | `inst_id → inst`, `stmt_id → stmt`, `branch_id → branch`, `resolved_net_id → net` |

The DDL in `src/sql/Schema.inc` carries the authoritative per-column comments;
this file states the semantics a consumer builds on. The columns of each
table follow.

### Hierarchy

**`module`** — `id, name, def_kind, file_id, line, col`, unique on
(name, file_id, line). `def_kind` is `module | interface | program |
package` (a package's pseudo-occurrence carries a `module` row of its own,
see *Packages*). However many parameterisations elaborate, the definition is
one row.

**`tree_node`** — `id, parent_node_id, name, node_kind, ordinal`. One path
segment per node, `[i]` included for array elements (`u[0]`, `lane[3]`), so
resolving `a.b[0].c` is one indexed lookup per segment against
(parent_node_id, name) and no path strings are stored. An instantiation
written without an instance name has no segment of its own in the source,
so it gets a synthesised one — `$buf$0`, `$rvclkhdr$1`: the definition
name, `$`-prefixed so it cannot collide with an identifier the source
could have written, and counted per scope so siblings differ. Gates
(`buf (y, a);`, the usual spelling in cell models), UDPs, unresolved
definitions and module instantiations all draw from one counter per scope.
Without it such a node answers to the name of the instance holding it, and
(parent_node_id, name) stops being a lookup. A gate or a UDP may be
nameless by right; a module instantiation may not, so a synthesised
`$def$n` on an `instance` node means the source did not fully survive
preprocessing — usually a macro that supplied the name and did not expand.
The definition inside the segment is a label, not a field: read the
definition from `module.name` or `inst.unresolved_def`.
`ordinal` is the order among siblings. `node_kind`:

* `root` — a top instance; has an `inst` row, no parent.
* `instance` — a resolved module/interface/program instance; has an `inst`
  row.
* `generate` — a generate block or one element of a generate array. A
  naming level; nothing subtypes it.
* `primitive` — a gate, switch or UDP; has a `prim` row.
* `unresolved` — an instantiation whose definition slang could not find;
  has an `inst` row with `module_id` NULL and `unresolved_def` set.
  A trace stops here, which is distinct from stopping at a gate.
* `package` — a package, a pseudo-occurrence above the roots: an `inst`
  row with `parent_inst_id` NULL and a `module` of `def_kind='package'`,
  its variables `net` rows. It is not in the elaborated tree — it has no
  parent and instantiates nothing — but the object rows let a `pkg::x`
  reference resolve to a real net. See *Packages*.

The verifier holds the bijections: instance-like kinds (`root`, `instance`,
`unresolved`, `package`) have `inst` rows and no others do; `primitive`
likewise. Parentless nodes are exactly the roots and packages.

**`inst`** — `id` IS the tree_node id (one id space for the hierarchy).
`parent_inst_id` is the nearest enclosing module instance, skipping generate
levels — the ancestry `tree_node` already encodes, denormalised one hop
because every ownership rule walks it; the verifier holds the two encodings
equal. `param_signature` is the elaborated parameter values, normalised,
in declaration order, localparams included. Extraction templates are grouped
by definition, elaborated parameters and binding context. Equal display
strings alone do not identify a specialization. Each occurrence gets fresh ids and
its cross-instance references are resolved when stamped.
Location is the instantiation site; the root has none.

**`inst_param`** — `param_signature` made queryable: `(inst_id, ordinal,
name, value)`, one row per elaborated parameter value, declaration order,
localparams and type parameters included — the same normalisation the
signature is built from, and the verifier holds the two representations
byte-for-byte equal per occurrence. "Every instance with WIDTH=8" is an
indexed seek on `(name, value)` here, rather than a `LIKE` over the
signature text that would also match `XWIDTH=8`.

**`prim`** — `id` IS the tree_node id; `inst_id` the instance whose
body wrote it; `prim_kind` is `gate | switch | udp` — `switch` is the
LRM's whole switch family (tran/tranif\*, the resistive variants, and the
MOS switches), not just what slang labels bidirectional; `def_name`
the gate's own word (`and`, `tranif1`) or the UDP's name. A primitive is not
a statement and has no terminals of its own: its dataflow is `net_dep` rows
carrying `prim_id`, one per LRM (input, output) pairing — an `inout` end
couples both ways, one row per direction, self-pairing excluded, so a
`tran a b` is exactly the two arcs a↔b. Expression
operators (`&`, `+`, `?:`) are not primitives — they stay inside their
statement's rows.

### Objects

`net.type_layout_id` and `term.type_layout_id` describe each object's own
elaborated type. NULL means no complete supported layout is available.
Examples include interface ports, unresolved terminals, dynamic containers,
tagged unions and aggregates containing unsupported members. A selectable
width of one alone cannot establish that an object is a scalar.

**`type_layout`** has `id, layout_kind, width, left_index, right_index,
element_width, element_type_layout_id`. Layouts share a row when these
attributes and the ordered member records match, including member type
text. Child rows precede their parents. IDs are local to the export.

* `scalar` is the shared one-bit leaf for integral layouts. It has no
  dimension columns or members. Enums use their base type. A one-element
  dimension such as `[7:7]` and a one-bit struct each retain their own node.
* `packed_array` and `unpacked_array` describe one dimension each. The
  signed left and right bounds preserve declaration order. Built-in integers
  use `[width-1:0]`. Check that index `i` is in bounds, then multiply
  `element_width` by `abs(i-right_index)` for packed dimensions or
  `abs(i-left_index)` for unpacked dimensions. Add this offset and follow
  `element_type_layout_id` to the element layout. `element_width` equals
  the child's width and lets a query compute a stride without a self-join.
* `packed_struct`, `unpacked_struct`, `packed_union` and `unpacked_union`
  leave the four dimension columns NULL. Follow `type_member` by layout ID.

**`type_member`** has primary key `(type_layout_id, ordinal)` in declaration
order, starting at zero. `name` is unique within the parent and follows
the [canonical segment rules](#naming-rules).
Bind the whole segment, including the trailing space in `\a.b `.
The inclusive `lo, hi` are relative to that parent in the same flattened space as a net
select. Struct members partition the width. Union members overlap, so a bit
can match several names. Add `lo` before descending into
`member_type_layout_id`, which is always present. `data_type_id` gives the
member's display text, retaining typedef names and omitting generated
anonymous type suffixes.

**`net`** — every object that can be driven, read or wired: nets and
variables, of the instance body and its generate scopes, and — because a
dependency end is an id and an id must exist — subroutine formals, locals
and block variables. `name` is the dotted path relative to `inst_id`,
generate and subroutine segments included (`g[0].sig`, `bump.v`): a net's
full path is its **instance's** tree path plus `name`. `scope_node_id` is
the instance or generate node that declares it — the filter for "signals
of this scope", never the name's anchor: prefixing the scope node's path
onto `name` counts every generate segment twice (`top.g[0].g[0].sig`).
Parameters, type parameters and specparams are *not* here:
they are not connectivity. `decl_kind` is
the net type's own word (`wire`, `wand`, `trireg`, a user-defined nettype's
name) or `variable`. `is_implicit=1` marks a net slang created for an
undeclared identifier under the active `` `default_nettype ``; its location
is the first use. `width` is the flattened bit width — the space bit
offsets index, so an unpacked array reports the whole of it (`logic [7:0]
a [0:3]` is 32) and a range on it is measurable against something. NULL only
for a type with no bits at all: an `event`, a `string`, a class handle.

`symbol_role` classifies the declaration. `design` includes module,
interface, program, generate and package objects. `block_local` covers
procedural block variables. Within a subroutine, formals, other locals
(including nested block variables) and the implicit return variable are
`subroutine_formal`, `subroutine_local` and `subroutine_return` respectively.
Locals are collected on use. Use `net_id` for identity even when names
and roles coincide. A role makes no claim about storage inference.
`data_type_id` interns display text. Parameterized types with identical
text and even the same width can have different member layouts.

**`term`** — one terminal per port, in port-list order (`ordinal`). The
root's terminals are the design's top-level ports; a child's are the pins
its parent connects — one noun, because they are the same object seen from
two sides. `term_kind` is `signal | interface`; `direction` is `input |
output | inout | ref`, NULL for an interface terminal (it has none) and for
a terminal of an unresolved instance (nobody knows). `modport` is the
declared modport, when the port declares one. A non-ANSI `.p({hi, lo})`
formal is one terminal whose inside has two segments. An unresolved instance
still gets terminal rows — one per connection its parent wrote, named as
the connection names them — so "connected to a black box" stays distinct
from "unconnected".

**`term_map`** — the INSIDE of a terminal (VPI's lowConn): which nets of
its own instance it stands for, one row per segment, `id` its own and
(term_id, ordinal) unique. An ANSI port is one whole-to-whole segment with `map_exact=1`; a
port expression produces one segment per element with its window of the
terminal (`term_lo/term_hi`) and of the net (`inner_lo/inner_hi`). Both
nets belong to the terminal's own instance; the outside is `net_conn`'s
business, and the two relations are kept apart so neither side's window is
mistaken for the other's.

**`net_conn`** — the OUTSIDE of a terminal (VPI's highConn): what the
parent wired to it, one row per atomic segment. Replicated signals have
one segment per copy, so `.q({2{r}})` tiles `q` with two rows. A replicated
constant or a fully constant resized input is a single value. `conn_kind` decides
which outer column is set — the kind first, then its pointer:

| conn_kind | outer end | |
|---|---|---|
| `signal` | `outer_net_id` | a net of the parent instance |
| `constant` | `constant_repr_id` | a proven constant, including aggregates |
| `unevaluated` | — | no net source and no proven value, e.g. `$urandom()` |
| `unconnected` | — | recorded, not omitted: absence would also mean "the exporter did not get this far". Claimed only for a pin the parent left empty — a connection whose shape this schema cannot spell (a sequence expression against a black box) records the nets it reaches as `expression_operand` instead |
| `expression_operand` | `outer_net_id` or `outer_hier_ref_id` | the actual is an expression; this row is one net it reads. `.en(state == RUN)` samples `state` but does not alias it to `en`; `map_exact` is 0 by construction |
| `interface` | `outer_intf_inst_id` | the bound interface instance, through pass-through chains: a grandchild handed the parent's own interface port resolves to the instance the parent was handed. An interface ARRAY port binds one element per segment, in declaration order — the leaves, for a multi-dimensional one — as a concatenated actual does on an ordinary port. It resolves through a pass-through chain like a scalar, including where the port is fed by a slice of a wider array, in which case the segment a row reads is not the one it occupies. NULL where the segment has no per-occurrence object at all. No dataflow arc pretends to cross an interface binding |
| `external_reference` | `outer_hier_ref_id` | tied to something with no name in the parent (`.p(u.g[7:4])`); the reference says what, with `access='connect'`. It crosses like any other connection once the reference resolves — with a `map_exact` of its own, so the arc is traceable bit by bit — while a tie to something with no row of its own (`.a(cu_glob)`, a `$unit` item) stays a recorded connection with no arc |

An explicit integral conversion clips discarded high segments, adds a zero
segment for unsigned widening or extends the segment carrying the sign bit.
Resized signal segments have conservative bit correspondence. Without an
explicit conversion, a width mismatch loses positional precision. Instance
arrays also degrade when the expression is shared. An unresolved instance
has no formal width, so terminal ranges and `map_exact` are NULL.

### Statements

**`proc`** — one row per always/always_ff/always_comb/always_latch/
initial/final block, `ordinal` in declaration order. Task and function
bodies do not get procedure rows: their statements belong to the calling
procedure — a `=` inside a function reached from an `assign` is still
`blocking`, and executes in no procedure (`proc_id` NULL).

`sensitivity_kind` records the effective procedural sensitivity.

| Value | Meaning |
|---|---|
| `explicit` | A leading event list, including the first statement of an outer block as in `always begin @(posedge clk); ... end`. |
| `implicit` | An inferred read set, e.g. `always_comb`, `always_latch` or a leading `@*` with reads. |
| `dynamic` | Timing such as a leading delay or an event after another statement, e.g. `always begin q = d; @(clk); end`. |
| `none` | No effective list, including valid `initial` and `final` blocks and an empty implicit read set on `@*`. |
| NULL | Sensitivity is unavailable because analysis failed, or the row represents a standalone assertion. |

slang represents module-level assertions as synthetic `always` processes.
An event in `assert property (@(posedge clk) ...)` clocks the property.
It contributes no process header event. An assertion inside a procedural
block keeps that block's context.

A body is walked **once per call site**, not once per subroutine. The
statements are the effect of *that* call, so they carry its gating stack
and its delay:

```systemverilog
always_ff @(posedge clk) begin
    if (g1) put(d1);
    if (g2) put(d2);
end
```

records the body's write twice, once under `g1` and once under `g2` — each
call carries its own gating.

Recursion is bounded by an active-call guard, so a self-calling task is
expanded once, not forever. Fan-out is bounded by a per-module budget: the
guard stops cycles but not a call DAG that branches, which costs 2^depth,
so a module that exceeds the budget stops instantiating bodies, counts the
call sites it skipped, and reports `analysis_status='partial'`. Measured
RTL does not come close — the heaviest caller among the designs exported
here has thirteen call statements.

**`branch` / `branch_label` / `branch_ref`** — the gating context a
statement sits under, as a tree. One row per *level* — an `if` arm, a case
point, one case arm, a loop body — shared by every statement under it, with
`parent_branch_id` chaining outward and `depth` 1 at the outermost.
`stmt.branch_id` names the level a statement is in; its conditions are the
levels up that chain, which `branch_ancestor` gives in one join. A level's
own reads are `branch_ref` rows.

| `branch_kind` | what the level carries |
|---|---|
| `if` | `sense` = `then`/`else`; `check_kind` a `priority if`/`unique if` qualifier. Its reads are the condition, so both arms name the same nets and `sense` is what separates them. |
| `case` | the branch **point**, one per case statement: `case_kind` the matching semantics (`case`/`casez`/`casex`/`inside`/`matches`), `check_kind` the qualifier, and its reads are the selector's. Its children are the arms. |
| `case_item` | one arm, `ordinal` its written position under the point. Its reads are that item's own labels; `branch_label` holds their evaluated values. |
| `case_default` | the `default` arm, with an `ordinal` like any other. No labels. |
| `loop` | a loop body. Its reads are the guard — `while`'s condition, `for`'s stop expression, `repeat`'s count; `forever` and `foreach` have none — and the `iter_*` columns are the iteration space. |

A level exists because the source spells it, not because something under it
landed a row: both arms of an `if`, every written case arm, a loop body that
does nothing. `if (c) ; else ;` is the case that says why — the condition is
read by the design, and there is no statement anywhere to hang that read on.

`branch_label` is `(branch_id, ordinal, value)` in written order. `value` is
the elaborated constant in full precision — the same normalisation
`inst_param.value` uses, so `4'b1?` in a `casez` reads `4'b1z` — and NULL
where constant evaluation does not reach the label, as for an `inside` range
over a variable. Such a label's reads are `branch_ref` rows on its level like
any other.

Arms are siblings, not a chain: an arm's reads are its own labels
and not the preceding arms'. The priority a plain `case` has — arm *k* is
reached only if arms 0…*k*−1 did not match — is `ordinal`, the written order
under the point. Source line does not carry it: a whole case may be written
on one.

`static_taken` is the compile-time verdict: 1 this arm runs, 0 it cannot,
NULL when the outcome is unknown. `localparam bit EN = 0; if (EN) q = b;
else q = c;` keeps the statement and the dependency rows of both arms and
marks the `then` level 0. A dead-code filter excludes a statement whose
level chain holds any `static_taken=0`; a parameterisation is per variant,
so the two `EN` values mark opposite arms.

**Function calls.** Before asking slang to evaluate an expression, the
exporter checks nested calls, including arguments and local initializers.
Recursive calls and automatic functions with static locals prevent folding.

A function with static lifetime may fold if all its arguments are inputs,
it has no local variables, and its only statement is an unconditional `return expr` or
blocking assignment to the entire result. The expression must not depend
on the previous result. A sequential `begin ... end` around this statement
is allowed. This covers Verilog index helpers such as `idx = r*4+c`.
Conditional, partial and compound result assignments remain conservative.

A runtime input can still prevent evaluation. Already elaborated parameter
values remain usable. The same rule applies to driver values, `if` conditions,
`case` selectors and labels, loop bounds and runtime bit indices. An unsafe
case selector or label leaves the case arm verdicts unknown. Each label's
own value is evaluated independently.

The **iteration space** on a loop level says what the index runs over:

```systemverilog
for (int j = 0; j < 8; j++) rev[j] = din[7-j];
```

is ONE statement whose `din → rev` row spans both signals at `exact=0`, with
`iter_net_id`/`iter_first`/`iter_step`/`iter_count` giving `j` = 0,1,…,7 to
substitute back. It is what separates that `exact=0` row from a bit smear.
The index arithmetic is not here — no expression shape is; read it in the
source at the location the row names.

`iter_step` is negative where the loop counts down, which `foreach` over a
packed dimension does: `foreach (din[j])` on `logic [7:0] din` publishes
`iter_first=7, iter_step=-1, iter_count=8`. `iter_count` NULL is "not
statically known"; `iter_first`/`iter_step` are NULL together when the
values are not an arithmetic progression and when the header gives the index
no start. `iter_net_id` is NULL for the loops that name no index (`while`,
`repeat`, `forever`) and for a header that steps more than one, which one
set of these columns does not describe. `iter_count = 0` comes with
`static_taken = 0`, including for `repeat(0)`. If a `for` index initializer,
stop condition, step or `repeat` count contains an unsafe call, the count
and progression remain NULL. Extra writes to the index in other initializers
or the loop body also prevent enumeration. A known loop index still has an
`iter_net_id`.

An index is a variable the header **steps**. `for (acc = 8'd0; kk < 4; kk =
kk + 1)` initialises `acc` and never steps it, so `acc` is an ordinary
variable of the body.

An index is not a `data` or `control` dependency source and never an
`assign_operand`. Where the RTL reads it as a value — `t(i)`,
`$display("%d", i)`, `assert (i < 4)` — the read is recorded like any other:
`t(i)` is a `procedure` dependency onto the formal.

**`call_site`** — `id, inst_id, caller_stmt_id, parent_call_site_id,
subroutine_name, depth, enclosing_branch_id, file_id, line, col`. One row per subroutine-body expansion, i.e. per
call. It exists because a body is walked once per call site and the formal
net is shared: without a per-call tag, a cone mixes the calls. Every `stmt`
and `net_dep` a body walk produced points here through `call_site_id`;
`parent_call_site_id` chains nested calls into a call string, `depth` is 1
at the outermost call, and `caller_stmt_id` is the statement that made the
call (NULL for a call in a control expression). `enclosing_branch_id` names
the innermost active branch when evaluating the call, NULL outside any
branch. In `if (en) if (f(x)) ...` this is the arm of `en`. The result of
`f(x)` has yet to select an arm. Join `branch_ancestor` from this level to
check the statically unreachable contexts of a binding without a statement.
See *Tracing across calls*.

**`stmt`** — one row per statement or statement-level construct; `{a,b} =
{x,y}` is ONE row however many targets it writes. `stmt_kind` is
`assignment | assertion | wait | call | system_task | event_control |
alias | release | trigger | disable`;
`construct` the construct's own word: on an assignment it is the enclosing
procedure's (`always_ff` for a clocked assignment, `assign` for a
continuous one), except `force`/`proc_assign` on the assignment a `force`
or procedural `assign` makes; `assert`, `$display`, `sensitivity`,
`wait` on their statement kinds; on a `call` row it is `call` for a user
subroutine and the method's own word (`push_back`) for a built-in method;
`release`/`deassign` on a release row. `assign_kind` (`continuous |
blocking | nonblocking`) is set exactly on assignments; `sequence` is
execution order within the procedure (NULL outside one, and on the
procedure-header `event_control` row that holds a non-plain sensitivity's
reads). `delay` is the delay control's normalised source text — `#3`,
`#(rise, fall)` — never a number this tool pretended to evaluate; intra-
assignment delays land on their own statement. `dropped_operand_count` is
operands not recorded: compile-time constants, and references that could not
be stored as a path. `branch_id` is the gating level (`branch`), NULL
outside every branch — the complete answer to "what gates this statement",
including for a kind that records no reads of its own.

**`stmt_target` / `assign_operand`** — the statement's target and its
right-hand references, (stmt_id, ordinal)-unique, in written order.
`stmt_target` is any statement's target, not only an assignment's — a
release names its lvalue here (fed by no dependency: releasing is not
driving, so the rows answer "where does the force end", never "who drives
this"), and a system task names its write target here — which is why it
is not `assign_target`. `assign_operand` keeps its name: an operand is an
assignment RHS read and nothing else produces one. Operands belong to the
STATEMENT, not to a target: which operand feeds which target is
`net_dep`'s answer, and pairing them here would be a cross product — for
`{a,b} = {x,y}`, four pairings where the RTL has two. A read occurring
twice is two rows. A target outside the instance
is not here — it is a `hier_ref` with `access='write'` on the same
statement.

**`branch_ref`** — one read of one level's condition, `(branch_id, ordinal,
net_id, lo, hi, is_exact)`. The level owns it: a condition is written once
and evaluated once, however many statements sit under it, and a level that
gates nothing at all still reads what it reads — `if (c) ; else ;` records c
here and nowhere else. What each gated statement gets is the *dependency*,
one per target, naming the level in `net_dep.branch_id`. A condition that
names something outside the instance is a `hier_ref` keyed the same way:
`branch_id` set, `stmt_id` NULL.

**`branch_ancestor`** — the gating tree's transitive closure,
`(branch_id, ancestor_branch_id, distance)`, the level itself included at
distance 0. `branch.parent_branch_id` answers one step outward and leaves
every other question a recursive walk, and asking a per-statement question
through a view that recurses costs 2.4 ms where a join costs 3.8 µs — SQLite
materialises the whole design's chains before it filters. So the walk is done
once, per module template, and shifted per occurrence.

Everything gating one statement, its conditions included:

```sql
SELECT r.net_id, r.lo, r.hi, r.is_exact
FROM stmt s
JOIN branch_ancestor a ON a.branch_id = s.branch_id
JOIN branch_ref r      ON r.branch_id = a.ancestor_branch_id
WHERE s.id = ?
```

Everything one level controls, transitively — the other direction, indexed
the same way:

```sql
SELECT s.id FROM branch_ancestor a
JOIN stmt s ON s.branch_id = a.branch_id
WHERE a.ancestor_branch_id = ?
```

An outward condition is a `hier_ref` rather than a `branch_ref`, so a query
that must not miss an XMR gating reads both against the same closure.

**`expr_ref`** — every read of a STATEMENT that is not an assignment operand,
classified: `assertion`, `wait` (a wait's condition), `event` (a sensitivity
expression that is not a plain net), `call_argument`, `system_task`. A branch
condition is not among them — it belongs to its level, above. One read lands
in exactly one of `assign_operand`, `expr_ref`, `branch_ref` or `proc_event`
— the verifier holds the view formulas that make double counting visible.

**`proc_event`** — one row per event a procedure triggers on
(`event_kind='sensitivity'`, `stmt_id` NULL) or waits on (`'wait'`, the
statement set). All of them, since an event list has no order. `edge_kind`
is `posedge`/`negedge`/`both`, or NULL for a level-sensitive event written
explicitly (`always @(b)`) — the event is a fact whether or not it names an
edge, and a signal appearing *only* in a sensitivity list is otherwise
invisible to every load query. `net_id` is NULL when the expression is not
a plain net; the reads then live as `expr_ref` rows with role `event`.

An *implicit* list (`always @*`, `always_comb`, `always_latch`) gets no
event rows: its sensitivity is the read set the dataflow rows already
carry. The clock is not identified.

### Dataflow

**`net_dep`** — the adjacency list `v_driver` and `v_load` index, and a
provenance record: every dependency names where it came from. One row per
statement- or primitive-level dependency occurrence: the same source
reaching the same
target from two statements is two rows, each naming its statement. `{a,b} =
{x,y}` is `x -> a` and `y -> b`, each naming its operand and target rows —
never the four-way cross product. `dep_kind`, and what must be set
(verifier-enforced):

| kind | means | names |
|---|---|---|
| `data` | assignment or source-less argument binding | Local ends name `stmt_target_id` / `assign_operand_id`, outward ends name `tgt_hier_ref_id` / `src_hier_ref_id`. A NULL source net with a source reference is external. With neither, see `const_value` and `v_driver.driver_kind`. A binding in a control expression has a `call_site_id` but no statement or target reference. |
| `control` | it reaches the target through a branch condition | `stmt_id`, the level in `branch_id` — whose reads are `branch_ref` rows — or `src_hier_ref_id` when the condition names something outside the instance, the target as `stmt_target_id` or `tgt_hier_ref_id`; `map_exact` 0 — a condition gates, it does not map |
| `primitive` | a gate/switch/UDP couples them | `prim_id`, per LRM (input, output) pairing; scalar-to-scalar couplings are per-bit |
| `alias` | an `alias` statement binds them into one object | `stmt_id`, and both an `stmt_target_id` and an `assign_operand_id`, since every name an alias binds is written and read at once. One row per ordered pair: `alias a = b = c;` binds every pair mutually rather than in a chain, so it is six rows, not two. `map_exact` is 1 — an alias is bit for bit by definition — unless a side could not be narrowed. |
| `procedure` | a call binds them | actual to formal by argument direction, formal to actual for outputs; `stmt_id` the calling statement (NULL for a call in a control expression), `expr_ref_id` (role `call_argument`) or `src_hier_ref_id` on the reading side |

**Constant values.** A non-NULL `constant_repr_id` on `net_dep` or `net_conn`
identifies a proven constant. `constant_repr(id, text)` interns the representation
across both tables. Integer keys include width and all four states. Uniform
ones, X and Z use compact width-plus-fill codes. The shared `nonintegral`
marker records successful evaluation without storing a value, so matching
IDs do not establish equality for real, string or aggregate values.
Function calls follow the evaluation rule under *Function calls* above.

Read `v_net_dep.const_value` and `v_net_conn.const_value` for the expanded
integer results. These are
unsigned, sized binary bit patterns (e.g. `8'b101`, `4'b0xz1`) after
elaboration and conversion, with leading zeros optionally omitted.
NULL means no proven integral value for this row. X and Z are literal bits.
A value describes the individual assignment target or connection segment,
even if that assignment is conditional. It does not imply an invariant net.
A mixed RHS such as `y = {a, 4'hf}` has no separate dependency for the
literal. In `{x,y} = {a,4'hf}` with four-bit targets, the existing
source-less row for `y` carries the value. Unresolved pins have only the
actual's type, so their values describe the actual before port conversion.

A dependency can cross by name on the target side with no source:
`assign u.x = 8'h5A;` and `$readmemh("f.hex", u.mem)` drive an object in
another instance from a source this schema does not name. They record a
source-less dependency against the resolved target, `dep_kind='data'`, and
`v_driver` reports the far net's driver as `constant` or `system_task`.

**Dataflow that crosses by name.** `assign q = u.x;` and a modport write
carry the resolved net at both ends and name the `hier_ref` row the
reference went through in place of a local operand/target row. The pairing
is made where the statement was walked — one row per (source element,
target element) that share bits.

On failure the two ends differ. An unresolved TARGET produces no
dependency, since `tgt_net_id` is NOT NULL. An unresolved SOURCE keeps its
row — `src_net_id` NULL, `src_hier_ref_id` set — and surfaces in
`v_driver` as `driver_kind='external'`; this distinguishes a signal driven
through an unresolvable name from an undriven one.

`src_net_id`/`tgt_net_id` repeat the referenced rows' net ids; the verifier
holds the copies equal.

**`conn_arc`** — the materialized, directed net-to-net crossings:
`id, src_net_id, dst_net_id, src_lo, src_hi, dst_lo, dst_hi, map_kind,
conn_id, term_map_id`. One row is one effective overlap between a `net_conn`
segment and a `term_map` segment, in one direction allowed by the terminal:

* `input` points from the outside net to the inside net;
* `output` points from the inside net to the outside net;
* `inout` and `ref` produce both directions;
* an `expression_operand` points outside to inside and carries
  `map_kind='inexact'`.

Both net ids are required. A constant, unevaluated or unconnected terminal, an interface
binding, and an outward reference that did not resolve have no pair of graph
endpoints and produce no row. `conn_id` and `term_map_id` preserve the two
source records at the actual row granularity; neither alone identifies the
overlap.

Ranges are inclusive flattened bounds. Whole exact ends are expanded
to `[0, width-1]`. `map_kind='exact'` means all four bounds are present, the two
widths are equal, and offset correspondence across the edge is safe. An
`inexact` arc may still carry a conservative source or destination range, which
is safe for rejecting a disjoint bit query; it does not promise an offset map.
The table is indexed on both net ids. It stores no transitive closure.

### Leaving the instance

**`hier_ref`** — one row per (reference, direction, statement) that leaves
its instance: an XMR, an interface member, a package item. Distinct
bit-selects of one path are distinct references — the select lives in
`lo/hi`, not in `path` — so the triple alone is not a key. `path` uses
canonical segments and evaluated indices where the reference can be
reconstructed. Upward references can retain source spelling, including
redundant escapes, even when resolved. Use `resolved_net_id` for identity
and the net's layout and bit interval for member lookup. `access` is
`read | write | connect`. The statement is part of the identity because a
task body is walked once per call site: two calls to a task reading `u.x`
are two statements and two rows, so "what does *this* statement read
outside the instance" has an answer for each.

The range is the one the RTL spells, not the one a dependency uses.
`assign {hi, lo} = u.x;` records one reference to the whole of `u.x`,
while the two dependencies through it carry `[7:4]` and `[3:0]` in
`net_dep` — where a range describes a particular dependency rather than
the reference itself. Because an occurrence knows its place in the
hierarchy, `resolved_net_id` names the actual net when the export can replay
the reference — and the instance it landed in is that net's, which
`v_hier_ref` publishes as `resolved_inst_id` so the question costs no join
of the consumer's own —

* downward (`u_cnt.cnt`): resolved, per occurrence;
* absolute paths — anchored at `$root` — resolved from the design root, so
  every occurrence of the body that spells one lands on the same object;
* through one of the instance's own interface ports (`bus.vld`, modports
  included): resolved to the interface instance each occurrence is actually
  bound to;
* package items (`pkg::mask`): resolved to the package's net (see
  *Packages*), the same for a bare name imported from the package;
* through an interface ARRAY port of the instance's own
  (`bus_arr[0].vld`): resolved to the element that occurrence's terminal
  binds in that segment, however many levels the array was forwarded
  through;
* upward references (`tb_top.glob`, a name that climbs out of the
  instance): searched for again per occurrence. LRM 23.8 resolves the first
  component by looking outward from where the reference stands, so the level
  that answers it belongs to the occurrence — two occurrences of one body can
  sit at different depths, under different surroundings, or under none that
  answers. Each is resolved on its own tree, or left NULL. A first component
  that is selected (`u_arr[2].x` seen from above) or that anchors on a
  generate block is not searched for, and stays NULL.

A NULL `resolved_net_id` means not resolved here. A dependency whose source went
through an unresolved reference is still written and surfaces in `v_driver`
as `'external'`, naming this row.

## Bit ranges

One encoding everywhere. A range is LSB-relative offsets
into the flattened object, NOT declared indices: `logic [15:8] off` has bit
15 at offset 7, `logic [0:7] up` has bit 0 at offset 7. A consumer that maps
offsets straight onto declared indices mislabels every signal not declared
`[N-1:0]`. Use `type_layout` to recover the declared bounds.

An aggregate is flattened into that same space, and the two kinds run in
opposite directions — the one thing a consumer cannot guess from a single
example:

* **Packed**, most significant first. In `struct packed { logic [7:0] hi;
  logic [7:0] lo; }` the member declared FIRST takes the HIGH offsets:
  `hi` is 8–15, `lo` is 0–7. It is one integral value, and the first
  member is its top bits.
* **Unpacked**, first element lowest. In `logic [7:0] arr [0:1]` the
  element declared first takes the LOW offsets: `arr[0]` is 0–7, `arr[1]`
  is 8–15. There is no integral value here at all — the space is the
  selectable one slang computes — and it counts up from the first element.

`width` is that flattened width for both, so a range is always measurable
against the whole (see `net`).

* NULL bits with `exact=1` — the whole object.
* NULL bits with `exact=0` — somewhere inside it, unknown where.
* present bits with `exact=1` — exactly those bits.
* present bits with `exact=0` — an upper bound, not the bits actually
  touched (a dynamic selector).

`map_exact` describes the correspondence BETWEEN the two ends, not either
end's own range. `q = a + b` has both ranges exact yet no per-bit
correspondence, because a carry crosses them: `map_exact=0` there is range
granularity, not doubt about the dependency. NULL means no second end to
correspond with (a constant, an unconnected pin).

`v_trace_edge` is the normalized consumer surface and therefore exposes none
of `src_exact`, `tgt_exact` or `map_exact`. Its `map_kind` is `exact` only when
all three fact-layer conditions establish a concrete equal-width mapping;
otherwise it is `inexact`. `edge_kind` is a separate axis: arithmetic and a
dynamic address are `data + inexact`, a branch condition is
`control + inexact`, and a bit-preserving assignment is `data + exact`.

Columns describing an end that does not exist are NULL together. The one
exception: an `'external'` dependency's source end exists — the reference
names it — so its window and `map_exact` are set beside a NULL
`src_net_id`.

**Reading a dynamic index.** `out = mem[raddr]` is ONE dependency row —
`mem` is one net however wide — with `src_lo/src_hi` NULL and
`src_exact=0`: somewhere in `mem`, upper bound the whole of it. The address
is a separate operand: `raddr` has its own data dependency onto `out`. A
tracer following `exact=0` through `mem` admits every writer of `mem`; the
flag marks the hop where bit precision is lost.

For a bit index or the base of an indexed part-select (`+:` or `-:`),
a call that may retain state ends the static prefix. On
`logic [1:0][3:0] bank`, `bank[1][flip()]` retains offsets 4–7 as an
upper bound. `bank[flip()][i]` has no narrower bound than the whole net,
even if evaluating `flip()` once returned zero. This applies to reads
and writes. Fixed part-select bounds and indexed widths are elaborated
constants. A fixed-size type query such as `$bits(flip())` does not
evaluate the call.

## The stable query interface

Twenty-one views. Their existence, column sets and order, column semantics,
NULL rules and row granularity are the contract; `verify-designdb.py`
asserts all of it on every export. Ground rules:

* A FACT view's row is one base-table row — `v_tree_node`, `v_node_path`,
  `v_net`,
  `v_term`, `v_term_map`, `v_net_conn`, `v_net_dep`,
  `v_stmt`, `v_stmt_target`, `v_stmt_operand`, `v_proc`, `v_proc_event`,
  `v_branch`, `v_call_site`,
  `v_hier_ref` — and
  count(view) == count(base) is checked. Every internal join is against a
  primary key; nothing fans out.
* `v_trace_edge` is the graph projection: one row per `net_dep`, followed by
  one row per `conn_arc` through `UNION ALL`. It normalizes ranges and mapping
  precision but does not compute reachability or copy `net_dep` into another
  table.
* `v_proc_write` is a composite view of direct assignment targets. The
  non-NULL key identifies the source relation, `target_id` for local writes
  and `hier_ref_id` for outward writes. Exactly one key is present.
* Not every id the contract publishes has a view to follow it into.
  `expr_ref` and `prim` are named by `v_net_attachment`,
  `v_net_dep`, `v_driver` and `v_load` and have none — a consumer that needs
  the row behind one of those ids reads the base table this document
  describes. For `prim` that is only `prim_kind`: the node's name, def_name
  and location are already in `v_tree_node` (`node_kind='primitive'`).
  Read parameters, definitions and bit layouts directly from `inst_param`,
  `module`, `type_layout` and `type_member`. Resolve hierarchical reference
  IDs from `v_net_dep`, `v_net_conn`, `v_net_attachment` and `v_proc_write`
  through `v_hier_ref`.
* `v_driver`, `v_load` and `v_net_attachment` are COMPOSITE: UNION ALL
  branches discriminated by their kind column, each branch's row count
  reconcilable by a formula the verifier evaluates. The dependency, event,
  statement and terminal branches reconcile against base tables; the two
  crossing branches reconcile against the `(net_conn, term_map)` overlap
  recomputed from the base tables, and a separate check pins
  `count(v_conn_arc)` to that same overlap — so a fault inside the
  composition breaks a count even though both composite views would still
  self-reconcile.
* `v_constant_repr` is an internal decoder. Read the public views for bit strings.
* `v_conn_arc` exists in the file but is NOT contract: it is the scaffolding
  the physical arc build and compatibility views share, may change or vanish
  without a version bump, and consumers must not query it.
* Point queries seek. `v_trace_edge` by `src_net_id` or `dst_net_id`,
  `v_driver`, `v_load` and `v_net_attachment` by `signal_net_id`/`net_id`,
  `v_net_dep` by `tgt_net_id`, and `v_net_conn` by `outer_net_id`
  use an index, never a base-table scan — the closure is the consumer's,
  one point query per hop, so a scan per hop would be a scan per net in
  the cone. The verifier asserts the query plan itself; a change to how a
  view is computed that regresses this fails the export rather than
  shipping a database that answers slowly. The guarantee does not carry
  into a recursive CTE: SQLite cannot push the recursion's current value
  down into a compound view, so a cone written as one recursive query
  materialises the whole view once and probes the copy. A closure that
  must stay index-fast issues one point query per hop from the
  application; the recursive form trades that for a single statement and
  one up-front materialisation.
* Explicit column lists, never `SELECT *`; no transitive closure — a
  fan-in cone is the consumer's recursive query over `v_trace_edge`, one step
  per row here.

**`v_db_info`** — the seal, one row, projected from `db_info`:
`schema_version, tool, tool_version, slang_version, producer_revision, top,
analysis_status, error_count, unresolved_count, empty_procedure_count,
duplicate_path_count, recursion_count, truncated_call_count,
checker_inst_count, unanalysed_inst_count, config_digest`.

**`v_tree_node`** — one row per node: `node_id, parent_node_id, node_name,
node_kind, ordinal, inst_id, parent_inst_id, module_id, module_name,
def_kind, param_signature, def_name, file_path, src_path, src_line,
src_col`. `def_kind` is the definition's, so an interface instance and a
module instance — both `node_kind='instance'` — are told apart here rather
than through a join to `module`. NULL by kind: `generate` has no subtype columns; `primitive`
has `inst_id` NULL, `parent_inst_id` its owning instance and
`def_name` the gate/UDP name; `unresolved` has `module_id` NULL and
`def_name` the unresolvable spelling; the root and generate levels
have no location.

**`v_node_path`** — one row per node: `node_id, node_path`. The dotted
path from the node's own root, assembled the one right way: the tree stores
a segment per node and no path strings, and the obvious hand-written
assemblies get it wrong — anchoring on `parent_node_id IS NULL` sweeps in
packages, which are parentless without being roots, and prefixing a net's
`scope_node_id` path counts every generate level twice. A package
contributes its own name and nothing else; the elaborated-tree paths are
the rows whose node is not a `package`.

Two properties to plan around. The walk covers the whole tree however few
paths are wanted — no value pushes down into a recursive CTE — so this is a
scan to take once and keep, not a per-row lookup. And a path does not
round-trip: an escaped identifier may hold a `.`, so match a path whole and
never split it back into segments.

**`v_net`** — one row per net: `net_id, inst_id, module_id, module_name,
param_signature, scope_node_id, net_name, decl_kind, data_type,
width, is_implicit, file_path, src_path, src_line, src_col, symbol_role, type_layout_id`.
No direction column — direction belongs to terminals, and a net's port-ness
is one `v_term_map` join away. A net's full path is its `inst_id`'s tree
path plus `net_name` — never `scope_node_id`'s, which repeats the generate
segments `net_name` already carries (see `net`).

**`v_term`** — one row per terminal: `term_id, inst_id,
module_id, module_name, term_name, term_kind, direction, data_type,
width, ordinal, modport, file_path, src_path, src_line,
src_col, type_layout_id`.

**`v_term_map`** — one row per inside segment: `term_map_id, term_id,
term_inst_id, term_name, map_ordinal, inner_net_id,
inner_net_name, term_lo, term_hi, term_exact, inner_lo, inner_hi,
inner_exact, map_exact`.

**`v_net_conn`** — one row per outside segment: `conn_id,
outer_net_id, outer_inst_id, outer_net_name, term_id, term_inst_id,
term_name, direction, conn_kind, ordinal, outer_lo, outer_hi,
outer_exact, term_lo, term_hi, term_exact, map_exact,
outer_intf_inst_id, outer_hier_ref_id, file_path, src_path, src_line,
src_col, const_value, src_end_line, src_end_col`. Not composed with `term_map`; `v_driver`/`v_load` are the
composition.

**`v_net_dep`** — one row per dependency: `dep_id,
src_net_id, src_inst_id, src_name, src_lo, src_hi,
src_exact, tgt_net_id, tgt_inst_id, tgt_name, tgt_lo,
tgt_hi, tgt_exact, stmt_id, assign_operand_id, stmt_target_id,
expr_ref_id, branch_id, prim_id, src_hier_ref_id,
tgt_hier_ref_id, dep_kind, map_exact, call_site_id, file_path, src_path,
src_line, src_col, const_value`. Location comes from the statement, the
primitive, or the call for a statement-less binding. The same rule applies
to `v_driver`, `v_load` and `v_trace_edge`. A row whose `src_inst_id` and
`tgt_inst_id` differ crossed by name; the `*_hier_ref_id` column on
that end names the reference it went through. `call_site_id` is set when
the row belongs to a binding or an expanded subroutine body.
Not deduplicated.

**`v_trace_edge`** — one directed graph edge:
`edge_id, edge_source, src_net_id, dst_net_id, src_lo, src_hi, dst_lo,
dst_hi, map_kind, edge_kind, dep_id, conn_arc_id, stmt_id,
assign_operand_id, stmt_target_id, expr_ref_id, branch_id, call_site_id,
prim_id, file_path, src_line, src_col`.

`edge_source` is `net_dep` or `conn_arc`; `edge_id` is the id in that source,
and exactly the matching typed id (`dep_id` or `conn_arc_id`) is set. The pair
`(edge_source, edge_id)` is the identity across the union. A source-less
dependency remains a row with `src_net_id` NULL because its provenance and
target are still facts, but it is not a traversable graph hop.

`edge_kind` is `data | control | primitive | procedure | alias | connection |
connection_expression`. It says what the dependency means. `map_kind` is
`exact | inexact` and says only whether offsets map across it. For `exact`, all
four range bounds exist and the widths match. For `inexact`, either range may
still be present as conservative coverage; a consumer may prune a disjoint
window but must widen rather than calculate an offset on the far side.

The statement-level provenance fields and location project the `net_dep`
source. A connection edge leaves them NULL; `conn_arc_id` reaches the physical
arc and from there its `conn_id` and `term_map_id` pair. Point lookups on either
net end use the corresponding `net_dep` and `conn_arc` indexes.

**`v_driver`** — every direct driving arc of `signal_net`, one row each:
`signal_net_id, signal_inst_id, signal_name, signal_ref, signal_lo,
signal_hi,
signal_exact, driver_net_id, driver_inst_id, driver_name, driver_ref,
driver_lo, driver_hi, driver_exact, driver_kind, dep_id, conn_id,
stmt_id, prim_id, term_id, map_exact, map_kind, call_site_id, file_path,
src_path, src_line, src_col`.

`signal_ref` and `driver_ref` are how each end was **spelled** when it was
reached by a hierarchical name, NULL when it was not. Both ends carry one
because either can be the named one: `assign q = u.x` names the driver,
`always_comb u.x = a` names the signal, and a view with only the driver's
spelling left the second invisible from the side that asks who drives `x`.
`v_load` mirrors them as `signal_ref`/`load_ref`.

`driver_ref` in detail — one meaning in two
situations. On an `external` row it is the only name there is. On a
crossing whose tie resolved (`.p(u.g[7:4])`) the driver net is named as
well, and `driver_ref` says what the parent wrote: where the bits live and
how they were referred to are different answers. On a dependency row it is
exactly that dependency's `src_hier_ref_id` path — including a resolved
XMR read, which names both a net and the reference it came through. The
rest of the reference is `v_hier_ref`. `driver_kind`:

* `data | control | primitive | procedure` — a dependency with a named
  source keeps its kind. `primitive` with a NULL
  `driver_net_id` is a gate with no input terminal (`pullup`, `pulldown`);
  `procedure` with one is a call into a subroutine declared outside this
  instance, whose formal is no net here.
* `connection` — the crossing: for an input/inout/ref terminal the
  parent-side net drives the child's internal net; for output/inout/ref the
  internal net drives the parent's. `inout` and `ref` arc both ways, one
  row each. An external tie (`.p(u.g[7:4])`) whose reference resolved
  crosses the same way, its far net as the outer end; one that did not
  resolve contributes no arc. The two windows are
  intersected on the terminal; a side's range is narrowed through the
  overlap when every link of its chain is exact, and degraded to `exact=0`
  otherwise. Interface bindings do not arc.
* `connection_expression` — the actual is an expression; each net it reads
  drives the internal net at range granularity.
* `constant` — use `dep_id` or `conn_id` to read the source row's
  `const_value`. A constant argument drives the formal. For a call in a
  condition only `call_site_id` identifies the call.
* `unevaluated` — an expression without a recorded net source or proven
  value. The driver remains visible with NULL `driver_net_id`.
* `external` — the source is a reference this export has no net row for:
  a `$unit` item, an upward name the search declined.
  `driver_net_id` is NULL and `driver_ref` carries the reference as
  written, so the row still answers what it reads; `src_hier_ref_id` on the
  dependency points at the rest of it (`v_hier_ref`: location, resolution
  NULL). Unlike a constant, the
  driver window is set: the referenced object's bits are known.
* `alias` — an `alias` statement binds the two nets into one object. Both
  directions exist, so each is the other's driver and the other's load;
  the kind excludes it from a multiple-driver count. `v_net_attachment`
  spells the same exclusion as `alias_binding`, for the reason
  `release_target` exists: the storage is a `stmt_target` row, and the
  statement writes nothing.
* `system_task` — a system task wrote the argument. `driver_net_id` is
  NULL, as for a constant, because the source is a file or a plusarg
  rather than a net; `stmt_id` names the call.
* `trigger` — a `-> ev` statement fired the event. `driver_net_id` is
  NULL as for a `system_task`, because nothing feeds an event: the cause
  is control reaching the statement, and `stmt_id` names it. Distinct
  from `constant`, which would say the event is held at a value.
* `terminal` — the design boundary. A root instance's input/inout/ref
  terminal drives the net it stands for: `driver_net_id` is NULL (the
  world outside the export is the driver) and `term_id` names the pin.
  It separates a net that reaches the boundary from one nothing drives.

An unconnected terminal contributes no row.

`map_kind` is the normalized precision `v_trace_edge` publishes — `exact` or
`inexact` — carried here beside the raw `map_exact`/`*_exact` flags, not
replacing them. It is `exact` only where a concrete equal-width mapping holds,
counting a whole exact end as its net's width, so an exact whole-to-whole
connection reads as `exact` rather than the widened bound a consumer reaches by
trusting `map_exact` alone. The verifier holds it equal to `v_trace_edge` for
the same dependency and to the physical `conn_arc` for the same crossing; a row
with no second end (a constant, a terminal) is `inexact`, never NULL.

**`v_load`** — every recorded read of `signal_net`, one row each:
`signal_net_id, signal_inst_id, signal_name, signal_ref, signal_lo,
signal_hi,
signal_exact, load_net_id, load_inst_id, load_name, load_ref, load_lo,
load_hi, load_exact, load_kind, dep_kind, dep_id, conn_id, stmt_id,
proc_id, term_id, map_exact, map_kind, call_site_id, branch_id, file_path,
src_path, src_line, src_col`. `branch_id` is set on the `condition` rows, whose read
belongs to a level rather than to a statement — with the level's own
`proc_id` and `call_site_id` beside it, since a level is walked per
expansion exactly as a statement is.

`load_ref` is `v_driver`'s `driver_ref` with the ends exchanged: how the
**load** end was spelled when it was reached by a hierarchical name, NULL
otherwise. A dataflow row takes it from the dependency's
`tgt_hier_ref_id` — `assign tb.glob = sig` reads `sig` into a name this
instance does not own — and a crossing from the resolved tie, on whichever
side the load is. A `statement` row never carries one: such a statement may
write outward through several references at once, and pairing one read with
all of them is the cross product that would cost this view its one row per
read. `load_kind`: `dataflow` (a dependency reads
it), `connection` (the crossing reads it; `load_net` is the far side),
`alias` (the other name the same object goes by),
`sensitivity`, `wait`, `statement` (an assertion, a `$display` or a call
argument whose statement has no local target), `condition` (a level reads it
and gates nothing this instance names — `stmt_id` is NULL, the read being the
level's), `terminal` (a root output/inout/ref
terminal reads the net it stands for — the boundary counterpart of
v_driver's `terminal`). The last five have `load_*` NULL: a reader with no
nameable target. One read, one row: a reference already carried into
`dataflow` by a dependency is not repeated as `statement` or `condition`. Membership
follows the netlist model — a clock net's loads include the flop clock
pins, so a sensitivity is a load.

`dep_kind` refines a `dataflow` row into the dependency's own
`data | control | primitive | procedure | alias`, so telling a signal read as a
datum from one read as a gate needs no rejoin to `net_dep`; it equals
`v_trace_edge`'s `edge_kind` for the same dependency and is NULL on every other
branch. `map_kind` is as on `v_driver`: the normalized `exact`/`inexact`
precision, equal to `v_trace_edge` for a dependency and to `conn_arc` for a
crossing, never NULL.

**`v_stmt`** — one row per statement: `stmt_id, inst_id,
module_id, module_name, scope_node_id, proc_id, ordinal, sequence,
stmt_kind, construct, assign_kind, delay, dropped_operand_count,
call_site_id, branch_id, file_path, src_path, src_line, src_col, src_end_line, src_end_col`.

**`v_stmt_target`** — one row per target reference: `target_id, stmt_id,
ordinal, net_id, net_name, target_kind, lo, hi, is_exact,
call_site_id`. An lvalue is not the same thing as a write, and
`target_kind` says which, in `v_net_attachment`'s vocabulary and computed
by the same expression: `written_by` (an assignment, a system task, or a
call binding a source-less input or writing its output actual),
`release_target` (a `release`/`deassign` names its lvalue and drives
nothing — this table is the only place it appears, so without the column
it is also the only place it can be mistaken for a driver) and
`alias_binding` (an `alias` binds without writing). The verifier holds the
two views equal per target row.

A calling statement can also bind an input to a constant or write back an
output argument. To select its direct local assignment targets, exclude
these binding rows by their target identity:

```sql
SELECT t.* FROM v_stmt_target t JOIN stmt s ON s.id=t.stmt_id
WHERE s.stmt_kind='assignment' AND NOT EXISTS (
    SELECT 1 FROM net_dep d JOIN call_site c ON c.id=d.call_site_id
    WHERE d.stmt_target_id=t.target_id AND c.caller_stmt_id=s.id
);
```

**`v_stmt_operand`** — one row per operand reference: `operand_id,
stmt_id, ordinal, net_id, net_name, lo, hi,
is_exact, call_site_id` (no classic abbreviation for *operand*, so
the word stays whole). No `target_kind` counterpart: a read is a read
whatever statement makes it.

Both carry their statement's `call_site_id`, for the reason `v_stmt` does:
a body called from N sites is N sets of these rows over ONE set of formal
nets, and a consumer that starts from a net's targets or operands — the
fallback when a dependency did not survive — needs the row itself to say
which expansion it belongs to.

**`v_net_attachment`** — everything touching one net, one row per
attachment: `net_id, inst_id, net_name, attachment_kind, lo, hi, is_exact,
stmt_id, term_map_id, conn_id, stmt_target_id, assign_operand_id,
expr_ref_id, proc_event_id, dep_id, hier_ref_id, branch_ref_id`. The structural adjacency the
directional views cannot ask flatly — "what hangs off this net" — with
`attachment_kind` naming the relation and exactly ONE of the typed
id columns pointing at that relation's own row (the exclusive-arc shape
`net_dep` uses, not one polymorphic id): `terminal_inside` →
`term_map_id`; `actual_outside` → `conn_id`; `written_by` /
`release_target` / `alias_binding` →
`stmt_target_id`; `read_by` → `assign_operand_id`; `statement_read` →
`expr_ref_id`; `condition` → `branch_ref_id`; `event` → `proc_event_id`; `dep_in` /
`dep_out` → `dep_id`; `named_from_outside` → `hier_ref_id`. The two
wiring kinds name the segment, not the terminal: one pin takes several —
`.q({2{r}})` tiles it twice — and a terminal id cannot tell those rows
apart. `lo/hi/is_exact`
are this net's window in the attachment. Each branch is one base
selection, count-reconciled; a point query by `net_id` seeks on every
branch; and the verifier holds that exactly one typed id is non-null per
row and is the one `attachment_kind` implies.

No location columns — eleven kinds sit at eleven different "where"s, and
one column would overload NULL again. The location is one join away
through the id the kind implies: the statement kinds (`written_by`,
`read_by`, `statement_read`, `release_target`,
`alias_binding`) through `stmt_id` against `v_stmt`; `condition` through
`branch_ref_id` against `v_branch`; `terminal_inside` through
`term_map_id` against `v_term_map` and `actual_outside` through `conn_id`
against `v_net_conn`; `event` through `proc_event_id` against
`v_proc_event`;
`dep_in`/`dep_out` through `dep_id` against `v_net_dep`;
`named_from_outside` through `hier_ref_id` against `v_hier_ref`.

**`v_proc`** has one row per procedure with `proc_id, inst_id, scope_node_id,
proc_kind, ordinal, sensitivity_kind, trigger_kind, file_path, src_path,
src_line, src_col`. Only explicit header events contribute to `trigger_kind`.
All edges give `edge`, all levels give `level`, both give `mixed`. Without
explicit header events the value is NULL. An expression event counts even
when it has no single net. Subsequent waits do not participate.

**`v_proc_write`** has one row per resolved direct assignment target in a
procedure with `target_id, hier_ref_id, stmt_id, net_id, lo, hi, is_exact,
proc_id, proc_kind, trigger_kind, assign_kind, construct, branch_id, call_site_id,
inst_id, net_inst_id, net_name`. `inst_id` owns the procedure. `net_inst_id`
owns the target and anchors `net_name`. They can differ for hierarchical writes.
Exactly one of `target_id` (local `stmt_target.id`) and `hier_ref_id`
(resolved outward `hier_ref.id`) is set. The target must have a data
dependency in the statement's own call context. Input bindings, copy-back,
release and system-task writes are excluded. Expanded bodies contribute
their own assignments. `force` and `proc_assign` are distinct constructs
with blocking assignment kind. A repeated target appears once per occurrence,
regardless of how many header events or operands the assignment has.

For example, find nonblocking writes in edge-triggered processes that
may overlap one top-level member. An inexact interval gives a candidate.
The query makes no inference about sampling time, clock or storage.

```sql
SELECT w.stmt_id, w.proc_id, w.lo, w.hi, w.is_exact
FROM net n JOIN type_member m ON m.type_layout_id=n.type_layout_id
JOIN v_proc_write w ON w.net_id=n.id
WHERE n.id=:net_id AND m.name=:field
  AND w.trigger_kind='edge' AND w.assign_kind='nonblocking'
  AND (w.lo IS NULL OR (w.lo<=m.hi AND w.hi>=m.lo));
```

**`v_proc_event`** — one row per event: `proc_event_id, proc_id,
inst_id, proc_kind, stmt_id, net_id, net_name, event_kind, edge_kind,
file_path, src_path, src_line, src_col`. The sensitivity entries of a
procedure's header (`stmt_id` NULL) and the waits its statements make.
`edge_kind` is NULL for
a level-sensitive event written explicitly; `net_id` is NULL when the event
expression is not a plain net. A point query by `net_id` seeks.

**`v_branch`** — one row per gating level, with its file resolved, its loop
index named and its labels gathered: `branch_id, inst_id, module_id,
module_name, parent_branch_id, depth, ordinal, branch_kind, sense, case_kind,
check_kind, static_taken, iter_net_id, iter_name, iter_first, iter_step,
iter_count, proc_id, call_site_id, labels, file_path, src_path, src_line,
src_col, cond_line, cond_col, cond_end_line, cond_end_col, is_unreachable`.
`is_unreachable` is 1 if this level or any ancestor has `static_taken=0`.
Zero means no such proof. A nested level may have `static_taken=1` while
an outer arm excludes it. `labels` is the item's evaluated label values comma-separated, for
the common read; `branch_label` is the row-per-label form and the only one
that tells a NULL value from an absent label. `proc_id` and `call_site_id`
say where the level was walked, as they do for a statement. The chain
outward is `parent_branch_id`, one step per row, and `branch_ancestor` is
that walk already done:

```sql
SELECT v.depth, v.branch_kind, v.sense, v.case_kind, v.check_kind,
       v.static_taken, v.labels, v.src_line,
       (SELECT group_concat(n.net_name)
          FROM branch_ref r JOIN v_net n ON n.net_id = r.net_id
         WHERE r.branch_id = v.branch_id) AS reads
FROM stmt s
JOIN branch_ancestor a ON a.branch_id = s.branch_id
JOIN v_branch v        ON v.branch_id = a.ancestor_branch_id
WHERE s.id = ?
ORDER BY v.depth;
```

Point queries by `branch_id` and by `parent_branch_id` both seek, and so do
both ends of `branch_ancestor`.

**`v_call_site`** — one row per subroutine-body expansion: `call_site_id,
inst_id, module_id, module_name, caller_stmt_id, parent_call_site_id,
subroutine_name, depth, enclosing_branch_id, file_path, src_path, src_line,
src_col`. Location identifies the call expression. Statements and dependencies
name their expansion directly. `v_stmt_target` and `v_stmt_operand` inherit
the statement's site. See *Tracing across calls*.

**`v_hier_ref`** — one row per reference that leaves its instance:
`hier_ref_id, inst_id, module_id, module_name, stmt_id, branch_id, ref_path,
access, resolved_inst_id, resolved_net_id, resolved_net_name, lo, hi,
is_exact, file_path, src_path, src_line, src_col`. At most one of `stmt_id`
and `branch_id` is set: a statement's reference belongs to the statement, a
condition's to the level that reads it, and a connection reference
(`access='connect'`) to neither — it is reached through the `net_conn` row
that names it. The target of the four
`hier_ref` ids the other views publish — `v_net_dep`'s
`src_hier_ref_id`/`tgt_hier_ref_id`, `v_net_conn`'s `outer_hier_ref_id`,
`v_net_attachment`'s `hier_ref_id`. `ref_path` rather than `path` because
this view spells three different things *path*: the reference, the file as
the filelist wrote it, and the file slang read. `resolved_*` are NULL when
the reference did not resolve here, never a fabricated object;
`resolved_inst_id` and `resolved_net_name` are the resolved net's own
instance and name, so all three are non-NULL exactly together. A point
query by `resolved_net_id` seeks — "who names this net from outside" is an
access path, not a scan.

The common case does not need it: `v_driver.driver_ref` and
`v_load.load_ref` already carry the spelling, so a walk over the
directional views never joins here. What is here is the rest of the
reference — access, where it landed, its window, its location.

### Source ranges

`file_path` is the reported filename and `src_path` is the resolved input
path. Lines and byte columns start at 1. Ends are exclusive. A range uses
the row's file and spans the written source, with macro positions mapped
to the invocation. Check the file digest before slicing.

* `stmt` and `net_conn` use `line, col` through `end_line, end_col`.
  Their views expose `src_line, src_col` through `src_end_line, src_end_col`.
  Both end columns are NULL when only a
  navigation point is known, including synthetic sensitivity rows, empty
  and defaulted connections, and connections located only by the instance.
  A cross-file or remapped endpoint also leaves the pair NULL.
* An ordinary assignment spans the expression, excluding the semicolon.
  A net initializer spans its declarator. A return spans the statement
  including its semicolon. Connection segments share the bound actual
  expression, which may omit enclosing parentheses. A split that loses
  the complete actual has no end.
* `branch` keeps the construct location. The four `cond_*` columns form
  a separate range in the same file or are all NULL. Both arms of an
  `if` share its predicate. A case point spans its selector, a case item
  its label list, and a `matches` item only its optional filter. Loops
  span their test or repeat count. Defaults, `foreach`, `forever` and
  loops without a test have no condition range.

## Naming rules

One classic abbreviation per word, never mixed with the full spelling, and
table and view surfaces share it — an object has one name everywhere. The
dictionary:

| word | | word | | word | |
|---|---|---|---|---|---|
| instance | `inst` | statement | `stmt` | source | `src` |
| terminal | `term` | procedure | `proc` | target | `tgt` |
| connection | `conn` | primitive | `prim` | declaration | `decl` |
| dependency | `dep` | expression | `expr` | definition | `def` |
| hierarchy | `hier` | reference | `ref` | assignment | `assign` |
| interface | `intf` | parameter | `param` | mapping | `map` |
| database | `db` | column | `col` | condition | `cond` |

Only identifiers are abbreviated: enum values and column names are data, mostly
the LRM's own words, so `'interface'` and `schema_version` stay spelled out.
Role words stay whole (driver, load, signal, resolved, parent, scope, node).
A word with no classic abbreviation is not given an invented one (operand,
ordinal, sequence, signature, width).

* Tables are `singular_snake_case`. `_id` appears exactly where a column
  holds another table's primary key, and nowhere else.
* A bit range is prefixed with the end it describes (`src_lo`,
  `term_exact`); where a row has only one, it spells it bare (`lo`/`hi`/
  `is_exact`). Views follow the same rule as tables: `v_net_dep` has two
  ends and prefixes both, `v_stmt_target` has one and does not. `map_exact`
  and `map_kind` describe correspondence between ends, never either end's
  coverage.
* The two sides of a terminal are `outer_*` (what the parent wired — the
  actual; VPI's highConn) and `inner_*` (what the pin stands for inside;
  vpiLowConn). Direction words never name structure: an `inout` pin's
  outer net drives AND loads the inner one, so driver/load vocabulary
  belongs to `v_driver`/`v_load`, which derive it per port direction.
* Kinds, directions and roles are their words. The words are a wire format
  fixed by this schema, not slang's enum printer. Enum values are data, not
  identifiers: they stay full words.
* Canonical path segments and `type_member.name` use slang's identifier
  spelling. Names matching `[A-Za-z_][A-Za-z0-9_$]*` are stored bare,
  including keywords. Both `cpu3` and `\cpu3 ` map to `cpu3`, and
  `\always ` maps to `always`. Other names keep a backslash and one
  trailing space, as in `\g.1 ` and `\d[0] `. Assemble paths from segments
  without splitting on dots or trimming whitespace. When emitting RTL,
  escape keywords according to the source language.
* `ordinal` is position in a declaration or extraction list; `sequence` is
  execution order inside a procedure. Neither is an identity.
* Every id is issued by the exporter in one pass; 0 is never an id. The
  REFERENCES clauses are enforced by the verifier's `foreign_key_check`,
  not per-insert, and the enum domains are enforced there too rather than
  by a CHECK: a string IN-list evaluated per row costs more than the rest
  of the insert, and the verifier covers the same domains plus the
  NULL-required combinations a CHECK cannot express. The value domains are
  contract and are listed in this document. `db_info` is the exception that
  keeps its CHECKs — the per-row cost that rules them out elsewhere is one
  row there.

## Against the standard object model

The vocabulary is the SystemVerilog object model's wherever one exists, because a reader arriving with VPI or netlist instincts
should not have to learn new words for old objects. Where this schema
departs from it, the departure is listed here rather than left to be
inferred — the same courtesy `vpi_user.h` gets from any tool that extends
it.

**The same object, the same name.** These carry the standard's meaning:

| here | standard |
|---|---|
| `module` | `vpiModule`, `vpiInterface`, `vpiProgram`, `vpiPackage` — the definition, per `def_kind` |
| `inst` | `vpiInstance` |
| `inst_param` | `vpiParameter` |
| `prim` | `vpiPrimitive` — `vpiGate`, `vpiSwitch`, `vpiUdp`, per `prim_kind` |
| `term` on the root | `vpiPort`; OpenAccess oaTerm, the block-boundary port |
| `term` on a child | `vpiPort` of the instance; OpenAccess oaInstTerm, the pin |
| `net` | `vpiNet`; OpenAccess oaNet |
| `proc` | `vpiProcess` — `vpiAlways`, `vpiInitial`, `vpiFinal` |
| `proc_event` | `vpiEventControl` on a process, `vpiEventStmt` for a wait |
| `net_conn` | `vpiHighConn` — the pin's outside |
| `term_map` | `vpiLowConn` — the pin's inside |
| `v_driver`, `v_load` | `vpiDriver`, `vpiLoad` — asked there as relations of a net |

**The same object, a different shape.** The name is the standard's; what the
row holds is not:

* `net` also carries what the standard files under `vpiVariables`. Dataflow
  does not distinguish them and a dependency end is one id, so they are one
  relation; `decl_kind` says which it was (`wire`, `trireg`, a nettype's own
  name, or `variable`).
* `net_conn` and `term_map` are row SETS. `vpiHighConn` and `vpiLowConn` are
  each one handle; here a connection is one row per atomic segment, each
  with its window of the formal, because `.q({2{r}})` is two segments of one
  pin and one handle cannot say so.
* `tree_node` is one relation for every kind of hierarchy level —
  instance, `vpiGenScope`, primitive, package, and an unresolved
  instantiation — under one id space, so `a.b[0].c` resolves by one indexed
  lookup per segment without knowing what each level is.
* A bit range is an LSB-relative offset into the flattened object, never
  `vpiLeftRange`/`vpiRightRange`'s declared indices. See *Bit ranges*.
* `stmt` is one relation where the standard has a class hierarchy of
  statements. `stmt_kind` discriminates, and a statement-level construct
  the model does not otherwise name gets a row on the same terms — the
  procedure header's `event_control`, an `alias`, a `release`.
* `data_type` interns display text. `type_layout` and `type_member` model
  fixed bit offsets independently of that spelling.

**No counterpart in the standard.** These are this schema's own, and a
consumer should not go looking for them in `vpi_user.h`:

* `net_dep` — the standard offers `vpiDriver` and `vpiLoad` as relations a
  simulator computes on demand. Here every arc is a stored row with its
  statement, its operand or target row, its bit windows and its call site,
  so a trace is a query rather than a callback.
* `hier_ref` — a reference that leaves its instance. The standard has
  `vpiFullName` as a string property; there is no object for the reference
  itself, and no place to put its resolution, its access direction or its
  window.
* `call_site` — one subroutine-body expansion. Needed because a body is
  walked once per call, which the standard's model does not represent.
* `branch` / `branch_label` — the gating context as a tree of levels. The
  standard has `vpiIf`, `vpiIfElse`, `vpiCase` and the loops as statement
  objects with a `vpiStmt` relation, i.e. the control flow as containers.
  Here they are not statements at all (see *What is not here*): a level is
  a context statements point AT, so "what gates this" is a chain walk from
  the statement rather than a search for the statement inside a tree.
  `vpiCaseItem`'s labels are rows with their values elaborated.
  `static_taken` and the iteration space have no counterpart: both are
  facts about the elaboration the standard leaves to a simulator.
* `stmt_target`, `assign_operand`, `expr_ref` — positioned, classified
  references. The standard keeps expression trees; these are the flattened
  reference rows the trees are reduced to (see *What is not here*).
* `db_info`, `src_file`, `file` — the seal and the provenance. Nothing in the
  object model answers "which files did this come from, and have they
  changed since".
* `stmt.stmt_kind`'s vocabulary is this schema's own words, not the
  standard's class names, though most name the same construct
  (`vpiAssignment`, `vpiContAssign`, `vpiTaskCall`, `vpiEventStmt`,
  `vpiDisable`).

## Provenance

`src_file` holds every file slang actually read, absolute path and
SHA-256, so a consumer can tell whether the database and the RTL diverged.
Its rows are interned in path order, which is what lets two exports of an
unchanged design be compared row for row: its ids come from SQLite rather
than an extractor counter, so its insert order is its id order, and the order
slang hands the buffers back in is the order a thread pool finished reading
them.
`file` holds the paths rows carry — relative to the export working directory —
joined to their src_file. `db_info` is the seal: one row, one column per
fact, every column NOT NULL but `top` — the space-separated names of the
elaborated top instances, NULL when the design elaborates none. It is a
STRICT table, so a count is an integer rather than a string that reads like
one, and `analysis_status`'s agreement with its counts is a CHECK rather
than a rule stated in prose.
`analysis_status` is `complete | partial | hierarchy_only`, and the exporter's
exit code (0, 3, 4) is the same word: a caller can branch on it without
opening the file. It agrees with the counts beside it, each of which is
published: `error_count`,
`empty_procedure_count` (skipped procedures), `duplicate_path_count` (two
siblings sharing one (parent, name) pair, so a path lookup stops resolving
uniquely), `truncated_call_count` and `unanalysed_inst_count` — an
occurrence stamped from a module body the analysis never reached, which has
hierarchy and connections and no procedure at all, though no design measured
here produces one. Any of the five non-zero makes `partial`, and `partial`
with all five zero is a malformed file: the status is never a claim a
consumer cannot look at. Unresolved instantiations do not make `partial`,
and neither do checkers: both are things the export declines to model, not
places the walk fell short. `hierarchy_only` has one cause: the compilation was fatally
errored, so slang analysed no dataflow to export. `unresolved_count`
counts unresolved instantiation *sites* (one per written instantiation, however many
occurrences stamp out); the per-occurrence picture is
`tree_node.node_kind='unresolved'`. `config_digest` fingerprints the inputs;
two exports with one digest saw the same filelist, defines and flags.

A `hierarchy_only` database of an infinitely recursive design holds a
*prefix* of the elaborated tree: an instance whose module AND parameters are
already those of one of its own ancestors keeps its own nets, terminals,
incoming connections, generate scopes and primitives, but no child
instances, because the recursion has no end. Parameters are part of the
test, so a finite parameterised recursion — a tree that halves its width
each level and terminates — is stamped whole. One level is recorded per
recursion, not the depth slang happened to reach before it rejected the
design. `recursion_count` is how many such instances there are, which is
what tells a truncated tree from a whole one: `hierarchy_only` says there is
no dataflow, not that the hierarchy stops early.

## What is not here

* No clock domains, no `clocked` flag, no election of "the" clock. That
  needs constraints this tool does not read; both events of
  `@(posedge clk or negedge rst_n)` are recorded, and the choice is the
  reader's.
* No branch-condition truth tables on statements. Which assignment "was in
  effect" is not evaluable from a waveform by SQL. The conditions are
  recorded — their structure in `branch`, their reads in `branch_ref` — and
  the evaluation is the reader's. `branch.static_taken` is not an evaluation: it reports what the
  elaboration settled.
* No `stmt` rows for control-flow constructs. `if`, `case`, loops and blocks
  are not statements here and `stmt` has no parent-statement column; a
  procedure's shape is `sequence` order plus each statement's `branch_id`.
  "What gates this statement" is that level and the chain above it, which
  `branch_ancestor` gives in one join; the *reads* of those levels are their
  `branch_ref` rows, not the statement's `control` dependencies — a gated
  statement that drives nothing (a `release`) has gating and no dependencies
  at all.
* No unrolled loop bodies. A constant-bounded loop is one statement with the
  iteration space on its `branch` row, not one statement per iteration. Bit
  precision inside the body is what that costs: `din[7-j] → rev[j]` is a
  whole-signal row at `exact=0`, recovered from the iteration space and the
  source at the location the row names.
* No pattern structure for `case … matches`. The point records
  `case_kind='matches'` and each arm is a level whose reads are its filter's;
  the patterns are not modelled.
* No source text. The file, line and column are here; the text is in the
  file.
* An assignment pattern is positioned per element only where its element
  order runs most significant first: a concatenation always, and a pattern
  against a PACKED aggregate. Against an unpacked one — and for a
  `'{index: value}` pattern against an array of either kind — the order is
  the opposite, so those record one dependency per operand against the
  whole target at `map_exact=0` rather than a window each. `'{default: e}`
  and `'{N{e}}` do the same for a different reason: one written expression
  stands for several members, and the row count follows what was written.
* No expression trees, no temporaries. `assign y = (a & b) | c` is three
  operands, three dependencies onto `y`, `map_exact=0`, and no
  fabricated `tmp` net. A consumer that needs the expression's shape reads
  the source at the location the row names.
* `-> ev` records as `stmt_kind='trigger'` naming the event it fires,
  the same shape a system task's write has: a target and a source-less
  dependency, surfacing in `v_driver` as `trigger`. Nothing feeds an
  event — the cause is control reaching the statement — so the kind is
  distinct from `constant`, which would say the event is tied off.
  `disable` records as `stmt_kind='disable'`; it names a block rather
  than a net, so it carries only the condition that gated it, which
  otherwise had no statement to be a read of.
* A system task that writes an argument — `$readmemh` into a memory,
  `$sscanf` or `$value$plusargs` into a variable, `$cast` into its
  destination — records a target and a source-less dependency, surfacing
  in `v_driver` as `system_task`. The signal is driven; the source is a
  file or a plusarg, outside anything this schema names, and the kind is
  distinct from `constant`. Called inside a CONDITION it still writes, and
  gets a `stmt` row of its own so the write has a statement to be told
  apart by — the answer the procedure-header `event_control` row is to
  reads with nowhere to belong.
* `force` records as a blocking assignment marked `construct='force'`
  (procedural `assign`, `'proc_assign'`) — the hijack is findable with
  one WHERE, and its dataflow stays a blocking assignment's.
  `release`/`deassign` record as `stmt_kind='release'`, naming their
  lvalues and driving nothing. What is still absent is any judgement of
  which driver "wins" while a force is active — that is simulation, not
  structure.
* Checkers are not modelled: a `checker` instantiation produces no rows —
  no tree node, no nets, none of its assertions. `db_info.checker_inst_count`
  says how many were passed over, so the absence is readable; it is not a
  cause of `partial`, since a construct this tool declines is not a walk
  that fell short.
* Variable initialisers (`logic [7:0] c = 0`) are not drivers; net
  initialisers (`wire w = a & b`) are, because the LRM says so.

## Known limits

* `$unit` compilation-unit items keep `resolved_*` NULL: nothing stamps the
  compilation unit, so there is no object to resolve onto. Their dataflow is
  not silent (`driver_kind='external'`), but the far object has no row: a
  trace ends at the reference text. So do the two upward shapes the search
  declines — a selected first component and one anchored on a generate
  block. (Package variables and ordinary upward names do resolve — see
  *Packages* and *Hierarchical references*.)

* A built-in method's effect on the object it is called on is not
  modelled. `q.push_back(x)` records the call (`stmt_kind='call'`,
  `construct='push_back'`) and its argument as a read, and nothing that
  says `q` was rewritten — so a queue has loads and no driver. Queues,
  dynamic and associative arrays are testbench constructs; the
  synthesizable subset does not meet them, and the mutation has no honest
  arc to record for the methods that take no value argument.
* Clocking blocks are not modelled: a clocking block declares no nets and
  gets no rows, and a `cb.sig` reference has no special handling. Virtual
  interfaces likewise — a `virtual interface` handle is a run-time value,
  and references through one degrade like any dynamic access. Both are
  testbench constructs; the synthesizable subset does not meet them.
* A non-ANSI concatenation formal (`.p({hi, lo})`) is exported as one
  terminal with its two inside segments and one `net_conn` row per member,
  each carrying the member's window of the formal. `examples/constructs/
  portshape.sv` covers it, with a declared Verilator expect-fail: Verilator
  rejects complex ports, Icarus accepts them.
* Task and function bodies have no `proc` rows; their statements
  belong to the procedure that reached them, and a subroutine no procedure
  walks contributes nothing. A body called from N sites is N sets of rows,
  bounded by a per-module expansion budget — a pathological call DAG that
  exceeds it reports the skipped sites rather than exhausting memory, and
  `db_info` says the export is `partial`.
* A subroutine's formals are one net per subroutine, not one per call site.
  The formal is shared, so a transitive cone that ignores call sites admits
  combinations no single call makes (`g1` with the second call's argument).
  This is *filterable* rather than fixed in the storage: every `stmt` and
  every `net_dep` a body walk produces carries a `call_site_id`, and the
  three statement views derive it for the rows that hang off a statement, so
  a consumer that follows one call's rows at each hop keeps each call's real
  combination (see *Tracing across calls*). Per-call-site formal NETS —
  materialising the shared net once per site — would remove the need to
  filter at all, and are not modelled.
* A function call contributes both a summary arc (each argument to the
  call's target) and the detail arcs through its formals, so a fan-out
  count over both double-counts that read. The detail path also stops at
  the function's return net, which has no arc onward to the target.
* A macro-assembled reference spans two buffers and cannot be recovered as
  one span; it is counted (the seal's external tally), not stored.
* Statements slang marks bad take their enclosing block out of the walk;
  `empty_procedure_count` says how often, and the diagnostics say why.

## Interfaces

An interface is not a special case in this schema. An interface instance
goes through the same template/stamp pipeline as a
module: a `tree_node` plus an `inst` (its `module` row says
`def_kind='interface'`), its variables are `net` rows, its procedures and
statements their ordinary rows. What differs is the boundary:

* On the USING module, an interface port is a `term` with
  `term_kind='interface'`, `direction` NULL (it has none) and `modport`
  when one is named. It has no `term_map` rows — no nets stand behind it —
  and its binding is a `net_conn` with `conn_kind='interface'` naming the
  bound interface `inst`, resolved through pass-through chains.
* No dataflow arc crosses the binding itself. Dataflow happens through
  MEMBER references: `bus.vld` resolves — modports included, past the
  modport symbol to the net behind it — to the interface instance this
  occurrence is actually bound to, and the dependency is an ordinary
  `net_dep` whose far end is that interface's net. Two modules on one
  interface meet at those nets, which is where a trace crosses.

* A subroutine DECLARED in the interface and called through a port
  (`bus.stamp(d)`) is walked, like every subroutine, at the call site — so
  its statements are the caller's rows, and the interface variables its
  body names resolve through the same terminal a member reference takes.
  The arcs land on the interface instance's nets, cross-instance, gated by
  whatever gated the call. Its FORMALS are not nets of the interface —
  nothing walks that body's own subroutines — so what an argument
  contributes stays an unresolved reference, `driver_kind='external'`,
  exactly as a package subroutine's formal does (see *Packages*).

So "what drives `axi_if.master`'s `vld`" is `v_driver` on the interface
instance's own net.

## Packages

A package is a *pseudo-occurrence*: not part of the elaborated tree — it
has no parent and instantiates nothing — but given the same object rows as
one. It is a `tree_node` with
`node_kind='package'` (`parent_node_id` NULL, above the roots), a matching
`inst` with `parent_inst_id` NULL and a `module` of `def_kind='package'`,
and each package variable is a `net` under it.

That is all it takes for a `pkg::mask` reference to resolve. slang settles
the `::` at compile time, so such a reference is a plain read of the
package variable's symbol; the exporter records it as a `hier_ref` whose
`path` keeps the `pkg::` prefix (`cfg_pkg::mask`) and whose
`resolved_net_id` is the package net. The dependency across it is an
ordinary `net_dep` — `driver_kind='data'`, not `'external'` — and an
imported bare `mask` resolves the same way, because the symbol still knows
its package. Two modules reading one package variable meet on its net,
exactly as two modules on one interface meet on the interface's net.

Only package *variables* become nets. A package subroutine's formals are
not among them, so a call that passes actuals through them records the
write to the actual — a `stmt_target` and a `procedure` dependency with no
source net, which `v_driver` reports as `driver_kind='procedure'` with a
NULL driver — and no dataflow THROUGH the subroutine: the argument binding,
the body's reads and the body's write to the formal are all `hier_ref` rows
that resolve to nothing, so what the actual is written FROM is not
recorded. A package subroutine that touches package variables
only — `enable = |mask` — is a different matter and arcs normally. A
package of nothing but
`localparam`, `typedef` and functions is a node with no nets. `$unit`
compilation-unit items are not stamped yet and
stay `external`. A package variable's initializer is not a driver (the LRM
rule for variables), so the exporter walks no package-internal dataflow;
its drivers and loads are the modules that reference it.

## Tracing across inout, tran and alias

Bidirectional structure is stored as arcs both ways. Three rules for a
walk over it:

* **Recursion terminates by dedup, not by direction.** A recursive CTE
  with `UNION` (never `UNION ALL`) carries a visited set for free; a
  `tran a b` (a↔b, two rows) or an aliased pair then costs one revisit
  that dedups away, not a loop. The visited set must be the net id and
  nothing else: one extra column that varies per hop — a depth, a path —
  makes every `(net, depth)` pair novel and the bidirectional arcs bounce
  forever. A depth is computed outside the cone, `MIN() GROUP BY net`,
  never carried through it.
* **Pairs share provenance.** The two arcs of one switch share `prim_id`;
  the two directions of one inout crossing share `conn_id`; an alias
  pair shares `stmt_id`. Treat rows with one provenance id as one
  undirected edge when the question is "what is electrically one node",
  and as two directed arcs when it is "which way may data flow".
* **Kinds keep counts right.** `alias` is excluded from multiple-driver
  counts by its kind; an inout bus with N modules on it has N potential
  drivers, and the schema reports that. Resolving which one wins is
  simulation, not structure.

A driver *count* counts sources, not rows: an arc is one (source element,
target element) pair, so `y = a + b` is two rows sharing one `stmt_id` and
one inout crossing is two rows sharing one `conn_id`. Deduplicate by the
provenance id and exclude the kinds that gate or bind rather than drive:

```sql
SELECT signal_net_id,
       count(DISTINCT COALESCE('s'||stmt_id, 'c'||conn_id,
                               'p'||prim_id, 't'||term_id)) AS drivers
FROM v_driver
WHERE driver_kind NOT IN ('alias', 'terminal', 'control')
GROUP BY signal_net_id HAVING drivers > 1;
```

`control` is out with `alias`: a condition gates its target, it does not
drive it.

## Tracing across calls

A task or function called twice is two call sites sharing one set of formal
nets. A fan-in cone that treats those formals as ordinary nets mixes the
two calls — it reaches a formal, then *both* callers' arguments, admitting
`g1` (call 1's gating) with call 2's argument, a path no execution takes.

`call_site_id` identifies the expansion that produced a row. `v_call_site`
names its caller statement, subroutine and depth; `parent_call_site_id`
links nested expansions. The tag is exposed on `v_trace_edge`, `v_net_dep`,
`v_driver`, `v_load`, `v_stmt`, `v_stmt_target` and `v_stmt_operand`.

A context-sensitive trace must track the call chain across argument bindings
and body dependencies. Nested calls have distinct ids: in
`outer(a)` calling `inner(u)`, `a → outer.u` belongs to the outer site,
while `outer.u → inner.v` and the inner body's dependencies belong to its
child site. Filtering the entire walk by one fixed `call_site_id` cuts this
path. Conversely, allowing every child of a parent can mix sibling calls.

The shared formal is still one net row. A trace that ignores call context
can mix calls; the tags do not add paths absent from the exported graph
(see *Known limits*).
