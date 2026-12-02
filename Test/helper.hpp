#ifndef HELPER_HPP
#define HELPER_HPP
#include <Euphemy/Io/EuphFile.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "TestBackend.hpp"
#include "WasmBase/WasmModule.hpp"
#include "WasmBase/WasmRegistryImportResolver.hpp"
#include "WasmBase/WasmValue.hpp"
#include <memory>

#ifndef WASM_TEST_DIR
//! Directory holding built test fixtures; empty means "next to the binary".
#define WASM_TEST_DIR ""
#endif

/*!
  \file helper.hpp
  \brief Small helpers the test translation units load and instantiate modules with.

  This header is internal: it is not part of the embedding surface.
*/

/**
 * \brief Loads a named binary module from the test fixture directory.
 * \param moduleName Fixture filename or module name understood by the harness.
 * \return Parsed module owned by the returned value.
 * \throws Standard parsing or I/O exceptions if the fixture cannot be loaded.
 */
WASM::Module loadTestModule(const char* moduleName);

/**
 * \brief Reads a whole file through `Euph::Io::File`.
 * \param path File to read.
 * \return The file's bytes, in order.
 * \throws Standard I/O exceptions when the file cannot be opened or read.
 *
 * The harness reads files through `Euphemy/Io` rather than `std::ifstream`
 * (`extern/MhLib/docs/REUSE.md` §7.1): one reader, one failure mode.
 */
std::vector<std::byte> readFileBytes(const std::string& path);

/**
 * \brief Reads a whole text file through `readFileBytes`.
 * \param path File to read.
 * \return The file's contents as text.
 * \throws Standard I/O exceptions when the file cannot be opened or read.
 */
std::string readTextFile(const std::string& path);

/**
 * \brief Reads a text file, returning an empty string when it is absent.
 * \param path File to read.
 * \return The file's contents, or an empty string when it cannot be opened.
 *
 * Optional harness inputs (a generated corpus, a known-failure list) use this:
 * "the file was not produced" is an empty input, not a failure.
 */
std::string readTextFileIfPresent(const std::string& path);

/**
 * \brief Creates or truncates a file and writes text into it.
 * \param path File to write.
 * \param text Bytes to write.
 * \throws Standard I/O exceptions when the file cannot be opened or written.
 *
 * The write half of the same rule: `Euph::Io::File` owns file I/O in this tree,
 * so a generated-source dump is not a second way to open one.
 */
void writeTextFile(const std::filesystem::path& path, std::string_view text);

/** \brief Owns a parsed module together with its instantiated runtime instance. */
struct LoadedModule {
	//! The parsed module; outlives `instance`.
	std::unique_ptr<WASM::Module> module;
	//! The instantiated runtime instance.
	std::unique_ptr<WASM::ModuleInstance> instance;
};

/**
 * \brief Loads and instantiates a test module using the supplied imports/backend.
 * \param moduleName Fixture filename or module name to load.
 * \param imports Resolver used to satisfy the module's imports.
 * \param backend Backend session used for instantiation.
 * \return Owning module and instance pair; the instance refers to the module.
 */
LoadedModule loadAndInstantiateTestModule(const char* moduleName, WASM::RegistryImportResolver& imports, TestBackend::Session& backend);

//! Invokes a no-argument export in its own call form (`GAP-1`, `GR-8`).
//! A register-form callable goes through `WASM::callCallable`; a frame-form one
//! is marshalled into a canonical frame. Calling a frame-form export through
//! the register helper leaves the callee's frame pointer uninitialised, which is
//! the wild write `GAP-16` found, so tests must not assume one form.
//! \param callable Exported callable to invoke.
//! \return The `i32` result.
std::int32_t callTestI32(const WASM::Callable& callable);
//! Invokes a no-argument export in its own call form. See callTestI32().
//! \param callable Exported callable to invoke.
//! \return The `i64` result.
std::int64_t callTestI64(const WASM::Callable& callable);

/**
 * \brief Registers a native host function under a module/name import pair.
 * \tparam HostFunc Native function-pointer type accepted by the resolver ABI.
 * \param resolver Import resolver receiving the registration.
 * \param module Import module name.
 * \param name Imported function name.
 * \param fn Native function pointer to expose to WebAssembly.
 * \param context Optional VM context passed to the callable; defaults to null.
 */
template<typename HostFunc>
void registerHostFunction(WASM::RegistryImportResolver& resolver, const char* module, const char* name, HostFunc fn, WASM::VMContext* context = nullptr)
{
	resolver.registerFunction(module, name, WASM::Callable {
											reinterpret_cast<void*>(fn),
											context,
											0
											});
}

/** \brief Minimal host-side state used by debug-import tests. */
struct DebugHost {
	//! How many times a debug import was called.
	int callCount = 0;
};

/**
 * \brief Move-only fixture that loads and instantiates a named text test module.
 *
 * Owns the module, instance, import resolver, and debug host state together.
 */
struct TextFixture {
public:
	std::unique_ptr<WASM::Module> module; //!< The parsed module; outlives `instance`.
	std::unique_ptr<WASM::ModuleInstance> instance; //!< The instantiated fixture.
	std::unique_ptr<WASM::RegistryImportResolver> resolver; //!< The resolver the fixture registered its imports with.
	//!std::unique_ptr<WASM::VMContext> vm_context;
	std::unique_ptr<DebugHost> debug_host;
private:
	TextFixture(const TextFixture& cpy) = delete;
	TextFixture& operator=(const TextFixture& cpy) = delete;
public:
	//! Moves the owned fixtures out of `mov`.
	TextFixture(TextFixture&& mov) = default;
	//! Releases the current fixtures and adopts `mov`'s.
	TextFixture& operator=(TextFixture&& mov) = default;
	/**
	 * \brief Loads and instantiates the named fixture with the supplied dependencies.
	 * \param moduleName Test module name or fixture filename.
	 * \param imports Resolver used to bind imported functions.
	 * \param backend Backend session used to instantiate the module.
	 */
	explicit TextFixture(const char* moduleName, WASM::RegistryImportResolver& imports, TestBackend::Session& backend);
};

#endif // HELPER_HPP
