#ifndef WASMRUNTIME_HPP
#define WASMRUNTIME_HPP

#include "WasmApi.hpp"

/*!
  \file WasmRuntime.hpp
  \brief The engine instance: load, instantiate, call, agents and configuration.

  This header is part of the exported surface: every declaration in it
  is exported (docs/EMBEDDING_SURFACE.md ES-4).
*/

WASMJIT_VISIBLE_BEGIN

#include "WasmApi.hpp"

#include "WasmAgent.hpp"
#include "WasmBackendRegistry.hpp"
#include "WasmByteOrder.hpp"
#include "WasmComponentInstance.hpp"
#include "WasmConcurrency.hpp"
#include "WasmDiagnostics.hpp"
#include "WasmHostBridge.hpp"
#include "WasmModule.hpp"
#include "WasmModuleInstance.hpp"
#include "WasmProfile.hpp"
#include "WasmStore.hpp"
#include "WasmValue.hpp"
#include "WasmVersion.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <Elvavena/Util/ElvScopeGuard.hpp>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WASM {

//! The knobs a runtime is created with (docs/EMBEDDING_SURFACE.md §4.7).
/** \brief Creation-time language, concurrency, bridge, diagnostic, budget, limit and compilation settings. */
struct RuntimeConfig {
	//! The language subset every load and instantiation is gated by
	//! (docs/proposals/PROFILES.md). The default is the full profile.
	ProfileConfig     profile{};

	//! The execution model (docs/proposals/THREADS.md). `Single` is
	//! the default; `Agents` lets several host threads enter the one instance
	//! concurrently (docs/proposals/THREADS.md TH-5).
	ConcurrencyModel  concurrency = ConcurrencyModel::Single;

	//! Borrowed; must outlive the runtime. A per-instance override stays legal.
	const HostBridge* hostBridge = nullptr;

	//! Borrowed diagnostic channel a created agent inherits (WasmDiagnostics.hpp).
	DiagnosticSink    sink = nullptr;
	void*             sinkUserData = nullptr; //!< opaque cookie delivered to `sink`

	//! The byte budget this runtime's store enforces
	//! (docs/proposals/CONFIGURATION.md `CFG-1`/`CFG-2`/`CFG-3`). Every field is
	//! `0` by default, which means "inherit": the total becomes
	//! `Store::allocationBudgetBytes()` (4 GiB unless `WASMJIT_MAX_TOTAL_BYTES`
	//! says otherwise) and a category becomes the resolved total.
	MemoryBudget      memory{};

	//! Tuning knobs for this runtime's store sub-allocators
	//! (docs/proposals/CONFIGURATION.md `CFG-6`). `0` fields take the defaults.
	StoreLimits       store{};

	//! Per-agent execution limits, applied by `createAgent()`
	//! (docs/proposals/CONFIGURATION.md `CFG-6`). `0` fields take the defaults.
	ExecutionLimits   execution{};

	//! The compilation policy the selected backend is asked to honour
	//! (docs/proposals/COMPILER_POLICY.md `CP-1`). The default is the behaviour
	//! every build had before the policy existed.
	CompilationPolicy compilation{};

	//! Continuation limits and provider for this runtime
	//! (docs/proposals/CONFIGURATION.md `CFG-4`). A `0` field — or
	//! `ContinuationProvider::Inherit` — follows the live process default, so a
	//! host that never asks for its own keeps `WASMJIT_MAX_CONTINUATIONS`,
	//! `WASMJIT_CONT_STACK_BYTES` and `setContinuationProvider` working.
	ContinuationSettings continuation{};

	//! Compatibility form of `memory.totalBytes`. A non-zero value is forwarded
	//! into the budget; a value that disagrees with a non-zero
	//! `memory.totalBytes` is refused at `create()`.
	std::uint64_t     allocationBudgetBytes = 0;

