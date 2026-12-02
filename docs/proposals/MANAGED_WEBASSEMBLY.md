# Managed WebAssembly {#prop_managed_webassembly}

*A Build-Time, Non-Canonical Re-encoding of Modules and Components*

Status: engine-seam feasibility study, revision 3 (2026-12-02). It asks whether a
module or component can be **re-encoded** at build time into a bespoke ELF/PE-shaped
container — named after the .NET managed assembly — that WasmJit decodes into the same
`WASM::Module` or `WASM::Component` more directly than a canonical `.wasm` allows, and
whether layout, rebinding and tenant declarations can travel with it. **Verdict:
feasible, and it is a re-encoding, not a wrapper.** The container does **not** embed a
canonical `.wasm` — it must not — and it is not a third artifact kind: it is a second
source that always decodes to one of the two existing types. The naive “dump the
decoded fields” idea is nearly right; it breaks only on the fields that are not
portable (`TypeId`, parser-only and one-shot state), and each of those has an answer:
store the structural types and re-intern them, drop the parser state and re-derive it.
The packer is build-time tooling; the decoder is a small additive engine entry point;
compilation to native code stays entirely in LibJIT, AsmJIT and SLJIT.
Audience: anyone designing the build side of a multi-module product, touching
`WASM::Artifact`/`Module`/`Component`, `TypeRegistry::internModule` or the loader
entry points, or reading
[`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12 (the linker question)
and §13 (front-end patching), which this note prices as tooling.

Follows the same split as [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) and
[`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md): §2 demands → §3 non-demands → §4 tree →
§5 gaps → §6 deviations → §7 plan → §8 tests → §16 references, with §9–§15 as
appendices (prior art, the container layout, the re-encoding, the three jobs priced, the
workflow, the limits, the evidence log). Contains **no new code**.

This note is **not** a proposal for the engine to grow a linker, a rewriter at load
time, or a dependency resolver. It **is** a proposal for one additive entry point that
decodes a second binary form into the two artifacts the engine already has, and for a
build-time packer that writes it. It asks the question one step to the left: *what can
a build-time tool do with the artifacts the engine already parses, and what would that
tool cost?* The answer is allowed to be “nothing worth building”, and §7 is written so
that outcome is visible early.

## 1. Document map

| Section | Question it answers |
|---|---|
| §2 | What would the format and its tool have to demand? (the six demands — §2.1 — the three jobs — §2.2 — what the tool must prove — §2.3 — and the dlopen-like ideal, an aspiration — §2.4) |
| §3 | What does it *not* demand? |
| §4 | What is in the tree that the format would build on, and what is genuinely absent? |
| §5 | Where do we fall short (`MWA1`–`MWA11`)? |
| §6 | Where may we deliberately play fast and loose (`MWAD1`–`MWAD7`)? |
| §7 | Plan (`MWA-0`…`MWA-8`), with the break class of each |
| §8 | Test survey — what would pin the container, and what is not in the tree |
| §9 | Appendix A: prior art — ELF, PE and the managed-assembly precedent |
| §10 | Appendix B: the container, concretely — a draft layout |
| §11 | Appendix C: the re-encoding — what it is, what it loses, how it is proved |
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
| **M1** | **Self-describing and bounded** | Every offset, count and length is checked against the file before it is used, and every nested structure is decoded inside a hard chunk end. This is [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2 applied to a second *source* for the two artifact kinds, not a new policy |
| **M2** | **A representation that decodes to one of the two kinds** | Whatever the encoding, decoding it must produce a valid `WASM::Module` or `WASM::Component` — never a third object type. It need not, and must not, contain a canonical `.wasm`: the representation is its own binary form, and the decoder ends in the existing model, intern and validate steps |
| **M3** | **A chunked representation, not one opaque blob** | Types, imports, functions, data, names, layout and provenance are separate named chunks, so a decoder can skip what it does not need (the “partially” in partial parse) and a layout edit touches one chunk. No chunk is a canonical module binary |
| **M4** | **Provenance** | The container names the tool and version that wrote it, and the hash of the input artifact. Without it a rewritten representation cannot be told from a corrupt one |
| **M5** | **A refusal rule** | A version it does not know, a critical chunk it cannot interpret, or a representation that fails validation is refused **before** anything is executed or interned — the same early-failure rule the plugin descriptor already follows ([`../BACKEND_PLUGIN_ABI.md`](../BACKEND_PLUGIN_ABI.md) §4.1) |
| **M6** | **No canonical output required** | Converting the container to a `.wasm` may be absent. The container is a build artefact; the source hash in the header is provenance, not a reconstruction promise |

M1 and M2 are what keep the format honest: it is a different **encoding of the same
model**, not a second model. M3 is what makes it a *preprocessing* format rather than
one opaque blob. M6 is what keeps it from pretending to be a `.wasm`: nothing in the
file promises that a canonical module can be recovered, only that a `Module` can.

Read M2's second half carefully, because it is the note's most load-bearing
distinction. The container is a **second-and-a-halfth kind**: a second *source* for
the two artifacts the engine already parses. Its header says which of the two the
representation will become, but `ArtifactKind` gains no third enumerator, no consumer
ever receives a “container” object, and the object a caller gets back is the same
`WASM::Module` or `WASM::Component` it would have got from a `.wasm`. That is why the
engine can own the decoder (§4.3) without owning a third artifact model.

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

1. **The decoded artifact is still valid.** Whatever the representation says, decoding
   it produces a model that goes through the same interning and validation as a parse.
   A representation the validator rejects is a failed build, not a runtime surprise.
2. **The representation means the same thing.** `strict` decodes the input *and* its
   own output and compares them field by field, refusing any difference it did not
   declare. There is no byte-identity claim, because there is no canonical byte form
   to be identical to.
3. **The layout is disjoint.** The regions the tool assigns do not overlap, and the
   assertion is a build step rather than a comment
   ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §8.2).
4. **The container round-trips its own representation.** Decoding it twice — or in a
   second process — yields the same model, and a hostile file is refused where the
   bounds checks are.

### 2.4 The ideal, stated as an aspiration

This subsection is a **preference, not a plan**: it has no ID, no milestone and no
price beyond §12's estimates. It is written down because the goal is genuinely larger
than the short-term boundary in §3, and leaving it unsaid would make §3 read like a
ceiling rather than like the first step.

> **The ideal.** Loading a managed artifact should feel like `dlopen`ing a third-party
> `.so`/`.dll`. The engine recognises the file, reads its manifest, resolves the
> dependencies it names — refusing an unsatisfied one before any code runs — accepts
> or assigns the layout so the artifact lands where it belongs in the shared memory,
> instantiates it with the resolver it already uses, and unloads it again. Every
> guarantee the engine gives a `.wasm` still holds: early refusal, bounded
> allocation, no native code, no new opcodes.

That is what “dlopen with all the bells and whistles” means, and it is worth being
precise about how far it goes past §3:

| Ideal step | Contradicts | What it would actually take |
|---|---|---|
| recognise a container in the engine | §3's “no linker or rewriter at load time” — recognition itself **is** taken in `MWA-6` | an additive entry point that yields the existing artifact; class **A** |
| resolve declared dependencies | §3's “no linker”; [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §3 | a dependency graph plus a resolution policy; a manifest is not a resolver, and this overlaps the component model and `wac`; class **D** at best |
| assign and apply the layout | [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §3 and §12.3 rungs 5–6 | a rewriting front end — class **E** there, and the reason §12 prices it instead of promising it |
| unload a loaded artifact | nothing: rung 8 shipped | already there for instances and images; a backend *plugin*'s image still lives to process exit |
| enforce per-tenant limits | §3's “no accounting” | `SLM-5`, class **D** |

Read the table as a warning, not a roadmap. §3 says what **this milestone** refuses;
the ideal says what would turn the note from a build-time format into a proposal for a
linker — the thing [`README.md`](../../README.md) explicitly calls over-engineering
when it is assumed rather than priced. If a later decision moves a row, it moves it
deliberately, with the class the row names.


## 3. What it does not demand

- **No linker or rewriter *at load time* in this milestone.** The engine **does** learn
  to read the container (`MWA-6`): that is the point of a second source, and it is an
  additive entry point that ends by producing a `Module` or a `Component`. What the
  engine is not asked to do is compute a layout, rewrite a module or resolve
  dependencies *while loading*. The runtime's existing entry points keep accepting
  `.wasm` exactly as they do
  ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §3; the boundary for the
  layout half is [`../SCOPE.md`](../SCOPE.md) §3, “linear-memory layout between
  modules”). The dlopen-like end-state is §2.4's aspiration, not this milestone's
  demand.
- **No third artifact kind.** The container is a second *source* for the two kinds the
  engine already has. `ArtifactKind` keeps its two enumerators, no consumer receives a
  “container” object, and a `.mwa` and a `.wasm` that denote the same module produce
  the same `WASM::Module`.
- **No native code.** A container never holds machine code, a register allocation or
  a relocation for a CPU. Compilation remains 100% runtime — LibJIT, AsmJIT and
  SLJIT — and a container that shipped code would be a cache with an ABI problem, not
  this note.
- **No replacement for parsing a `.wasm`.** The `.wasm` decoder stays the only reader
  of the canonical binary, and it is not reused by the container decoder: the
  container has its own schema, decoded into the same model. Neither format's reader
  learns the other's bytes.
- **No replacement for legacy exception desugaring.** The front-end pass described in
  [`LEGACY_EXCEPTIONS.md`](LEGACY_EXCEPTIONS.md) keeps running in the loader for
  ordinary modules. The packer may *also* run it at build time, but that is an
  optimisation, not a requirement, and the two must agree or the loader pass stays.
- **No spec change, no new opcode, no new execution model.** The format is outside
  the WebAssembly specification, deliberately: the model it decodes to is not.
