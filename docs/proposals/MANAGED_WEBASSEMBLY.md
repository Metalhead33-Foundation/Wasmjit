# Managed WebAssembly {#prop_managed_webassembly}

*A Build-Time Container for Partially Preprocessed Modules and Components*

Status: engine-seam feasibility study, revision 1 (2026-12-02). It asks whether a
bespoke container — ELF/PE-shaped, named after the .NET managed assembly because a
portable file whose payload is not native code is exactly that precedent — can move
the *layout*, *rebinding* and *declaration of per-tenant limits* out of the runtime
and into the build. **Verdict: feasible as tooling, not as an engine feature, and
not as a re-encoder of WebAssembly.** The tree already keeps the guest bytes a
container needs (`FunctionBody::code`, `DataSegment::data`/`offsetExpr`,
`Global::initOpcode`) and already has a `DataStream` to write them; what it does not
keep is a portable identity for the parsed type graph, which is why the container
must carry the original bytes as the authority and the preprocessing as an overlay.
Compilation to native machine code is explicitly **not** part of this note: that
stays the runtime's job, in LibJIT, AsmJIT and SLJIT.
Audience: anyone designing the build side of a multi-module product, touching
`WASM::Artifact`/`Module`/`Component` or the loader entry points, or reading
[`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12 (the linker question)
and §13 (front-end patching), which this note prices as tooling.

Follows the same split as [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) and
[`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md): §2 demands → §3 non-demands → §4 tree →
§5 gaps → §6 deviations → §7 plan → §8 tests → §16 references, with §9–§15 as
appendices (prior art, the container layout, the serialisation surface, the three
jobs priced, the workflow, the limits, the evidence log). Contains **no new code**.

This note is **not a proposal for the engine to grow a linker or a package loader**.
The engine's decision not to link is recorded in
[`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §3 and §12; this note does not
re-open it. It asks the question one step to the left: *what can a build-time tool
do with the artifacts the engine already parses, and what would that tool cost?* The
answer is allowed to be “nothing worth building”, and §7 is written so that outcome
is visible early.

## 1. Document map

| Section | Question it answers |
|---|---|
| §2 | What would the format and its tool have to demand? (the six demands — §2.1 — the three jobs — §2.2 — and what the tool must prove — §2.3) |
| §3 | What does it *not* demand? |
| §4 | What is in the tree that the format would build on, and what is genuinely absent? |
| §5 | Where do we fall short (`MWA1`–`MWA11`)? |
| §6 | Where may we deliberately play fast and loose (`MWAD1`–`MWAD7`)? |
| §7 | Plan (`MWA-0`…`MWA-8`), with the break class of each |
| §8 | Test survey — what would pin the container, and what is not in the tree |
| §9 | Appendix A: prior art — ELF, PE and the managed-assembly precedent |
| §10 | Appendix B: the container, concretely — a draft layout |
| §11 | Appendix C: the serialisation surface — what round-trips and what does not |
| §12 | Appendix D: the three jobs, priced |
| §13 | Appendix E: the workflow, end to end |
| §14 | Appendix F: what the engine would still not know |
| §15 | Appendix G: the evidence log |
| §16 | References |

## 2. What the format and its tool would have to demand

### 2.1 Six demands

The container is a file. Everything below follows from that one sentence, because a
file crosses a trust boundary and outlives the process that wrote it.

| # | Demand | Why it is not negotiable |
|---|---|---|
| **M1** | **Self-describing and bounded** | Every offset, count and length is checked against the file before it is used, and a nested payload is decoded through its own preamble inside a hard section end. This is [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2 applied to a third artifact kind, not a new policy |
| **M2** | **A valid WebAssembly payload** | Whatever the overlay says, the bytes it wraps must still be a module or component the existing parser accepts. The container must never be the only thing that understands its own payload |
| **M3** | **An overlay, separate from the payload** | Layout, tenant, provenance and toolchain facts live in named chunks beside the Wasm bytes, not woven into them, so a reader can ignore the overlay and get the original artifact back |
| **M4** | **Provenance** | The container names the tool and version that wrote it, the hash of the input artifact and the hash of the payload it ships. Without it a rewritten module cannot be told from a corrupt one |
| **M5** | **A refusal rule** | A version it does not know, a critical chunk it cannot interpret, or a payload that fails validation is refused **before** anything is executed or interned — the same early-failure rule the plugin descriptor already follows ([`../BACKEND_PLUGIN_ABI.md`](../BACKEND_PLUGIN_ABI.md) §4.1) |
| **M6** | **Optional bidirectionality** | Converting the container back to a plain `.wasm` is allowed to be lossy or absent. The canonical source of a module stays the `.wasm` it was packed from, and the container carries that fact |

M1 and M2 are what stop the format from becoming a second execution engine. M3 is
what makes it a *preprocessing* format rather than a second encoding of Wasm. M6 is
what keeps it honest: a build cache may be one-way, and saying so is cheaper than
maintaining a re-encoder nobody needs.

### 2.2 The three jobs it takes over from the build

[`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.1 splits a linker into
five jobs. The engine already does four of them (resolve, bind, dedupe, unload) and
deliberately does not do the third — **lay out** — because offsets are baked in
before the engine ever sees the bytes. A build-time tool is the natural owner of
that job, and of two neighbours:

| Job | What the tool needs | What the runtime keeps |
|---|---|---|
| **Assign data/stack/heap layout across modules** | the modules' `DataSegment` offset expressions, their `Global` initialisers, and a region plan for the shared memory | nothing: the plan is a build artefact |
| **Rebind an already-built module to that layout** | arithmetic on the few constant expressions that seed `__data_end`, `__heap_base`, `__stack_pointer` and the active segment offsets, then re-validation | validation, at load, as it already happens |
| **Declare per-tenant limits** | a name and a byte budget per packed artifact | enforcement, if it ever exists — and it does not ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLM5`, [`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md) `MP-4`) |

The wording matters. The tool **assigns**, **rebinds** and **declares**. It does not
enforce, isolate or account, because none of those is a property of a file.

### 2.3 What the tool must prove

A preprocessing tool that changes a module owes four proofs, and each is a test:

1. **The payload is still valid.** The rewritten bytes go through the same validator
   as any other module. A rewrite that the validator rejects is a failed build, not
   a runtime surprise.
2. **Nothing else changed.** The overlay says which constant expressions were
   edited; a `strict` pack mode diffs the decoded module against the input and
   refuses any other difference.
3. **The layout is disjoint.** The regions the tool assigns do not overlap, and the
   assertion is a build step rather than a comment
   ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §8.2).
4. **The container round-trips its own overlay.** Reading the container back yields
   the same payload, the same layout record and the same hashes — including on a
   hostile file, which is where the bounds checks earn their place.

## 3. What it does not demand

- **No engine linker, and no engine loader.** The engine is not asked to compute a
  layout, rewrite a module or recognise a third artifact kind by default. Loading a
  container is an embedder opt-in (a tool-side parser and a host-side call), and the
  runtime's existing entry points keep accepting `.wasm` exactly as they do
  ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §3; the boundary is
  [`../SCOPE.md`](../SCOPE.md) §3, “linear-memory layout between modules”).