	//! The byte-order policy every instantiation honours
	//! (docs/proposals/BIG_ENDIAN.md `BE-2`). The default is the policy
	//! `WASMJIT_BYTE_ORDER` names and `Strict` when it names none, so a build
	//! that never asks for anything converts every multi-byte access whenever the
	//! host's order differs from the guest's — the only behaviour that conforms.
	//! The decision reached per module is readable from
	//! `ModuleInstance::byteOrderDecision()`; on a little-endian host every policy
	//! behaves identically (`BED5`), and a backend that cannot convert refuses the
	//! module rather than degrading (`BED4`).
	ByteOrderPolicy   byteOrder = byteOrderPolicyFromEnvironment();

	//! \par Reading a runtime configuration from a configuration file
	//! One section configures the whole struct, because every child keeps its own
	//! keys and no key of one family collides with another:
	//! ```
	//! [WasmJit]
	//! sProfile              = scalar
	//! sConcurrency          = single
	//! sByteOrder            = adaptive
	//! uTotalBytes           = 268435456
	//! sLevel                = full
	//! uFuel                 = 1000000
	//! sProvider             = native-stacks
	//! ```
	//! `fromSection` reads the runtime's own keys and delegates the five child
	//! families and the profile to their readers, so the file is described once,
	//! beside the fields it fills. `hostBridge`, `sink` and `sinkUserData` are
	//! pointers into the embedder and are never touched: they stay `nullptr`, and
	//! an embedder that wants a bridge assigns it in code, because a borrowed
	//! pointer cannot come out of a text file.
	//!
	//! Precedence is unchanged and explicit: the struct this returns is what the
	//! caller passes to `Runtime::create`, so a value read here is *the* value;
	//! the environment still seeds the process defaults that a `0` field inherits
	//! (`WASMJIT_MAX_TOTAL_BYTES`, `WASMJIT_MAX_CONTINUATIONS`,
	//! `WASMJIT_CONT_STACK_BYTES`), and a file that leaves a key out inherits them
	//! exactly as a default-constructed `RuntimeConfig` does.
	//!
	//! `uAllocationBudgetBytes` is read as well, for the compatibility field
	//! above; `uTotalBytes` is the preferred spelling, and a file that sets both
	//! to different values is refused by `create()` with the message the existing
	//! check already produces.
	//!
	//! The section is read through a copy, so a `const` configuration stays
	//! `const` (see `MemoryBudget::fromSection`).
	/** \brief Reads a runtime configuration from one configuration-file section. \param section Section to read; the caller's object is not modified. \return The configuration the section describes; every absent key keeps its default. */
	static RuntimeConfig fromSection(const Euph::Conf::ConfigurationSection& section);

	//! The same read, from a named section of a configuration the caller has
	//! already parsed (for example with `Euph::Conf::Configuration::fromString`).
	//! A configuration that carries no such section yields the defaults, never an
	//! error: an empty file configures nothing.
	/** \brief Reads a runtime configuration from a named section of a parsed configuration. \param config Parsed configuration to read; it is not modified. \param sectionName Section to read; `"WasmJit"` when omitted. \return The configuration the section describes. */
	static RuntimeConfig fromConfiguration(const Euph::Conf::Configuration& config,
			std::string_view sectionName = "WasmJit");
};

//! \brief The engine instance (docs/EMBEDDING_SURFACE.md §4, ES-1)
//!
//! A `Runtime` is the owner the engine-instance role never had: the `Store`, the
//! loaded modules, their instances and the selected backend. It is *not* a realm
//! (that is `ModuleInstance`) and not an execution context (that is
//! `Agent`/`ExecutionState`) — see §3.2 of the note for the ladder.
//!
//! The shape is the one in §4.7. Deliberately absent: `Result<T>`, a compiled-
//! function table, a context factory and a closed backend enum.
//!
//! Concurrency: compilation is serialized, so `instantiate` must not be called
//! concurrently on one runtime (docs/BACKEND_PLUGIN_ABI.md §6 rule 4);
//! `safepoint()` and `load*` follow the same rule. Execution is different —
//! calls on *different* instances may run on different agents, and one
//! instance's entry discipline follows `RuntimeConfig::concurrency`: `Single`
//! refuses a second entrant, `Agents` admits several
//! (docs/proposals/THREADS.md MF-2/MF-7).
/** \brief Owns the runtime Store, loaded modules, module instances, and selected backend. */
class WASMJIT_API Runtime
{
public:
	//! Selects a backend by explicit name (docs/BACKEND_PLUGIN_ABI.md BP-2/BP-3).
	//! The empty name is refused: choosing a backend is the embedder's decision.
	/** \brief Creates a runtime using a named registered or loadable backend. \param backend Backend name; must be non-empty. \param config Runtime creation settings. \return Owning runtime pointer. \throws std::exception if backend selection or creation fails. */
	static std::unique_ptr<Runtime> create(std::string_view backend,
			const RuntimeConfig& config = {});