- **No security boundary.** A container with a layout overlay is not a sandbox and
  does not make a shared memory safe. It packages code that the host already trusts
  ([`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLMD1`).
- **No per-tenant accounting.** A container can *name* a tenant and *declare* a
  budget; nothing in the engine attributes a `memory.grow` to it. That remains
  `SLM-5`'s decision, and this note does not pretend a field is a check.
- **No component-first scope.** Core modules are the first representation because the
  schema is tractable (§11). A component representation is a separate milestone with
  its own identity problem, not a footnote.
  *On the `experiment/managed-webassembly-elf` branch this order is deliberately
  inverted — components first, in an ELF dialect — see §11.7; the milestone it
  belongs to is still `MWA-7`, and the inversion is an experiment, not a re-plan.*
- **No requirement that every module be packed.** A plain `.wasm` and a container
  coexist; a host mixes them freely.

## 4. What is in the tree

**Snapshot (2026-12-02, working tree on `2254972`, `extern/MhLib` at `dc1115c`).**
§4.1–§4.4 describe shipped behaviour and carry this stamp; §4.5 is what is genuinely
absent. Re-measure the file-level claims with [`../FRESHNESS.md`](../FRESHNESS.md)
§8; the field names below are anchors in the headers, not counts.

### 4.1 The model a container would re-encode

`WASM::Artifact` (`WasmBase/WasmArtifact.hpp`) is a parsed artifact with three
pieces of preamble state — `kind`, `version`, `layer` — and a borrowed `Store`.
`WASM::Module` and `WASM::Component` add the decoded body. What matters for a
representation is **what the packer can copy and what the decoder must rebuild**:

| Field group | Kept as | Role in the representation |
|---|---|---|
| `FunctionBody::code` (`WasmType.hpp`) | the instruction bytes after the locals declaration | copied verbatim into the code chunk; **no instruction encoder**, no per-opcode model |
| `DataSegment::data` | the segment bytes | copied verbatim |
| `Global::initOpcode`, `DataSegment::offsetExpr`, `ElementSegment::initExprs` | raw expression bytes, plus a typed `(opcode, value)` view when the expression is a single `const`/`global.get` | copied verbatim; extended-const trees (`i32.add`, …) stay opaque, so nothing is lost and only the simple bases are field-editable |
| `Module::sections` | `type`, `size`, `offset` | **not stored**: the chunk table replaces it, and chunk order is free |
| `Module::typeIds`, `typeGroups` | Store-scoped `TypeId`s and group ranges | **not stored as handles**: the representation carries `Subtype`-shaped definitions plus group ranges, and the decoder re-interns them |
| name maps, `CompilationHint`s, custom payloads | decoded and retained | optional chunks, kept verbatim in `strict`, dropped in `compact` |
| `Component::validated_`, `localTypeIds`, `indexSpaces_` | one-shot validation state | **not stored**: re-derived by `Component::validate()` on load |

The type row is the only genuinely hard one, and it has a clean answer. A `TypeId` is
a handle into a process-wide registry, but the *definition* behind it is portable: a
`Subtype` (`WasmType.hpp`) is `isFinal`, `isShared`, local supertype indices, the
`descriptor`/`describes` indices and the composite payload — no store handles — and
`TypeRegistry::internModule` (public, `WasmTypeRegistry.hpp`) takes exactly that shape
and returns the `typeIds`. So the representation stores definitions and group ranges;
the decoder interns them into whatever `Store` it is loading into. The ids differ
between processes, which is correct — they are supposed to.

The first row is just as important: the packer never re-encodes an instruction. Wasm
bodies are bytes in the model and bytes in the representation, which is what keeps the
format out of the encoder business.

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
- **There is no writer — and no schema.** No `save`, `write` or `serialize` member
  exists on `Artifact`, `Module` or `Component`, and the decoded model has never been
  given a serial form. The only serialiser in `WasmBase/` is the canonical type
  registry's private string form (`WasmTypeRegistry.cpp`), an identity hash input, not
  an interchange format. What *does* exist is the seam a decoder needs:
  `TypeRegistry::internModule` and `Module::validate`/`Component::validate` are public.

### 4.3 The loader seam a container would extend

`Artifact::readPreamble` reads magic (4) + version (2) + **layer** (2) and
`Artifact::parse` dispatches layer 0 to `Module` and layer 1 to `Component`; the
policy and its pitfalls are [`../SAFETY.md`](../SAFETY.md) §2.1. The runtime entry
points mirror that split: `Runtime::loadBytes`/`loadFile` take a core module and
refuse a component with its own message, while
`Runtime::loadComponentBytes`/`loadComponentFile` take a component.

A container is **not** a third kind here, and its decoder is **not** a `.wasm` parser:
it reads the decoded-field representation into a `Module` or a `Component`, calls
`TypeRegistry::internModule` for the type chunk, and ends in the same `validate()` a
parse ends in. The container's own magic is read before anything else — or located
inside an ELF/PE envelope — and its `kind` byte says which of the two to build.
`ArtifactKind` gains no enumerator; the entry point (`loadContainer`-shaped,
`MWA-6`) is separate from `Artifact::parse`, which keeps its contract intact
([`../API_ABI_STABILITY.md`](../API_ABI_STABILITY.md) §2.2). Because `Module::parseBody`
and the section processors are private, the decoder lives inside `WasmBase` (a new
factory or friend), not in `Tools/`; that is additive (class **A**) and changes no
layout. The packer is the half that lives outside the engine.

The entry point belongs in the engine, not in an embedder helper, because `Runtime`
owns the `Store`, the type interning, the budget and the module registry — the three
things a container decoder must cooperate with. Putting it outside would give the
embedder a second way to allocate types, which is exactly what
[`../EMBEDDING_SURFACE.md`](../EMBEDDING_SURFACE.md) §4.3 forbids.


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
  container header is the same contract in a file: version first, body second.

And the DLL analogy in [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.2
is the reason a *build* tool is the right place for this: the resolver and the
descriptor already behave like a loader for roughly 80% of the job, and the 20% that
is missing — layout — is exactly what a packer can compute offline.

### 4.5 What is genuinely absent

- **No writer for a parsed artifact**, no schema for the decoded model, and no
  container format at all.
- **No equivalence rule.** Two `Module` objects that denote the same module can differ
  in name maps, retained custom payloads, hint records and section offsets, so
  “serialise the fields” is not one function but a policy — and `strict` has to say
  which differences it tolerates before it can compare two decodes.
- **No portable type identity today.** The stored `TypeId`s belong to a `Store` — but
  the answer is known: carry `Subtype` definitions and group ranges, re-intern on load
  (§4.1). The gap is that no packer can currently obtain those definitions without
  re-reading the input's type section or asking the registry for canonical views.
- **No rewriter.** Nothing computes a layout or edits a data-segment offset; the
  capability is rungs 5–6 of
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.3, class **E** there.
- **No provenance.** No input hash, tool version or representation hash accompanies a
  module through the loader.
- **No tenant declaration.** `MemoryBudget` is per store; there is no place to say
  “this artifact is tenant *foo* and may spend at most *N* bytes”.
- **No component serialisation story.** `Component` holds `unique_ptr` children and
  one-shot validation state, and its `localTypeIds` are Store-scoped in the same way.

## 5. Gaps

| # | Gap | Evidence | Severity |
|---|---|---|---|
| `MWA1` | **No encoder and no decoder.** Nothing turns the decoded model into a portable representation, nothing decodes one back, and the schema does not exist | §4.2; `WasmTypeRegistry.cpp`; no `save`/`write` on the artifact types | **High** — the study's whole subject |
| `MWA2` | **No container magic and no second-source entry point.** Detection is the single `\0asm` preamble; nothing in the engine reads a representation, and the header/version/refusal contract does not exist | `Artifact::readPreamble`/`parse`; [`../SAFETY.md`](../SAFETY.md) §2.1 | **High** — a format without a refusal rule is a parser bug waiting to happen |
| `MWA3` | **No equivalence rule.** Optional state (name maps, retained custom payloads, hints, section offsets) makes “the same module” have many decodes, so `strict` must define which differences it tolerates before it can compare two of them | `Module`'s name maps and hint records; `Section::offset` | **Medium** — correctness of `strict` mode and of the packer's proof |
| `MWA4` | **`TypeId` is not portable, and the definitions are hard to obtain.** The parser discards the parsed `Subtype`s after interning; `typeGroups` keeps only ranges; `canonicalType` returns a canonical view, not the input's declaration form. A packer must re-read the type section or the registry must offer the definitions | `WasmModule.cpp::processTypeSection`; `WasmTypeStore.hpp::CoreTypeView`; [`../TYPE_IDENTITY.md`](../TYPE_IDENTITY.md) | **High** — it is the one field group the naive dump cannot carry (§11.2) |
| `MWA5` | **Layout is not a field in the input.** The bases are globals seeded by raw `initOpcode` bytes and active segments carry raw offset expressions; the representation turns them into typed records (§10.3), but nothing populates or edits those records today | `Global::initOpcode`, `DataSegment::offsetExpr`; [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §12.3 rungs 5–6 | **High** — the job that makes the format worth having |
| `MWA6` | **No provenance.** No input hash, tool version or representation hash travels with an artifact, so a rewritten module cannot be distinguished from a corrupted one | §4.5; `Elv::Util::Crc32C`/`Hash128` exist but no caller uses them for an artifact | **Medium** — an operational failure mode, not a semantic one |
| `MWA7` | **No component representation.** `Component` has `unique_ptr` children, one-shot `validate()` that releases the parser AST, and Store-scoped `localTypeIds`/`localSchemeIds` | `WasmComponent.hpp`; `Component::validated_` | **Medium** — a second milestone, not a footnote |
| `MWA8` | **No input policy for a second binary format.** [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2 are written for two preambles; a container adds a header, a chunk table, per-chunk tables and counts, and the engine *decodes* all of it | [`../SAFETY.md`](../SAFETY.md) §2.1; §2.2.1 is the precedent for tooling parser bounds | **High** — the first hostile file the decoder sees is the interesting one |
| `MWA9` | **No encode/decode evidence.** No corpus, no fixture and no semantic oracle pin “encode then decode yields an equivalent model” | `Test/` has parse and byte-order cases but no such case | **Medium** — without it the format is a hypothesis |
| `MWA10` | **No substrate decision and no measured tooling cost.** ELF, PE, a RIFF-style chunk file and a fresh magic are four different bills, and none has been paid | §9; no ELF/PE reader in Elvavena or Euphemy (`extern/MhLib/docs/REUSE.md` §7.2/§7.5) | **Low** — the substrate is replaceable; the representation model is not |
| `MWA11` | **Per-tenant accounting is engine work.** A container may declare a tenant and a budget; `MemoryBudget` charges the store, and `memory.grow` carries no identity | [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) `SLM5`; [`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md) `MP-4` | **High if promised, none if declared** — the tool must not imply enforcement |

Reading: **`MWA1`, `MWA4` and `MWA5` are the study.** The first is the missing
encoder/decoder pair; the second is the one field group the naive dump cannot carry;
the third is the only reason to have a container. `MWA2` and `MWA8` are the safety pair
and must land before any file is decoded. `MWA10` is deliberately last: the substrate
is a presentation choice, and §10 shows why an independent magic is the cheapest
start.

## 6. Where we may deliberately play fast and loose

| # | Deviation | Why it is safe | What it buys |
|---|---|---|---|
| `MWAD1` | **The container is optional and additive.** A `.wasm` stays a first-class input, the two artifact *types* stay the only two, and the container is an extra engine entry point | §3: no spec change, no frozen surface moved; `ArtifactKind` keeps its two enumerators | No migration, and no third artifact model in the engine |
| `MWAD2` | **Conversion to `.wasm` is optional — and there is no `.wasm` inside.** The container carries a different encoding, not the canonical one; its source hash is provenance, not a reconstruction promise | §3, M2 and M6: the artifact must decode to a `Module` or a `Component`, not to bytes, and emitting a `.wasm` would be a second encoder | No wrapper, no embedded canonical binary, and no lossy re-emission mistaken for the source |
| `MWAD3` | **Re-encode the decoded model; do not embed a canonical module binary** | §3 and M2: the decoder ends in the existing model, `internModule` and `validate`, so a wrong encoding fails the same way a wrong `.wasm` does. The non-portable fields are replaced by structure (`Subtype` definitions), not trusted | A table-walk decode instead of LEB scanning, partial chunk skipping, and field-level edits (§12.2) |
| `MWAD4` | **Equivalence is a mode, not byte-identity.** `strict` decodes the input and its own output and compares them field by field; `compact` may drop names and hints and says so in the header flags | §3: names and custom sections are non-semantic to execution; the flag records the choice (M4); there is no canonical byte form to compare against | A reproducible *decode* without pretending to reproduce bytes |
| `MWAD5` | **Unknown chunks are skipped only when non-critical; an unknown version is refused before the body is touched** | §3 and M1/M5: the refusal rule is exactly `SAFETY.md` §2.1 applied earlier, never later | Forward compatibility without a silent misparse |
| `MWAD6` | **The tool may compute a layout the engine cannot verify.** The host accepts the residue through the initializer contract or through re-validation | `SHARING_LINEAR_MEMORY.md` §14: layout is a negotiated contract, not an engine check; the engine already refuses what the validator rejects | The layout job happens where the information is (the build), not where it is not (the runtime) |
| `MWAD7` | **Own magic first; an ELF/PE envelope is the intended end-state.** The first format carries a four-byte magic so the chunk model can be tested; re-hosting it in ELF/PE sections changes no chunk id and no rule | §3: the substrate is not the contract, and the engine's decoder — not the OS loader — is what opens the file (§9.3) | A format that can be read on day one and made a literal ELF/PE dialect later without touching the representation model |

Guardrails (things that must stay true):

- The decoder fills the existing model and calls the existing `internModule` and
  `validate`; it never parses a `.wasm`, and the `.wasm` parser never learns the
  container.
- A `strict` pack either proves field-by-field equivalence with the input's decode or
  refuses; byte-identity is neither promised nor possible.
- A metadata chunk (`LAYT`, `TENT`, `MANI`, `RWRW`) is *advisory*: a decoder that
  ignores it still gets the artifact the header describes.
- No claim of enforcement is made from a declaration (`MWA11`).

## 7. Plan

Most milestones here are **tool-side**: they live in `Tools/` (the folder that already
holds the binding emitter) and are never linked into `WasmBase` or a backend.
**`MWA-6` is the one engine-side row** — the reader that turns a container into a
`Module` or a `Component` — and it is additive, which is class **A**; none of the set
needs class **B**, **C** or **E**. *Packing* itself is already a class **D** decision
in [`../API_ABI_STABILITY.md`](../API_ABI_STABILITY.md) §4.1, which lists “packaging”
among the things the project decided not to build *in-engine*. The engine does not
pack; it reads what a packer wrote. Both halves of that sentence are the decision this
note keeps.

| Milestone | Work | Closes | Class | Done when |
|---|---|---|---|---|
| **MWA-0 — This study** ✅ | The verdict, the six demands, the three jobs, the tree survey and the priced appendices. | — | — | This note exists, is indexed, and `./Test/WasmJit '[docs]'` passes |
| **MWA-1 — The container definition** | Promote §10 from a draft to the normative layout: magic, version, chunk ids, criticality, bounds, hash algorithm, refusal order, and the envelope story (own magic now, ELF/PE section mapping later). No code. | `MWA2`, `MWA10` | A (docs) | A hostile-file checklist exists beside the layout, and every field has a bound and an owner |
| **MWA-2 — The representation, encoder and decoder** | A tool-side encoder plus an engine-side decoder over `Elv::Io::DataStream`: decode the input into the model, write the typed chunks of §10/§11, read them back into a `Module`, and compare field by field. | `MWA1`, `MWA3`, `MWA4`, `MWA9` | A (tool + one engine factory) | The spec-suite corpus encodes and decodes, `strict` reports zero differences against the input's decode, and `compact` differs only in the chunks it declared |
| **MWA-3 — The packer CLI** | `pack`, `inspect`, `verify` and `hash` subcommands; a hostile-input policy attached to `verify` (the §2.2.1 precedent for a bounded tooling parser). | `MWA6`, `MWA8` | A (tool) | `verify` refuses a truncated chunk table, an out-of-range length, an unknown critical chunk and a bad hash, each with a named diagnostic |
| **MWA-4 — The layout planner (annotate mode)** | Read `__data_end`/`__heap_base`/`__stack_pointer` and the active segment records, compute disjoint regions for a declared set of artifacts, and write the layout chunk **without touching the representation chunks**. | `MWA5` (first half) | A (tool) | The disjointness assertion is a build step, and the host can apply the record through [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §14's initializer contract with zero engine change |
| **MWA-5 — The rebinder (rewrite mode)** | Rewrite the typed constant records the layout names — a field edit in the representation, not a LEB rewrite — re-validate, and record every edit in a rewrite ledger chunk. | `MWA5` (second half) | A (tool) | The rewritten representation decodes and validates, the ledger explains every field that changed, and an unlisted change is a build failure |
| **MWA-6 — Engine ingestion** | An additive `Runtime`/`Artifact` entry point (`loadContainer`-shaped) that recognises the envelope, verifies it, decodes the representation into the existing model, and runs `internModule`/`validate` — no `.wasm` parser involved. `ArtifactKind` gains no enumerator. | `MWA8` (with `MWA-3`) | **A** | A `.mwa` and the `.wasm` it was packed from load to the same model (same types, imports, exports, segments and bodies) through the same `Store` and instance model, and `Artifact::parse` is unchanged |
| **MWA-7 — The component representation** | Encode a `Component` as the same kind of representation, with a rule for its one-shot validation state and its nested core modules. | `MWA7` | A (tool) | A component encodes, decodes and validates, and its nested core modules are their own representation records decoded by the same decoder |
| **MWA-8 — Accounting declarations (priced)** | Decide whether a tenant record is worth carrying at all, given that `SLM-5` is the only place enforcement could live. | `MWA11` | D | A written decision — carry it, or do not — with the cost of both. **No code in this milestone** |

Ordering: `MWA-1` first because a format without a refusal order cannot be tested;
`MWA-2` next because it is the study's hypothesis made executable; `MWA-3` before
`MWA-4`, so hostile input is refused by a tool that already exists; `MWA-4` before
`MWA-5`, because annotation is useful without rewriting and rewriting is not useful
without a plan; `MWA-6`/`MWA-7` after the representation is trustworthy; `MWA-8` last and
never as code by default.

Stop conditions, stated before any of it is built:

- **If `MWA-2` cannot reconstruct a valid model from the decoded fields** — chiefly,
  if the type chunk cannot reproduce an acceptably equivalent type graph — the note
  stops. M2 forbids the obvious fallback (embedding a canonical `.wasm`), so there is
  no degraded mode to fall back to.
- **If `MWA-5` cannot re-validate a rewritten representation**, the tool stops at annotate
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
| the `[spec]` suite | the semantic oracle a round-trip would be measured against: the same module must produce the same results after encoding and decoding |
| `[component-corpus]` / `[component-subtyping]` | that component artifacts parse and validate, including the nested-core-module path |
| `[docs]` / `[docs][references]` | that this note keeps the folder's shape, and that its references are last |

Nothing in that list reads a file that is not a `.wasm`, and nothing writes one.

### 8.2 What `MWA-2` and `MWA-5` would add

| Test | What it pins |
|---|---|
| `a packed module decodes to the same model` | field-by-field equivalence (`strict`): types, imports, definitions, segments, bodies and names match the directly-parsed module |
| `a container and its source .wasm load to the same model` | the second-source contract (M2/`MWA-6`): both paths yield the same `Module` through the same `Store`, and no third type exists |
| `a doctored type chunk is refused` | the type chunk is re-interned and validated, not trusted; a definition that does not match its declared shape fails |
| `a truncated chunk table is refused before a field is allocated` | the refusal order of §2.1 M1/M5, with a named diagnostic rather than an allocation or a crash |
| `an out-of-range length is refused` | the `SAFETY.md` §2.2 bound, applied to the container's own tables and counts |
| `an unknown critical chunk is refused, a non-critical one is skipped` | forward compatibility without a silent misparse (`MWAD5`) |
| `a rewritten representation still decodes and validates` | `MWA-5`'s core obligation: the rewrite goes back through the same decoder and validator |
| `the layout the planner assigns is disjoint` | the host-side assertion of [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §8.2, now a build step |
| `the ledger explains every changed field` | `MWA-5`'s audit trail: no unrecorded edit survives `strict` |

A hostile-input corpus is part of `MWA-3`, not an afterthought: fuzz the header, the
chunk table, every per-chunk count, the lengths and the hash, and require a refusal
rather than a crash. That is the tooling half of
[`../SAFETY.md`](../SAFETY.md) §2.2.1, and the reason `MWA-8` in §5 is listed with the
safety pair rather than with the ergonomics.

Reading for this revision: **no container exists, so every row above is planned.**
The honest §8 reading is “none yet” ([`../PROPOSALS.md`](../PROPOSALS.md) §3), and the
first milestone that changes it is `MWA-2`.

## 9. Appendix A: prior art — ELF, PE and the managed-assembly precedent

### 9.1 The containers worth copying

| Precedent | What it gives | What does not transfer |
|---|---|---|
| **ELF** | a section table with names, types, offsets and sizes; `SHT_NOTE` for arbitrary metadata; a stable reader on every Unix toolchain | it is shaped for *native* code and relocations: program headers, segments, `PT_LOAD` and a **CPU** machine type. A Wasm representation is not a CPU, so an ELF dialect has to choose a machine value deliberately and document the choice |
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

**The competitor was measured, not argued** (2026-12-02, on the
`experiment/managed-webassembly-elf` branch): [`RELOCATABLE_WASM.md`](RELOCATABLE_WASM.md)
runs the toolchain and reports the three answers this subsection depends on. A Go
`wasip1` module is fully linked, defines and exports its own memory, and has no
relocatable form (`RWO1`); its linker has no `-import-memory`, no `-shared` and no
PIC mode (`RWO2`). The linking convention has **no data-symbol import** — an undefined
data symbol is a link error, and `--allow-undefined` silently resolves it to address
zero (`RWO3`) — so an object cannot be linked against a prebuilt module. Layout is a
link-time absolute (`--import-memory` leaves `.data` at `65536`, `RWO4`), and the one
load-address-independent form is PIC `--shared`, which needs a rebuild and a
cooperating loader (`RWO5`). Nothing in any of it supplies an allocator (`RWO6`).
That is the measured version of the paragraph above: the in-spec format wins exactly
where a rebuild is possible, and the packer keeps the case where it is not.

### 9.3 What an ELF/PE envelope buys — and what it does not

**It buys tooling interoperability.** `readelf`, `objdump`, `llvm-objdump` and a
hundred scripts already understand a section table; a RIFF-style file needs a new
reader. It also buys a *story*: “this is a PE file with a Wasm representation” is easier to
explain to a build engineer than “this is our magic”.

**It does not buy operating-system loader interoperability.** WasmJit never asks the
OS to map a module and never hands a file to `dlopen`; its own reader opens the file
and dispatches. What an ELF/PE envelope buys is that *other* tools — and, later,
WasmJit's own reader — find the chunks through a familiar section table. The OS loader
is not involved either way.

**It costs a machine type and a header.** An ELF dialect needs a deliberate
`e_machine` value, since the field names a CPU and a Wasm representation is not one, plus a
program-header story it does not need. A PE dialect needs the optional header and the
data directories that .NET already spends on the CLI header. Both are affordable, and
both are *later*: `MWAD7` keeps the first format an independent magic so the representation
model can be tested before the envelope is chosen.

### 9.4 What Java and .NET put in a managed artifact, and what is worth copying

The joke in the title is also a checklist. A managed assembly is not just “code in a
container”; it carries a small set of things every extension ecosystem reinvents:

| Managed-artifact feature | Worth copying? | Where it lands here |
|---|---|---|
| **assembly identity and version** | yes | the header's `tool id`/`tool version`, plus a `NAME` row; the *artifact's* version is a `MANI` field, because it is the producer's, not the format's |
| **a dependency manifest** | yes | `MANI`: the inputs and their hashes, so a host can refuse a set that was not packed together |
| **side-by-side versions** | yes | the source/representation hashes plus the tenant name; two versions of one module are simply two files |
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
| 4 | 2 | format major | a decoder refuses a major it does not know, **before** the body |
| 6 | 2 | format minor | forward-compatible additions only |
| 8 | 4 | flags | bit 0 `strict`, bit 1 `compact`, bit 2 `rewritten`; all other bits zero |
| 12 | 1 | kind | 0 = core module, 1 = component |
| 13 | 3 | reserved | zero |
| 16 | 4 | header size | `>= 80`, 8-byte aligned, `<=` file size |
| 20 | 4 | chunk count | bounded by `(header size - 80) / 32` and by the file size |
| 24 | 8 | file size | must equal the device length; a reader refuses a mismatch |
| 32 | 16 | representation hash | `Hash128` over the representation chunks, in ascending chunk-id order |
| 48 | 16 | source hash | `Hash128` of the `.wasm` the representation was packed from — **provenance only**, never used to reconstruct it |
| 64 | 4 | tool id | `0x0001` for `wasmjit-mwa` |
| 68 | 4 | tool version | major.minor.patch into three bytes plus one reserved |
| 72 | 4 | header CRC32C | over bytes 0–71 with this field zeroed |
| 76 | 4 | reserved | zero |
| 80 | … | chunk table | `chunk count` entries of 32 bytes each |

The three flags are claims the packer makes, not hints: bit 0 `strict` means the
packer decoded its own output and compared it field by field with the input's decode;
bit 1 `compact` means names and hints were deliberately dropped; bit 2 `rewritten`
means a layout rewrite was applied and a `RWRW` ledger must be present.

The two hashes are `Elv::Util::Hash128` and the per-header checksum is
`Elv::Util::Crc32C` — the tree's own checksums, reused rather than reinvented
(`extern/MhLib/docs/REUSE.md` §7.4). Neither is a
security primitive: they detect truncation and accidental corruption, not an
adversary, and §14 says so again.

### 10.2 Chunk table and chunk ids

Each table entry is 32 bytes: id (4), flags (4: bit 0 critical), offset (8), size (8),
CRC32C (4), reserved (4). Offsets are 8-byte aligned, chunks do not overlap, and the
table is sorted by offset so a decoder can walk it once.

| Id | Critical | Contents |
|---|---|---|
| `TYPE` | yes | the structural types: `Subtype`-shaped definitions (final, shared, supertypes, `descriptor`/`describes`, composite) plus the `rec` group ranges — everything `internModule` needs |
| `IMEX` | yes | imports and exports: `(module, field)`, kind, and a type reference into `TYPE` |
| `DEFN` | yes | defined functions (their type index), tables, memories, globals (with typed constant initialisers) and tags |
| `CODE` | yes | one record per defined function: its locals declaration and its instruction bytes, verbatim |
| `SEGM` | yes | element and data segments: mode, table or memory index, typed offset record, data bytes |
| `NAME` | no | names, branch and compilation hints, string literals — kept in `strict`, dropped in `compact` |
| `LAYT` | no | the layout record: one row per packed artifact (`heap_base`, `data_end`, `stack_base`, `stack_limit`, region offset and size) |
| `TENT` | no | the tenant declaration: a UTF-8 name and declared maxima, explicitly **not** enforced |
| `MANI` | no | the build manifest: tool arguments, input paths, per-input hashes — excluded from the representation hash |
| `RWRW` | no | the rewrite ledger: every typed constant record `MWA-5` changed, with its old and new value |

A component uses its own required group (`CTYP`, `CIMP`, `CDEF`, `CMOD`, …) under the
same rules; §10.6 defines the part of it the experiment branch implements, and
`MWA-7` owns the rest.

**Empty is not absent.** A module with no code still has a zero-length `CODE` chunk, so
a decoder never has to guess whether a missing critical chunk means “empty” or
“truncated”. An unknown id is skipped when its critical bit is clear and refused when
it is set — the whole forward-compatibility rule, and `MWAD5`.

### 10.3 Encoding rules — what “easily re-parseable” means

The representation is deliberately **not** a `.wasm` and deliberately **not** canonical.
Six rules make decoding a table walk rather than a LEB scan:

| Rule | Why |
|---|---|
| everything is written and read through `Elv::Io::DataStream<Elv::Util::Endian::Little>` | one vocabulary for the packer and the decoder, and the fixed-width choices below make `operator>>` a direct read |
| counts, indices and byte lengths are fixed-width `uint32` little-endian, **not** LEB | every table row has a known size and can be sought directly; no `while (byte & 0x80)` in the decoder |
| tables are 8-byte aligned and addressed by `(chunk, row)` or an index | no pointer arithmetic over a byte stream, no section-order rules |
| a chunk never contains a nested binary format | `CODE` holds instruction bytes for one body; it is not a module, a section or a custom section |
| constant expressions are a typed `(opcode, value)` record **when** they are a single `const`/`global.get`; an extended-const tree stays as a bounded opaque blob | the layout-relevant bases are field writes; an arbitrary expression is preserved exactly and is not rewritten |
| strings live in a per-chunk pool with `(offset, length)` rows | one bound check per string, not one per read |

The cost is size: fixed-width indices are larger than LEB. The format trades bytes for
a decoder that is a loop over arrays, and that trade is the whole point — `MWAD3`
records it as a deliberate deviation rather than an oversight.

### 10.4 The refusal order

The order is the design, because each step makes the next one cheaper to check:

1. **Envelope and magic.** A `\x7fELF` or `MZ` prefix means “find the section that
   carries the `\x7fMWA` header”; a bare `\x7fMWA` means the header is at offset 0. A
   file that is neither is not this container; the loader uses the `.wasm` path or
   refuses, and never both.
2. **Header size and file size.** Both are compared to the device length before a
   single offset is used ([`../SAFETY.md`](../SAFETY.md) §2.2).
3. **Format major.** An unknown major is refused here; an unknown minor is allowed.
4. **Flags and reserved fields.** Non-zero reserved bits are refused, so a future
   flag cannot be silently misinterpreted.
5. **Chunk table bounds, alignment and overlap.** Every `(offset, size)` must lie
   inside the file and must not intersect another chunk; the table itself must fit
   inside the header.
6. **Per-chunk CRC32C.** A chunk is verified before its contents are read.
7. **Chunk structure, before allocation.** Every count is checked against its chunk's
   own size (the `SAFETY.md` §2.2 rule), every string offset against its pool, every
   type reference against `TYPE`'s row count, every constant record against its
   opcode's shape. Nothing is allocated on an unchecked count.
8. **Decode and intern.** Types are interned through `TypeRegistry::internModule`;
   definitions, segments and bodies are built into the model. This is the first point
   at which a `Module` or a `Component` exists.
9. **Validate.** The same `validate()` a parse ends in — types, limits, indices,
   bodies, profiles.
10. **Metadata.** `LAYT` rows disjoint and inside the declared regions; `TENT` maxima
    non-zero and within the store budget; `RWRW` entries match the fields they claim.
11. **Execution.** Only after all of the above — this is `M5`, and it is why a hostile
    container never reaches the validator with anything but a plausible model.

### 10.5 The same model inside an ELF or PE envelope

If the substrate later changes, the *representation model does not*. An ELF dialect would
put the header in `SHT_NOTE`/section metadata and each chunk in a section
(`.mwa.types`, `.mwa.code`, `.mwa.layout`, …), keeping the same ids and the same refusal
order. A PE dialect would use the same sections under a `.mwa$` prefix, or a data directory
the way .NET uses the CLI header. Both are mechanical; neither changes §10.1–§10.4.
That is why `MWA10` is a **Low** gap and `MWAD7` is safe.

The reader's first step is therefore **envelope detection**, and it is one lookup
earlier than §10.4's first step, not a different contract: a `\x7fELF` or `MZ` prefix
says “the `\x7fMWA` header is in that section”, and a bare `\x7fMWA` says “at offset
zero”. From there the refusal order is identical.

The set of envelopes is deliberately open. An ELF section table, a PE section table, a
RIFF chunk list and a Java-style attribute table are four ways to answer one question —
*where is the `\x7fMWA` header?* — and the reader is free to know all four. None of
them changes a chunk id, a bound or the representation model, which is why “whatever dialect
it is written in” is a property of the envelope, not of the format.

### 10.6 The component chunk group, normatively

§10.2 promised a component group and deferred it to `MWA-7`. This subsection is
the part of it the experiment branch implements, in the ELF dialect of §10.5, and
it is written down **before** the next kind is added rather than after. A chunk's
id is the `kind` byte of its 16-byte chunk header (§11.7); the section id is what
the chunk carries, so a decoder never has to infer the kind from a name.

| Kind | Id | Section | Payload |
|---:|---|---|---|
| 0 | `CRAW` | any | the section body verbatim — the stage-1 representation, still used for every kind without a typed form |
| 1 | `CCIN` | 2 `core instance` | typed `CoreInstance` table |
| 2 | `CINS` | 5 `instance` | typed `ComponentInstance` table |
| 3 | `CALI` | 6 `alias` | typed `Alias` table |
| 4 | `CSTA` | 9 `start` | typed `Start` table |
| 12 | `CMOD` | 1 `core module` | the module's sections, each length-prefixed and bounded |
| 11 | `CREC` | 3 `core type` | typed `CoreTypeDef` table, when every definition is a recursive group carrying its AST |
| 9 | `CSUB` | 4 `nested component` | a nested container, decoded recursively |
| 10 | `CTYP` | 7 `type` | typed `ComponentTypeDef` table, when every definition is one the parser interned |
| 7 | `CCAN` | 8 `canon` | typed `Canon` table |
| 5 | `CIMP` | 10 `import` | typed `ImportDecl` table |
| 6 | `CEXP` | 11 `export` | typed `ComponentExport` table |
| 8 | `CVAL` | 12 `value` | typed `ValueDecl` table |

**`Custom` stays raw, and that is the answer, not an omission.** A custom section is
`id 0` plus a name and an opaque payload; the payload has no schema the container
could type, and the name is the only structured part of it. The parser already keeps
the body — `ComponentSection::data` exists for exactly this reason — so the bytes
round-trip losslessly through `CRAW` today. Typing the wrapper would buy a queryable
name and cost a second spelling of a section the engine treats as opaque; the place
it earns its keep is `MWA-3`'s `strict`/`compact` modes, where metadata is *kept or
dropped by kind* (`NAME` in §10.2), and that decision belongs to the milestone that
owns metadata retention rather than to this codec.

**The typed envelope.** Every typed payload is the same four parts:

| Part | Width | Meaning |
|---|---|---|
| `recordCount` | u32 | rows that follow; at most the row block's byte length, because a row is at least one byte |
| `poolSize` | u32 | bytes of string pool that follow |
| pool | `poolSize` | UTF-8 bytes, no separators, no NULs |
| rows | rest | `recordCount` fixed-shape rows |

A string field is an `(offset, length)` pair of u32s into the pool, so one read
bounds one string. Nothing is LEB-encoded: every index, count and offset is a
fixed-width little-endian u32, which is the trade §10.3 records.

**Rows.** `SortIdx` is `u8 sort`, then `u8 coreSort`/`u32 coreIndex` only when
`sort == core`, then `u32 index`. `CoreSortIdx` is `u8 sort`, `u32 index`.
`NameAttributes` is `u8 tag`, string name, `u32 count`, then `u8 kind` + string
per attribute.

| Chunk | Row |
|---|---|
`ExternType` is `u8 kind` (0 core-module, 1 func, 2 value, 3 type, 4 component, 5
instance), then a `u32 typeIndex` — except value, which carries a `ValueBound`, and
type, which carries a `TypeBound`. `ValueBound` is `u8 kind` (0 eq, 1 type), a
`u32 valueIndex` when eq, else a `ComponentValueType`: `u8 kind` (0 type-index, 1
primitive, 2 canonical id) and then a `u32 index` or a `u8` primitive code.
`TypeBound` is `u8 kind` (0 eq, 1 sub-resource) and a `u32 typeIndex`. The enum
bytes are range-checked on read, so an out-of-range tag is a named refusal rather
than a silent cast.

| `CCIN` | `u8 kind`; if instantiate: `u32 moduleIndex`, `u32 argCount`, then `string name`, `u32 instanceIndex` per argument; if inline exports: `u32 count`, then `string name`, `CoreSortIdx` |
| `CINS` | `u8 kind`; if instantiate: `u32 componentIndex`, `u32 argCount`, then `string name`, `SortIdx`; if inline exports: `u32 count`, then `NameAttributes`, `SortIdx` |
| `CALI` | `SortIdx`, `u8 kind`; export/core-export: `u32 instanceIndex`, `string name`; outer: `u32 outerCount`, `u32 index` |
| `CSTA` | `u32 funcIndex`, `u32 argCount`, `u32 arg` per argument, `u32 resultCount` |
| `CIMP` | `NameAttributes`, `ExternType` |
| `CEXP` | `NameAttributes`, `SortIdx`, `u8 hasType`, then `ExternType` when it is 1 |
| `CCAN` | `u8 kind`, seven `u32` indices (`coreFunc`, `func`, `type`, `coreType`, `table`, `memory`, `context`), the context `ValueType` (`u8 opcode`, `i32 heap`, `u8 exact`, `u8 shared`), `u32 optCount` with a `u8 kind` + `u32 index` per option, `u32 resultCount` with a `ComponentValueType` per result, then two optional `u8` flags (`async`, `shared`, each `u8 present` + `u8 value`) |
| `CVAL` | `ComponentValueType`, `u32 length`, then `length` bytes of encoded initialiser, kept verbatim |
| `CTYP` | one row per definition, in section order: `u16 kind`, `u16 flags`, `u8 primitive`, `u32 length`, `u32 nameCount` with an `(offset, length)` pair per name, `u32 childCount` with `u8 slot` (`0` absent, `1` primitive, `2` local index) + `u8 primitive` + `u32 index` per child, `u32 paramCount`, then the resource payload (`u8 opcode`, `i32 heap`, `u8 exact`, `u8 shared`, `u8 hasDestructor`, `u32 destructor`, `u8 abstract`) |
| `CREC` | one row per definition, in section order: `u8 kind`, `u8 isRecGroup`, `u32 memberCount`, then per member `u8 isFinal`, `u8 isShared`, `u32 supertypeCount` + `u32` per supertype, `u8 hasDescriptor` + `u32`, `u8 hasDescribes` + `u32`, `u8 compositeTag` (`0` func, `1` struct, `2` array, `3` cont) and its payload — func: two `u32` counts with a storage type each (`u8 packed`, `u8 opcode`, `i32 heap`, `u8 exact`, `u8 shared`); struct: `u32 count` with a storage type + `u8 mutable` each; array: one field; cont: one `u32` function type index |
| `CMOD` | no row schema: the payload is the module's sections in file order, `u8 id`, `u32 size`, then `size` bytes. The preamble is implied rather than stored, and a decoder rebuilds the byte stream (`\0asm`, version, then each `id` + LEB128 size + body) and hands it to the engine's own module parser, so the container cannot invent a module the parser would refuse. Promoting these section records to real chunks of a module container (`TYPE`/`IMEX`/`DEFN`/`CODE`/`SEGM`, §10.2) is the next step and needs no change to this row's meaning |
| `CSUB` | no row schema: the payload **is** a whole container. The writer encodes the nested component recursively with the section payload as its artifact bytes (a nested component was parsed from that payload, so its own section offsets are payload-relative), and the reader builds a container over the payload and decodes it at depth + 1 |

**What the typed form adds to §10.4's refusal order,** between the per-chunk
checksum and the decode:

1. `poolSize` must fit inside the chunk, and `recordCount` must not exceed the
   row block's byte length — both before a single row is read.
2. Every string's `(offset, length)` must lie inside the pool.
3. Every inner count (arguments, exports, attributes) is bounded the same way,
   so a truncated chunk cannot make a reader spin.
4. A row table that does not end exactly at the chunk's end is refused: the
   count is the schema, and trailing bytes mean the count lied.
5. A kind byte, a sort byte or a section id outside its enum is refused by name.

**Two kinds are implemented but unproven.** No corpus fixture has a `start` or a
`value` section, so `CSTA` and `CVAL` share their refusal paths and their envelope
with the exercised kinds but have never carried a corpus record end to end. The
tests say so (`[managed-container]` asserts the rule for them if a fixture ever
gains one); the note says so here rather than letting a green suite imply more
than it measured.

**One section per kind, on the encode side.** A typed chunk carries no per-section
count, so the writer types a section only when the component holds exactly one of
its kind; a second section of the same kind stays `CRAW`. That is a property of
the *writer*, not of the format — a chunk could carry its own record count per
section — and it is what a decoder may rely on today without the format
changing later.

**What the typed form is not.** It is not the whole representation: seven of the
thirteen component section kinds are still `CRAW`, and a container mixes the two
freely. It is also not yet *editable* in the sense `MWA-5` needs — a layout record
edits a `DEFN`/`SEGM` row of a **module**, which stays stage 1 until modules get
their typed tables.

## 11. Appendix C: the re-encoding — what it is, what it loses, how it is proved

The prompt that produced this note was literal: *serialise every field of
`WASM::Artifact` / `WASM::Module` / `WASM::Component` through `Elv::Io::DataStream`
and unserialise it, with round-trip tests.* That is essentially the design, with three
corrections: `TypeId`s become structural types, parser-only state is not serialised,
and the encoding is chosen for **decoding**, not for fidelity to the C++ structs. The
result is not a wrapper around a `.wasm` — it is a second, non-canonical binary form
of the same model.

### 11.1 The shape: a decoded-field re-encoding, and the two shapes it is not

| # | Shape | What it is | Verdict |
|---|---|---|---|
| **W1** | **Wrapper around a canonical `.wasm`** | the input bytes verbatim plus metadata chunks | **rejected**: it keeps the LEB-and-section scan the format exists to avoid, and M2 forbids embedding a canonical module at all |
| **W2** | **Canonical re-encode to a fresh `.wasm`** | decode the model, emit a new module binary | **rejected**: it needs a full Wasm encoder (sections, LEBs, ordering), and the output is the same binary class as the input |
| **W3** | **Decoded-field re-encoding** | the model's portable fields in tables designed for direct access (§10.3), with instruction bytes and data payloads copied verbatim | **the design** (`MWAD3`) |

W3 is the naive field dump done properly: every field that is portable travels as a
typed record; every field that is not is replaced by structure or re-derived; and the
schema is shaped so that a decoder reads arrays, not a byte stream. It still ends in
`internModule` and `validate()`, so it cannot produce a `Module` that a `.wasm` could
not have produced.

### 11.2 The non-portable things, and their answers

| Field group | Why it cannot travel as-is | Answer |
|---|---|---|
| `Module::typeIds`, `typeGroups` | a `TypeId` is a handle into a live `Store`; the parsed `Subtype`s are discarded after interning, and `typeGroups` keeps only `(first, count)` | carry `Subtype`-shaped definitions plus group ranges; the decoder calls `TypeRegistry::internModule` and gets fresh ids (§4.1). At pack time the definitions come from re-reading the input's type section or from an additive registry accessor. `canonicalType` can *describe* the structure, but turning canonical supertypes back into local indices is work, not a lookup |
| parser-only state, `Section::offset` | not part of the module's meaning, and offsets are a view over the input file | not stored; the chunk table replaces the section table, and neither is compared by `strict` |
| `Component::validated_`, `localTypeIds`, `indexSpaces_` | a **one-shot transition**, not a state: `validate()` may release the parser AST | not stored; `Component::validate()` runs on load, exactly as it does after a parse |
| name maps, hints, unknown custom payloads | optional, and a policy decision | `strict` keeps them as opaque chunks, `compact` drops them, and the header flags say which happened |

Nothing in that table is a blocker; each is a decision with a named owner. The first
row is the one that makes the “dump everything” idea fail, and the one that also
makes it fixable.

### 11.3 How “easier than a `.wasm`” is made true — and what it costs

| Property of the representation | The `.wasm` equivalent | What it buys |
|---|---|---|
| fixed-width table rows | LEB-encoded vectors and section bodies | a decoder seeks by index; no prefix scan, no bit-twiddling |
| counts and lengths known before allocation | counts interleaved with payload | one bounded check per table (the `SAFETY.md` §2.2 rule, made cheap) |
| no section-order rules, no size recomputation | sections in a fixed order, each with a LEB size | the decoder walks chunks; a packer edits one chunk |
| typed records for plain constants, bounded blobs otherwise | `i32.const`/`end` byte sequences | layout edits are field writes where the base is plain |
| chunk skipping | one continuous byte stream | partial decode: read `TYPE`/`IMEX`/`DEFN` and skip `CODE` |

The costs are real and stated: **size** (fixed-width indices are larger than LEB, so
the representation is bigger than the `.wasm` it came from), **a second schema to
version** (the container version is not the Wasm version; `MWA-1` owns it), and **no
interoperability** (no `wasm-tools`, no JS engine; the `.wasm` remains the interchange
format and this is a build artefact).

The distinction that keeps this honest: **the decoder is not a second Wasm decoder.**
It reads a different schema into the same model and knows nothing about opcodes, LEBs
or section order. The `.wasm` parser remains the only reader of `.wasm`, and neither
learns the other.

### 11.4 Equivalence: what `strict` compares

| Field group | Compared how | Tolerated difference |
|---|---|---|
| types | structural: `Subtype` definitions and group boundaries | `TypeId` values |
| imports and exports | names, kinds, type structure, order | none — order is index-space semantic |
| globals, segments | mode, target index, and the constant record — the typed value when there is one, the blob otherwise | none: a blob is copied, and the typed view is derived |
| function bodies | locals declaration and instruction bytes | none — they are copied verbatim |
| names, hints, custom payloads | exact | absent in `compact`, and the flag says so |
| section offsets and order | **not compared** | not part of the model |
| component definitions and index spaces | structural | parser-AST shape |

The rule behind the table: a difference is tolerated only when the two models are
interchangeable to every consumer — the engine, a backend and the host. `strict`
encodes that as field equality on every field a consumer can read, which is what
`MWA3` means by an equivalence rule rather than a normalisation rule.

### 11.5 What is lost, and why that is acceptable

- **Byte-identity.** Never promised; there is no canonical byte form to compare to.
- **The original section framing.** Section order, sizes and the exact LEB spellings are
  not part of the model; the representation stores definitions in its own tables.
- **Custom-section order and placement.** Kept as opaque chunks in `strict`, dropped
  in `compact`.
- **The component parser AST.** Re-derived by `validate()`.
- **A canonical `.wasm` output.** Optional and explicitly not a goal (M6).

The contract is “decodes to an equivalent `Module` or `Component`”, not “is the same
file”. That is precisely what the `strict` flag attests, and the only claim the note
makes.

### 11.6 What the decoder must not become

- **Not a trusting reader.** `validate()` always runs; `strict`'s pack-time proof is
  not a load-time shortcut.
- **Not an instruction decoder.** Function bodies are opaque bytes to it.
- **Not `Artifact::parse`.** Two formats, one model, two entry points; neither guesses
  the other, and a `.wasm` is never mistaken for a container or vice versa.
- **Not a replacement for legacy-EH desugaring.** The loader pass stays for `.wasm`;
  the packer may pre-apply it, but the two must agree or the pass stays.


### 11.7 The experiment branch: component-first, ELF-first

This branch inverts §7's order on purpose, because the two things that order was
protecting — a decodable schema and a cheap envelope — are exactly what an
experiment should find out cheaply. Three decisions differ from §7:

| §7 says | The branch does | Why |
|---|---|---|
| `MWA-1`/`MWA-2`: own magic first, core modules first, ELF later (`MWAD7`) | an ELF64 dialect first, and components first | the envelope is what the tooling story rests on (`readelf` reads it on day one), and a component is the harder artifact: a slice that works there works for a module |
| §3: "no component-first scope" | `Component` is the first and only artifact the container carries | components embed their core modules as section payloads, so one path covers more of the model per line of code |
| §10.2's chunk ids (`TYPE`, `IMEX`, `DEFN`, …) | one chunk per **component section**, named `.wj.chunk.N`, carrying a typed table for the four record-only kinds (`CCIN`, `CINS`, `CALI`, `CSTA` — §10.6) and the section body for the other nine | stage 1 of W3 (§11.1) landed the envelope, the provenance and the refusal order; stage 2 replaces payloads section kind by section kind, starting where the schema is only indices and names |

The slice that exists on the branch (`WasmBase/WasmManagedContainer.{hpp,cpp}`, one
class **A** engine-side reader plus the writer beside it):

| Piece | Value |
|---|---|
| identification | `\x7fELF`, `ELFCLASS64`, `ELFDATA2LSB`, `EV_CURRENT`, `e_type = ET_REL` (a processing input, not a loadable image), `e_machine = EM_NONE` (there is no allocated `EM_*` for WebAssembly, and the payload is not native code), no program header table |
| table of contents | the ELF **section table**, which is §10.2's chunk table under another name: `.shstrtab`, `.note.wasmjit`, then `.wj.chunk.NN` per chunk, 8-byte aligned, non-overlapping, bounded |
| provenance | a single `SHT_NOTE` named `WASMJIT`: format version, artifact kind, flags, `Hash128` of the input bytes, `Hash128` of the representation, chunk count (M4) |
| chunk framing | a 16-byte fixed header inside each section: kind, reserved, `Crc32C` of the payload, payload length — so a chunk is verified before it is read (M1, §10.4 step 6) |
| refusal order | §10.4, with the ELF steps replacing the magic step: header → sizes → version → reserved → table bounds/overlap → per-chunk CRC → per-chunk structure → decode → validate |
| round trip | `Artifact::parse` → encode → decode → `validate()`; the encode is byte-deterministic, and a decoded component re-encodes without its source artifact to the same chunk payloads (the source hash differs, because there is no source to hash) |

The writer lives beside the reader in `WasmBase` on this branch, because the
round-trip proof is a test and the test links the engine; moving it to `Tools/`
is `MWA-3` and changes no chunk id, no bound and no refusal step.

The envelope was checked against a reader that is not ours: `readelf -h` prints
`ELF64`, `REL`, `Machine: None` and `Start of section headers: 312`; `readelf -S`
lists `.shstrtab`, `.note.wasmjit` and `.wj.chunk.0…N`; `readelf -n` prints the
note under owner `WASMJIT` with a 48-byte descriptor. That is the tooling half of
§9.3, measured rather than assumed. The suite's `[managed-container]` tag pins the
round trip, the determinism, the re-encode without the source artifact and five
refusals.

What it is **not** yet, stated so the stage boundary is visible: twelve of the
thirteen component section kinds are carried (§10.6 — `CCIN`, `CINS`, `CALI`,
`CSTA`, `CMOD`, `CREC`, `CTYP`, `CCAN`, `CIMP`, `CEXP`, `CVAL` typed, `CSUB`
recursive), and the last one is `Custom`, which stays raw by design; for the
module-side kinds
those the canonical LEB encoding is inside — W1's weakness, moved from the file to
the section. The remaining order is fixed by the dependency, not by taste:
`CTYP` is next, and measuring it changed the plan twice. First: a type section
is **syntax**, not canonical records — its children are *local type indices*, the
numbering the type index space uses, and a canonical graph numbers children the
canonical way. Second: `id` is set by the **parser**, and only for three of the
five kinds. `DefinedValue`, `Func` and `Resource` are interned as they are read
(`WasmComponentParser.inc` lines 610/644/650) and their records keep
`ComponentValueType{TypeIndex}` children, so a *pre-validation* component still
carries its type syntax; `Component` and `Instance` keep inline declaration lists
instead, which `releaseParserAst()` clears.

So `CTYP` needs the accessor in a **syntax mode** — the same records, but with a
`LocalIndex` child slot instead of a refusal — plus a rebuild that routes through
the parser's non-interning adders (`addComponentList` already creates without
interning when a child is a local index, which is how the parser gets the same
behaviour today). The closed mode stays as it is: a packer that wants identity
must not silently reinterpret a local index. `CREC` needed no engine work at all: `Subtype` names
supertypes and a continuation's function type by *local index*, so the core type
section is syntax too and its AST is already portable. `CMOD` is now carried as well, as the
module's own sections rather than as an opaque blob; promoting those to real chunks
of a module container (`TYPE`/`IMEX`/`DEFN`/`CODE`/`SEGM`) is the next step, and it
needs no change to what the chunk means,
whose parser scratch `releaseParserAst()` clears and which therefore need the
registry path of `MWA4`, and `CSUB` last.
The typed tables are also not yet *editable* in the sense `MWA-5` needs: a layout
record edits a module's `DEFN`/`SEGM` row, which stays stage 1. §15's evidence log
records the slice as such rather than as a shipped format.

### 11.8 The registry accessor, as built

`MWA4` asked for one thing: *give me the portable definition behind a `TypeId`*.
`TypeStore::portableComponentGraph` is that accessor for the component domain, and
`TypeStore::internComponentGraph` is its inverse, so the property is testable at
the registry rather than at the container:

| Decision | Why |
|---|---|
| A `TypeId` becomes an index into the graph it travels in | the graph is dependency-ordered, every child before its parent, which is the order a type section declares them in |
| A `StringId` becomes the text | interning a name into another store must be a decision the caller makes, not a side effect of copying |
| A primitive stays inline, never a record | a field typed `u32` is stored as a primitive; interning it as a record would change the record's intern key and therefore its identity |
| A resource is carried but rebuilds nominally | two resources with the same representation are different resources (TM-9), so the root's identity cannot survive a graph that contains one — the test says so instead of pretending otherwise |
| A parser-local index is refused, not guessed | the same `u32` slot holds a local index before validation and a `TypeId` after; the accessor resolves only what it can prove |

**The end-to-end oracle.** `[typegraph]` also packs every accepted corpus case and
decodes it into a fresh store, which re-validates it: **140 packed, 140 unpacked
and re-validated**, and it is the test that found what the fixtures could not.

  * An `own`/`borrow` slot holds a component-local index in a parser record and a
    `TypeId` in a canonical one. Reading it as a `TypeId` in syntax mode produced a
    record *of the wrong kind* downstream (`std::get: wrong index for variant`),
    which is the failure mode a "resolve if it looks plausible" rule earns. The
    mode now decides, because the mode is what the caller knows.
  * A nested component was validated on its own during decode, so a component with
    an outer alias failed with *outer alias count exceeds the enclosing scope
    chain*. Validation belongs to the tree: only the root validates.

Evidence: `[typegraph]` covers four focused cases (field names, dependency order,
sharing, the parameter/result split), one refusal (a core type is not a component
type), a seven-fixture sweep, and a sweep over the component corpus. The corpus
run measures **140 components, 209 closed types: 158 rebuild to their own
identity, 51 carry a resource and rebuild structurally** (same kind, same graph
size, fresh nominal identity), with no open types and no component the validator
did not accept.

Two things the corpus found that the fixtures could not:

  * a name slot can hold a `StringId` that was never interned — it names nothing.
    `describePortable` reads such a slot as the empty string, because interning
    `""` back returns the same id rather than inventing one; the first corpus run
    failed with `type store: string id out of range` on
    `shared-everything-dynamic-linking_002`, which is exactly the case a
    fixture-only test would have shipped broken.
  * nominal records are 24% of the corpus's closed types, so "rebuild to the same
    `TypeId`" was never going to be the only oracle. The nominal branch asserts
    the stronger property that survives: rebuild, then graph the result again and
    compare the shapes.

**Both modes now exist.** `PortableMode::Syntax` carries a child slot as a
`LocalIndex` — the numbering a type section uses — and `internComponentGraph`
routes such a child through `ComponentValueType{TypeIndex}`, which the adders
deliberately do not intern (the same path the parser takes, so a parser-built and
a codec-built record agree). `PortableMode::Closed` still refuses a local index,
and that refusal is the contract: a packer wanting identity must not silently
reinterpret one. `[typegraph]` proves the syntax path on pre-validation
components — a definition graphs, rebuilds and re-graphs to the same shapes, with
local indices preserved — which is what `CTYP` will encode.

**Why two modes and not one relaxed rule.** The accessor resolves a `TypeId` into *identity-bearing*
records, and that is what it must do for a packer that wants to carry a closed
type. A type *section*, by contrast, is syntax: its children are local indices
(`ComponentValueType::Kind::TypeIndex`), which the closed mode refuses by design.
Both are needed and they must not be confused, which is why the mode is an
explicit parameter rather than a relaxed refusal.

The core domain (`CREC`) still needs its own half — `CanonStorageType`,
`CanonFieldType` and concrete `CanonHeapType`s are `TypeId`-bearing in the same
way — and that half is what turns `CTYP`/`CREC` from "waiting on `MWA4`" into
"waiting on a codec".

### 11.9 The tool, as built (`MWA-3`)

`Tools/Managed/` builds `wasmjit-managed`, three verbs and no state. It owns no
format knowledge the library does not have: every refusal it prints is one the
container reader raises, so the tool cannot disagree with the engine.

| Verb | What it does |
|---|---|
| `pack <in.wasm> <out.mwa>` | parses the artifact, encodes it, writes the container |
| `inspect <in.mwa>` | prints the note (format, kind, both hashes, chunk count) and the chunk table with each chunk's id and payload size |
| `verify <in.mwa>` | decodes the container and lets the engine validate the result |

A smoke run on `component_export_surface.wasm` (186 bytes in, 1520 bytes out):

```
format               0.1.0
kind                 component
chunks               9

idx  kind   section               bytes
0    CRAW   7                         2
1    CMOD   1                        60
2    CCIN   2                        17
3    CALI   6                        32
4    CRAW   7                         5
...
ok: 9 chunks, 9 sections, 2 type definitions
```

That table is the whole point of the dialect in one screen: the chunk ids say
which sections are typed and which are still raw, and `CRAW 7` twice shows the
two-section fallback rule doing its job on a real file.

**The tool measured the notes.** Packing the whole corpus and reading each chunk
table back gives the distribution the note had been assuming:

| Type section | Components |
|---|---:|
| present and fully typed (`CTYP`) | 37 |
| present but fell back (`CRAW 7`) | **22** |
| no type section at all | 81 |

So a type section falls back **37% of the time it exists** (22 of 59), because of
the two AST-bearing kinds. That is not a corner case, and it reorders what comes
next: the declaration grammar (`Component`/`Instance` declarations) is the largest
remaining *functional* gap.

**The first attempt at that grammar was reverted, and the reason is recorded here so
the next one does not repeat it.** The writers and readers for all five
`ComponentDecl` kinds (and the four `InstanceDecl` kinds) were implemented —
recursive, depth-bounded at `kTypeDeclarationNesting`, reusing the `CALI` alias
record and the `CCAN` value-type record — and the section predicate was rewritten to
accept every definition whose AST is still present. The corpus then reported **22 →
32** fallbacks instead of the expected 0: ten components that the old conservative
predicate accepted are now refused, and the encode path never runs for them.

So the grammar was not shipped. What the next attempt needs is not more code but one
measurement: a probe that prints `definition.kind`, `definition.declarations.index()`
and `definition.id` for each definition the predicate refuses, run over
`annotated-names_031.wasm` (53 bytes, one 43-byte type section, one `component` type
with two declarations) — a file the predicate must accept and does not.

The 8× size ratio is also the honest cost: a 186-byte component is all envelope.
The dialect is designed for artifacts where the payload dominates, and the note's
`MWAD` rows already price the alternative substrates.

`verify` refuses a core module container with a named message, because a module
container's chunk ids (`TYPE`/`IMEX`/`DEFN`/`CODE`/`SEGM`) are the next step and
`CMOD`'s section records are not those chunks yet.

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

A rebind edits a short, closed list of things. In the input they are constant expressions
the parser keeps as bytes; in the representation they are typed records (§10.3), so the
edit is a field write:

| What | In the input | In the representation |
|---|---|---|
| the three base globals | `Global::initOpcode` (`i32.const N; end`) | a `DEFN` row: typed `(opcode, value)` if it is a plain `const`, a raw blob otherwise |
| active data segment offsets | `DataSegment::offsetExpr` | a `SEGM` row, same rule |
| the stack bounds globals | the same global list | the same `DEFN` table |
| element segment offsets | `ElementSegment::initExprs` / `TableType::initExpr` | a `SEGM` row, same rule |

The **rewrite ledger** (`RWRW`) records every one of them, with the old and new value,
so `strict` can prove that nothing else moved. This is the concrete advantage of a
decoded representation over a wrapped `.wasm`: a rewrite changes one fixed-width row and
recomputes one chunk hash — there is no section size to recompute and no LEB to re-emit.
A wrapper would need a **section re-framer** for the same edit; the representation needs
a store.

The narrowing is stated, not hidden: if a base is an **extended-const tree** — an
`i32.add` of two constants, say — rewrite mode refuses it instead of editing bytes it
does not model. The expression is preserved verbatim, so nothing is lost; the layout
just cannot be imposed on that module, and the ledger says why.

**What re-validation does and does not catch.** A rewritten representation goes back
through the decoder and the validator, which catches a malformed record, an
out-of-range index and a type error. It does **not** catch a program that baked an
address into *data* rather than into a global — a static initialiser holding
`__heap_base`, a hand-written offset table, a language runtime that recorded a pointer
in a data segment. The packer cannot see that either, so rewrite mode is opt-in per
artifact and the ledger says what changed, not what it proved. That is `MWA-5`'s
honest boundary, and the reason annotate mode (`MWA-4`) is the safer default.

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
`pack` writes a container in one of the three modes below; `verify` runs §10.4's
refusal order plus the overlay checks; `inspect` never validates, it only prints.

### 13.2 The three modes

| Mode | Representation | Who applies the layout | Engine work |
|---|---|---|---|
| **annotate** | untouched | the host, through [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §14's initializer contract | none |
| **rewrite** | edited by `MWA-5`, ledger attached | nobody: the representation was built to its region | none |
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
// The engine entry point (MWA-6): recognise, verify, construct the existing artifact.
auto loaded = runtime.loadContainer("script.mwa");
WASM::Module& module = loaded.module();       // the same type a .wasm yields
auto& instance = runtime.instantiate(module, resolver);
// annotate mode only: the engine exposes the layout record; the host negotiates it.
loaded.negotiateLayout(instance);             // calls the §14 `init` export
```

`loadContainer` is the additive engine surface `MWA-6` adds; it returns the artifact
plus the overlay it carried. `negotiateLayout` is ordinary guest-code calling with a
layout record, exactly as §14 describes. A host that never calls `loadContainer` is
unaffected, and `ArtifactKind` is still the two values it always was.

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
- **No automatic third kind.** The container is read by an explicit engine entry
  point; `ArtifactKind` keeps two enumerators, and a plain `.wasm` is never mistaken
  for a container.
- **No guaranteed faster load.** The chunked representation may let a decoder skip
  chunks it does not need, but validation cannot be skipped and no measurement exists
  (§11.3/§11.4). A validated-module cache is a different design with a different trust
  model.
- **No canonical `.wasm` inside, and no byte-identity.** The contract is model
  equivalence (§11.4/§11.5); a container is not a `.wasm` and does not become one.
- **No dependency resolution at load.** The manifest names inputs; resolving them is a
  loader policy and remains §2.4's aspiration, not this milestone's work.
- **No toolchain contract for the base globals.** Recognising `__heap_base` in a
  module is a per-toolchain heuristic (§12.1), and the language matrix in
  [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) §10 is the evidence that the
  toolchains do not agree on one.
- **No rewrite of an arbitrary constant expression.** Only a plain `const`/`global.get`
  is field-editable; an extended-const tree is preserved verbatim and rewrite mode
  refuses it (§12.2).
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

- No container was produced, encoded, decoded or fuzzed.
- No CLI, reader, writer or rewriter exists — `MWA-1`…`MWA-8` are a plan.
- No ELF or PE prototype was built; §9 is a reading of those formats' contracts, not
  a measurement of a toolchain.
- No decode-time or load-time comparison was made, because there is no decoder to
  measure against.
- No hostile file was tested; §10.4 is the checklist a hostile-input corpus would be
  built from, and `MWA-3` is where it lands.
- The suite run above proves the tree still parses and executes what it parsed
  before the dependency bump. It proves **nothing** about a format that does not
  exist, and it is quoted here only as the baseline the note must not disturb.

### 15.1 The experiment branch's first slice (2026-12-02, `experiment/managed-webassembly-elf`)

The log above is the study's baseline and is kept as such. This entry records what
the branch added, so the two are not confused:

| Command | Result |
|---|---|
| `env MAKE=/usr/bin/make /usr/bin/make -j16` (regenerated `WasmBase` and `Test` Makefiles first) | exit 0, no compiler errors |
| `./Test/WasmJit '[managed-container]'` | **294 assertions in 9 cases, all passed** (stage 1 was 94 in 6; stage 2 adds the typed-kind and typed-round-trip cases) |
| `./Test/WasmJit '[typegraph]'` | **779 assertions in 9 cases, all passed** (§11.8: four focused cases, one refusal, the seven-fixture sweep and the corpus sweep) |
| `./Test/WasmJit` | **24,484 assertions in 921 cases, all passed** (the baseline above was 23,881 in 903; the delta is this slice plus the corpus's own growth) |
| `doxygen Doxyfile` | exit 0, **no warnings** |
| `readelf -h/-S/-n` on a produced container | a real ELF64 with five sections and a `WASMJIT` note |

What this does **not** claim: no CLI (`MWA-3`), no layout chunk (`MWA-4`), no
rewrite (`MWA-5`), no engine entry point (`MWA-6`), no core-module container, and
no fuzzing beyond the five named refusals. The chunk payload is still the section
body, so §11.1's W1 objection stands until the typed tables land.

## 16. References

- [`SHARING_LINEAR_MEMORY.md`](SHARING_LINEAR_MEMORY.md) — §2.5 (the preferred
  end-state), §8.2 (the disjointness assertion), §10 (the toolchain matrix), §12 (the
  linker question and the 80% the engine already does), §13 (front-end allocator
  injection) and §14 (the initializer contract this note composes with).
- [`RELOCATABLE_WASM.md`](RELOCATABLE_WASM.md) — the experiment that measured
  §9.2's competitor (`RWO1`–`RWO7`), and the reason the packer's niche is stated
  against evidence rather than an argument.
- [`MEMORY_PROVIDER.md`](MEMORY_PROVIDER.md) — `MP-4` and `MPD4`: why a per-tenant
  byte quota is not a security boundary.
- [`LEGACY_EXCEPTIONS.md`](LEGACY_EXCEPTIONS.md) — the front-end pass that proves a
  rewrite can live beside the decoder.
- [`COMPONENT_MODEL.md`](COMPONENT_MODEL.md) and
  [`SYNTHETIC_OBJECTS.md`](SYNTHETIC_OBJECTS.md) — the managed-extension direction and
  the object-model half this note deliberately does not own.
- [`../SAFETY.md`](../SAFETY.md) §2.1/§2.2/§2.2.1 — artifact detection, input-derived
  bounds, and the tooling-parser precedent §10.4 extends.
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
  `WasmBase/WasmComponent.hpp`, `WasmBase/WasmRuntime.hpp` — the model, its fields and
  the decoder seam.
- `WasmBase/WasmTypeRegistry.hpp` (`internModule`, `canonicalType`),
  `WasmBase/WasmTypeStore.hpp` (`CoreTypeView`), `WasmBase/WasmModule.cpp` and
  `WasmBase/WasmTypeRegistry.cpp` — type interning and the private identity serialiser.
- [WebAssembly core specification, binary format](https://webassembly.github.io/spec/core/binary/index.html)
  — the canonical binary whose model every container must decode to.
- [WebAssembly tool conventions, `Linking.md`](https://github.com/WebAssembly/tool-conventions/blob/main/Linking.md)
  — the in-spec relocatable-object competitor of §9.2.
- [Component Model explainer](https://github.com/WebAssembly/component-model/blob/main/design/mvp/Explainer.md)
  — the specified boundary a component representation would decode to.
- [System V ABI, ELF gABI](https://refspecs.linuxfoundation.org/elf/gabi4+/contents.html)
  — the section/segment model §9.1 borrows and §9.3 refuses to depend on.
- [Executable and Linkable Format](https://en.wikipedia.org/wiki/Executable_and_Linkable_Format)
  — the overview of the convention this note's container dialect is written in
  (§10.5), and the ELF64 header/section-table vocabulary `WasmManagedContainer.hpp`
  encodes.
- [PE/COFF specification](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)
  and [ECMA-335](https://ecma-international.org/publications-and-standards/standards/ecma-335/)
  — the managed-assembly precedent the name comes from.
- [RIFF](https://learn.microsoft.com/en-us/windows/win32/xaudio2/resource-interchange-file-format--riff-)
  — the chunk model §10.2 reduces to.
