# Changelog

All notable changes to this project are documented here. The format is loosely
based on [Keep a Changelog](https://keepachangelog.com/). The tool uses
[Semantic Versioning](https://semver.org/); the database contract consumers read
carries its own integer, `db_info.schema_version`, which moves independently.

## [Unreleased]

## [0.4.0] — 2026-12-31

### Added

* [Schema v24](doc/schema-history.md#v24) exposes array bounds, aggregate
  member offsets, statement and connection ranges, branch predicates and
  static unreachability. Re-export RTL for readers using this contract.
* Query process sensitivity and direct procedural writes through `v_proc`
  and `v_proc_write`.

### Fixed

* Keep distinct layouts and bit selections across parameter specializations.
* Limit `force` and procedural `assign` to their own writes.

## [0.3.2] — 2026-12-28

### Changed

* The exporter writes schema v23. Re-export RTL and use a reader that
  supports v23. See [schema history](doc/schema-history.md#v23) for the
  column and value-domain changes.
* `net.symbol_role` distinguishes design objects, block locals, subroutine
  arguments, locals and return variables. `call_site.enclosing_branch_id`
  identifies the active branch even for calls inside conditions.
* `v_net_dep.const_value` and `v_net_conn.const_value` expose sized binary
  values. Repeated values share storage across assignments and ports.
  Nonintegral constants retain their classification with a NULL bit string.
  Expressions without a recorded source or proven value report `unevaluated`.

### Fixed

* Preserve call-site IDs on argument bindings in conditions and track
  nested calls and calls in net declaration initializers.
* Preserve caller locations and nested function reads in conditions and arguments.
* Evaluate stateless automatic functions in configuration tests and constant
  drivers. Keep loop counts unknown when calls can retain state, and mark
  zero-count repeat bodies unreachable.
* Keep drivers and loads visible on all possible bits when a runtime index
  calls a function that can retain state. Preserve known outer selections
  and exact indices from simple, stateless Verilog functions.
* Correct selected port mappings, alias slices, call output writes,
  generate scope ownership and unpacked package variable widths.

## [0.3.1] — 2026-09-29

### Changed

* slang parses with everything its `--compat vcs` applies: ten relaxed
  compilation rules (`AllowUseBeforeDeclare`, `AllowHierarchicalConst`,
  `RelaxEnumConversions`, `RelaxStringConversions`,
  `AllowRecursiveImplicitCall`, `AllowBareValParamAssignment`,
  `AllowSelfDeterminedStreamConcat`, `AllowMergingAnsiPorts`,
  `AllowArrayConcatAssignPattern`, `AllowLibModuleRedefinition`), one analysis
  rule (`AllowMultiDrivenLocals`), `+incdir+`/`-I` searched before the
  including file's own directory, and spaces allowed after a macro line
  continuation backslash. Constructs VCS accepts no longer cost the statements
  around them: tinyriscv and VeeRwolf both export `complete` with no
  elaboration errors. The schema is unchanged (still v22); `config_digest`
  includes the mode, so its value differs from 0.3.0 for the same inputs.
* `-v` library files are loaded as libraries rather than as ordinary sources:
  a source definition of the same module wins silently wherever the filelist
  lists the library (previously a library listed after the sources replaced
  the source module), and an uninstantiated library module no longer becomes
  a top. Under `--single-unit` library files see the sources' macros.
* A module defined in more than one source file is reported on the terminal
  with the location of the copy that was exported (slang keeps the last one
  read); previously this was a warning in the log only.
* The VeeRwolf reference export uses `--single-unit`, as Verilator builds it:
  `common_defines.vh` defines the `RV_*` macros every later VeeR file uses.
  Measured performance in the README reflects the complete parse (3,955
  instances, up from 1,925).

## [0.3.0] — 2026-08-31

### Added

* Schema v22 exposes `map_kind` (`exact`/`inexact`) on `v_driver` and `v_load`,
  the normalized mapping precision previously only on `v_trace_edge`. Its value
  matches `v_trace_edge` for a dependency and the physical `conn_arc` for a
  crossing, and is `inexact` (never NULL) where a row has no second end. A
  consumer that needs per-arc spelling and provenance no longer recomputes
  precision from the raw `map_exact`/`*_exact` flags.
* `v_load` gains `dep_kind`, the dependency's own
  `data`/`control`/`primitive`/`procedure`/`alias` that `load_kind` folds into
  `dataflow`, so distinguishing a datum read from a gate read needs no rejoin to
  `net_dep`.

### Changed

* The public database contract is schema v22: still 27 tables and 19 stable
  views, with the two added columns and unchanged row granularity. The raw
  `src_exact`/`tgt_exact`/`map_exact` and range columns remain. Consumers must
  re-export RTL before reading the schema v22 layout.
* Database verification holds the new columns equal to the graph contract row
  for row: each view's `map_kind` against `v_trace_edge` and `conn_arc`, and
  `v_load.dep_kind` against the dependency's own kind.

## [0.2.0] — 2026-08-30

### Added

* Schema v21 materializes directed `conn_arc` rows from effective
  `net_conn × term_map` overlaps. Every arc keeps both provenance ids, explicit
  conservative ranges, `exact`/`inexact` mapping precision, and indexes on its
  source and destination nets.
* `v_trace_edge` provides one normalized graph contract over `net_dep` and
  `conn_arc`. It separates RTL semantics in `edge_kind` from bit correspondence
  in `map_kind`, preserves statement and source provenance, and supports indexed
  one-hop lookup in either direction without storing a transitive closure.

### Changed

* The public database contract now contains 27 tables and 19 stable views.
  Existing fact tables and the `v_driver` / `v_load` compatibility views remain
  available. Consumers must re-export RTL before reading the schema v21 layout.
* Database verification independently recomputes connection overlap geometry
  from the fact tables, checks materialized-arc equivalence, exact-range
  invariants, concat pairing, dynamic-index semantics, and indexed query plans.
* The field reference, schema history, coverage report, bilingual README, and
  measured generation/query performance describe the schema v21 contract.

## [0.1.0] — 2026-08-28

First release.

`rtl-designdb` elaborates a SystemVerilog design with slang v11.0 and writes it
to one SQLite file — hierarchy, declarations, and net-to-net dataflow — with no
simulator involved and no runtime in the output.

Ships schema v20: 26 tables, and a stable interface of 18 `v_` views whose
columns, NULL rules and row granularity are the versioned contract. Rows hang off
the elaborated instance rather than a folded module. Gating levels form a tree
with a precomputed transitive closure. Every database carries a typed `db_info`
seal, and the process exit code reports the same completeness without opening the
file: `0` complete, `3` partial, `4` hierarchy only, `2` bad input, `1` failed.

Input is a VCS-style filelist. See [README.md](README.md) for the command
surface and [doc/designdb-schema.md](doc/designdb-schema.md) for the field
reference.
