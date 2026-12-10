# IR & codegen — as-built notes

> `doc NN`/`doc 14` section references below are provenance to the
> retired plan chapters; this document is authoritative (see
> `architecture.md` §7).

## String/aggregate lowering

String stores preserve the blob representation invariant (length unit,
live code units, zero padding) through memory operations rather than
`extractvalue`/`insertvalue` aggregate reconstruction. Cross-capacity
stores zero the destination capacity, copy the bounded source payload,
and clamp the length unit when truncating. `=`/`<>` compare the length
unit and then scan only the live units in a bounded runtime loop; the
loop is allocation-free and libc-free. This avoids O(capacity) SSA
chains for ordinary `STRING[255]`/`STRING[511]` programs while keeping
the exact truncation and comparison semantics.

Object emission runs LLVM's narrow `memcpyopt` pass on a cloned module
before invoking the target backend. Aggregate load/store copies are
legal IR but instruction selection scalarizes them element-by-element,
which made DAG combining dominate large string/FB programs; `memcpyopt`
recognizes those copies while they are still cheap IR patterns. This is
not a full optimization pipeline and the canonical package bitcode is
still emitted before the object-only transformation.

## Library object linking

A compatible host-target library package has two roles during an
application build. Its `IrBitcode` is linked into the application
package's retained bitcode so the `.tplc` remains a complete,
retargetable interchange artifact. Its relocatable `TargetObj` is
linked directly into the native `.so`, avoiding a second LLVM backend
compilation of unchanged library bodies. These paths are deliberately
separate: object linking is a native-link optimization, not a reduction
of the package contract.

The driver scans object symbol tables in-process for defined and
undefined `__tplc_pou_*` symbols, seeds the closure from call sites in
the application module, and links only library objects that provide a
needed symbol. `objcopy` localizes unexported POU definitions plus the
library-local `tplc_abi_version`; this prevents same-named baked-in
helper POUs in different libraries from colliding while preserving each
object's internal implementation. Whole unused library objects are
omitted, but the current monolithic object granularity cannot strip
unused functions from an otherwise-needed object. Missing, non-ELF, or
endian-incompatible objects select the legacy whole-module bitcode
pipeline instead.

## Online-change emission (online-change.md)

- `tplc-mir/migrate.rs` decodes LAYD/SMAP/TYPC from a predecessor
  package, expands leaf fields (struct/FB members, array elems), and
  classifies rules: `copy` (same name + identical canonical type sig),
  `transform` (signed/unsigned int widening chains, `REAL→LREAL`,
  TIME by ns, `STRING(n)→(m)` prefix, array-bound growth, same-size
  enum reorder), `default-init`, `dropped`, `deny`. Type signatures
  are canonical (structure, not index), so rules survive TYPC index
  reordering between compilations.
- `tplcc build --change-against <pkg>` plans the diff up front; any
  `deny` rule fails the build with `CHANGE-DENY<n>` diagnostics (the
  unsafe change never reaches a runtime). Clean plans emit a MIGD
  section: `predecessor_hash` (sha256 over pred LAYD+SMAP+TYPC),
  rule table, embedded predecessor LAYD.
- `llvm_emit::emit_migrate` emits `tplc_migrate`: old/new layout-hash
  compare → `TPLC_E_MIGRATE_LAYOUT` (-32), deny-rule marker → -33,
  then per-rule copy/memcpy, widening `s/zext`, literal-init stores;
  blob-range checks → -35; `out_status` OK/OK_DEGRADED,
  `out_first_error` = first failed field index. Descriptor `flags`
  bit0 set; `Module::open` requires the symbol when the flag is set.
- JIT-verified in `tplc-codegen/tests/llvm_e2e.rs` (copy, INT→DINT
  widen, hash race, blob-range) and end-to-end via
  `tests/online_change/e2e.sh`.

## Behavior vectors (P1-10)

`tplcc vectors run <file.jsonl|dir>` executes JSONL vectors on the L1
interpreter: `{id, program, cycles:[{i:hex, t_ns, expect_q:hex,
expect_fields:{name:val}, expect_fault:rc}], source, checked_arith,
shadow}`. `i`/`expect_q` are image bytes
routed through the io_bindings (same addressing as runtime); field
expects accept `T#500ms`, `TRUE`, `16#…`, ints, floats.
`checked_arith: true` compiles every leg (active and `shadow`
candidate) with `--checked-arith` semantics: integer div/mod by
zero aborts the scan with `expect_fault: -19`, int
add/sub/mul/neg overflow and `INT_MIN / -1` with `-20`, and
out-of-range conversions with `-21`, instead of saturating,
wrapping, or truncating. `expect_fault` asserts the task rc; on the L2 leg
`vector_run.py` additionally greps the runtime's
`program fault rc=` line and keeps `%Q` frozen after the faulted
scan.

Corpus: `tools/oracle/corpus/` (spec-derived vectors incl. TON,
CTU, string/conv/ref cases and the `div.zero.*`/`ovf.*`/`rng.*`
arithmetic trio, all green). `tools/oracle-matiec/`
holds the quarantined GPL adapter skeleton per doc 14 §3 (subprocess
only, outputs = data); matiec isn't installed — `source:"spec"`
vectors stand in until `iec2c` produces real traces.
