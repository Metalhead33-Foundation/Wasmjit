#ifndef WASMMANAGEDCONTAINER_HPP
#define WASMMANAGEDCONTAINER_HPP

#include "WasmApi.hpp"

/*!
  \file WasmManagedContainer.hpp
  \brief The managed container: an ELF64 dialect carrying a parsed component.

  This is the first slice of `docs/proposals/MANAGED_WEBASSEMBLY.md` (§11.7),
  built on the `experiment/managed-webassembly-elf` branch. It is an
  **experiment**, and it says so: the container is a second *source* for a
  `WASM::Component`, never a third artifact kind, and it holds no canonical
  `.wasm` — no `\0asm` preamble and no section framing of its own.

  Everything is little-endian and written through `Elv::Io::DataStream`, the same
  vocabulary the decoders read with. The layout is:

  | Part | What it is |
  |---|---|
  | ELF header | `\x7fELF`, `ELFCLASS64`, `ELFDATA2LSB`, `ET_REL`, `e_machine = EM_NONE`, no program headers |
  | `.shstrtab` | section names, including the note's own `WASMJIT` |
  | `.note.wasmjit` | one `SHT_NOTE`: format version, artifact kind, source hash, representation hash, chunk count |
  | `.wj.chunk.N` | one component section per chunk, 8-byte aligned, `SHT_PROGBITS`, payload = 16-byte chunk header + the section body |

  The ELF section table **is** the chunk table: names, offsets, sizes and the
  bound of every region come from it, so a decoder walks one array.

  \section wasm_managed_container_reuse What this is built from

  | Need | Existing type used | Not invented here |
  |---|---|---|
  | byte-order-aware writing and reading | `Elv::Io::DataStream` (`Elvavena/Io/ElvDataStream.hpp`) | a hand-rolled little-endian writer |
  | a byte sink and a byte source | `Euph::Io::MemoryDevice`, `Euph::Io::ConstBufferDevice` | a second growable-buffer type |
  | per-chunk integrity and provenance | `Elv::Util::Crc32C`, `Elv::Util::fnv1a128` (`Elvavena/Util/ElvChecksum.hpp`) | a fourth hash |
  | the section payloads | `WASM::ComponentSection` and `Component`'s own per-section decoder | a second component parser |

  \warning This header is internal (`WasmBase.pro`'s `WASMJIT_INTERNAL_HEADERS`):
  it reaches into `Component` through a friend declaration so the decoder can
  reuse the parser's per-section path. It is not part of the embedder surface.
*/

WASMJIT_VISIBLE_BEGIN

#include "WasmArtifact.hpp"
#include "WasmComponentSection.hpp"
#include <Elvavena/Util/ElvChecksum.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace WASM {

class Component;
class Store;

