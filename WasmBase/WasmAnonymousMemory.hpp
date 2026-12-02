#ifndef WASMANONYMOUSMEMORY_HPP
#define WASMANONYMOUSMEMORY_HPP

/*!
  \file WasmAnonymousMemory.hpp
  \brief The core's one anonymous virtual-memory API: reserve, commit, guard,
         discard and release.

  This header is internal to `WasmBase/` (docs/EMBEDDING_SURFACE.md §6.1.1):
  it is installed under `include/wasmjit/internal` so the public headers'
  include closure is complete, and no embedder or backend calls it. Its
  symbols are **hidden** — the library is built with `-fvisibility=hidden` and
  nothing here is marked `WASMJIT_API` — so adding a primitive does not change
  the link-visible ABI.

  \par Why not `Euph::Io::MemoryMapped`
  `Euphemy/Io` owns *file* mapping (`EuphMemoryMapped.hpp`, `mapFile(bool)`),
  and `EuphFile.hpp` owns file I/O. What the engine needs is anonymous
  address space with a lifetime it controls: a GC region outlives an instance,
  a linear memory reserves its declared maximum and commits pages as it grows,
  and a continuation stack is a thread-affine mapping owned by a `ucontext`.
  That is a different contract, not a duplicate one
  (`extern/MhLib/docs/REUSE.md` §3 case 3).

  \par Why one owner and not three
  Before this header the tree held four copies of the same platform code
  (`WasmGcHeap.cpp`, and both linear-memory classes in `WasmMemory.cpp`), under
  two different macro vocabularies, plus a fifth inline copy for the
  continuation stack. `REUSE.md` §3 allows a local helper where the general one
  does not fit; it does not allow four. This is the owner, and the four callers
  are now spelled the same way.

  \par Platform vocabulary
  Everything is `std::size_t` bytes and `void*` addresses, and every failure is
  a `nullptr` or a `false` — never an errno. The Windows path uses
  `VirtualAlloc`/`VirtualFree`/`VirtualProtect`; the POSIX path uses
  `mmap`/`mprotect`/`madvise`/`munmap`. `AnonymousMemoryKind::Stack` adds the
  kernel's `MAP_STACK` hint where the host defines it.
*/

#include <cstddef>
#include <cstdint>

namespace WASM {

/** \brief What an anonymous mapping is for. */
enum class AnonymousMemoryKind : std::uint8_t {
	//! Region, heap or linear-memory storage: a plain anonymous mapping.
	Data = 0,
	//! A native stack: adds the `MAP_STACK` hint where the host defines it.
	Stack = 1,
};

/** \brief Returns the host's page granularity for anonymous mappings.
 \return The page size in bytes, or 0 when the host cannot report it. */
std::size_t anonymousPageSize() noexcept;

/** \brief Reserves `bytes` of address space with no access at all.
 \param bytes Size of the reservation; the host rounds it up.
 \return Base of the reservation, or nullptr when the host refuses it.

 A reservation holds no resident memory and cannot be read or written until
 `commitAnonymous` covers part of it. The base pointer never moves. */
void* reserveAnonymous(std::size_t bytes) noexcept;

/** \brief Commits an already-reserved range read/write.
 \param base First byte to commit; it must lie inside a live reservation.
 \param bytes Length of the range; the host rounds it up to a page.
 \return true when the range is readable and writable afterwards.

 Committed pages arrive zero-filled, which is what the specification requires
 of a newly grown linear-memory page and what the GC heap assumes. */
bool commitAnonymous(void* base, std::size_t bytes) noexcept;

/** \brief Removes all access from a committed range, making it a guard page.
 \param base First byte to guard.
 \param bytes Length of the range; the host rounds it up to a page.
 \return true when the range is inaccessible afterwards. */
bool guardAnonymous(void* base, std::size_t bytes) noexcept;

/** \brief Asks the host to drop the contents of a committed range.
 \param base First byte to discard.
 \param bytes Length of the range.
 \return true when the pages were released and will read back as zero.

 The address range stays valid: this is "return the pages, keep the address",
 which is what `memory.discard` may do instead of writing zeroes. A `false`
 answer means the caller owns the zero-fill (docs/proposals/MEMORY_CONTROL.md).
 On Windows there is no equivalent short of decommitting, so the answer is
 always `false` there. */
bool discardAnonymous(void* base, std::size_t bytes) noexcept;

/** \brief Releases a reservation or a mapping obtained from this header.
 \param base Base returned by `reserveAnonymous` or `mapAnonymous`.
 \param bytes Size the mapping was created with (ignored where the host
        releases by base alone, but kept for symmetry and POSIX `munmap`). */
void releaseAnonymous(void* base, std::size_t bytes) noexcept;

/** \brief Reserves and commits `bytes` read/write in one step.
 \param bytes Size of the mapping.
 \param kind What the mapping is for; `Stack` asks for the kernel hint.
 \return Base of the mapping, or nullptr when the host refuses it. */
void* mapAnonymous(std::size_t bytes,
		AnonymousMemoryKind kind = AnonymousMemoryKind::Data) noexcept;

} // namespace WASM

#endif // WASMANONYMOUSMEMORY_HPP
