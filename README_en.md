# RTLDebugDBKit

> **SystemVerilog → elaborate → SQLite**

<p>
  <img alt="Release" src="https://img.shields.io/github/v/release/neveltyc/RTLDebugDBKit?sort=semver&style=flat-square&color=3366cc">
  <img alt="CI" src="https://img.shields.io/github/actions/workflow/status/neveltyc/RTLDebugDBKit/ci.yml?branch=main&style=flat-square&label=CI">
  <img alt="schema" src="https://img.shields.io/badge/schema-v24-3366cc?style=flat-square">
  <img alt="slang" src="https://img.shields.io/badge/slang-v11.0-3366cc?style=flat-square">
  <img alt="license" src="https://img.shields.io/badge/license-BSD--3--Clause-3366cc?style=flat-square">
</p>

[简体中文](README.md) · **English**

RTLDebugDBKit elaborates SystemVerilog with slang and writes the design
hierarchy, nets, port connections, RTL statements, control conditions and
static data dependencies into SQLite.

It exists to answer questions like:

* What drives this signal?
* What logic reads this signal?
* Which RTL does a driver correspond to?
* Which `if` / `case` / loop gates an assignment?
* What are a signal's upstream and downstream dependencies?
* How are the two sides of a module / interface boundary wired?

> [!NOTE]
> The database records the elaborated design structure and its static
> relationships. It holds no waveform values, no simulation time, and no
> runtime state.

---

## Install