- **No native code.** A container never holds machine code, a register allocation or
  a relocation for a CPU. Compilation remains 100% runtime — LibJIT, AsmJIT and
  SLJIT — and a container that shipped code would be a cache with an ABI problem, not
  this note.
- **No replacement for parsing a `.wasm`.** The engine's decoder stays the only
  decoder. The container's payload is fed to it; the container never grows a second
  section reader for module bodies.
- **No replacement for legacy exception desugaring.** The front-end pass described in
  [`LEGACY_EXCEPTIONS.md`](LEGACY_EXCEPTIONS.md) keeps running in the loader for
  ordinary modules. The packer may *also* run it at build time, but that is an
  optimisation, not a requirement, and the two must agree or the loader pass stays.
- **No spec change, no new opcode, no new execution model.** The format is outside
  the WebAssembly specification, deliberately: the payload inside it is not.
- **No security boundary.** A container with a layout overlay is not a sandbox and
  does not make a shared memory safe. It packages code that the host already trusts
  ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLMD1`).
- **No per-tenant accounting.** A container can *name* a tenant and *declare* a
  budget; nothing in the engine attributes a `memory.grow` to it. That remains
  `SLM-5`'s decision, and this note does not pretend a field is a check.
- **No component-first scope.** Core modules are the first payload because the
  serialisation is tractable (§11). A component payload is a separate milestone with
  its own identity problem, not a footnote.
- **No requirement that every module be packed.** An unpacked `.wasm` and a packed
  container coexist; a host mixes them freely.

## 4. What is in the tree

**Snapshot (2026-12-02, working tree on `2254972`, `extern/MhLib` at `dc1115c`).**
§4.1–§4.4 describe shipped behaviour and carry this stamp; §4.5 is what is genuinely
absent. Re-measure the file-level claims with [`../FRESHNESS.md`](../FRESHNESS.md)
§8; the field names below are anchors in the headers, not counts.

### 4.1 The artifact a container would wrap

`WASM::Artifact` (`WasmBase/WasmArtifact.hpp`) is a parsed artifact with three
pieces of preamble state — `kind`, `version`, `layer` — and a borrowed `Store`.
`WASM::Module` and `WASM::Component` add the decoded body. The important property
for a container is *how much of the body is still raw bytes*:

| Decoded field | Kept as | Consequence for a container |
|---|---|---|
| `FunctionBody::code` (`WasmType.hpp`) | the instruction bytes after the locals declaration | a function body needs **no re-encoder**; the bytes are the payload |
| `DataSegment::data`, `offsetExpr` | the payload bytes, and the offset expression verbatim | an active segment is relocated by editing one expression, not by re-encoding the data |
| `Global::initOpcode` | the initialiser expression verbatim | `__data_end`/`__heap_base`/`__stack_pointer` are reachable as bytes |
| `ElementSegment::initExprs`, `TableType::initExpr` | verbatim expressions | a table base is reachable the same way |
| `Module::sections` | `type`, `size`, `offset` | the section table is a view over the file; offsets are not portable |
| `Module::typeIds`, `typeGroups` | **Store-scoped `TypeId`s**, and group ranges only | the structural types live in the **Store's registry**, not in the module |
| name maps, `CompilationHint`s, custom payloads | decoded and retained | optional state; a serialiser must decide whether it travels |
| `Component::validated_`, `localTypeIds`, `indexSpaces_` | one-shot validation state | a validated component is not the same object as its bytes |

The third-to-last row is the load-bearing one. `Module::processTypeSection` interns
the parsed groups through `store().types().internModule(...)` and then discards the
parsed subtype buffers; `typeGroups` records only `(first, count)`. A process that
dumps `typeIds` therefore dumps *indices into another object's registry*, which mean
nothing in the process that reads the container. Any container has to solve that
(§11.2), and the cheapest solution is not to dump the module's fields at all.

### 4.2 The serialisation primitives already present

- **`Elv::Io::DataStream`** (`extern/MhLib/Elvavena/Io/ElvDataStream.hpp`) is the
  tree's byte-order-aware reader/writer, including `ULEB128`/`SLEB128`, arrays and
  enum helpers. `WasmType.hpp` already aliases it as `WasmStream` and every decoder
  in the tree reads through it, so a writer would use the same vocabulary as the
  reader.
- **Devices** are the byte source/sink: `Elv::Io::Device`, the read-only
  `Euph::Io::ConstBufferDevice` used by every in-memory parser entry point, and
  `Euph::Io::File` /
  `Euph::Io::MemoryDevice` for the on-disk and in-memory ends.
- **Checksums** already exist in `Elv::Util` (`Crc32C`, `Hash128`, `Fnv1a128` in
  `ElvChecksum.hpp`), which is what M4 wants for provenance; they are listed in
  `extern/MhLib/docs/REUSE.md` §7.4 precisely so a
  tool does not invent a fourth hash.
- **There is no writer.** No `save`, `write` or `serialize` member exists on
  `Artifact`, `Module` or `Component`; the only serialiser in `WasmBase/` is the
  canonical type registry's private string form (`WasmTypeRegistry.cpp`), which is
  an identity hash input, not an interchange format.

### 4.3 The loader seam a container would meet

`Artifact::readPreamble` reads magic (4) + version (2) + **layer** (2) and
`Artifact::parse` dispatches layer 0 to `Module` and layer 1 to `Component`; the
policy and its pitfalls are [`../SAFETY.md`](../SAFETY.md) §2.1. The runtime entry
points mirror that split: `Runtime::loadBytes`/`loadFile` take a core module and
refuse a component with its own message, while
`Runtime::loadComponentBytes`/`loadComponentFile` take a component.

A container must therefore **not** pretend to be a `.wasm`: a third magic is a third
kind, and `Artifact::parse` must not be taught to guess. The opt-in entry point is a
host-side call that recognises the container, verifies it, hands the embedded payload
to the existing parser, and applies the overlay. Nothing in the frozen
`Artifact::parse` contract changes ([`../API_ABI_STABILITY.md`](../API_ABI_STABILITY.md)
§2.2).

### 4.4 The two precedents the tree already has

The shape “read a valid artifact, change it, prove the change” is not new here, and
neither is “a versioned metadata block checked before anything else”:

- **Front-end desugaring for legacy exception handling** (`WasmBase/WasmLegacyEh.cpp`,
  [`LEGACY_EXCEPTIONS.md`](LEGACY_EXCEPTIONS.md)) reads a module the engine accepts,
  rewrites the exception constructs, and leaves a module the validator accepts. It is
  the existing proof that a rewrite pass can live next to the decoder without
  becoming a second decoder.
- **The backend plugin descriptor** (`wasmjit_backend.h`,
  [`../BACKEND_PLUGIN_ABI.md`](../BACKEND_PLUGIN_ABI.md) §4.1) is a versioned record
  whose `abi_version` and `core_abi_version` are checked before any other call. A
  container header is the same contract in a file: version first, payload second.

And the DLL analogy in [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.2
is the reason a *build* tool is the right place for this: the resolver and the
descriptor already behave like a loader for roughly 80% of the job, and the 20% that
is missing — layout — is exactly what a packer can compute offline.

### 4.5 What is genuinely absent

- **No writer for a parsed artifact**, and no container format at all.
- **No normalisation rule.** Two `Module` objects that denote the same module can
  differ in name maps, retained custom payloads, hint records and section offsets, so
  “serialise the fields” is not one function but a policy.
- **No portable type identity.** The stored `TypeId`s belong to a `Store`; the
  structural types do not travel with the module (§4.1).
- **No rewriter.** Nothing computes a layout or edits a data-segment offset; the
  capability is rungs 5–6 of
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.3, class **E** there.
- **No provenance.** No input hash, tool version or payload hash accompanies a
  module through the loader.
- **No tenant declaration.** `MemoryBudget` is per store; there is no place to say
  “this artifact is tenant *foo* and may spend at most *N* bytes”.
- **No component serialisation story.** `Component` holds `unique_ptr` children and
  one-shot validation state, and its `localTypeIds` are Store-scoped in the same way.

## 5. Gaps

| # | Gap | Evidence | Severity |
|---|---|---|---|
| `MWA1` | **No artifact writer.** Nothing turns a parsed `Module` or `Component` into bytes; the only serialiser is the type registry's private identity form | §4.2; `WasmTypeRegistry.cpp`; no `save`/`write` on the artifact types | **High** — the study's whole subject |
| `MWA2` | **No container identity or versioning.** Detection is exactly two artifacts behind one magic, and a third kind has no room in it | `Artifact::readPreamble`/`parse`; [`../SAFETY.md`](../SAFETY.md) §2.1 | **High** — a format without a refusal rule is a parser bug waiting to happen |
| `MWA3` | **No normalisation rule.** Optional state (name maps, retained custom payloads, hints, section offsets) makes “the same module” have many serialisations, so two packs of one input can differ | `Module`'s name maps and hint records; `Section::offset` | **Medium** — correctness of `strict` mode and of content hashes |
| `MWA4` | **Type identity is Store-scoped.** `typeIds` are indices into a live `Store`; `typeGroups` keeps only ranges, and the structural types are discarded after interning. A field dump cannot be read in another process | `WasmModule.cpp::processTypeSection`; `WasmTypeIdentity.hpp`; [`../TYPE_IDENTITY.md`](../TYPE_IDENTITY.md) | **High** — it decides whether the container carries fields or bytes (§11.2) |
| `MWA5` | **Layout is not a field.** The bases are globals seeded by raw `initOpcode` bytes and active segments carry raw offset expressions, so rebinding is an expression rewrite plus re-validation, not a struct edit | `Global::initOpcode`, `DataSegment::offsetExpr`; [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.3 rungs 5–6 | **High** — the job that makes the format worth having |
| `MWA6` | **No provenance.** No input hash, tool version or payload hash travels with an artifact, so a rewritten module cannot be distinguished from a corrupted one | §4.5; `Elv::Util::Crc32C`/`Hash128` exist but no caller uses them for an artifact | **Medium** — an operational failure mode, not a semantic one |
| `MWA7` | **No component payload.** `Component` has `unique_ptr` children, one-shot `validate()` that releases the parser AST, and Store-scoped `localTypeIds`/`localSchemeIds` | `WasmComponent.hpp`; `Component::validated_` | **Medium** — a second milestone, not a footnote |
| `MWA8` | **No input policy for a non-`.wasm` container.** [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2 are written for two preambles; a container adds length fields, a chunk table and a nested payload | [`../SAFETY.md`](../SAFETY.md) §2.1; §2.2.1 is the precedent for tooling parser bounds | **High** — the first hostile file the tool sees is the interesting one |
| `MWA9` | **No round-trip evidence.** No corpus, no fixture and no semantic oracle pin “pack then read yields an equivalent module” | `Test/` has parse and byte-order cases but no round-trip case | **Medium** — without it the format is a hypothesis |
| `MWA10` | **No substrate decision and no measured tooling cost.** ELF, PE, a RIFF-style chunk file and a fresh magic are four different bills, and none has been paid | §9; no ELF/PE reader in Elvavena or Euphemy (`extern/MhLib/docs/REUSE.md` §7.2/§7.5) | **Low** — the substrate is replaceable; the payload model is not |
| `MWA11` | **Per-tenant accounting is engine work.** A container may declare a tenant and a budget; `MemoryBudget` charges the store, and `memory.grow` carries no identity | [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLM5`; [`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md) `MP-4` | **High if promised, none if declared** — the tool must not imply enforcement |

Reading: **`MWA1`, `MWA4` and `MWA5` are the study.** The first is the missing
writer; the second decides what a container *is* (fields or bytes + overlay); the
third is the only reason to have one. `MWA2` and `MWA8` are the safety pair and must
land before any file is parsed. `MWA10` is deliberately last: the substrate is a
presentation choice, and §10 shows why an independent magic is the cheapest start.

## 6. Where we may deliberately play fast and loose

| # | Deviation | Why it is safe | What it buys |
|---|---|---|---|
| `MWAD1` | **The container is optional and additive.** A `.wasm` stays a first-class input and `Artifact::parse` keeps its two kinds | §3: no spec change, no frozen surface moved; the container is a host-side opt-in | No migration, no second format in the engine |
| `MWAD2` | **Conversion back to `.wasm` is optional.** The container is allowed to be a one-way build artefact | §3 and M6: the canonical source is the input bytes the container carries, and their hash is in the header | No re-encoder, and no risk of a lossy re-emission being mistaken for the original |
| `MWAD3` | **Carry the bytes and an overlay, not a dump of parser fields** | §3: the payload must remain a valid artifact the existing parser accepts (M2); the parser stays the only decoder | Portable type identity for free — the receiving Store re-interns on load (§11.2) |
| `MWAD4` | **Normalisation is a mode, not the default.** `strict` keeps every custom section verbatim; `compact` may drop names and hints and says so in the header flags | §3: name and custom sections are non-semantic to execution; the flag records the choice (M4) | A reproducible content hash without forbidding a smaller distributable |
| `MWAD5` | **Unknown chunks are skipped only when non-critical; an unknown version is refused before the payload is touched** | §3 and M1/M5: the refusal rule is exactly `SAFETY.md` §2.1 applied earlier, never later | Forward compatibility without a silent misparse |
| `MWAD6` | **The tool may compute a layout the engine cannot verify.** The host accepts the residue through the initializer contract or through re-validation | `SHARING_LINEAR_MEMORY.md` §14: layout is a negotiated contract, not an engine check; the engine already refuses what the validator rejects | The layout job happens where the information is (the build), not where it is not (the runtime) |
| `MWAD7` | **No ELF/PE machine-type abuse.** The first format carries its own magic; ELF/PE would be *envelopes* around the same chunk model | §3: the substrate is not the contract; a native container buys tooling interoperability, not loader interoperability (§9.3) | A format that can be read on day one and re-hosted later without touching the payload model |

Guardrails (things that must stay true):

- The payload is handed to `Artifact::parse` or `Component::fromFile`; the packer
  never grows a second body decoder.
- A `strict` pack either reproduces the input byte-for-byte in the payload chunk or
  refuses.
- An overlay chunk is *advisory*: a reader that ignores it still gets the payload the
  header describes.
- No claim of enforcement is made from a declaration (`MWA11`).

## 7. Plan

Every milestone here is **tool-side**: it lives in `Tools/` (the folder that already
holds the binding emitter) and is never linked into `WasmBase` or a backend. Where a
milestone touches the engine it does so additively, which is class **A**; none needs
class **B**, **C** or **E**. Packing itself is already a class **D** decision in
[`../API_ABI_STABILITY.md`](../API_ABI_STABILITY.md) §4.1, which lists “packaging”
among the things the project decided not to build *in-engine*. This note keeps that
decision and builds outside it.

| Milestone | Work | Closes | Class | Done when |
|---|---|---|---|---|
| **MWA-0 — This study** ✅ | The verdict, the six demands, the three jobs, the tree survey and the priced appendices. | — | — | This note exists, is indexed, and `./Test/WasmJit '[docs]'` passes |
| **MWA-1 — The container definition** | Promote §10 from a draft to the normative layout: magic, version, chunk ids, criticality, bounds, hash algorithm, refusal order. No code. | `MWA2`, `MWA10` | A (docs) | A hostile-file checklist exists beside the layout, and every field has a bound and an owner |
| **MWA-2 — Payload and overlay round-trip** | A tool-side reader/writer over `Elv::Io::DataStream` that stores the payload verbatim plus an empty overlay, reads it back, and re-parses the payload with `Artifact::parse`. | `MWA1`, `MWA3`, `MWA9` | A (tool) | The spec-suite corpus packs and unpacks, `strict` reproduces every input byte-for-byte, and `compact` differs only in the sections it declared |
| **MWA-3 — The packer CLI** | `pack`, `inspect`, `verify` and `hash` subcommands; a hostile-input policy attached to `verify` (the §2.2.1 precedent for a bounded tooling parser). | `MWA6`, `MWA8` | A (tool) | `verify` refuses a truncated chunk table, an out-of-range length, an unknown critical chunk and a bad hash, each with a named diagnostic |
| **MWA-4 — The layout planner (annotate mode)** | Read `__data_end`/`__heap_base`/`__stack_pointer` and the active segment offsets, compute disjoint regions for a declared set of artifacts, and write the layout chunk **without touching the payload**. | `MWA5` (first half) | A (tool) | The disjointness assertion is a build step, and the host can apply the record through [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §14's initializer contract with zero engine change |
| **MWA-5 — The rebinder (rewrite mode)** | Rewrite the constant expressions the layout names, re-validate, and record every edit in a rewrite ledger chunk. | `MWA5` (second half) | A (tool) | The rewritten payload validates, the ledger explains every byte that changed, and an unlisted change is a build failure |
| **MWA-6 — Host ingestion** | An embedder-side `loadContainer` that verifies, unwraps the payload and feeds the existing parser; no change to `Artifact::parse`. | `MWA8` (with `MWA-3`) | A if a `Runtime` overload is added; otherwise tool-side | A host loads a packed and an unpacked module through the same instance model and observes identical results |
| **MWA-7 — The component payload** | Serialise a `Component` as bytes-plus-overlay, with a rule for its one-shot validation state and nested modules. | `MWA7` | A (tool) | A component packs, re-parses and validates, and the nested core modules still go through `Artifact::parse` |
| **MWA-8 — Accounting declarations (priced)** | Decide whether a tenant record is worth carrying at all, given that `SLM-5` is the only place enforcement could live. | `MWA11` | D | A written decision — carry it, or do not — with the cost of both. **No code in this milestone** |

Ordering: `MWA-1` first because a format without a refusal order cannot be tested;
`MWA-2` next because it is the study's hypothesis made executable; `MWA-3` before
`MWA-4`, so hostile input is refused by a tool that already exists; `MWA-4` before
`MWA-5`, because annotation is useful without rewriting and rewriting is not useful
without a plan; `MWA-6`/`MWA-7` after the payload is trustworthy; `MWA-8` last and
never as code by default.

Stop conditions, stated before any of it is built:

- **If `MWA-2` shows the parsed fields cannot round-trip without the bytes**, the
  container is bytes-plus-overlay only — which is already `MWAD3`'s recommendation,
  so the cost is a paragraph, not a redesign.
- **If `MWA-5` cannot re-validate a rewritten payload**, the tool stops at annotate
  mode and the host applies the layout at runtime through §14. The container keeps
  its value; the rewrite does not ship.
- **If `MWA-3`'s hostile-input policy grows past `SAFETY.md` §2.2.1's shape** (a
  progress guarantee, an input budget, a depth budget, owned input), the format is
  not ready to be a file format.
- **If a future Wasm proposal makes a layout a specification-level concept** —
  imported memory limits, a shared-stack proposal, anything that lets the host
  assign a base — the tool loses its unique job and this note is superseded, not
  extended.

## 8. Test survey

### 8.1 What exists

| Evidence | What it pins |
|---|---|
| `Artifact::parse` / `readPreamble` cases (`Test/ByteOrderTests.cpp`, `Test/ComponentCorpusTests.cpp`) | that a `.wasm` is detected by its preamble and dispatched to the right artifact, including from a byte range |
| the `[spec]` suite | the semantic oracle a round-trip would be measured against: the same module must produce the same results after packing and unpacking |
| `[component-corpus]` / `[component-subtyping]` | that component artifacts parse and validate, including the nested-core-module path |
| `[docs]` / `[docs][references]` | that this note keeps the folder's shape, and that its references are last |

Nothing in that list reads a file that is not a `.wasm`, and nothing writes one.

### 8.2 What `MWA-2` and `MWA-5` would add

| Test | What it pins |
|---|---|
| `a packed module unpacks to the same bytes` | `strict` round-trip: the payload chunk is byte-identical to the input, including every custom section |
| `a packed module decodes to the same module` | structural equality: sections, imports, globals, segments and function bodies match the directly-parsed module |
| `a truncated chunk table is refused before the payload` | the refusal order of §2.1 M1/M5, with a named diagnostic rather than a parse error from inside Wasm |
| `an out-of-range length is refused` | the `SAFETY.md` §2.2 bound, applied to the container's own fields |
| `an unknown critical chunk is refused, a non-critical one is skipped` | forward compatibility without a silent misparse (`MWAD5`) |
| `a rewritten module still validates` | `MWA-5`'s core obligation: the rewrite goes back through the same validator |
| `the layout the planner assigns is disjoint` | the host-side assertion of [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §8.2, now a build step |
| `the ledger explains every changed byte` | `MWA-5`'s audit trail: no unrecorded edit survives `strict` |

A hostile-input corpus is part of `MWA-3`, not an afterthought: fuzz the chunk table,
the lengths and the hash, and require a refusal rather than a crash. That is the
tooling half of [`../SAFETY.md`](../SAFETY.md) §2.2.1, and the reason `MWA-8` in §5 is
listed with the safety pair rather than with the ergonomics.

Reading for this revision: **no container exists, so every row above is planned.**
The honest §8 reading is “none yet” ([`../PROPOSALS.md`](../PROPOSALS.md) §3), and the
first milestone that changes it is `MWA-2`.

## 9. Appendix A: prior art — ELF, PE and the managed-assembly precedent

### 9.1 The containers worth copying

| Precedent | What it gives | What does not transfer |
|---|---|---|
| **ELF** | a section table with names, types, offsets and sizes; `SHT_NOTE` for arbitrary metadata; a stable reader on every Unix toolchain | it is shaped for *native* code and relocations: program headers, segments, `PT_LOAD` and a **CPU** machine type. A Wasm payload is not a CPU, so an ELF dialect has to choose a machine value deliberately and document the choice |
| **PE** | a section table, data directories, and the exact precedent this note is named after: a **PE file whose payload is IL plus metadata, not machine code** (the CLI header reached through the COM-descriptor directory). .NET proves that a portable container can hold managed code and be read by ordinary tools | the Windows loader's mapping rules and the PE optional header's native assumptions. WasmJit does its own detection, so the loader half of PE buys nothing here |
| **RIFF** | the simplest thing that works: a four-character chunk id, a length, a payload, repeated; the same model as WAV/AVI, and every programmer can parse it | 32-bit sizes (RF64 exists as the patch), and no notion of criticality — both have to be added |
| **Java class / JAR** | a versioned constant pool, an attribute table, and the “managed code in a portable container” workflow a modding ecosystem actually uses | the class-file format is tied to the JVM's execution model; the lesson is the *attribute table*, not the constant pool |

The common shape is not the envelope. It is **a table of contents plus bounded
chunks**, which is why §10 starts there and treats ELF/PE as an optional wrapper.

### 9.2 Relocatable WebAssembly: the in-spec competitor

WebAssembly already has a build-time preprocessing format, and it is stronger than
this note in one important way: the **linking convention** (`wasm-ld -r`, the
`linking` custom section, relocatable objects with a symbol table and relocation
entries) lets a real linker combine modules and assign a layout *at build time*, with
the toolchain's own knowledge of every section.

That is the honest competitor, and the note does not pretend otherwise:

- If the embedder **can rebuild** every module, `wasm-ld -r` or one supermodule is
  better than a bespoke container, and
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.6 already says so
  (option 2).
- If the embedder **cannot** rebuild one module — a third-party artifact — a
  relocatable object cannot be produced from it either, and neither can a rewrite be
  validated against the original source. That is the narrow case where a packer that
  edits constant expressions is the only option, and it is exactly the trigger in
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.7 item 1.
- The **WASI dynamic-linking** story (`--experimental-pic`, `MAIN_MODULE` /
  `SIDE_MODULE`) is the toolchain-level version of the same idea; it buys coexistence
  for modules built by that toolchain, at the cost of that toolchain's constraints.

So the container is not a replacement for `wasm-ld`; it is what is left when `wasm-ld`
cannot be run. §7's stop conditions keep that ordering: if a rebuild is possible, the
packer should lose.

### 9.3 What an ELF/PE envelope buys — and what it does not

**It buys tooling interoperability.** `readelf`, `objdump`, `llvm-objdump` and a
hundred scripts already understand a section table; a RIFF-style file needs a new
reader. It also buys a *story*: “this is a PE file with a Wasm payload” is easier to
explain to a build engineer than “this is our magic”.

**It does not buy loader interoperability.** WasmJit does not ask the operating
system to map a module and does not hand a file to `dlopen`; it reads bytes through
`Elv::Io::Device` and dispatches on a preamble. A PE envelope would therefore be
decoration around the chunk model, not a capability.

**It costs a machine type and a header.** An ELF dialect needs a deliberate
`e_machine` value, since the field names a CPU and a Wasm payload is not one, plus a
program-header story it does not need. A PE dialect needs the optional header and the
data directories that .NET already spends on the CLI header. Both are affordable, and
both are *later*: `MWAD7` keeps the first format an independent magic so the payload
model can be tested before the envelope is chosen.

### 9.4 What Java and .NET put in a managed artifact, and what is worth copying

The joke in the title is also a checklist. A managed assembly is not just “code in a
container”; it carries a small set of things every extension ecosystem reinvents:

| Managed-artifact feature | Worth copying? | Where it lands here |
|---|---|---|
| **assembly identity and version** | yes | the header's `tool id`/`tool version`, plus a `NAME` row; the *artifact's* version is a `MANI` field, because it is the producer's, not the format's |
| **a dependency manifest** | yes | `MANI`: the inputs and their hashes, so a host can refuse a set that was not packed together |
| **side-by-side versions** | yes | the source/payload hashes plus the tenant name; two versions of one module are simply two files |
| **an entry point** | yes | the module's exports already name it; `NAME` may repeat the conventional one, and the host is still free to ignore it |
| **attributes / annotations** | not yet | those are the text format's business ([`ANNOTATIONS.md`](ANNOTATIONS.md)), and the engine consumes binaries; a container that carried them would be a second text pipeline |
| **embedded resources** | no | resources are the embedder's asset system ([`../EMBEDDING_SURFACE.md`](../EMBEDDING_SURFACE.md)); a module that needs bytes asks the host for them |
| **debug symbols** | already there | the Wasm `name` section travels verbatim in `strict` and is dropped in `compact` |
| **a strong name / signature** | a separate decision | §14 says the hashes are checksums, not signatures; signing is not smuggled into a format note |

The right-hand column is the useful half: four rows are cheap and land in §10, one is
already in the Wasm `name` section, two are someone else's subsystem, and one is a
decision deliberately not taken.

## 10. Appendix B: the container, concretely — a draft layout

This is a **draft**, not a specification (`MWA-1` promotes it). It is written down
because a feasibility study that cannot name its fields is a slogan, and because the
refusal order below is the part that has to be reviewed before anything is built.

### 10.1 Header

All integers little-endian, matching the `Elv::Io::DataStream<Endian::Little>`
vocabulary the tree already writes Wasm with. The magic is chosen so it can never
collide with a `.wasm` `\0asm` or a component preamble: the first byte differs.

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 4 | magic | `7F 4D 57 41` (`\x7fMWA`) |
| 4 | 2 | format major | a reader refuses a major it does not know, **before** the payload |
| 6 | 2 | format minor | forward-compatible additions only |
| 8 | 4 | flags | bit 0 `strict`, bit 1 `compact`, bit 2 `rewritten`; all other bits zero |
| 12 | 1 | kind | 0 = core module, 1 = component |
| 13 | 3 | reserved | zero |
| 16 | 4 | header size | `>= 80`, 8-byte aligned, `<=` file size |
| 20 | 4 | chunk count | bounded by `(header size - 80) / 32` and by the file size |
| 24 | 8 | file size | must equal the device length; a reader refuses a mismatch |
| 32 | 16 | payload hash | `Hash128` of the payload chunk's bytes |
| 48 | 16 | source hash | `Hash128` of the `.wasm` the payload came from (`strict` packs only) |
| 64 | 4 | tool id | `0x0001` for `wasmjit-mwa` |
| 68 | 4 | tool version | major.minor.patch into three bytes plus one reserved |
| 72 | 4 | header CRC32C | over bytes 0–71 with this field zeroed |
| 76 | 4 | reserved | zero |
| 80 | … | chunk table | `chunk count` entries of 32 bytes each |

The two hashes are `Elv::Util::Hash128` and the per-header checksum is
`Elv::Util::Crc32C` — the tree's own checksums, reused rather than reinvented
(`extern/MhLib/docs/REUSE.md` §7.4). Neither is a
security primitive: they detect truncation and accidental corruption, not an
adversary, and §14 says so again.

### 10.2 Chunk table and chunk ids

Each table entry is 32 bytes: id (4), flags (4: bit 0 critical), offset (8), size (8),
CRC32C (4), reserved (4). Offsets are 8-byte aligned, chunks do not overlap, and the
table is sorted by offset so a reader can walk it once.

| Id | Critical | Contents |
|---|---|---|
| `WASM` | yes | the payload: a complete `.wasm` module or component, byte-for-byte |
| `LAYT` | no | the layout record: one row per packed artifact (`heap_base`, `data_end`, `stack_base`, `stack_limit`, region offset and size) |
| `TENT` | no | the tenant declaration: a UTF-8 name and declared maxima, explicitly **not** enforced |
| `MANI` | no | the build manifest: tool arguments, input paths, per-input hashes, and anything else that would break reproducibility — deliberately excluded from the payload hash |
| `RWRW` | no | the rewrite ledger: every constant expression `MWA-5` changed, with old and new bytes |
| `NAME` | no | an index from artifact name to chunk row, so a host can find a module without a second table |

An unknown id is skipped when its critical bit is clear and refused when it is set.
That is the whole forward-compatibility rule, and it is `MWAD5`.

### 10.3 The refusal order

The order is the design, because each step makes the next one cheaper to check:

1. **Magic.** A file that is not `\x7fMWA` is not this container; the loader falls
   back to the `.wasm` path or refuses, and never both.
2. **Header size and file size.** Both are compared to the device length before a
   single offset is used ([`../SAFETY.md`](../SAFETY.md) §2.2).
3. **Format major.** An unknown major is refused here; an unknown minor is allowed.
4. **Flags and reserved fields.** Non-zero reserved bits are refused, so a future
   flag cannot be silently misinterpreted.
5. **Chunk table bounds, alignment and overlap.** Every `(offset, size)` must lie
   inside the file and must not intersect another chunk; the table itself must fit
   inside the header.
6. **Per-chunk CRC32C.** A chunk is verified before its contents are read.
7. **Payload hash.** The whole payload is hashed and compared to the header; only now
   is the payload handed to `Artifact::parse`, inside its chunk's hard end.
8. **Overlay semantics.** `LAYT` rows must be disjoint and must fit the declared
   regions; `TENT` maxima must be non-zero and must not exceed the store budget;
   `RWRW` entries must match the bytes they claim.
9. **Execution.** Only after all of the above — this is `M5`, and it is why the
   container never reaches the validator with anything but a plausible payload.

### 10.4 The same model inside an ELF or PE envelope

If the substrate later changes, the *payload model does not*. An ELF dialect would
put the header in `SHT_NOTE`/section metadata and each chunk in a section
(`.mwa.payload`, `.mwa.layout`, …), keeping the same ids and the same refusal order.
A PE dialect would use the same sections under a `.mwa$` prefix, or a data directory
the way .NET uses the CLI header. Both are mechanical; neither changes §10.1–§10.3.
That is why `MWA10` is a **Low** gap and `MWAD7` is safe.

## 11. Appendix C: the serialisation surface — what round-trips and what does not

The prompt that produced this note was literal: *serialise every field of
`WASM::Artifact` / `WASM::Module` / `WASM::Component` through `Elv::Io::DataStream`
and unserialise it, with round-trip tests.* That is one of three possible
representations, and the study's main finding is that it is the wrong one. This
appendix says why, and what to do instead.

### 11.1 Three candidate representations

| # | Representation | What it writes | What it costs |
|---|---|---|---|
| **R1** | **Field dump** | every public field of the parsed structs, in order, with a schema version | the file format inherits the C++ structs. `Module` and `Component` are installed, exported (`WASMJIT_API`) types ([`../EMBEDDING_SURFACE.md`](../EMBEDDING_SURFACE.md) §6), so their layouts are ABI and a field rename becomes a format break; `TypeId`s are meaningless in another process; parser-only and one-shot state has no sensible wire form; and the **reader must trust** the dump or re-validate it, which is a second decoder |
| **R2** | **Canonical re-encode** | a fresh `.wasm` emitted from the parsed fields | a Wasm **encoder** (sections, LEBs, ordering rules) — a second half of the decoder, with its own conformance burden. Feasible because function bodies are already raw bytes (§4.1), but it buys nothing the original bytes do not already provide |
| **R3** | **Payload + overlay** | the input `.wasm` verbatim, plus typed chunks describing what the preprocessing decided | none of the above: no re-encoder, no schema over C++ structs, and the receiving `Store` re-interns types exactly as it does for a fresh parse |

**Recommendation: R3** (`MWAD3`). It is also the only representation that satisfies
M2 without interpretation: the payload *is* a valid artifact, not a description of
one.

### 11.2 Why R1 cannot be made portable

Three concrete blockers, in descending order of severity:

1. **`TypeId` is a handle into a live `Store`.** `Module::typeIds` holds the result of
   `store().types().internModule(...)`, and `typeGroups` holds only `(first, count)`.
   The structural subtype buffers are discarded after interning. A dump therefore
   carries *numbers that name another object's rows*; the reading process has either
   to reconstruct the rows (from what?) or to allocate ids in the same order (which
   it cannot promise). R3 sidesteps this entirely: the payload's type section is the
   source, and `internModule` runs again.
2. **Optional state is not part of the module.** Name maps, retained custom payloads,
   branch and compilation hints, and `Section::offset` all vary with how a module was
   built and read. A dump has to choose, and every choice is a normalisation rule
   (`MWA3`). R3's payload keeps whatever the input had, and `strict`/`compact` decide
   only whether it is preserved.
3. **A validated component is not its bytes.** `Component::validate()` may release
   the parser AST and fills `localTypeIds`/`localSchemeIds` and `indexSpaces_`; it is
   a **one-shot** transition (`validated_`). Dumping the post-validation object
   captures a state that the reading process cannot re-enter — it can only re-parse.

### 11.3 What R3 does *not* buy

R3 does not make loading faster by skipping the parser. The payload is parsed on
every load, exactly as a `.wasm` is. The container's value is in the **overlay** and
in the **provenance**, not in a faster decode. If a future embedder wants a faster
decode, that is a cache of a *validated* module, which is a different object with a
different trust model — and it would need a serialisation of the type registry, not of
`Module`.

### 11.4 The round-trip matrix, field group by field group

| Field group | R1 dumpable? | R2 re-encodable? | R3 carried? | Note |
|---|---|---|---|---|
| `FunctionBody::code`, `DataSegment::data` | yes (bytes) | yes (verbatim bytes) | yes (inside the payload) | the trivial part |
| `Global::initOpcode`, `DataSegment::offsetExpr`, `ElementSegment::initExprs` | yes (bytes) | yes | yes | and this is what `MWA-5` edits |
| section order and sizes | yes | yes, with an ordering rule | yes | a re-encoder would have to re-derive them |
| `typeIds`, `typeGroups` | **no** | no (must come from the structural types) | yes, by re-interning | §11.2 item 1 |
| name maps, hints, custom payloads | yes, but with a policy | only if the encoder emits custom sections | yes, verbatim in `strict` | §11.2 item 2 |
| `Component` children and validation state | **no** | only from the structural AST | yes, by re-parsing | §11.2 item 3 |

The matrix is the argument: the two rows that make a field dump attractive (bodies
and initialisers) are exactly the rows that R3 carries for free, and the three rows
that make it impossible are the rows R3 does not need at all.

## 12. Appendix D: the three jobs, priced

### 12.1 Assigning the layout

**What the planner reads.** For each artifact: its memories and their declared
limits, its `Global` initialisers, its active `DataSegment` offset expressions, and
its element segments. The three globals that matter are `__data_end`, `__heap_base`
and `__stack_pointer` (with `__stack_low`/`__stack_high` where the toolchain emits a
bounds check). They are **not guaranteed to be exported**, and the name section that
would identify them is optional, so recognising them is a per-toolchain rule — the
same shape as [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §13's allocator
table, and the same reason that table is work rather than a lookup.

**What it computes.** A set of disjoint regions in the shared memory: static data per
module, a stack per module, a heap per module (or one heap if the modules import one
allocator). The arithmetic is easy; the constraints are not:

| Constraint | Consequence |
|---|---|
| the Wasm stack grows **downward** from `__stack_pointer` | a region is `[stack_base - size, stack_base)`, and the bounds global must describe it |
| there is **no guard page** in a shared linear memory | a stack overflow writes into the neighbour silently; a gap can be reserved but not enforced |
| the heap grows **upward** through `memory.grow`, which has no region notion | the plan must reserve the declared maximum, and a module that exceeds it corrupts the neighbour (`SLM6`/`SLMD3`) |
| alignment | stacks usually need 16 bytes; a region that ignores it breaks the target's ABI |
| the memory's own maximum | the sum of regions must fit `memory.max`, not just the current size |

**What it cannot do.** It cannot know a module's *actual* stack depth (that is a
runtime property), cannot stop a module from growing past its region, and cannot
prove that a program never computes an address outside its region. The plan is a
partition, not a sandbox (`SLMD1`).

### 12.2 Rebinding an already-built module

A rebind edits a short, closed list of things, all of which are constant expressions
the parser already keeps as bytes:

| What | Where it lives | Change |
|---|---|---|
| the three base globals | `Global::initOpcode` (`i32.const N; end`) | replace the immediate |
| active data segment offsets | `DataSegment::offsetExpr` | replace the immediate, or turn `global.get $__memory_base` into a constant |
| the stack bounds globals | the same global list | same edit, with the new limits |
| element segment offsets | `ElementSegment::initExprs` / `TableType::initExpr` | same edit, for a shared table |

The **rewrite ledger** (`RWRW`) records every one of them, with the old and new bytes,
so `strict` can prove that nothing else moved.

**What re-validation does and does not catch.** A rewritten module goes back through
the validator, which catches a malformed expression, an out-of-range index and a type
error. It does **not** catch a program that baked an address into *data* rather than
into a global — a static initialiser holding `__heap_base`, a hand-written offset
table, a language runtime that recorded a pointer in a data segment. The packer
cannot see that either, so rewrite mode is opt-in per artifact and the ledger says
what changed, not what it proved. That is `MWA-5`'s honest boundary, and the reason
annotate mode (`MWA-4`) is the safer default.

### 12.3 Declaring per-tenant limits

A `TENT` chunk can carry a name, a declared maximum byte count and a declared maximum
instance count. It is a **declaration**, and the note says so three times because the
temptation to read it as a quota is strong:

- the engine charges `MemoryBudget` per `Store`, and `Runtime` owns one `Store` per
  process (`README.md`, “One instance per module”);
- `memory.grow` is an instruction executed by guest code, and the engine sees the
  memory, never the tenant;
- a host can refuse to instantiate a module whose *declared* sizes exceed a policy it
  chose — that is a real, useful check, and it happens **before** execution;
- a host cannot attribute a later `grow` to the tenant that caused it without the
  engine work priced in [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLM-5`.

So `MWA-8` is a decision, not a milestone: carry the declaration because it makes the
build's intent legible, or drop it because a number that cannot be enforced invites
the wrong assumption. Both are defensible; silently implying enforcement is not.

## 13. Appendix E: the workflow, end to end

### 13.1 The tool

Four subcommands, and no fifth until one of them is measured:

```text
wasmjit-mwa plan   --out plan.mwap --chunk 65536 big.wasm scripts/*.wasm
wasmjit-mwa pack   big.wasm    --plan plan.mwap --strict  -o big.mwa
wasmjit-mwa pack   script.wasm --plan plan.mwap --rewrite --tenant mods/foo -o script.mwa
wasmjit-mwa verify --strict script.mwa
wasmjit-mwa inspect script.mwa        # chunks, hashes, layout rows, ledger
```

`plan` reads every artifact through the engine and writes a human-readable plan;
`pack` writes a container in one of the three modes below; `verify` runs §10.3's
refusal order plus the overlay checks; `inspect` never validates, it only prints.

### 13.2 The three modes

| Mode | Payload | Who applies the layout | Engine work |
|---|---|---|---|
| **annotate** | untouched | the host, through [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §14's initializer contract | none |
| **rewrite** | edited by `MWA-5`, ledger attached | nobody: the module was built to its region | none |
| **hybrid** | edited, plus the ledger | the host checks the ledger and calls `init` for anything the rewrite could not express | none |

Annotate mode is the one to build first: it is the whole benefit of a layout plan
with **zero** engine change, and it is the fallback if `MWA-5` fails its stop
condition. Rewrite mode is what a third-party module needs, and the only mode that
cannot be replaced by a rebuild.

### 13.3 The host side

The host never sees a container unless it asks for one; the sketch below is
deliberately **not** an API proposal:

```cpp
WASM::Runtime runtime;
const auto container = wasmjit::mwa::open("script.mwa");   // embedder-side helper
// The payload is a real .wasm: the existing parser and validator see it.
auto module = runtime.loadBytes(container.payload());
auto& instance = runtime.instantiate(*module, resolver);
// annotate mode only: hand the record to the module's initializer.
container.negotiateLayout(instance);   // calls the §14 `init` export, then forgets
```

`container.payload()` is a `std::span<const std::byte>` over a verified chunk;
`negotiateLayout` is ordinary guest-code calling with a layout record, exactly as
§14 describes. Nothing here is a new engine surface, and a host that does not call
`open` is unaffected.

### 13.4 The worked scenario

The scenario from [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §2.1 — one
monolith and many scripts — packed with a 64 KiB chunk:

| Artifact | Region | Stack | Heap | Tenant record |
|---|---|---|---|---|
| `big.wasm` | `0x0010_0000`–`0x0060_0000` (5 MiB) | 1 MiB, top `0x0060_0000` (`0x0050_0000`–`0x0060_0000`) | from `0x0030_0000`, max 2 MiB | `game`, max 5 MiB |
| `script-a.wasm` | `0x0060_0000`–`0x0064_0000` (256 KiB) | 64 KiB, top `0x0064_0000` (`0x0063_0000`–`0x0064_0000`) | from `0x0061_0000`, max 128 KiB | `mods/a`, max 256 KiB |
| `script-b.wasm` | `0x0064_0000`–`0x0068_0000` (256 KiB) | 64 KiB, top `0x0068_0000` (`0x0067_0000`–`0x0068_0000`) | from `0x0065_0000`, max 128 KiB | `mods/b`, max 256 KiB |

In each region the low part is static data, the heap grows upward from after it, and
the stack sits at the top — 2 MiB + 2 MiB + 1 MiB fills the monolith's region, and
64 KiB + 128 KiB + 64 KiB fills each script's.

The table is the tool's output, not a promise the engine keeps: a script that grows
past 192 KiB still corrupts its neighbour (§12.1), and the tenant column is
decoration unless `SLM-5` ever lands (§12.3).

## 14. Appendix F: what the engine would still not know

Even with a perfect packer, the following remain true, and a note that hid them would
be selling something:

- **No link step, and no relocation of code.** Function indices are fixed at
  validation; `MWA-5` edits constant *data* expressions, not calls. A module that
  needs a symbol bound at load is `wasm-ld`'s job, not this format's.
- **No guest teardown.** `Runtime::unload` frees the instance and its code; it does
  not run a module's destructors, because there is no `fini` in the model
  ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.2 and §14). A container
  can name a `fini` export; only the host can call it.
- **No per-tenant accounting.** §12.3. A declaration is not a quota.
- **No semantic proof.** Re-validation proves the module is *well formed*, not that it
  is *the same program*. The ledger, the hashes and `strict` mode are the best
  available evidence, and they are evidence, not proof.
- **No default recognition.** `Artifact::parse` keeps its two kinds; a container is
  read by an opt-in host (§4.3).
- **No faster load.** The payload is parsed every time (§11.3). A validated-module
  cache is a different design with a different trust model.
- **No toolchain contract for the base globals.** Recognising `__heap_base` in a
  module is a per-toolchain heuristic (§12.1), and the language matrix in
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §10 is the evidence that the
  toolchains do not agree on one.
- **No protection against an address baked into data.** §12.2. This is the single
  strongest argument for annotate mode being the default.
- **No security story.** The hashes are checksums, not signatures; a container is a
  file, and a file can be replaced. Signing is a separate decision and is not made
  here.

## 15. Appendix G: the evidence log

**Snapshot (2026-12-02, working tree on `2254972`, `extern/MhLib` at `dc1115c`).**
This note is a reading of the tree, not an experiment on a container, and the log is
written to make that distinction visible.

**What was run.** After the MhLib bump, the tree was regenerated and rebuilt from
`build/Desktop-Debug` (`/usr/bin/qmake6`, then `make -j16` with the absolute-path
`MAKE` override), and the full suite was executed:

| Command | Result |
|---|---|
| `env MAKE=/usr/bin/make /usr/bin/make -j16 QMAKE=/usr/bin/qmake6` | exit 0, no compiler errors |
| `./Test/WasmJit` | **23,881 assertions in 903 cases, all passed** |
| `./Test/WasmJit '[docs]'` | 1,119 assertions in 4 cases before this note was added, **1,156 after** — adding a note adds checks, which is the point of [`../FRESHNESS.md`](../FRESHNESS.md) §8 |

**What was read.** `WasmArtifact.hpp`, `WasmModule.hpp`, `WasmType.hpp`,
`WasmComponent.hpp`, `WasmRuntime.hpp`, `WasmModule.cpp` (the type-section
interning), `WasmTypeRegistry.cpp`, `WasmSection.hpp`,
`extern/MhLib/Elvavena/Io/ElvDataStream.hpp`, `Elvavena/Util/ElvChecksum.hpp`,
`Euphemy/Io/EuphConstBufferDevice.hpp`, `Euphemy/Io/EuphFile.hpp`, and the three
external precedents in §9.

**What was not run, and is therefore not claimed.**

- No container was produced, packed, unpacked or fuzzed.
- No CLI, reader, writer or rewriter exists — `MWA-1`…`MWA-8` are a plan.
- No ELF or PE prototype was built; §9 is a reading of those formats' contracts, not
  a measurement of a toolchain.
- No parse-time or load-time comparison was made, because R3 does not skip parsing
  and there is nothing to compare yet.
- No hostile file was tested; §10.3 is the checklist a hostile-input corpus would be
  built from, and `MWA-3` is where it lands.
- The suite run above proves the tree still parses and executes what it parsed
  before the dependency bump. It proves **nothing** about a format that does not
  exist, and it is quoted here only as the baseline the note must not disturb.

## 16. References

- [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) — §2.5 (the preferred
  end-state), §8.2 (the disjointness assertion), §10 (the toolchain matrix), §12 (the
  linker question and the 80% the engine already does), §13 (front-end allocator
  injection) and §14 (the initializer contract this note composes with).
- [`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md) — `MP-4` and `MPD4`: why a per-tenant
  byte quota is not a security boundary.
- [`LEGACY_EXCEPTIONS.md`](LEGACY_EXCEPTIONS.md) — the front-end pass that proves a
  rewrite can live beside the decoder.
- [`COMPONENT_MODEL.md`](COMPONENT_MODEL.md) and
  [`SYNTHETIC_OBJECTS.md`](SYNTHETIC_OBJECTS.md) — the managed-extension direction and
  the object-model half this note deliberately does not own.
- [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2/§2.2.1 — artifact detection, input-derived
  bounds, and the tooling-parser precedent §10.3 extends.
- [`../API_ABI_STABILITY.md`](../API_ABI_STABILITY.md) §2.2/§4.1 — the frozen surfaces
  and the break classes, including “packaging” as a class **D** decision.
- [`../TYPE_IDENTITY.md`](../TYPE_IDENTITY.md) — store-scoped `TypeId` interning, the
  reason `MWA4` exists.
- [`../BACKEND_PLUGIN_ABI.md`](../BACKEND_PLUGIN_ABI.md) §4.1 — the versioned
  descriptor checked before any other call, the model for the container header.
- [`../SCOPE.md`](../SCOPE.md) §3 — “linear-memory layout between modules” as an
  embedder/build boundary.
- [`../PROPOSALS.md`](../PROPOSALS.md) §3 — “none yet” is a valid §8 reading.
- [`../FRESHNESS.md`](../FRESHNESS.md) §2.4/§8 — the §4 stamp and the probe.
- `extern/MhLib/docs/REUSE.md` §7.2/§7.4/§7.5 —
  the serialisation and checksum types this note reuses instead of reinventing.
- `WasmBase/WasmArtifact.hpp`, `WasmBase/WasmModule.hpp`, `WasmBase/WasmType.hpp`,
  `WasmBase/WasmComponent.hpp`, `WasmBase/WasmRuntime.hpp` — the artifact, its raw
  fields, the loader seam.
- `WasmBase/WasmModule.cpp`, `WasmBase/WasmTypeRegistry.cpp` — type interning and the
  private identity serialiser.
- [WebAssembly core specification, binary format](https://webassembly.github.io/spec/core/binary/index.html)
  — the payload every container must carry unchanged.
- [WebAssembly tool conventions, `Linking.md`](https://github.com/WebAssembly/tool-conventions/blob/main/Linking.md)
  — the in-spec relocatable-object competitor of §9.2.
- [Component Model explainer](https://github.com/WebAssembly/component-model/blob/main/design/mvp/Explainer.md)
  — the specified boundary a component payload would wrap.
- [System V ABI, ELF gABI](https://refspecs.linuxfoundation.org/elf/gabi4+/contents.html)
  — the section/segment model §9.1 borrows and §9.3 refuses to depend on.
- [PE/COFF specification](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)
  and [ECMA-335](https://ecma-international.org/publications-and-standards/standards/ecma-335/)
  — the managed-assembly precedent the name comes from.
- [RIFF](https://learn.microsoft.com/en-us/windows/win32/xaudio2/resource-interchange-file-format--riff-)
  — the chunk model §10.2 reduces to.
