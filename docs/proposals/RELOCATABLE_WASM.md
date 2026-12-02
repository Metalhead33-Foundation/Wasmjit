# Relocatable WebAssembly {#prop_relocatable_wasm}

*Can the In-Spec Build-Time Format Replace the Packer? An Experiment*

Status: experiment report (2026-12-02), run on the
`experiment/managed-webassembly-elf` branch. It answers one question, asked by
[`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md) §9.2: can **relocatable
WebAssembly** — `wasm-ld`'s `linking` section, the symbol table, `R_WASM_*`
relocations, and the PIC/`__memory_base` convention — make an independently
built module (a Go module, or any third-party artifact) usable with
[`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md)'s one-memory-many-modules
idea, and so solve the memory-layout and allocator problems **without** a bespoke
container? **Verdict: no, on all three counts, and the measurement says exactly
where each one fails.** Inside **one link unit** the in-spec format is the better
answer and the note says so; across artifacts it is not an answer at all, because
the convention has no data-symbol import and no cross-link layout.

Audience: anyone pricing [`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md)
§9.2/`MWA-7`, or reading [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md)
§12 (the linker question) and §13 (front-end allocator injection).

Follows the same split as the other engine-seam notes: §2 the mechanism → §3 what
it does not give → §4 what was run → §5 findings → §6 where the experiment is
weaker than the ideal → §7 consequences → §8 command survey → §9 evidence log →
§10 references. **Contains no new code**: it prices a toolchain, and the
measurement is the deliverable.

## 1. Document map

| Section | Question it answers |
|---|---|
| §2 | What does the relocatable/PIC mechanism actually specify? |
| §3 | Which of the three questions does it *not* answer? |
| §4 | What was measured, on which toolchains? |
| §5 | What are the findings (`RWO1`–`RWO7`)? |
| §6 | Where is this experiment weaker than the real scenario (`RWOD1`–`RWOD4`)? |
| §7 | What follows for the tree (`RWO-0`…`RWO-3`)? |
| §8 | Which commands were run, and how do they read? |
| §9 | Appendix: the evidence log, verbatim and trimmed |
| §10 | References |

## 2. The mechanism, in the toolchain's own terms

Relocatable WebAssembly is not a proposal in the specification. It is a
**convention** on top of the binary format, documented in the tool-conventions
repository's `Linking.md`, and implemented by `wasm-ld` (LLD's wasm flavour).
Four pieces matter here:

| Piece | What it is |
|---|---|
| a **relocatable object** (`.o`) | a wasm binary with a `linking` custom section holding a symbol table and per-segment info, one or more `reloc.*` custom sections, and an **import of `env.__linear_memory`** — a placeholder that says "I do not own memory; somebody will" |
| the **symbol table** | `F <name>` for functions, `D <name> segment=N offset=M size=S` for data, and the binding/visibility flags |
| the **relocations** | `R_WASM_MEMORY_ADDR_LEB`, `R_WASM_FUNCTION_INDEX_LEB`, `R_WASM_TABLE_INDEX_*`, … — the *linker* turns each into a number |
| the **PIC convention** (`--experimental-pic`, `-fPIC`) | data addresses are expressed through `__memory_base`, function addresses through `__table_base`, both **imported globals** the loader must set; data symbols become GOT globals |

The last row is the only one that makes a *linked* module relocatable at load
time. Everything above it is consumed once, by the linker, and never seen again.

## 3. What it does not give

The three questions of the experiment, stated as the conditions a "yes" would
have to meet:

1. **Shared linear memory.** A module built today must be able to run against a
   memory it did not define, in a region it does not choose, alongside modules
   built at other times by other toolchains. Relocatable objects say nothing
   about this: they say *how a linker should combine them into one module that
   defines its own memory*.
2. **Memory layout.** Two independently produced artifacts must be placeable in
   one memory without overlap, without relinking, and without the host rewriting
   code. The convention has to carry a base that a loader supplies.
3. **The allocator.** The artifacts must agree on who owns the heap and how
   `malloc` crosses the boundary, without rebuilding both sides.

## 4. What was run

**Snapshot (2026-12-02, `experiment/managed-webassembly-elf`, `extern/MhLib` at
`193a378`).** One host (Linux x86-64), these toolchains, nothing installed:

| Tool | Version |
|---|---|
| Go | `go1.27.4-X:nodwarf5 linux/amd64` |
| TinyGo | `0.40.1 linux/amd64` (using Go 1.27.4 and LLVM 20.1.1) |
| clang | `23.1.6` |
| LLD | `23.1.0` — the host has no `wasm-ld` binary, so the measurement invokes `lld -flavor wasm`, which is the same driver |
| wabt | `1.0.41` (`wasm-objdump`) |
| wasm-tools | `1.252.0` |

Nothing here is a WasmJit feature: every command is a toolchain invocation whose
output was read. The evidence is §9; the readings are §5.

## 5. Findings

| # | Finding | Evidence | Severity |
|---|---|---|---|
| `RWO1` | **A Go module is fully linked and owns its memory.** `GOOS=wasip1 GOARCH=wasm go build` emits a module with a *defined* memory (`pages: initial=32`), 8 mutable globals initialised to 0, 20,911 data segments, and **no** `linking` or `reloc.*` section. There is no relocatable form of it to obtain | §9 E1 | **High** — the experiment's first half is answered by the artifact itself |
| `RWO2` | **Go has no switch that would make the artifact cooperate.** `-buildmode=c-shared` succeeds (it exports `_initialize` instead of `_start`) but still *defines* memory; `-ldflags=-import-memory`, `--import-memory` and `-shared` are `flag provided but not defined`; `-buildmode=pie` is `not supported on wasip1/wasm` | §9 E2–E4 | **High** — a library-shaped Go module exists, an import-memory-shaped one does not |
| `RWO3` | **Data symbols cannot be imported.** A relocatable object's data symbol is `D <name> segment=N offset=M`; linking an object that *references* an undefined data symbol fails (`undefined symbol: <name>`), and `--allow-undefined` does **not** import it — the reference becomes `i32.const 0; i32.load`. Only *functions* become imports | §9 E5–E8 | **High** — this is the single fact that makes "link against a prebuilt module" impossible |
| `RWO4` | **Layout is a link-time absolute, not a load-time base.** The default global base is `65536`; `--import-memory` imports the memory and leaves the data segment at `init i32=65536`; `--global-base=131072` moves it. Two independent link runs both choose `65536`, so two such modules in one memory write to the same address | §9 E6, E9 | **High** — it is the layout problem, demonstrated |
| `RWO5` | **The one load-address-independent form requires rebuilding everything.** `-fPIC` + `--experimental-pic -shared` emits a module importing `env.memory`, `env.__memory_base` and `env.__table_base`, with data symbols as address globals — a cooperating loader can place it. It is not a property a prebuilt artifact can acquire, and it is not available to Go (see `RWO2`) | §9 E10 | **High** — the in-spec answer is "relink the world", which §12.6 option 2 already says |
| `RWO6` | **No allocator is involved.** Nothing in the convention moves a heap or names a `malloc`: the PIC story shares an allocator only by *convention* (side modules import `malloc` from the main module's dlmalloc). Go's allocator is `runtime.mallocgc`, internal, and its heap start is computed at run time from linker-provided module data, which is an address **baked into a data segment** — the exact boundary [`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md) §12.2 names | §9 E1, E10 | **High** — "relocations give nobody an allocator" is the whole finding |
| `RWO7` | **TinyGo could not be measured here.** `tinygo 0.40.1` refuses this host's Go 1.27 (`requires go version 1.19 through 1.25`). Its documented behaviour is the same shape as Go's (defines memory, no dynamic linking), but this note does not claim a measurement it did not make | §9 E11 | **Low** — a gap in the evidence, not in the conclusion |

