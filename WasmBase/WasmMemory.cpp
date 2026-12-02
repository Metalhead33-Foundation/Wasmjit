#include "WasmMemory.hpp"
#include <Euphemy/Memory/EuphVirtualMemory.hpp>
#include "WasmVMContext.hpp"
#include "WasmTrap.hpp"
#include <cstring>
#include <stdexcept>
#include <limits>
#include <algorithm>

namespace WASM {

uint64_t wasm_memory_size(const LinearMemory* memory)
{
	if (memory == nullptr)
		return 0;
	// A shared memory's metadata can be updated by another host thread. The
	// acquire load pairs with the release fence in Store::growMemory; an
	// unshared memory is read directly (it has a single owner, THREADS.md TD9).
	if (memory->isShared)
		return __atomic_load_n(&memory->memorySize, __ATOMIC_ACQUIRE);
	return memory->memorySize;
}

void wasm_memory_discard(VMContext* context, uint32_t memoryIndex,
		uint64_t destination, uint64_t length)
{
	if (context == nullptr || context->memories == nullptr
			|| memoryIndex >= context->memoryCount) {
		reportTrap(TrapKind::Internal, "memory.discard memory index is out of range");
		return;
	}
	const LinearMemory* memory = context->memories[memoryIndex];
	if (memory == nullptr) {
		reportTrap(TrapKind::Internal, "memory.discard linear memory is null");
		return;
	}
	const uint64_t size = wasm_memory_size(memory);
	// The range check precedes any page touch: a zero-length range at the end
	// of memory is valid, but any byte outside it traps (MEMORY_CONTROL.md MC-2).
	if (destination > size || length > size - destination) {
		reportTrap(TrapKind::OutOfBoundsMemoryAccess);
		return;
	}
	if (length == 0)
		return;

	constexpr uint64_t page = 0x10000;
	const uint64_t start = destination & ~(page - 1);
	const uint64_t end = destination + length;
	const uint64_t rounded = end + (page - 1);
	const uint64_t roundedEnd = std::min(rounded < end ? size : (rounded & ~(page - 1)),
			size);
	if (roundedEnd <= start)
		return;
	const auto* owner = static_cast<const StoreOwnedMemory*>(memory->hostData);
	if (owner != nullptr && owner->discardHint(start, roundedEnd - start))
		return;
	std::memset(memory->memoryBase + start, 0, static_cast<size_t>(roundedEnd - start));
}

StoreOwnedMemory::StoreOwnedMemory(uint64_t initialPages, uint64_t maxPages, bool isShared,
		bool is64, uint64_t pageSize)
{
	// Guard against initialPages/maxPages overflow in constructor calculations.
	// `pageSize` comes from a decoded MemoryType (1 or 65536); a zero page size
	// would make every byte calculation meaningless.
	if (pageSize == 0 || initialPages > (UINT64_MAX / pageSize)) {
		throw std::invalid_argument("initialPages exceeds addressable representation limit");
	}

	const uint64_t initialBytes = initialPages * pageSize;

	if (maxPages == UINT64_MAX) {
		memory.memoryMax = UINT64_MAX;
	} else if (maxPages > (UINT64_MAX / pageSize)) {
		// A memory64 declaration can request up to 2^64 bytes, which is not
		// representable as a byte count. Treat it as unbounded; an actual grow
		// past the address space still fails at allocation.
		memory.memoryMax = UINT64_MAX;
	} else {
		memory.memoryMax = maxPages * pageSize;
	}

	// Invariant: initial size must never exceed max size
	if (initialBytes > memory.memoryMax) {
		throw std::invalid_argument("initialPages exceeds maxPages");
	}

	memory.isShared   = isShared;
	memory.is64       = is64;
	memory.pageSize   = pageSize;
	memory.memorySize = 0; // Commits set the actual size explicitly
	memory.memoryBase = nullptr;
	memory.hostData   = this;
}

const LinearMemory* StoreOwnedMemory::getMemory() const
{
	return &memory;
}

LinearMemory* StoreOwnedMemory::getMemory()
{
	return &memory;
}

// ── Private (Unshared) Linear Memory Implementation ──

PrivateLinearMemory::PrivateLinearMemory(uint64_t initialPages, uint64_t maxPages, bool is64,
		uint64_t pageSize)
	: StoreOwnedMemory(initialPages, maxPages, false, is64, pageSize)
{
	const uint64_t initialBytes = initialPages * pageSize;

	if (initialBytes > std::numeric_limits<size_t>::max()) {
		throw std::bad_alloc();
	}

	backing.resize(static_cast<size_t>(initialBytes), 0);
	memory.memoryBase = backing.data();
	memory.memorySize = initialBytes;
}

bool PrivateLinearMemory::growMemory(uint64_t deltaPages)
{
	if (deltaPages == 0) return true; // Conformance: zero growth always succeeds

	const uint64_t pageSize = memory.pageSize;
	if (pageSize == 0 || deltaPages > (UINT64_MAX / pageSize)) return false;

	const uint64_t deltaBytes = deltaPages * pageSize;
	if (UINT64_MAX - memory.memorySize < deltaBytes) return false;

	const uint64_t newSize = memory.memorySize + deltaBytes;
	if (memory.memoryMax != UINT64_MAX && newSize > memory.memoryMax) return false;
	if (newSize > std::numeric_limits<size_t>::max()) return false;

	backing.resize(static_cast<size_t>(newSize), 0);
	memory.memoryBase = backing.data();
	memory.memorySize = newSize;
	return true;
}

// ── Shared Linear Memory Implementation ──

bool SharedLinearMemory::reserveMemory(size_t bytes)
{
	// The reservation is the core's one anonymous-memory owner: no access, no
	// resident memory, and a base pointer that never moves (Euphemy/Memory/EuphVirtualMemory.hpp;
	// extern/MhLib/docs/REUSE.md §3 case 3).
	reservedBytes = bytes;
	reservedRegion = Euph::Memory::reserveAnonymous(bytes);
	return reservedRegion != nullptr;
}

void SharedLinearMemory::releaseMemory()
{
	if (!reservedRegion) return;
	Euph::Memory::releaseAnonymous(reservedRegion, reservedBytes);
	reservedRegion = nullptr;
	reservedBytes = 0;
}

bool SharedLinearMemory::commitMemory(size_t newBytes)
{
	if (!reservedRegion || newBytes > reservedBytes || newBytes <= memory.memorySize)
		return false;

	const size_t delta = newBytes - static_cast<size_t>(memory.memorySize);
	// The pages were reserved with no access, so the commit is a permission
	// change; the host hands back zero-filled pages, exactly as for a fresh
	// mapping (Euphemy/Memory/EuphVirtualMemory.hpp).
	if (!Euph::Memory::commitAnonymous(
			static_cast<uint8_t*>(reservedRegion) + memory.memorySize, delta))
		return false;

	memory.memorySize = newBytes;
	return true;
}

SharedLinearMemory::SharedLinearMemory(uint64_t initialPages, uint64_t maxPages, bool is64,
		uint64_t pageSize)
	: StoreOwnedMemory(initialPages, maxPages, true, is64, pageSize), reservedRegion(nullptr), reservedBytes(0)
{
	// 1. Calculate and reconcile true maximum reserved capacity. An unbounded
	// (or unrepresentable, memory64-style) maximum is capped at kMaxSharedMemoryBytes.
	uint64_t requestedMaxBytes;
	if (maxPages == UINT64_MAX || maxPages > (UINT64_MAX / pageSize)) {
		requestedMaxBytes = kMaxSharedMemoryBytes;
	} else {
		requestedMaxBytes = maxPages * pageSize;
	}
	uint64_t capBytes = std::min(requestedMaxBytes, kMaxSharedMemoryBytes);

	if (capBytes > std::numeric_limits<size_t>::max()) {
		throw std::bad_alloc();
	}

	// Reconcile metadata to reflect capped capacity explicitly
	memory.memoryMax = capBytes;

	// 2. Reserve Address Space
	if (!reserveMemory(static_cast<size_t>(capBytes))) {
		throw std::bad_alloc();
	}

	memory.memoryBase = static_cast<uint8_t*>(reservedRegion);

	// 3. Perform Initial Commit
	const uint64_t initialBytes = initialPages * pageSize;
	if (initialBytes > 0) {
		if (!commitMemory(static_cast<size_t>(initialBytes))) {
			releaseMemory();
			throw std::bad_alloc();
		}
	}
}

SharedLinearMemory::~SharedLinearMemory()
{
	releaseMemory();
}

bool SharedLinearMemory::growMemory(uint64_t deltaPages)
{
	if (deltaPages == 0) return true; // WASM Spec Conformance: zero growth always succeeds

	std::scoped_lock lock(mutex);

	const uint64_t pageSize = memory.pageSize;
	if (pageSize == 0 || deltaPages > (UINT64_MAX / pageSize)) return false;

	const uint64_t deltaBytes = deltaPages * pageSize;
	if (UINT64_MAX - memory.memorySize < deltaBytes) return false;

	const uint64_t newSize = memory.memorySize + deltaBytes;
	if (newSize > reservedBytes || newSize > memory.memoryMax) return false;
	if (newSize > std::numeric_limits<size_t>::max()) return false;

	return commitMemory(static_cast<size_t>(newSize));
}

bool SharedLinearMemory::discardHint(uint64_t offset, uint64_t bytes) const
{
	// The reservation can return pages to the OS while keeping the
	// address space valid: `discardAnonymous` is `madvise(MADV_DONTNEED)` on
	// POSIX and reports false where the host has no equivalent, in which
	// case the caller's zero-fill is the specified fallback.
	if (!reservedRegion || bytes == 0)
		return false;
	if (offset > memory.memorySize || bytes > memory.memorySize - offset)
		return false;
	return Euph::Memory::discardAnonymous(
			static_cast<uint8_t*>(reservedRegion) + offset,
			static_cast<size_t>(bytes));
}

// ── Reserved (non-shared) Linear Memory Implementation ──

ReservedLinearMemory::ReservedLinearMemory(uint64_t initialPages, uint64_t maxPages, bool is64,
		uint64_t pageSize)
	: StoreOwnedMemory(initialPages, maxPages, false, is64, pageSize), reservedRegion(nullptr), reservedBytes(0)
{
	// `StoreOwnedMemory` normalises the declared maximum to bytes, keeping
	// UINT64_MAX as "unbounded". A reservation has to know its size, so an
	// unbounded memory is refused by name rather than silently capped
	// (MEMORY_PROVIDER.md MP-1, §6.2 MPD3).
	if (memory.memoryMax == UINT64_MAX) {
		throw std::invalid_argument("a reserved linear memory needs a declared maximum: the "
				"policy reserves `max` bytes of address space up front. Declare a max, or use "
				"MemoryAllocationPolicy::Growable (docs/proposals/MEMORY_PROVIDER.md MP-1).");
	}
	if (memory.memoryMax > std::numeric_limits<size_t>::max()) {
		throw std::bad_alloc();
	}

	const uint64_t initialBytes = initialPages * pageSize;
	reservedBytes = static_cast<size_t>(memory.memoryMax);

	if (reservedBytes == 0) {
		// A `(memory 0 0)` declaration reserves nothing and stays empty.
		memory.memorySize = 0;
		return;
	}

	if (!reserveMemory(reservedBytes)) {
		throw std::bad_alloc();
	}
	memory.memoryBase = static_cast<uint8_t*>(reservedRegion);
	memory.memorySize = 0;

	if (initialBytes > 0 && !commitMemory(static_cast<size_t>(initialBytes))) {
		releaseMemory();
		throw std::bad_alloc();
	}
}

ReservedLinearMemory::~ReservedLinearMemory()
{
	releaseMemory();
}

bool ReservedLinearMemory::reserveMemory(size_t bytes)
{
	// The reservation is the core's one anonymous-memory owner: no access, no
	// resident memory, and a base pointer that never moves (Euphemy/Memory/EuphVirtualMemory.hpp;
	// extern/MhLib/docs/REUSE.md §3 case 3).
	reservedBytes = bytes;
	reservedRegion = Euph::Memory::reserveAnonymous(bytes);
	return reservedRegion != nullptr;
}

void ReservedLinearMemory::releaseMemory()
{
	if (!reservedRegion) return;
	Euph::Memory::releaseAnonymous(reservedRegion, reservedBytes);
	reservedRegion = nullptr;
	reservedBytes = 0;
}

bool ReservedLinearMemory::commitMemory(size_t newBytes)
{
	if (!reservedRegion || newBytes > reservedBytes || newBytes <= memory.memorySize)
		return false;

	const size_t delta = newBytes - static_cast<size_t>(memory.memorySize);
	// The pages were reserved with no access, so the commit is a permission
	// change; the host hands back zero-filled pages, exactly as for a fresh
	// mapping (Euphemy/Memory/EuphVirtualMemory.hpp).
	if (!Euph::Memory::commitAnonymous(
			static_cast<uint8_t*>(reservedRegion) + memory.memorySize, delta))
		return false;

	memory.memorySize = newBytes;
	return true;
}

bool ReservedLinearMemory::growMemory(uint64_t deltaPages)
{
	if (deltaPages == 0) return true; // Conformance: zero growth always succeeds

	const uint64_t pageSize = memory.pageSize;
	if (pageSize == 0 || deltaPages > (UINT64_MAX / pageSize)) return false;

	const uint64_t deltaBytes = deltaPages * pageSize;
	if (UINT64_MAX - memory.memorySize < deltaBytes) return false;

	const uint64_t newSize = memory.memorySize + deltaBytes;
	if (newSize > memory.memoryMax || newSize > reservedBytes) return false;
	if (newSize > std::numeric_limits<size_t>::max()) return false;

	return commitMemory(static_cast<size_t>(newSize));
}

bool ReservedLinearMemory::discardHint(uint64_t offset, uint64_t bytes) const
{
	// The reservation can return pages to the OS while keeping the
	// address space valid: `discardAnonymous` is `madvise(MADV_DONTNEED)` on
	// POSIX and reports false where the host has no equivalent, in which
	// case the caller's zero-fill is the specified fallback.
	if (!reservedRegion || bytes == 0)
		return false;
	if (offset > memory.memorySize || bytes > memory.memorySize - offset)
		return false;
	return Euph::Memory::discardAnonymous(
			static_cast<uint8_t*>(reservedRegion) + offset,
			static_cast<size_t>(bytes));
}

}