	/** \brief Destroys instances, modules, Store state, and the backend session. */
	~Runtime();

	Runtime(const Runtime&) = delete;
	Runtime& operator=(const Runtime&) = delete;
	Runtime(Runtime&&) = delete;
	Runtime& operator=(Runtime&&) = delete;

	//! \par Loading (P2)
	//! A core module from bytes or a path; no `Elv::Io::Device` in this surface.
	//! A Component artifact is refused by `Module::fromFile` with its own message.
	/** \brief Parses and retains a core module from an in-memory byte range. \param bytes Complete WebAssembly module bytes. \return Shared pointer to the loaded immutable module. \throws std::exception if parsing, validation, or profile checks fail. */
	std::shared_ptr<const Module> loadBytes(std::span<const std::byte> bytes);
	//! Loads a core module from a filesystem path (same rules as `loadBytes`).
	/** \brief Loads and retains a core module from a filesystem path. \param path Path to the module file. \return Shared pointer to the loaded immutable module. \throws std::exception if file access, parsing, validation, or profile checks fail. */
	std::shared_ptr<const Module> loadFile(const std::filesystem::path& path);

	//! \par Components (CM-21)
	/** \brief Parses, validates and retains a Component Model component from memory. \param bytes Complete component bytes. \param options Component Model feature policy. \return Shared pointer to the loaded definition. \throws std::exception if parsing, validation, or a disabled feature fails. */
	std::shared_ptr<const LoadedComponent> loadComponentBytes(
			std::span<const std::byte> bytes,
			const ComponentOptions& options = ComponentOptions{
					ComponentFeatures::implemented()});
	/** \brief Loads, validates and retains a component from a path. \param path Path to the component file. \param options Component Model feature policy. \return Shared pointer to the loaded definition. \throws std::exception if file access, parsing, validation, or a disabled feature fails. */
	std::shared_ptr<const LoadedComponent> loadComponentFile(
			const std::filesystem::path& path,
			const ComponentOptions& options = ComponentOptions{
					ComponentFeatures::implemented()});
	/** \brief Instantiates a loaded component. \param component Definition loaded by this runtime. \param imports Component-level host imports. \param executor Optional embedder executor; null means single-agent. \return Reference to the runtime-owned instance. \throws std::exception if the definition is foreign, imports are missing/mismatched, or instantiation fails. */
	ComponentInstanceHandle& instantiateComponent(const LoadedComponent& component,
			ComponentHostImports imports = {},
			std::unique_ptr<ComponentExecutor> executor = {});
	/** \brief Instantiates a loaded component with explicit embedder settings. \param component Definition loaded by this runtime. \param imports Component-level host imports. \param executor Optional embedder executor. \param options Host bridge, profile, compilation policy, stack reserve and entry discipline. \return Reference to the runtime-owned instance. */
	ComponentInstanceHandle& instantiateComponent(const LoadedComponent& component,
			ComponentHostImports imports,
			std::unique_ptr<ComponentExecutor> executor,
			const ComponentInstanceOptions& options);
	/** \brief Lists the component instances owned by this runtime. \return Pointers to live instances. */
	std::vector<ComponentInstanceHandle*> componentInstances();

