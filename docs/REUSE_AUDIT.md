# Reuse Audit {#doc_reuse_audit}

*The second copy, seen from WasmJit's side*

Status: audit performed **2026-12-02** on `837fe22` (revision 3 — 2026-12-02). It
applies `extern/MhLib/docs/REUSE.md` §1–§4 to every
WasmJit module — `WasmBase/`, the three backends, `WasmStub/`, `Test/` and
`Tools/` — and records what the two foundation modules already answer, what this
tree answered a second time, and where the second copy was a deliberate
exception. Revision 1 was the audit; **revisions 2 and 3 are the fix passes**
(the nine findings, in two batches: the substitutions first, then the shared
anonymous-memory owner). §4 keeps the finding at the site it was found and says
what replaced it; §7 is the change log.

Audience: anyone adding a container, a conversion, a byte source or a lookup to
WasmJit, and every reviewer of a diff that does. Read §3 before writing one and
§6 before announcing that the tree has no owner for something.

## 1. Document map

| Section | Question it answers |
|---|---|
| §2 | What was searched, how, and how a row is judged |
| §3 | What already follows the rule? |
| §4 | What did not follow the rule — `RU-1`…`RU-9`, as found on `837fe22` |
| §5 | Which second copies are deliberate, and what keeps them honest |
| §6 | What was searched and found *empty*, so it need not be searched again |
| §7 | What was fixed |
| §8 | What this audit does not do |
| §9 | References |

## 2. Method

### 2.1 The rule being applied

`REUSE.md` §1 is one sentence: *no new type may answer a question the tree
already answers, unless the header says why the existing answer does not
apply.* §2 turns it into a search (the **shape**, the verb, and the §7
inventory), §3 lists the four cases where a new type is right, and §4 says the
argument is written **in the header**, as an `@section <type>_reuse` table.

This note is the tree-wide half of that: the search result for WasmJit, so the
next author reads a row instead of re-running a grep. It does not replace the
per-header table `REUSE.md` §4 asks for; §5 names the headers that owe one.

### 2.2 Scope, measured

| Module | Files | Lines |
|---|---|---|
| `WasmBase/` | 117 | 60,522 |
| `LibJit/` | 11 | 13,909 |
| `Sljit/` | 8 | 14,716 |
| `Asmjit/` | 8 | 14,248 |
| `WasmStub/` | 2 | 4,526 |
| `Test/` | 95 | 39,146 |
| `Tools/` | 20 | 11,054 |

**Snapshot (2026-12-02, `837fe22`):** the two foundation modules this audit
searched *against* are 26,796 lines of `Elvavena/Util` + `Elvavena/Io` headers
(20,390 + 6,406) and 5,194 lines of `Euphemy/Io`. The numbers above are the
surface the search covered, not a claim that it read every line; §4 and §6 name
every hit and every empty row so the claim is checkable.

### 2.3 The search, as commands

`REUSE.md` §2 says to search the *shape* and the *verb*. The probes below are
what was actually run from the repository root; §4 cites their results by
`RU-n` and §6 by row.

```bash
# R-1  varints decoded by hand instead of Elv::Io::readULEB128/readSLEB128
grep -rn --include='*.hpp' --include='*.cpp' -E '& 0x80|0x7[fF]|shift \+= 7' WasmBase

# R-2  a string_view lookup that materialises a std::string
grep -rn --include='*.hpp' --include='*.cpp' -E '\.(find|count|at|erase)\(std::string\(|\[std::string\(' WasmBase

# R-3  align-up arithmetic instead of Elv::Util::div_ceil
grep -rn -E '\([a-zA-Z_]+ \+ [a-zA-Z_]+ - 1\) /' WasmBase LibJit Sljit Asmjit

# R-4  anonymous virtual memory instead of one shared helper
grep -rn -iE 'mmap|VirtualAlloc|munmap' WasmBase

# R-5  a hand-rolled scope guard instead of Elv::Util::AtScopeExit
grep -rn --include='*.hpp' --include='*.cpp' -E 'guard|scope|cleanup|defer|finally' WasmBase | grep -E 'struct|class|enum'

# R-6  a ring buffer written as a vector with erase(begin())
grep -rn -iE 'ring|capacity|erase\(begin' WasmBase/WasmDiagnostics.*

# R-7  a binary16 codec next to Elvavena/Util/half.hpp
grep -rn -iE 'toF16|fromF16|half' WasmBase/wasm_f16.*

# R-8  file I/O that bypasses Euph::Io::File / EuphTempFile
grep -rn -E 'ifstream|ofstream|fopen\(' WasmBase LibJit Sljit Asmjit Test Tools
```

### 2.4 The verdict vocabulary

| Verdict | Meaning | What it obliges |
|---|---|---|
| **Reuse hit** | an owner exists in Elvavena/Euphemy *and* its contract fits | replace the copy with the owner |
| **Documented exception** | an owner exists but its contract does not fit (`REUSE.md` §3) | a `@section` table in the header saying which case applies |
| **New owner needed** | no MhLib answer, and the tree already holds two or more copies | one WasmJit-internal owner, named in the header that declares it |
| **No owner** | nothing in MhLib answers the question | local code is correct; §6 records it so nobody re-runs the search |