//! The managed container's own format and envelope constants.
/** \brief Declarations of the ELF64 dialect and its chunk model. */
namespace Managed {

//! Format major version; a reader refuses an unknown major outright.
inline constexpr uint16_t kFormatMajor = 0;
//! Format minor version; a reader accepts any minor at or below this one.
inline constexpr uint16_t kFormatMinor = 1;
//! ELF `e_type`: a processing input, not a loadable program image.
inline constexpr uint16_t kElfRelocatable = 1;
//! ELF `e_machine`: no allocated `EM_*` denotes WebAssembly, and this is not machine code.
inline constexpr uint16_t kElfMachineNone = 0;
//! The note type inside `.note.wasmjit`.
inline constexpr uint32_t kNoteContainer = 1;
//! Size of the ELF header.
inline constexpr std::size_t kElfHeaderSize = 64;
//! Size of one ELF section-header entry.
inline constexpr std::size_t kSectionHeaderSize = 64;
//! Size of the fixed chunk header that precedes every payload.
inline constexpr std::size_t kChunkHeaderSize = 16;
//! The null, `.shstrtab` and `.note.wasmjit` sections that precede the chunks.
inline constexpr uint16_t kFixedSectionCount = 3;

//! What a chunk carries.
/**
 * \brief Kind of a chunk payload: a typed record table, or a raw section body.
 *
 * Stage 2 of `docs/proposals/MANAGED_WEBASSEMBLY.md` §11.7 replaces a section's
 * body with typed records, one section kind at a time. A kind with no typed form
 * yet travels as `RawSection` — the stage-1 representation — so one container may
 * mix the two.
 *
 * Every typed payload has the same envelope: `recordCount` (u32), `poolSize`
 * (u32), the string pool (UTF-8, no separators), then `recordCount` rows. A
 * string field is an `(offset, length)` pair into the pool; offsets and lengths
 * are byte counts, so a decoder bounds one read per string.
 */
enum class ChunkKind : uint8_t {
	//! The payload is the component section's body, byte for byte (stage 1).
	RawSection = 0,
	//! A typed table of `CoreInstance` records (component section 2).
	CoreInstances = 1,
	//! A typed table of `ComponentInstance` records (component section 5).
	Instances = 2,
	//! A typed table of `Alias` records (component section 6).
	Aliases = 3,
	//! A typed table of `Start` records (component section 9).
	Starts = 4,
	//! A typed table of `ImportDecl` records (component section 10).
	Imports = 5,
	//! A typed table of `ComponentExport` records (component section 11).
	Exports = 6,
	//! A typed table of `Canon` records (component section 8).
	Canons = 7,
	//! A typed table of `ValueDecl` records (component section 12).
	Values = 8,
	//! A nested component, encoded as its own container (component section 4).
	NestedComponents = 9,
	//! A typed table of `ComponentTypeDef` records (component section 7).
	TypeDefs = 10,
	//! A typed table of `CoreTypeDef` records (component section 3).
	CoreTypes = 11,
	//! A core module's sections (component section 1).
	Modules = 12
};

//! The highest chunk kind this revision's reader accepts.
inline constexpr uint8_t kMaxChunkKind = static_cast<uint8_t>(ChunkKind::Modules);

//! The provenance record carried in `.note.wasmjit`.
/** \brief Version, kind, hashes and chunk count of one container. */
struct ContainerNote {
	uint16_t major = kFormatMajor; //!< Format major; a mismatch is refused.
	uint16_t minor = kFormatMinor; //!< Format minor; newer minors are refused.
	uint16_t patch = 0; //!< Producer patch level; advisory.
	ArtifactKind kind = ArtifactKind::Component; //!< The artifact the chunks decode to.
	uint8_t flags = 0; //!< Reserved; a non-zero value is refused in this slice.
	Elv::Util::Hash128 sourceHash{}; //!< `fnv1a128` of the input artifact bytes.
	Elv::Util::Hash128 representationHash{}; //!< `fnv1a128` of the chunk payloads, ascending.
	uint32_t chunkCount = 0; //!< Must equal the section count minus `kFixedSectionCount`.
};

//! One component section as the container holds it.
/** \brief A chunk's section type, file window and checksum. */
struct ContainerChunk {
	uint32_t index = 0; //!< Position in the container, zero-based.
	ChunkKind kind = ChunkKind::RawSection; //!< How the payload is encoded.
	ComponentSectionType type = ComponentSectionType::Invalid; //!< The section it carries.
	uint64_t offset = 0; //!< Absolute offset of the chunk header.
	uint64_t size = 0; //!< Payload size, excluding the 16-byte chunk header.
	uint32_t crc32c = 0; //!< `Crc32C` of the payload.
};

//! A validated view over a container's bytes.
/**
 * \brief Reads and checks the envelope, the section table and the note.
 *
 * The constructor runs the refusal order: header, sizes, version, reserved
 * fields, section-table bounds and overlap, then the note. Payload bytes are
 * returned as spans; payload() verifies that chunk's checksum before handing it
 * out, so a doctored section is refused where it is read.
 */
class ContainerReader {
public:
	/**
	 * \brief Validates a container and indexes its chunks.
	 * \param bytes The whole file.
	 * \throws std::runtime_error naming the refusal step that failed.
	 */
	explicit ContainerReader(std::span<const std::byte> bytes);

	/** \brief Returns the container's note. \return The decoded provenance record. */
	const ContainerNote& note() const { return note_; }
	/** \brief Returns the chunks in file order. \return Non-owning view of the chunk table. */
	std::span<const ContainerChunk> chunks() const { return chunks_; }

	/**
	 * \brief Checks a chunk's checksum and returns its payload.
	 * \param chunk One entry from chunks().
	 * \return The payload bytes, excluding the chunk header.
	 * \throws std::runtime_error when the checksum does not match.
	 */
	std::span<const std::byte> payload(const ContainerChunk& chunk) const;

private:
	std::span<const std::byte> bytes_; //!< The file the reader was built over.
	ContainerNote note_{}; //!< Decoded note.
	std::vector<ContainerChunk> chunks_; //!< Decoded chunk table.
};

/**
 * \brief Tests the four-byte ELF magic without validating anything else.
 * \param bytes The first bytes of a candidate file.
 * \return true when the file starts with the ELF magic.
 */
[[nodiscard]] bool looksLikeContainer(std::span<const std::byte> bytes) noexcept;

/**
 * \brief Encodes a parsed component into the container.
 *
 * Section payloads are taken from `ComponentSection::data` when the record
 * carries them (a component decoded from a container does), and from
 * `artifactBytes` at `ComponentSection::offset/size` otherwise (a component
 * parsed from a `.wasm` does). The output is deterministic: the same component
 * and the same input bytes produce the same container, byte for byte.
 *
 * \param component The component to encode. Its section records, not its AST,
 *        are what travel — which is also why encoding still works after
 *        `validate()` has released the parser AST.
 * \param artifactBytes The `.wasm` the component was parsed from, or an empty
 *        span when every section record already carries its payload.
 * \return The container bytes.
 * \throws std::runtime_error when a section record is inconsistent with the
 *         supplied bytes.
 */
std::vector<std::byte> encodeComponent(
		const Component& component, std::span<const std::byte> artifactBytes);

/**
 * \brief Decodes a container back into a validated component.
 *
 * The chunks are fed to `Component`'s own per-section decoder — the same one a
 * parse uses — and the result goes through `Component::validate()`. No `.wasm`
 * parser and no section framing are involved.
 *
 * \param containerBytes The whole container file.
 * \param store The store that receives the component's canonical types; it must
 *        outlive the returned component.
 * \return The decoded, validated component.
 * \throws std::runtime_error on a refusal or a malformed section body.
 */
std::unique_ptr<Component> decodeComponent(
		std::span<const std::byte> containerBytes, Store& store);

} // namespace Managed
} // namespace WASM

WASMJIT_VISIBLE_END
#endif // WASMMANAGEDCONTAINER_HPP