	//! \par Instantiation (R1)
	//! Idempotent: at most one instance per `Module`. A second call returns the
	//! existing instance; a second *instance* is not expressible through this API
	//! (docs/THREADSAFETY.md §3.1). `imports` is borrowed and must outlive it.
	/** \brief Instantiates a loaded module, reusing an existing instance when present. \param module Module loaded/owned by this runtime. \param imports Resolver used to satisfy imports; must remain valid while the instance uses borrowed imports. \return Reference to the runtime-owned instance. \throws std::exception if the module is foreign, imports fail, or instantiation fails. */
	ModuleInstance& instantiate(const Module& module, ImportResolver& imports);
	//! The instance of `module`, or nullptr when it has not been instantiated here.
	/** \brief Finds this runtime's instance of a module. \param module Module to look up. \return Instance pointer, or nullptr when not instantiated here. */
	ModuleInstance*       instanceOf(const Module& module) noexcept;
	//! Const form of `instanceOf`.
	/** \brief Read-only lookup of this runtime's instance of a module. \param module Module to look up. \return Const instance pointer, or nullptr when not instantiated here. */
	const ModuleInstance* instanceOf(const Module& module) const noexcept;
	//! True when `instantiate` has already produced an instance of `module`.
	/** \brief Tests whether this runtime already owns an instance of a module. \param module Module to test. \return true when an instance exists. */
	bool                  hasInstance(const Module& module) const noexcept;
	//! Number of live instances owned by this runtime.
	/** \brief Returns the number of live module instances owned by this runtime. \return Instance count. */
	std::size_t           instanceCount() const noexcept;

	//! \par Unloading — the `dlclose` half of the module-lifetime model
	//! Destroys the instance of `module` and gives back everything it owned: the
	//! backend's compiled code, its callable range, its memories, tables and GC
	//! regions. The `Module` itself stays loaded (`modules_`), so the same module
	//! can be instantiated again afterwards — that half is `unloadImage`.
	//!
	//! What unload *invalidates*, and the host must therefore drop first: every
	//! `Callable` obtained from the instance (`callExport` handles, exports
	//! published into a `RegistryImportResolver`), every `ModuleInstance&` of
	//! that module, and every reference obtained from its heap. The engine
	//! cannot detect a stale `Callable` — it is a raw code pointer — so this is a
	//! documented precondition, not a checked one. The one case it *does* check
	//! is re-entrancy: an instance with a call in flight is refused.
	/** \brief Unloads one module's instance and its backend resources. \param module Module whose instance is destroyed; it must have been instantiated by this runtime. \return true when an instance was unloaded, false when there was none. \throws std::runtime_error when a call is in flight on that instance. */
	bool unload(const Module& module);

	//! \par Image lifetime — the *unmap* half of the module-lifetime model
	//! `loadBytes`/`loadFile` return the image handle: the shared pointer is both
	//! identity (the runtime keys instances by it) and ownership (the parsed
	//! image lives exactly as long as one handle does). The runtime takes its own
	//! reference so an instance can outlive the embedder's handle; `unloadImage`
	//! gives that reference back, and the image is freed with the last handle.
	//!
	//! The two halves are not interchangeable. An instance points into its image
	//! (`sourceModule()`, the interned type ids, the active segments), so an image
	//! that still has an instance is refused with a named error instead of being
	//! destroyed underneath it — and so is an image the store still retains for a
	//! *failed* instantiation, whose record keeps the image alive for the table
	//! slots that name its functions (`Store::retainFailedInstance`). After the
	//! call the runtime no longer owns the image: `hasImage` is false, a later
	//! `instantiate` refuses it with the existing “not loaded by this runtime”
	//! error, and loading the same bytes again produces a new image.
	//!
	//! Two things outlive it by design: the store interns the module's types, so
	//! their `TypeId`s and canonical forms stay for the store's lifetime
	//! (docs/TYPE_IDENTITY.md §6.1); and a *component* definition follows its own
	//! `LoadedComponent` lifetime, not this one.
	/** \brief Releases this runtime's reference to a parsed core module image. \param module Image to release; the caller must keep a live reference for the duration of the call. \return true when the runtime held the image and dropped it, false when it did not. \throws std::runtime_error when the module still has an instance, or when the store retains one from a failed instantiation. */
	bool unloadImage(const Module& module);
	//! True while this runtime still holds the parsed image of `module`.
	/** \brief Tests whether this runtime holds a module image. \param module Candidate image. \return true while the runtime keeps the image alive. */
	bool hasImage(const Module& module) const noexcept;
	//! Number of parsed core module images this runtime holds.
	/** \brief Returns the number of core module images the runtime holds. \return Image count. */
	std::size_t imageCount() const noexcept;