Reading: `RWO3` and `RWO4` are the answers to questions 1 and 2, and `RWO6` is
the answer to question 3. `RWO1`/`RWO2` say the Go half never even reaches the
question: the artifact has no relocatable form, and its runtime's addresses are
fixed by its own linker. **Verdict: no.** Relocatable WebAssembly does not render
[`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md)'s packer redundant, and it does
not solve shared-memory layout or allocation for artifacts that cannot be
rebuilt.

## 6. Where this experiment is weaker than the ideal

| # | Deviation | Why it is safe | What it buys |
|---|---|---|---|
| `RWOD1` | **One host, one Go, one LLD.** No Windows/macOS, no older Go, no wasm-ld from another LLVM | the findings are about the *format convention* and about flags that either exist in a toolchain's interface or do not; a second host would re-measure the same interfaces | a measurement that can be repeated verbatim (§9) instead of a survey |
| `RWOD2` | **`lld -flavor wasm` stands in for a `wasm-ld` binary.** The host has none, and LLD dispatches on flavour | it is the same driver: `wasm-ld` *is* `lld -flavor wasm`, and the outputs are identical modulo the program name in diagnostics | the measurement happens at all |
| `RWOD3` | **The Go artifact is a hello-world.** Its 20,911 data segments are a property of the runtime, not of the program | the claim is about *where the addresses come from*, not how many there are; a larger program adds segments of the same kind | a corpus small enough to inspect by hand |
| `RWOD4` | **Nothing was executed.** The Go module was inspected, not loaded into WasmJit | the experiment asks whether the artifact *can* be placed in a shared memory; that is answered by its imports, its segments and its toolchain flags, before any engine is involved | no engine change was needed to answer the question |

Guardrail: every "no" above is a statement about the **convention**, not about a
toolchain's quality. A future Go with a PIC mode, or a `wasm-ld` that imports data
symbols, would re-open `RWO1`–`RWO4` — which is `RWO-2`/`RWO-3` in §7.

## 7. Consequences for the tree

The experiment changes no code, and the only artefact it leaves is this note.

| Milestone | Work | Closes | Done when |
|---|---|---|---|
| **RWO-0 — This report** ✅ | The three questions, the measurement, the findings and the log. | — | This note exists, is indexed, and `./Test/WasmJit '[docs]'` passes |
| **RWO-1 — Record the decision** ✅ | Say in [`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md) §9.2 what the experiment found, so the packer's niche is stated against a measurement rather than an argument. | `RWO3`, `RWO4`, `RWO6` | §9.2 cites this note and keeps the "if a rebuild is possible, the packer should lose" ordering |
| **RWO-2 — Re-open if Go grows a mode** | A Go release with `-import-memory`, PIC, or a relocatable object form. | `RWO1`, `RWO2` | Re-run §9's E1–E4 and E10; if any succeeds, the shared-memory answer changes and this note's verdict is superseded, not extended |
| **RWO-3 — Re-open if the convention grows a data import** | `Linking.md` gaining a data-symbol import (as opposed to `--allow-undefined`'s address-0 resolution). | `RWO3` | Re-run E7/E8; a data import would let a prebuilt module's data be referenced, which is the one thing the packer exists to avoid |

Ordering: `RWO-0`/`RWO-1` are this change. `RWO-2`/`RWO-3` are **triggers**, not
work: they name the event that would make the measurement stale, which is what
[`../FRESHNESS.md`](../FRESHNESS.md) §3 asks of a dated claim.

## 8. Command survey

| Command | Result | Reading |
|---|---|---|
| `GOOS=wasip1 GOARCH=wasm go build` | **passed**, 1.9 MB module | `RWO1`: defined memory, no `linking` section |
| `go build -buildmode=c-shared` | **passed**, `_initialize` exported | `RWO2`: a library shape, still its own memory |
| `go build -ldflags=-import-memory` | **failed**: `flag provided but not defined` | `RWO2` |
| `go build -buildmode=pie` | **failed**: `not supported on wasip1/wasm` | `RWO2` |
| `clang --target=wasm32 -c` ×2 | **passed** | `RWO3`: `linking`, `reloc.CODE`, `env.__linear_memory` |
| `wasm-ld a.o b.o` | **passed**, one memory, `.data` at `65536` | `RWO4` |
| `wasm-ld b.o` (undefined data) | **failed**: `undefined symbol: shared_counter` | `RWO3` |
| `wasm-ld b.o --allow-undefined` | **passed** — silently, with `i32.const 0` | `RWO3`, and the most dangerous row here |
| `wasm-ld a.o --import-memory` | **passed**, data still at `65536` | `RWO4` |
| `clang -fPIC` + `wasm-ld --experimental-pic -shared` | **passed**, imports `__memory_base` | `RWO5` |
| `tinygo build -target=wasi` | **skipped** (`RWO7`) | not measured |

## 9. Appendix: the evidence log

Trimmed to the lines that carry the finding; commands were run in `/tmp`, never
in the tree.

**E1 — the Go artifact.**

```text
$ GOOS=wasip1 GOARCH=wasm go build -o go.wasm .
$ wasm-objdump -h go.wasm            # 12 sections, none named linking/reloc
   Import count: 10                 # wasi_snapshot_preview1 only
   Memory count: 1
   Global count: 8
   Data   count: 20911
$ wasm-objdump -x go.wasm | grep -A1 '^Memory\['
Memory[1]:
 - memory[0] pages: initial=32
$ wasm-objdump -x go.wasm | grep '-> "memory"'
 - memory[0] -> "memory"
```

**E2–E4 — the Go switches.**

```text
$ go build -buildmode=c-shared -o go_c.wasm .    # succeeded
   Export: func[1229] <_rt0_wasm_wasip1_lib> -> "_initialize"
           memory[0] -> "memory"                  # still a defined memory
$ go build -ldflags=-import-memory .             # flag provided but not defined
$ go build -ldflags=-shared .                    # flag provided but not defined
$ go build -buildmode=pie .                      # not supported on wasip1/wasm
```

**E5 — a relocatable object.**

```text
$ clang --target=wasm32 -c a.c -o a.o
$ wasm-objdump -x a.o
Custom "linking"
  - symbol table [count=2]
    - 0: F <bump> func=0
    - 1: D <shared_counter> segment=0 offset=0 size=4
  - segment info [count=1]
    - 0: .data.shared_counter p2align=2
Custom "reloc.CODE"
  - R_WASM_MEMORY_ADDR_LEB offset=0x9 symbol=1 <shared_counter>
  - R_WASM_MEMORY_ADDR_LEB offset=0x19 symbol=1 <shared_counter>
Import[1]:
  - memory[0] pages: initial=1 <- env.__linear_memory
```

**E6 — one link unit produces one memory.**

```text
$ wasm-ld a.o b.o --no-entry --export=start -o ab.wasm
Memory[1]:
 - memory[0] pages: initial=2
Data[1]:
 - segment[0] <.data> memory=0 size=4 - init i32=65536
```

**E7–E8 — data symbols cannot be imported.**

```text
$ wasm-ld b.o --no-entry --export=start -o b.wasm
error: b.o: undefined symbol: bump
error: b.o: undefined symbol: shared_counter

$ wasm-ld b.o --no-entry --export=start --allow-undefined -o b_allow.wasm   # ok
$ wasm-objdump -d b_allow.wasm
<start>:
  call 0 <bump>          # the function became an import
  i32.const 0            # the data symbol did not: address 0
  i32.load 2 0
```

**E9 — the layout is absolute.**

```text
$ wasm-ld a.o --no-entry --import-memory -o a_import.wasm
 - memory[0] pages: initial=2 <- env.memory        # imported …
 - segment[0] <.data> memory=0 size=4 - init i32=65536   # … data unmoved
$ wasm-ld a.o --no-entry --global-base=131072 -o a_base.wasm
 - segment[0] <.data> memory=0 size=4 - init i32=131072
```

**E10 — the PIC side module, the one relocatable answer.**

```text
$ clang --target=wasm32 -fPIC -c a.c -o a_pic.o
$ wasm-ld --experimental-pic -shared a_pic.o -o a_pic.so --export-all
Import[3]:
 - memory[0] pages: initial=1 <- env.memory
 - global[0] i32 mutable=0 <- env.__memory_base
 - global[1] i32 mutable=0 <- env.__table_base
Global[4]:
 - global[3] i32 mutable=0 <shared_counter> - init i32=0
```

**E11 — TinyGo.**

```text
$ tinygo build -target=wasi -o t.wasm .
requires go version 1.19 through 1.25, got go1.27
```

## 10. References

- [`MANAGED_WEBASSEMBLY.md`](MANAGED_WEBASSEMBLY.md) §9.2 — the in-spec
  competitor this note measures, and §12.2 (an address baked into data is the
  boundary a rewrite cannot cross).
- [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12 — the linker
  question, the five jobs, and §12.6 option 2 ("rebuild everything") that `RWO5`
  re-derives; §13 — front-end allocator injection, the alternative `RWO6` prices.
- [`../SCOPE.md`](../SCOPE.md) §3 — "linear-memory layout between modules" as an
  embedder/build boundary.
- [WebAssembly tool conventions, `Linking.md`](https://github.com/WebAssembly/tool-conventions/blob/main/Linking.md)
  — the `linking` section, the symbol table and the `R_WASM_*` relocations of §2.
- [WebAssembly tool conventions, `DynamicLinking.md`](https://github.com/WebAssembly/tool-conventions/blob/main/DynamicLinking.md)
  — the PIC convention, `__memory_base`/`__table_base` and the GOT globals of
  `RWO5`.
- [Go, `wasip1` port](https://go.dev/wiki/WebAssembly) — the build modes and the
  missing switches of `RWO2`.
- [TinyGo targets](https://tinygo.org/docs/reference/microcontrollers/targets/) —
  the target set `RWO7` could not measure.
- [LLD, WebAssembly driver](https://lld.llvm.org/WebAssembly.html) — the flags
  §9 exercises (`--import-memory`, `--global-base`, `--experimental-pic`,
  `--allow-undefined`).