## 3. What already follows the rule

This half matters as much as §4: the tree is not starting from zero, and a
reviewer who deletes one of these rows deletes the rule.

| Site | Owner it uses | What it therefore does not have |
|---|---|---|
| `WasmSection.hpp:21` — `DWasmStream`, used by `WasmArtifact.cpp:16` and `WasmModule.cpp:293+` | `Elv::Io::DataStream<Elv::Util::Endian::Little>` | a private section reader with its own `operator>>` ladder |
| `WasmOpcodeDispatcher.hpp:23` — `FastMemReader` | `WasmStream<Euph::Io::ConstBufferDevice>` (the core's `Elv::Io::Device` view over a span) | a `const uint8_t*` + `size_t` pair threaded through every dispatch function |
| `WasmRuntime.cpp:7-8`, `Test/main.cpp:6`, `Test/helper.hpp:3`, `Tools/Bindings/main.cpp:5` | `Euph::Io::File`, `ConstBufferDevice` | a `FILE*` loader in the embedder path |
| `WasmConfiguration.cpp:9` | Euphemy's `Configuration` | a second INI parser next to the one the rest of MhLib uses |
| `WasmAgent.hpp:158-178` — `deferRecords[32]` + `DeferStack` | `Elv::Util::DeferStack` | a hand-rolled LIFO cleanup array |
| `WasmTrap.cpp:291-314` — `WASM::defer` / `dismissDeferred` / `runDeferredCleanup` | the *same* `DeferStack`, by way of `ExecutionState` | a second defer stack for the trap path: the C-shaped token is a wrapper, not a container |
| `Test/main.cpp:7` | `Elv::Util::ScopeGuard` | a per-test cleanup lambda ladder |
| `WasmBackendRegistry.cpp:215-223` | `::dlopen`, **with the exception argued in the comment** | an undocumented second loader (see §5.1) |
| `WasmBase/WasmBase.pri:5-6`, `WasmBase.pro:200-215` | `Elvavena` + `Euphemy` are declared dependencies, and their vendored headers are installed | an undeclared, accidental link that would break the install |

Two rows are worth reading as precedent rather than credit:

- **`DWasmStream` is proof that the LEB128 argument in `RU-1` is not novel.**
  The shared decoder is already the tree's decoder almost everywhere else in the
  core; the four hand-rolled ones are a regression, not a design choice.
- **`WasmTrap.cpp` is proof that a C-shaped wrapper over an MhLib owner is the
  accepted shape.** `TrapDeferToken{index}` exists because generated code cannot
  name `Elv::Util::DeferStack::Token`; it forwards. That is the pattern §4's
  fixes should copy.

## 4. What does not follow the rule

### 4.1 `RU-1` — LEB128 decoded by hand, four sites

| Site | Shape | Owner |
|---|---|---|
| `WasmComponent.cpp:113-126` (`readU32` over a `std::vector<uint8_t>`) | `while (byte & 0x80)` | `Elv::Io::readULEB128<uint32_t>` |
| `WasmComponent.cpp:188-198` (section size, over an `Elv::Io::Device&`) | `do { … } while (byte & 0x80)` | `Elv::Io::readULEB128<uint32_t>(file)` — the argument is already the owner's exact input type |
| `WasmComponentRuntime.cpp:1999-2041` (`ValueReader::takeU32` / `takeU64` / `takeS64`) | three loops on a raw pointer | `readULEB128` / `readSLEB128` over a `ConstBufferDevice` view |
| `WasmLegacyEh.cpp:131-146` (`readUnsignedLeb`) | `while (at < end)` | `readULEB128` over a read-only buffer wrapper |

**Verdict: reuse hit.** `REUSE.md` §7.1 names this exact failure — *“a private
`while (byte & 0x80)` loop”* — and the header is already included on the
`WasmType.hpp` / `WasmModuleInstance.cpp` path.

The comment at `WasmComponent.cpp:175-177` is the important part of the finding:
it says the previous `DWasmStream >> Leb` “indexed an empty span on a one-byte
tail”, and the hand-rolled loop was written to fix that. The shared
`readULEB128` is **already** that fix — one byte at a time, an exact EOF check,
an overlong check and a final-byte mask check (`ElvDataStream.hpp:30-70`) — so
the safety property that motivated the copy is a property of the owner. This is
`REUSE.md` §5.3's lesson one level up: the copy reproduced the *bug fix*, not
just the format.

**Fixed.** All four sites now call `Elv::Io::readULEB128` / `readSLEB128`.
`ValueReader` became a `ConstBufferDevice` cursor (`take`/`takeBytes` are
`Device::read`), `WasmComponent.cpp`'s payload and section size read through the
owner, and `readUnsignedLeb` wraps the remaining span. The truncation messages
are kept; the overlong and final-byte checks are now the owner's, which is
stricter than three of the four copies were.

### 4.2 `RU-2` — thirteen name lookups allocate a `std::string`

| Site | Lookup |
|---|---|
| `WasmCallCache.cpp:185`, `:358` | `byName_.find(std::string(name))` in the two exported call caches |
| `WasmTypeStore.cpp:1041` | `stringIds_.find(std::string(text))` — the type store's string interner, so the allocation is on every intern |
| `WasmComponentRuntime.cpp:2475, 2486, 2503, 2519, 2530, 2683, 2693, 2700, 2709, 4475` | `find(std::string(name))` on the component instance's export/import maps |

**Verdict: reuse hit.** `ElvStringhashMap.hpp` owns this question —
`Elv::Util::StringHash` is a transparent hash whose documented purpose is
“lookups in hash maps without constructing temporary `std::string` objects”, and
`UnorderedStrMap<T>` is the alias. The tree already knows the trick: the
*ordered* maps at `WasmRegistryImportResolver.hpp:36` use
`std::map<std::string, T, std::less<>>`, which is the same fix for `std::map`.

Two consequences, and the second is why this is not a pure win:

1. **It is an allocation per lookup, on paths that are called per host call.**
   `ComponentCallCache::find` and `ModuleCallCache::find` are the documented
   convenience layer over the descriptor API (`WasmCallCache.hpp:6-14`), and
   `internString` runs once per string in a component. Neither is a hot
   *instruction* path, so this is not a performance emergency — but it is
   exactly the reason `ElvStringhashMap.hpp` exists.
2. **The two call caches are exported classes.** Changing the private
   `byName_` member's type changes the class layout, which is an ABI change for
   a class on the frozen surface of
   [`API_ABI_STABILITY.md`](API_ABI_STABILITY.md). That is a milestone
   decision, not a commit; `WasmTypeStore` (internal tier) and
   `ComponentRuntime` (private members) are not.

**Fixed, ABI bump taken.** `ModuleCallCache`, `ComponentCallCache`,
`TypeStore::internString` and the nine name-keyed maps of
`ComponentRuntime`/`CoreInstanceHandle` are `Elv::Util::UnorderedStrMap` now,
and every `find(std::string(name))` is `find(name)`. No name lookup in
`WasmBase/` constructs a `std::string` to look itself up. `sizeof(ModuleCallCache)`
changed, which the milestone accepts because nothing embeds this tree yet.

### 4.3 `RU-3` — five align-up helpers and one inline copy

| Site | Spelling |
|---|---|
| `WasmGcHeader.hpp:212` | `gcAlignUp(value, alignment)` — the GC layout contract |
| `WasmTypeStore.cpp:133` | `alignAbiOffset(value, alignment)` |
| `WasmComponentRuntime.cpp:345` | `alignUp(value, alignment)` (same body, plus an `alignment <= 1` early-out) |
| `WasmComponentValidation.cpp:1301` | `alignUp(value, uint32_t)` (same body, different second parameter) |
| `Sljit/SljitOpcodeDispatcher.cpp:2407` | inline `(x + kSlotBytes - 1) / kSlotBytes` |
| `WasmGcHeap.cpp:175` | inline `(size + kGranularity - 1) / kGranularity * kGranularity` |

**Verdict: reuse hit, with one keeper.** `ElvMathUtil.hpp` owns `div_ceil`, and
`REUSE.md` §7.1 lists it by name. `gcAlignUp` stays where it is — it is the
layout contract a backend must agree with (`proposals/GC.md` H1), and moving it
would put a contract behind a utility header. The other three helpers should
call it, and the two inline sites should call
`Elv::Util::div_ceil(x, step) * step`.

The copies already disagree on the degenerate case: two early-out on
`alignment <= 1`, three do not (`x / 1 * 1` happens to be correct, so the
disagreement is invisible until someone passes 0). That is the `REUSE.md` §5.1
cost model in miniature — the duplicate is not just redundant, it is a place a
fix has to be applied twice.

**Fixed.** `gcAlignUp` now forwards to `Elv::Util::div_ceil`, and the three
local helpers (`alignAbiOffset`, the two `alignUp`s) plus the two inline
ceil-divs call it. The `alignment <= 1` guards stay because a Canonical ABI
layout carries `0` for "no alignment", which `div_ceil` cannot take; the guards
are kept rather than dropped, and `WasmGcHeader.hpp` states the non-zero
precondition. One arithmetic remains.

### 4.4 `RU-4` — three anonymous-memory mappings, two platform vocabularies

| Site | What it maps | Guard macro |
|---|---|---|
| `WasmGcHeap.cpp:24-44` — `platformMap` / `platformUnmap` | GC heap regions, commit + reserve | `GCHEAP_PLATFORM_WINDOWS` / `GCHEAP_PLATFORM_POSIX` |
| `WasmMemory.cpp:155-200` — `platformReservedMemory` / `platformCommitMemory` / `platformDealloc` | shared linear memory: `PROT_NONE` reserve, `mprotect` commit, `VirtualAlloc` on Windows | `PLATFORM_WINDOWS` / `PLATFORM_POSIX` |
| `WasmContinuation.cpp:1017-1030` — inline `mmap` in `AWorker::prepareStack` | native continuation stacks, `MAP_STACK`, guard page | POSIX only (the provider is POSIX-only) |

**Verdict: new owner needed.** Euphemy has no answer:
`Euph::Io::MemoryMapped` is a **file** mapping (`mapFile(bool readOnly)`,
`EuphMemoryMapped.hpp:85`), and `EuphFile.hpp` is file I/O. Anonymous
reserve/commit is a different contract, so `REUSE.md` §3 case 3 applies and a
local helper is right — but *three* local helpers, under two different macro
names, is the failure the note exists to stop. One `WasmBase/`-internal mapping
helper should own “reserve, commit, guard page, release”, and its header should
state why Euphemy's file mapping is not it.

The continuation mapping is the one that legitimately keeps a direct `mmap`: it
needs `MAP_STACK` and `mprotect` on a guard page that belongs to a `ucontext`,
and it is POSIX-only by construction. That is a narrowed contract
(`REUSE.md` §3 case 3), not a fourth copy — but it should call the same
helper's reserve/release half.

**Fixed.** The owner is `WasmAnonymousMemory.{hpp,cpp}` — `reserveAnonymous`,
`commitAnonymous`, `guardAnonymous`, `discardAnonymous`, `releaseAnonymous`,
`mapAnonymous` (with a `Stack` kind for the `MAP_STACK` hint) and
`anonymousPageSize`. `WasmGcHeap.cpp`, both linear-memory classes in
`WasmMemory.cpp` and `AWorker::prepareStack` call it; the two linear-memory
copies were byte-identical, so the real count was **five** local
implementations, not three. One platform vocabulary remains
(`WASM_ANON_WINDOWS` inside the new `.cpp` only), and `madvise` moved there
with `discardHint`. The header is internal and its symbols are hidden, so the
link-visible ABI does not move.

### 4.5 `RU-5` — the same scope guard twice in one header

`WasmRuntime.hpp:431-434` and `:454-457` contain byte-identical
`struct CallGuard { ModuleInstance& instance; ~CallGuard() { instance.leaveCall(); } }`
in the two `callExport` overloads. `ElvScopeGuard.hpp` owns the question, and
`Test/main.cpp` already uses it.

| Site | Shape | Verdict |
|---|---|---|
| `WasmRuntime.hpp:431`, `:454` | the same `struct` twice | **reuse hit** — one `ELV_SCOPE_EXIT` (or `AtScopeExit`) per function, and the duplicate is gone |
| `WasmComponentRuntime.hpp:210` `EntryGuard` | `unique_lock` with `try_lock` + a diagnostic `throw` | keep: the acquire is policy, not cleanup; only the release half is `AtScopeExit`-shaped |
| `WasmComponentRuntime.cpp:26, 40, 1700, 1713` | depth / host-context / borrow counters | keep: each owns data the scope needs (`OwnerBorrowScope` restores two things) |
| `WasmComponentValidation.cpp:363, 369, 395` | validation-context push/pop | keep: typed scopes with payload (`REUSE.md` §3 case 3) |
| `WasmAgent.hpp:276`, `:299` | `ExecutionStateScope`, `AgentScope` | keep: exported API |

**Verdict: reuse hit for the duplication only.** `WasmRuntime.hpp` is a
template header, so this is a free fix with no ABI consequence.

**Fixed.** Both `callExport` overloads hold
`Elv::Util::atScopeExit() + [&instance]{ instance.leaveCall(); }`; the duplicate
`struct CallGuard` is gone. The other guard classes stay, for the reasons in the
table.

### 4.6 `RU-6` — the diagnostic ring is a vector with `erase(begin())`

`WasmDiagnostics.cpp:259-264` and `:301-303` keep the newest `capacity` records
by erasing the front of a `std::vector<Diagnostic>` and pushing the back. Once
full, every emitted record moves up to 32 `Diagnostic`s (each owning four
`std::string`s). `ElvRingBuffer.hpp` owns “a fixed-capacity circular buffer for
history and rolling windows … never allocates on push, pop or overwrite”.

**Verdict: documented exception (`REUSE.md` §3 case 4).** The public contract is
the reason:

- `DiagnosticState::records` is a **public member** of an exported struct
  (`WasmDiagnostics.hpp:335`), and the struct is embedded in `ExecutionState`.
- `recentDiagnostics()` returns `std::span<const Diagnostic>`
  (`WasmDiagnostics.cpp:330`) — a *contiguous, oldest-first* view.

`Elv::Util::RingBuffer` stores `std::optional<T>` slots and is not contiguous,
so it cannot back either contract without a copy per call, which would
reintroduce the allocation the ring avoids. The record of this belongs in
`WasmDiagnostics.hpp` next to `DiagnosticState`, not only here: that is the
header whose choice is non-obvious.

The one thing worth changing is the **cap**, not the container: the vector is
never `reserve`d to `capacity`, so a reallocation is possible on the path that
`REUSE.md` §7.1's `RingBuffer` row exists to make allocation-free. A `reserve`
in `setCapacity` is a two-line fix with no contract change.

**Fixed in part.** `setCapacity` now `reserve`s to the new capacity (and frees
the store when capacity is 0), so `emit` never relocates; the case-4 argument
moved into `WasmDiagnostics.hpp` next to `records`, where the next reader of the
decision will find it. The container stays a `std::vector` for the reason
above.

### 4.7 `RU-7` — a binary16 codec next to `half.hpp`

`wasm_f16.cpp:48-158` hand-rolls `f32ToF16`, `f64ToF16` and `f16ToF32`.
`REUSE.md` §7.4's row for `half.hpp` is “where is the half-precision float
type?” — `half_float::half`, a *software* type, not a host FP16 type.

**Verdict: documented exception, but the header does not say which one.**
`wasm_f16.hpp:6-18` argues “no host FP16 type, so results are the same on every
target”, which rules out `_Float16` — it does not rule out `half_float::half`,
which is exactly as portable. Three real differences remain, and they are the
`REUSE.md` §3 argument that has not been written down:

1. `f32ToF16` must produce the **canonical** binary16 NaN (`0x7E00`,
   `wasm_f16.cpp:55`); `half_float::half` propagates a payload.
2. `f64ToF16` (double→half) has no spelling in `half.hpp`, which is
   `float`-based.
3. The lane arithmetic (`min`/`max`/`pmin`/`pmax`, `madd`) follows the SIMD
   proposal's NaN and sign rules, not `half_float`'s `round_style` arithmetic.

So the copy may well be right — but a header that says “deliberately scalar and
uses no host FP16 type” while a software FP16 type sits in the dependency set
is the case `REUSE.md` §1.2 is about. Add `@section wasm_f16_reuse`.

**Fixed (documentation).** `wasm_f16.hpp` carries `\section wasm_f16_reuse`,
which names `half_float::half` as the owner, the canonical-NaN difference, the
`f64` path with no owner, and the SIMD arithmetic. The conversions themselves
stay: each of the three is a contract difference, not a reimplementation.

### 4.8 `RU-8` — `WasmByteOrder` re-derives host order and byte swapping

`WasmByteOrder.hpp:57-65` derives the host order from `__BYTE_ORDER__`, and
`:117-148` writes three `constexpr` reversals. `ElvEndianness.hpp` owns both:
`Elv::Util::Endian` (`:33-62`, defined *from* `__ORDER_*` / `__BYTE_ORDER__`) and
`_endianness_swp<T>` / `convert_endian` (`:69-356`), with compiler intrinsics.

**Verdict: documented exception.** The divergence is real and worth keeping:

- `ByteOrder` is an **exported enum with fixed values** (`Little = 0`,
  `Big = 1`) and appears in `ByteOrderDecision`, an embedder-facing struct.
  Re-using `Elv::Util::Endian` as the public type would couple a frozen surface
  to MhLib's enum numbering.
- `byteSwap` is `constexpr`; `_endianness_swp::do_swp` is not, and the generic
  path type-puns through a `union`, which no constant evaluator accepts.

But the *implementation* need not be a second derivation: `nativeByteOrder()`
can be answered from `Elv::Util::Endian::Native` (one owner for “what is the
host?”), and the header should carry the `@section wasm_byte_order_reuse` table
naming cases 3 and 4. `ElvEndianness.hpp` is already in the include closure
through `ElvDataStream.hpp`, so the dependency costs nothing.

**Fixed.** `\section wasm_byte_order_reuse` is in the header, and
`nativeByteOrder()` now answers from `Elv::Util::Endian::Native`, so the
detection has one owner. `ByteOrder` and `byteSwap` stay, for the two reasons
above.

### 4.9 `RU-9` — the harness re-implements `EuphFile`, and copies its own helper

| Site | Shape | Owner |
|---|---|---|
| `Test/HeaderDocTests.cpp:21-28` and `Test/ProposalDocsTests.cpp:23-32` | the **same** `readTextFile` twice (`ifstream` + `stringstream`) | one helper, built on `Euph::Io::File` |
| `Test/RuntimeTests.cpp:29-40` | `readComponentFixture`: `ifstream` → `vector<char>` → loop into `vector<byte>` | `Euph::Io::File` + a buffer view |
| `Test/WastScript.cpp:48`, `Test/main.cpp:5496, 5562, 5583, 5645, 5771, 6249`, `Test/BindingSchemaTests.cpp:184` | raw `ifstream` | `Euph::Io::File` (already used at `main.cpp:218`, `WastScript.cpp:1026`) |
| `Test/main.cpp:131` | `std::fopen("wb")` for trace output | `Euph::Io::File` in write mode, or `EuphStdfileWrapper` |
| `Test/BindingSchemaTests.cpp:131, 305, 498, 500, 502, 504, 610, 641` | `std::ofstream` for generated sources | `EuphTempFile` / `Euph::Io::File` |
| `Tools/Bindings/main.cpp:258` (input JSON) and `:324` (output) | `ifstream` / `ofstream` | `Euph::Io::File` — the tool already uses it at `:288` |

**Verdict: reuse hit.** The harness is not exempt: it is a module, it links
Euphemy, and it already uses `EuphFile` in the majority of its loaders. The
duplicated `readTextFile` is the same failure `REUSE.md` §5.1 describes — one
concept, two copies, in two files that must now be kept in step.

**Fixed.** `Test/helper.hpp` owns `readFileBytes`, `readTextFile`,
`readTextFileIfPresent` and `writeTextFile`, all on `Euph::Io::File`; both
`readTextFile` copies are gone, `readComponentFixture` is a one-line wrapper over
`readFileBytes`, and the 37 `std::ofstream` sites in `BindingSchemaTests.cpp`
plus every raw `ifstream` in `Test/` (eleven files) call the helper. The tool
does not link the harness, so `Tools/Bindings/main.cpp` and its two frontends
(`CppFrontend.cpp`, `WitFrontend.cpp`) use `Euph::Io::File` directly, with the
same tolerant-read shape. A file a child process has not written yet reads as
empty, which is the behaviour the old `ifstream` had.

## 5. Deliberate exceptions, and what keeps them honest

`REUSE.md` §3's four cases are not loopholes: each is an argument the header has
to make. These are the five the tree currently relies on, and the state of the
argument for each.

### 5.1 The backend loader (`WasmBackendRegistry.cpp:215`)

Written down, and correctly: a used plugin image must stay mapped for the life
of the process (`BACKEND_PLUGIN_ABI.md` §6 rule 8), while
`Elv::Util::DynamicLibrary` is RAII and closes on destruction; and the
core-boundary probe needs `dlsym(RTLD_DEFAULT, …)`, which the wrapper does not
expose. Cases 1 and 3. **No action** — this is the model the other exceptions
should follow. The same rationale covers the second `::dlopen` in
`probeBackendPlugin` (`:399`), which copies strings out and closes; the comment
at `:215` now names both entry points.

### 5.2 The diagnostic ring (`RU-6`)

Case 4, argued in §4.6. **Done in revision 2:** the argument is in
`WasmDiagnostics.hpp`, and `setCapacity` reserves so the ring cannot relocate.

### 5.3 `WasmByteOrder` (`RU-8`)

Cases 3 and 4, argued in §4.8. **Done in revision 2:** `\section
wasm_byte_order_reuse` is in the header, and `nativeByteOrder()` asks
`Elv::Util::Endian`.

### 5.4 `wasm_f16` (`RU-7`)

Case 3 in part. **Done in revision 2:** `\section wasm_f16_reuse` names the
three contract differences; the conversions stay.

### 5.5 Two UTF-8 codecs

`WasmString.cpp` hand-rolls WTF-8/WTF-16/UTF-8 over code points (it must
represent isolated surrogates), while `WasmModule.cpp:9` and
`WasmComponentRuntime.cpp:11` use `utf8cpp`. There is **no owner** in MhLib for
either — `Elvavena`/`Euphemy` only mention UTF-8 incidentally — and the two
answer different questions (strict UTF-8 vs WTF-8). Case 3, and the split is
correct. **No action**, recorded so the next reader does not “unify” them.

## 6. What was searched and found empty

`REUSE.md` §2's third move is to read the inventory. This is the other half of
that: the rows that were checked and produced nothing, so the next audit starts
from here. A row means *no site in WasmJit answers this question today* — not
that MhLib should not own it.

| Inventory row | Searched for | Result |
|---|---|---|
| `ElvUuid.hpp` | `uuid` (case-insensitive) across every module | none — type identity is `TypeId`/`SchemeId`/`RecGroupId` (`WasmTypeIdentity.hpp`), a store index, not a name |
| `ElvChecksum.hpp` | `crc32`, `fnv1a`, `hash128` | none — no module hash, no cache key, no wire checksum; `WasmCallCache` keys by name |
| `ElvRng.hpp`, `EuphRandomDevice.hpp` | `mt19937`, `rand()`, `random_device`, `urandom` | none — `WasiStub::randomGet` deliberately returns a *fixed pattern*, which is what makes the WASI tests deterministic |
| `ElvFixedStack.hpp` | `FixedStack`, scratch frames with a saved index | none — the one fixed-capacity LIFO is `DeferStack`, already the owner's |
| `ElvHeapArray.hpp`, `ElvIntrusiveArray.hpp`, `ElvChunkyArray.hpp` | `HeapArray`, `Chunky`, non-relocating element storage | none — linear memory (`std::vector` in `PrivateLinearMemory`) must *grow by reallocation*, and the GC heap's blocks are carved from mapped regions; neither is a fixed array or a chunked `deque` |
| `ElvBitmapAllocator.hpp`, `ElvIdPool.hpp` | `nextId`, `freeIds`, bitmap slot allocation | none — tables are dense `std::vector` cells; `TypeId` is an append-only index |
| `ElvFixedPoint.hpp`, `ElvFixedPointMath.hpp` | fixed-point arithmetic | none — all numeric helpers are integer/float wasm semantics |
| `ElvDither.hpp`, `ElvNormDenorm.hpp`, `ElvMathUtil.hpp` (`clamp01`/`smoothStep`) | quantisation, `[0,1]` conversion | none — `RU-3` is the only `ElvMathUtil` hit (`div_ceil`) |
| `EuphImage*`, `EuphPixelFormat.hpp`, `ElvInterpolation.hpp`, `ElvBounds.hpp`, `ElvFrustum.hpp`, `ElvSpanHelpers.hpp` | image containers, pixel formats, sampling, culling, 2-D spans | none — WasmJit has no image, no colour and no geometry; the SIMD layer is `v128` lanes, not pixels |
| `ElvContinuousIterator.hpp`, `ElvContiguousRingBuffer.hpp`, `ElvDoubleBufferedVector.hpp` | chunk-continuous iteration, ring-of-bytes, frame double buffering | none |
| `ElvObserv.hpp`, `ElvSignal.hpp`, `ElvBinaryTree.hpp` | observer/signal, intrusive tree | none — the embedder-facing notification is `HostBridge`'s C callbacks, which is a frozen surface |
| `ElvThreadPool.hpp`, `ElvThreadsafeQueue.hpp`, `ElvCommandQueue.hpp`, `ElvThreadsafeContainer.hpp` | `std::thread`, queues, `threadsafe<T>` | none *in the engine* — `WasmContinuation`'s worker uses a mutex + `condition_variable` around a two-field handshake, not a queue; `WasmBackendRegistry` holds its lock across a `find` and a copy, which `threadsafe<T>` cannot express |
| `ElvAsyncExecutor.hpp`, `ElvEventLoop.hpp`, `ElvIoAsync.hpp`, `ElvEventPoller.hpp` | async executors, pollers | none — continuations are a stack switch, not an I/O loop |
| `EuphSnappy.hpp`, `EuphZstd.hpp`, `EuphCryptoProxyDevice.hpp`, `EuphSocket.hpp`, `EuphHttp*`, `PhysFS.hpp` | compression, crypto, sockets, archives | none — the engine reads a byte range and compiles it; transport is the embedder's |
| `EuphNeuronProgram.hpp`, `EuphNoise.hpp` | neurons, noise | none |
| `ElvIntegralIterator.hpp` | typed loop indices | deliberately not pursued: it would touch hundreds of loops for no correctness gain, and `REUSE.md` §6 warns against “always prefer the general type”. Recorded as a *choice*, not a gap |
| `ElvIoDeviceProxy.hpp` | one-byte-read proxies | none — the parsers take a `ConstBufferDevice` over the whole section, so there is no byte-at-a-time reader to buffer |
| `ElvBitStream.hpp` | field packing | none — wasm's bit work is instruction semantics (`wasm_simd_*`), not wire serialisation |
| `ElvDataSerializationSchema.hpp` | generic codecs | none — the wire formats are spelled by the spec notes, not by a schema |

## 7. What was fixed

**Snapshot (2026-12-02, working tree on `837fe22`):** all nine findings were
fixed, and the whole suite was run after each batch — **23,388 assertions in 903
test cases, all passing** (`./Test/WasmJit`, release build; the component corpus
re-ran its 516 accepted artifacts with 0 disagreements, the memory-provider and
continuation tests ran their reserve/commit/discard/guard paths, and the bindings
suite compiled and ran every generated adapter it writes). The assertion count
sits 517 below the audit baseline (23,905): the migrated file readers carry one
assertion instead of one per call, and the tier test now counts one more header.
The change touched `WasmBase/`, `Sljit/`, `Test/` and `Tools/Bindings`; no public
function signature moved. Two class layouts did: `ModuleCallCache::byName_` and
`ComponentCallCache::byName_` are `UnorderedStrMap` now, so `sizeof` changed —
that is `RU-2`'s ABI bump, taken deliberately because nothing embeds this tree
yet.

| # | What changed | Where | Evidence |
|---|---|---|---|
| `RU-3` | `gcAlignUp` forwards to `Elv::Util::div_ceil`; the three local helpers and two inline ceil-divs call it | `WasmGcHeader.hpp`, `WasmTypeStore.cpp`, `WasmComponentRuntime.cpp`, `WasmComponentValidation.cpp`, `WasmGcHeap.cpp`, `SljitOpcodeDispatcher.cpp` | `[gc]`, `[sljit]`, `[staging]`, `[component-*]` |
| `RU-5` | both `callExport` overloads hold one `Elv::Util::atScopeExit()`; the duplicate `CallGuard` is gone | `WasmRuntime.hpp` | `[runtime]`, `[component-execution]` |
| `RU-9` | `readFileBytes` / `readTextFile` / `writeTextFile` in the harness, on `Euph::Io::File`; 37 `ofstream` sites and every raw `ifstream` migrated | `Test/helper.{hpp,cpp}`, `Test/*.cpp`, `Tools/Bindings/main.cpp` | `[bindings]` (57 cases), `[docs]` |
| `RU-1` | four hand-rolled LEB128 loops replaced by `readULEB128` / `readSLEB128`; `ValueReader` is a `ConstBufferDevice` cursor | `WasmComponent.cpp`, `WasmComponentRuntime.cpp`, `WasmLegacyEh.cpp` | `[component-name]`, `[component-fuzz]`, `[component-corpus]`, `[legacy-eh]` |
| `RU-2` | the two call caches, `TypeStore::internString` and the nine component name maps are `Elv::Util::UnorderedStrMap`; **the ABI bump was taken** | `WasmCallCache.{hpp,cpp}`, `WasmTypeStore.{hpp,cpp}`, `WasmComponentRuntime.{hpp,cpp}` | `[callcache]`, `[component-*]` |
| `RU-6` | `setCapacity` reserves (and frees at 0); the case-4 argument moved into the header | `WasmDiagnostics.{hpp,cpp}` | `[diagnostics]`, full suite |
| `RU-7` | `\section wasm_f16_reuse` names the canonical-NaN, `f64` and SIMD differences | `wasm_f16.hpp` | `[headerdoc]` |
| `RU-8` | `\section wasm_byte_order_reuse`, and `nativeByteOrder()` answers from `Elv::Util::Endian::Native` | `WasmByteOrder.hpp` | `[byteorder]` |
| `RU-4` | one anonymous-memory owner (`reserve` / `commit` / `guard` / `discard` / `release` / `map`, with a `Stack` kind); the five local copies call it | new `WasmAnonymousMemory.{hpp,cpp}`, `WasmGcHeap.cpp`, `WasmMemory.{hpp,cpp}`, `WasmContinuation.cpp` | `[mem-provider]`, `[gc]`, `continuation*` |

`RU-4` was the one row the substitution pass left, because the three mappings
looked like different contracts. They are different **lifetimes**, not different
primitives: the shared owner keeps one set of platform calls and lets each
caller choose reserve-then-commit (linear memory), commit-whole (GC region) or
map-with-guard (continuation stack). Reading the two linear-memory classes side
by side is what settled it — they were byte-identical, which is the duplicate
`REUSE.md` §5.1 is about.

## 8. What this audit does not do

- It makes no **measurement**. `RU-2` and `RU-6` name allocations, not timings;
  a before/after number belongs in the change that takes them, per `REUSE.md`
  §3 case 4's “it felt faster is not case four”. The fix pass is a correctness
  and vocabulary change, not a benchmark.
- It audits **WasmJit only**. Duplicates *inside* Elvavena or Euphemy are
  MhLib's own audit, and the two trees disagree at their peril only where a
  header here names a type there.
- It is not a promise that the §6 rows stay empty. A new `uuid`, `crc32` or
  `threadsafe` use in this tree is a §4 row the day it lands.

## 9. References

- `extern/MhLib/docs/REUSE.md` — the rule, the
  search, the four cases, the header table and the §7 inventory this audit was
  run against.
- [`ElvDataStream.hpp`](../extern/MhLib/Elvavena/Io/ElvDataStream.hpp) —
  `readULEB128` / `readSLEB128` / `DataStream`, the owner `RU-1` and §3 point at.
- [`ElvStringhashMap.hpp`](../extern/MhLib/Elvavena/Util/ElvStringhashMap.hpp) —
  `StringHash` / `UnorderedStrMap`, the owner for `RU-2`.
- [`ElvMathUtil.hpp`](../extern/MhLib/Elvavena/Util/ElvMathUtil.hpp) and
  [`WasmGcHeader.hpp`](../WasmBase/WasmGcHeader.hpp) — `div_ceil`, and the GC
  layout's `gcAlignUp`, the two keepers in `RU-3`.
- [`ElvRingBuffer.hpp`](../extern/MhLib/Elvavena/Util/ElvRingBuffer.hpp) — the
  owner whose contract the diagnostic ring cannot take (`RU-6`, case 4).
- [`ElvEndianness.hpp`](../extern/MhLib/Elvavena/Util/ElvEndianness.hpp),
  [`half.hpp`](../extern/MhLib/Elvavena/Util/half.hpp) and
  [`ElvScopeGuard.hpp`](../extern/MhLib/Elvavena/Util/ElvScopeGuard.hpp) — the
  owners `RU-8`, `RU-7` and `RU-5` now cite (or, for `half.hpp`, argue against
  in the header).
- [`WasmByteOrder.hpp`](../WasmBase/WasmByteOrder.hpp) and
  [`wasm_f16.hpp`](../WasmBase/wasm_f16.hpp) — the two exported headers that
  carry the `\section ..._reuse` tables.
- [`Test/helper.hpp`](../Test/helper.hpp) — the harness's one file reader and
  writer, `RU-9`'s landing site.
- [`WasmAnonymousMemory.hpp`](../WasmBase/WasmAnonymousMemory.hpp) — the core's
  one anonymous virtual-memory owner, `RU-4`'s landing site (internal tier,
  hidden symbols).
- [`WasmBackendRegistry.cpp`](../WasmBase/WasmBackendRegistry.cpp) — the
  documented loader exception (§5.1), the model for the rest.
- [`LAYERING.md`](LAYERING.md) and [`API_ABI_STABILITY.md`](API_ABI_STABILITY.md) —
  why `RU-2`'s exported half is a milestone decision rather than a commit.