	//! \brief Calls
	//! The lookup happens once; the calling convention does not change
	//! (docs/ABI.md). A missing export, or an export with no compiled body, is a
	//! named error rather than a null call.
	//!
	//! A typed entry uses the **register form**: a callable compiled in the
	//! staging-frame form is refused with a named error (`GAP-16`), because the
	//! register signature carries no frame pointer. Use `ModuleCallCache` (which
	//! marshals either form) or `callCallableFrame` with a frame for those.
	template<typename Ret, typename... Args>
	/** \brief Looks up and invokes an exported function with typed C++ arguments. \tparam Ret Expected C++ return type. \tparam Args C++ argument types matching the export's ABI. \param instance Instance owned by this runtime. \param name Exported function name. \param args Arguments forwarded to the callable. \return Export result as Ret. \throws std::runtime_error for a foreign instance, missing export, non-executable body, rejected concurrent entry, or a staging-frame callable at this register-form entry. */
	Ret callExport(ModuleInstance& instance, std::string_view name, Args&&... args);

	//! Like `callExport`, but writes results into a caller-owned buffer instead of
	//! returning them (multi-value and void results).
	template<typename... Args>
	/** \brief Invokes an export and writes its result tuple to caller-owned storage. \tparam Args C++ argument types matching the export's ABI. \param instance Instance owned by this runtime. \param name Exported function name. \param results Caller-owned result buffer with sufficient ABI capacity. \param args Arguments forwarded to the callable. \throws std::runtime_error for a foreign instance, missing export, non-executable body, rejected concurrent entry, or a staging-frame callable at this register-form entry. */
	void callExportWithResults(ModuleInstance& instance, std::string_view name,
			void* results, Args&&... args);

	//! Frame end (P6): collect on every live instance at a safepoint.
	/** \brief Runs deferred GC reclamation for all runtime-owned instances at a safepoint. */
	void safepoint();

	//! \par Identity and capability (P4)
	/** \brief Returns the selected backend name. \return Non-owning view of the runtime-owned name string. */
	std::string_view backendName() const noexcept { return backendName_; }
	//! Engine version string (docs/API_ABI_STABILITY.md).
	/** \brief Returns the engine version string. \return Static version string view. */
	std::string_view version() const noexcept { return WASM::versionString(); }
	//! Plugin ABI version the selected backend was loaded against.
	/** \brief Returns the backend plugin ABI version. \return ABI version number. */
	std::uint32_t    abiVersion() const noexcept { return WASM::abiVersion(); }
	//! The config this runtime was created with.
	/** \brief Returns the immutable runtime creation settings. \return Const reference to the config. */
	const RuntimeConfig& config() const noexcept { return config_; }
	//! The configured language profile.
	/** \brief Returns the configured language profile. \return Profile exclusion configuration. */
	ProfileConfig    profile() const noexcept { return config_.profile; }
	//! True when the configured profile admits `profile`.
	/** \brief Tests whether the runtime's engine supports a named profile. \param profile Profile to query. \return true when the profile is supported. */
	bool             supports(Profile profile) const noexcept { return supportsProfile(profile); }

