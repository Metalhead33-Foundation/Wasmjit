TEMPLATE = subdirs

# Define the subprojects with aliases
Elvavena.subdir = extern/MhLib/Elvavena
Euphemy.subdir  = extern/MhLib/Euphemy

# Now add those aliases (plus your other folders) to SUBDIRS
SUBDIRS = Elvavena Euphemy WasmBase WasmStub LibJit Asmjit Sljit ExampleBackend Bindings Managed Test

# Dependencies now work because 'Elvavena' is a recognized target
WasmBase.depends = Elvavena Euphemy
WasmStub.depends = WasmBase
LibJit.depends   = WasmBase
# Both alternative code generators live next to LibJit. `Sljit/` is an
# executing backend: it links the shared core the same way LibJit does,
# registers as `sljit`, and refuses what it does not lower
# (docs/WRITING_A_BACKEND.md §11). `Asmjit/` owns its code generator, executes
# the same generic suite, and registers as `asmjit` (Asmjit/Asmjit.md).
Asmjit.depends   = WasmBase
Sljit.depends    = WasmBase
# The first-party binding schema/emitter tool (docs/EMBEDDING_SURFACE.md §12.8).
# It consumes the public descriptor metadata; it is not an engine library and is
# never linked into WasmBase or a backend.
Bindings.subdir = Tools/Bindings
Bindings.depends = WasmBase
# The container tool: `pack`, `inspect` and `verify` for the managed dialect
# (docs/proposals/MANAGED_WEBASSEMBLY.md `MWA-3`).
Managed.subdir = Tools/Managed
Managed.depends = WasmBase
# A loadable example backend, built in its own directory so `Test` proves the
# plugin ABI against something the frontend was not compiled with
# (docs/BACKEND_PLUGIN_ABI.md BP-3).
ExampleBackend.subdir = Test/ExampleBackend
ExampleBackend.depends = WasmBase
Test.depends     = Elvavena Euphemy WasmBase WasmStub LibJit Asmjit Sljit ExampleBackend