Download the binary for your platform from
[Releases](https://github.com/neveltyc/RTLDebugDBKit/releases/latest).

```bash
# Linux
chmod +x rtl-designdb-linux-amd64
./rtl-designdb-linux-amd64 --version
```

---

## Command line

```text
rtl-designdb [options] <source...>
```

| Option | Meaning |
| --- | --- |
| `-f`, `-file <file>` | VCS-style filelist |
| `+define+A=B` | Define a macro |
| `+incdir+<dir>` | Include directory |
| `-I <dir>` | Include directory |
| `--top <module>` | Set the top module |
| `--single-unit` | All files share one compilation unit, so a macro defined in an earlier file reaches later ones (Verilator's default; needed by projects such as VeeR that define macros in a common header) |
| `-o <file.db>` | Output database |
| `--diag [N]` | Show diagnostics |
| `--log <file>` | Log file path |
| `--nolog` | Do not write a log |
| `--time-report` | Report per-phase timing |
| `--quiet` | Reduce output |
| `--version` | Print version |
| `-h`, `--help` | Show help |

The filelist understands:
`+define+` · `+incdir+` · `-f` · `-file` · `-v` · `$VAR` · `${VAR}`

Relative paths resolve against the filelist's own directory.

`-v` library files follow VCS: a library module only fills in what the sources leave undefined, a source definition of the same name wins without a warning, and a library module nobody instantiates never becomes a top. When two source files define the same module, slang keeps the one read last, and the run says which one was exported.

slang always parses with the rules of `--compat vcs`: the 10 compilation rules VCS relaxes (use before declaration, implicit enum/string conversions, and so on) and 1 analysis rule (multiply driven function locals); `` `include`` searches `+incdir+`/`-I` before the including file's own directory; and a macro line continuation may have spaces after the backslash. RTL written against commercial simulators needs no source edits first.

---

## Generate a database

```bash
# Elaborate the top from a filelist and write design.db
rtl-designdb -f rtl.f --top veerwolf_core -o design.db
```

Check the database status:

```bash
sqlite3 -box design.db "SELECT * FROM v_db_info;"
```

`analysis_status`:

| Status | Meaning |
| --- | --- |
| `complete` | Elaboration and export finished |
| `partial` | Database is usable, but has analysis gaps |
| `hierarchy_only` | Hierarchy only |

> [!TIP]
> When distributing or archiving `design.db`, compress it with `zstd` or `xz`:
> SQLite files are highly redundant and typically shrink several-fold (about
> 5–7× with zstd, ~12× with xz), a significant storage saving; decompress once
> before use.

---

## The database

Tool version **0.4.0** uses database schema **24**.

RTLDebugDBKit stores an **instance-level design**.

```systemverilog
reg_block u_reg0 (...);
reg_block u_reg1 (...);
```

Even when two instances come from the same module definition, the database
records them separately:

```text
top.u_reg0.q
top.u_reg1.q
```

Drivers, loads, statements and dependencies all hang off a concrete instance.

### Main objects

| Category | Table / View | Contents |
| --- | --- | --- |
| Metadata | `v_db_info` | schema version, analysis status, gap counts |
| Hierarchy | `module` | module definition |
| Hierarchy | `v_tree_node` | instance / generate / primitive nodes |
| Hierarchy | `v_node_path` | full hierarchical path |
| Object | `v_net` | net / variable |
| Object | `type_layout` / `type_member` | Array dimensions and struct/union member offsets |
| Object | `v_term` | terminal |
| Object | `v_term_map` | terminal to inside-instance object mapping |
| Connection | `v_net_conn` | instance-boundary connection |
| Trace graph | `v_trace_edge` | normalized one-hop net → net dependencies |
| Dataflow | `v_driver` | direct driver of a net |
| Dataflow | `v_load` | direct load of a net |
| Dataflow | `v_net_dep` / `net_dep` | net → net static dependency |
| Dataflow | `v_net_attachment` | other relations attached to a net |
| Statement | `v_stmt` | RTL statement and source location |
| Statement | `v_stmt_target` | statement write target |
| Statement | `v_stmt_operand` | statement read operand |
| Process | `v_proc` / `v_proc_write` | Process sensitivity and direct assignment targets |
| Process | `v_proc_event` | event control |
| Control | `v_branch` | `if` / `case` / loop |
| Control | `branch_ref` | nets a branch condition reads |
| Control | `branch_ancestor` | branch nesting |
| Reference | `v_hier_ref` | hierarchical reference |

Full definitions are in [`doc/designdb-schema.md`](doc/designdb-schema.md).

### Common columns

| Column | Meaning |
| --- | --- |
| `*_id` | Object ID |
| `inst_id` | Owning instance |
| `net_id` | Net ID |
| `stmt_id` | Statement ID |
| `branch_id` | Branch ID |
| `src_path` | Source file |
| `src_line`, `src_col` | Source location |
| `width` | Bit width |
| `symbol_role` | Declaration role of a net or variable |
| `type_layout_id` | Bit layout. Scalars share a `scalar` leaf. NULL means no complete layout is available. |
| `sensitivity_kind` | Process sensitivity. `none` means no effective list. Analysis failure and standalone assertions yield NULL. |
| `enclosing_branch_id` | Innermost branch enclosing the call |
| `const_value` | Full four-state integer bits on `v_net_dep` and `v_net_conn`. Nonintegral constants retain kind `constant` with NULL bits. |
| `*_kind` | Object or relation type |
| `*_exact` | Whether the range / mapping is exact |
| `edge_kind` | RTL semantics of a one-hop dependency |
| `map_kind` | `exact` or `inexact` bit correspondence across an edge |

> [!TIP]
> The precise semantics of bit ranges, NULL, row granularity and exactness
> are in the schema document.

---

## Relationships

### Dataflow

```systemverilog
assign q = a & b;
```

becomes:

```text
a ──▶ q
b ──▶ q
```

Cases like a dynamic index still keep the dependency, but the bit mapping may
not be exact.

```systemverilog
out = mem[raddr];
```

Here `mem` is known to affect `out`, but the specific element may not be
statically determinable.

### Module boundary

Connections across a module are kept through the terminal:

```text
outside net ── terminal ── inside net
```

Main query entries:
`v_trace_edge` · `v_net_conn` · `v_term_map` · `v_driver` · `v_load`

### Hierarchical reference

```systemverilog
assign q = u_core.state;
```

If slang can resolve `u_core.state`, the database records the target instance
and object; on a resolution failure it still keeps the reference and its
resolution status.

---

## Querying

A common trace path:

> **path → net → trace edge → statement → branch → fan-in**

| To find | Query entry |
| --- | --- |
| A net from its path | `v_node_path` + `v_net` |
| Drivers | `v_driver` |
| Loads | `v_load` |
| RTL location | `v_stmt` |
| Enclosing control conditions | `v_branch` + `branch_ancestor` |
| Nets a branch uses | `branch_ref` |
| One hop upstream/downstream | `v_trace_edge` |

<details>
<summary><strong>Handy SQL</strong></summary>

```sql
-- A net from an instance path and signal name
SELECT n.net_id, p.node_path, n.net_name
FROM v_net n JOIN v_node_path p ON p.node_id = n.inst_id
WHERE p.node_path = 'veerwolf_core.rvtop.veer.dec.tlu'
  AND n.net_name = 'mhpmc_inc_e4';
```

```sql
-- Direct drivers
SELECT driver_kind, driver_name, stmt_id, src_path, src_line
FROM v_driver WHERE signal_net_id = :net_id;
```

```sql
-- Direct loads
SELECT load_kind, load_name, stmt_id, src_path, src_line
FROM v_load WHERE signal_net_id = :net_id;
```

```sql
-- Statement source location
SELECT stmt_kind, src_path, src_line, src_col, src_end_line, src_end_col
FROM v_stmt WHERE stmt_id = :stmt_id;
```

```sql
-- Branches enclosing a statement
SELECT b.depth, b.branch_kind, b.sense, b.is_unreachable,
       b.src_path, b.cond_line, b.cond_col, b.cond_end_line, b.cond_end_col
FROM stmt s
JOIN branch_ancestor a ON a.branch_id = s.branch_id
JOIN v_branch b ON b.branch_id = a.ancestor_branch_id
WHERE s.id = :stmt_id
ORDER BY b.depth;
```

```sql
-- Fan-in, four levels up
WITH RECURSIVE c(net_id, depth) AS (
  SELECT :net_id, 0
  UNION
  SELECT e.src_net_id, c.depth + 1
  FROM v_trace_edge e JOIN c ON e.dst_net_id = c.net_id
  WHERE e.src_net_id IS NOT NULL AND c.depth < 4
)
SELECT depth, count(*) FROM c GROUP BY depth ORDER BY depth;
```

</details>

Downstream consumer repository: [neveltyc/RTLTracer](https://github.com/neveltyc/RTLTracer). The single-file build (a database query tool) is at `rtltracer-v<schema_version>.py` on the `dist-bundle` branch.

---

## Schema contract

The schema version:

```text
db_info.schema_version
```

Schema v24 publishes **21 public `v_*` views**.

Prefer a view for ordinary queries. A few relations are exposed directly as
public base tables:
`net_dep` · `conn_arc` · `branch_ref` · `branch_ancestor` · `module` · `inst_param` · `expr_ref` · `prim` · `type_layout` · `type_member`

> [!WARNING]
> `v_conn_arc` and `v_constant_repr` are internal views outside the public query interface.

Consumers should treat [`doc/designdb-schema.md`](doc/designdb-schema.md) as
authoritative. Schema changes are in
[`doc/schema-history.md`](doc/schema-history.md).

---

## Build from source

Requirements:

* CMake 3.20+
* A C++20 compiler

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

SQLite is compiled into `rtl-designdb` by default.

```bash
# Use the system SQLite
cmake -B build -DCMAKE_BUILD_TYPE=Release -DDESIGNDB_SYSTEM_SQLITE=ON
```

The system SQLite must be 3.37 or newer.

---

## Logging and exit codes

Default log:

```text
rtldbgdb-elab.log
```

| Code | Result |
| ---: | --- |
| `0` | `complete` |
| `3` | `partial` |
| `4` | `hierarchy_only` |
| `2` | Input or option error |
| `1` | Export failure |

`0`, `3` and `4` all keep the database.

---

## Performance

Release build on macOS arm64, schema v24. Times are medians of five fresh exports.

| Design | Definitions | Instances | Nets | Statements | Dependencies | Connection arcs | Trace edges | Time | DB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| picorv32 | 1 | 1 | 225 | 744 | 3,373 | 0 | 3,373 | 0.02 s | 0.95 MiB |
| tinyriscv | 26 | 43 | 870 | 1,567 | 5,248 | 451 | 5,699 | 0.03 s | 1.50 MiB |
| VeeRwolf | 101 | 3,955 | 30,358 | 16,226 | 51,926 | 28,295 | 80,221 | 0.35 s | 20.35 MiB |

```bash
# See per-phase timing
rtl-designdb ... --time-report
```

---

## Documentation

* [`doc/designdb-schema.md`](doc/designdb-schema.md) — schema, columns and relationships
* [`doc/schema-history.md`](doc/schema-history.md) — schema history
* [`CHANGELOG.md`](CHANGELOG.md) — release changes
* [`third-party-licenses.md`](third-party-licenses.md) — third-party licences

<details>
<summary><strong>Repository layout</strong></summary>

```text
src/                    rtl-designdb
src/sql/                schema / index / views
doc/                    documentation
examples/               example and test RTL
scripts/                verification and release scripts
.github/workflows/      CI / release
```

</details>

---

## Licence

BSD 3-Clause — [`LICENSE`](LICENSE)