	//! \par Configuration introspection (docs/proposals/CONFIGURATION.md `CFG-5`)
	/** \brief Returns the byte budget this runtime's store resolved and enforces. \return The resolved budget. */
	const MemoryBudget& memoryBudget() const noexcept { return store_.budget(); }
	/** \brief Returns where the resolved budget came from. \return The budget source (default, environment or explicit). */
	MemoryBudgetSource  memoryBudgetSource() const noexcept { return store_.budgetSource(); }
	/** \brief Returns the continuation budget this runtime's continuations are created under. \return The resolved live-count and stack-size limits. */
	ContinuationBudget  continuationBudget() const noexcept { return store_.continuationBudget(); }
	/** \brief Returns the continuation provider this runtime's continuations use. \return The resolved provider. */
	ContinuationProvider continuationProvider() const noexcept { return store_.continuationProvider(); }
	/** \brief Returns what the selected backend reported it can compile. \return The backend's compilation capabilities. */
	BackendCompilationCapabilities compilationCapabilities() const;
	//! The degree the last instantiation actually achieved: equal to the request
	//! unless a `Lax` policy regressed it (docs/proposals/COMPILER_POLICY.md).
	/** \brief Returns the optimization level the last instantiation achieved. \return The achieved level (the requested one before any instantiation). */
	OptimizationLevel   achievedOptimizationLevel() const noexcept { return achievedLevel_; }
	//! The whole policy the last instantiation achieved: the request unless a
	//! `Lax` ladder regressed the degree or left the function to the backend's
	//! interpreter (which is exact, so the degree is unchanged in that case).
	/** \brief Returns the compilation policy the last instantiation achieved. \return The achieved policy (the requested one before any instantiation). */
	const CompilationPolicy& achievedCompilationPolicy() const noexcept { return achievedPolicy_; }

	//! \par Execution half (§3.2)
	//! An engine instance hands out agents; it does not become one. The created
	//! agent inherits the configured diagnostic sink.
	/** \brief Creates an agent with this runtime's diagnostic sink configured. \return Owning pointer to the new execution agent. */
	std::unique_ptr<Agent> createAgent();

	//! Runtime-scoped storage (`ES-2` option B, docs/EMBEDDING_SURFACE.md §4.3):
	//! this runtime's own store, by value. There is no process-wide store, and a
	//! handle from another runtime is rejected.
	/** \brief Returns the Store used by this runtime's modules and instances. \return Mutable reference to the runtime Store. */
	Store& store() noexcept;

private:
	//! Constructs an owned runtime around an already-selected backend instance.
	/** \brief Constructs a runtime around an already-created backend. \param backendName Selected backend identifier. \param backend Backend session and keep-alive state. \param config Runtime creation settings. */
	Runtime(std::string backendName, BackendInstance backend, RuntimeConfig config);

	//! True when `instance` was produced by this runtime's `instantiate`.
	/** \brief Tests whether an instance is owned by this runtime. \param instance Candidate instance. \return true when this runtime created and owns it. */
	bool owns(const ModuleInstance& instance) const noexcept;
	//! True when `module` was loaded (or otherwise registered) by this runtime.
	/** \brief Tests whether a module is loaded or registered with this runtime. \param module Candidate module. \return true when this runtime owns its lifetime. */
	bool ownsModule(const Module& module) const noexcept;
	//! The handle this runtime holds for `module`, or null when it holds none.
	/** \brief Looks up the owned handle of a loaded module image. \param module Module to look up. \return Shared handle, or nullptr when this runtime does not own the image. */
	std::shared_ptr<const Module> imageOf(const Module& module) const noexcept;

	//! Creates (adopts) the instance for one compile attempt at `policy`.
	/** \brief Runs one instantiation attempt and adopts its instance. \param module Module to instantiate. \param imports Resolver for the module's imports. \param policy The policy this attempt compiles under. \return The adopted instance. */
	ModuleInstance& adoptInstance(const Module& module, ImportResolver& imports,
			const CompilationPolicy& policy);

	std::string backendName_; //!< selected backend name (BP-2)
	//! Prototype backend for capability queries and configuration refusal. Each
	//! instance gets its own from the registry, so compiled code belongs to the
	//! module that produced it and can be given back by `unload`.
	BackendInstance backend_; //!< owned backend session
	//! Re-creates the selected backend for one module. A compiled-in backend is
	//! re-created by name; a plugin by the path it was loaded from, because a
	//! runtime must keep working when `WASMJIT_BACKEND_PATH` changes afterwards.
	BackendFactory backendFactory_;
	RuntimeConfig config_; //!< creation knobs
	//! The optimization level the last successful instantiation achieved.
	OptimizationLevel achievedLevel_ = OptimizationLevel::Basic;
	//! The whole policy the last successful instantiation achieved.
	CompilationPolicy achievedPolicy_{};
	//! The runtime-scoped store (docs/EMBEDDING_SURFACE.md §4.3 option B). Every
	//! consumer receives it through its own object; there is no process-wide
	//! store and no thread-local fallback.
	Store store_;
	std::vector<std::shared_ptr<const Module>> modules_; //!< loaded modules kept alive
	//! One instance and its backend per module. Declaration order is
	//! destruction order reversed: `instance` is declared last so it dies first,
	//! which unregisters the callable range before the backend frees the code.
	struct LoadedModule {
		BackendInstance backend; //!< the backend that compiled this module
		std::unique_ptr<ModuleInstance> instance; //!< the adopted instance
	};
	std::unordered_map<const Module*, LoadedModule> instances_; //!< at most one instance per module
	//! Loaded component definitions, kept alive for their instances.
	std::vector<std::shared_ptr<const LoadedComponent>> loadedComponents_;
	//! Component instances, destroyed before their loaded definitions.
	std::vector<std::unique_ptr<ComponentInstanceHandle>> componentInstances_;
};

template<typename Ret, typename... Args>
Ret Runtime::callExport(ModuleInstance& instance, std::string_view name, Args&&... args)
{
	if (!owns(instance))
		throw std::runtime_error("the instance was not created by this runtime");
	const std::optional<Callable> callable = instance.exportedFunction(name);
	if (!callable)
		throw std::runtime_error("no exported function named '" + std::string(name) + "'");
	if (callable->fnPtr == nullptr)
		throw std::runtime_error("exported function '" + std::string(name)
				+ "' has no compiled body (this backend does not execute modules)");
	if (!instance.enterCall(config_.concurrency == ConcurrencyModel::Agents))
		throw std::runtime_error("the instance is already executing a call; concurrent"
				" execution of one instance is not supported (ConcurrencyModel::Single,"
				" docs/proposals/THREADS.md MF-2)");
	//! The call slot is a scope, not a type (`extern/MhLib/docs/REUSE.md` §7.1):
	//! `ElvScopeGuard.hpp` already spells "run this on scope exit".
	auto guard = Elv::Util::atScopeExit()
			+ [&instance]() noexcept { instance.leaveCall(); };
	return WASM::callCallable<Ret>(*callable, std::forward<Args>(args)...);
}

template<typename... Args>
void Runtime::callExportWithResults(ModuleInstance& instance, std::string_view name,
		void* results, Args&&... args)
{
	if (!owns(instance))
		throw std::runtime_error("the instance was not created by this runtime");
	const std::optional<Callable> callable = instance.exportedFunction(name);
	if (!callable)
		throw std::runtime_error("no exported function named '" + std::string(name) + "'");
	if (callable->fnPtr == nullptr)
		throw std::runtime_error("exported function '" + std::string(name)
				+ "' has no compiled body (this backend does not execute modules)");
	if (!instance.enterCall(config_.concurrency == ConcurrencyModel::Agents))
		throw std::runtime_error("the instance is already executing a call; concurrent"
				" execution of one instance is not supported (ConcurrencyModel::Single,"
				" docs/proposals/THREADS.md MF-2)");
	//! The call slot is a scope, not a type (`extern/MhLib/docs/REUSE.md` §7.1).
	auto guard = Elv::Util::atScopeExit()
			+ [&instance]() noexcept { instance.leaveCall(); };
	WASM::callCallableWithResults(*callable, results, std::forward<Args>(args)...);
}


} // namespace WASM

WASMJIT_VISIBLE_END
#endif // WASMRUNTIME_HPP
