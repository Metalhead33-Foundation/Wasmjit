#include "WasmManagedContainer.hpp"

#include "WasmComponent.hpp"
#include "WasmStore.hpp"

#include <Elvavena/Io/ElvDataStream.hpp>
#include <Euphemy/Io/EuphConstBufferDevice.hpp>
#include <Euphemy/Io/EuphMemoryDevice.hpp>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace WASM {
namespace Managed {
namespace {

using Elv::Util::Crc32C;
using Elv::Util::Fnv1a128;
using Elv::Util::Hash128;
using Euph::Io::ConstBufferDevice;
using Euph::Io::MemoryDevice;
using LittleReader = Elv::Io::DataStream<Elv::Util::Endian::Little, ConstBufferDevice>;
using LittleWriter = Elv::Io::DataStream<Elv::Util::Endian::Little, MemoryDevice>;

// ELF constants we rely on. They are spelled here rather than included from a
// platform header so the reader is the same on every host.
constexpr uint8_t kElfMagic[4] = { 0x7F, 'E', 'L', 'F' };
constexpr uint8_t kElfClass64 = 2;
constexpr uint8_t kElfDataLittle = 1;
constexpr uint8_t kElfVersionCurrent = 1;
constexpr uint32_t kElfEvCurrent = 1;
constexpr uint32_t kShtNull = 0;
constexpr uint32_t kShtProgbits = 1;
constexpr uint32_t kShtStrtab = 3;
constexpr uint32_t kShtNote = 7;
constexpr uint32_t kNoteDescriptorSize = 48;
constexpr uint32_t kNoteNameSize = 8; // "WASMJIT" and its NUL, already 4-aligned.
constexpr std::size_t kMaxSectionCount = 4096;
constexpr std::size_t kSectionAlignment = 8;

[[noreturn]] void refuse(const std::string& what)
{
	throw std::runtime_error("managed container: " + what);
}

std::size_t alignTo(std::size_t value, std::size_t alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}

uint32_t checksumOf(std::span<const std::byte> bytes)
{
	Crc32C crc;
	crc.update(bytes);
	return crc.finalize();
}

// Appends zero bytes to a device, which is how a section is aligned.
void writeZeros(MemoryDevice& device, std::size_t count)
{
	static const std::byte zeros[8] = {};
	while (count != 0) {
		const std::size_t step = count < sizeof(zeros) ? count : sizeof(zeros);
		device.write(zeros, 1, step);
		count -= step;
	}
}

// Pads to an absolute offset, refusing a layout that would move backwards.
void padTo(MemoryDevice& device, uint64_t target)
{
	const auto at = static_cast<uint64_t>(device.tell());
	if (at > target)
		refuse("internal layout error");
	writeZeros(device, static_cast<std::size_t>(target - at));
}

// One chunk on the wire: a fixed 16-byte header followed by the payload.
struct FramedChunk {
	std::vector<std::byte> bytes;
	uint32_t crc32c = 0;
};

FramedChunk frameChunk(ChunkKind kind, ComponentSectionType type,
std::span<const std::byte> payload)
{
	FramedChunk framed;
	framed.crc32c = checksumOf(payload);
	MemoryDevice device(Elv::Io::Mode::WRITE);
	LittleWriter stream(device);
	stream << static_cast<uint8_t>(kind) << static_cast<uint8_t>(type)
		<< uint16_t(0) << framed.crc32c << static_cast<uint64_t>(payload.size());
	if (!payload.empty())
		device.write(payload.data(), 1, payload.size());
	framed.bytes = device.getBuffer();
	return framed;
}

// The note payload: header, name, descriptor — the ELF `SHT_NOTE` shape.
std::vector<std::byte> buildNote(const ContainerNote& note)
{
	MemoryDevice device(Elv::Io::Mode::WRITE);
	LittleWriter stream(device);
	stream << kNoteNameSize << kNoteDescriptorSize << kNoteContainer;
	static const char name[kNoteNameSize] = { 'W', 'A', 'S', 'M', 'J', 'I', 'T', '\0' };
	device.write(name, 1, kNoteNameSize);
	stream << note.major << note.minor << note.patch
		<< static_cast<uint8_t>(note.kind) << note.flags
		<< note.sourceHash.high << note.sourceHash.low
		<< note.representationHash.high << note.representationHash.low
		<< note.chunkCount << uint32_t(0);
	return device.getBuffer();
}

} // namespace

std::vector<std::byte> encodeComponent(const Component& component,
		std::span<const std::byte> artifactBytes)
{
	// 1. One payload per section: from the record when it carries one, else from
	//    the artifact the component was parsed from.
	std::vector<std::vector<std::byte>> payloads;
	payloads.reserve(component.sections.size());
	for (const ComponentSection& section : component.sections) {
		std::vector<std::byte> payload;
		if (!section.data.empty()) {
			if (section.data.size() != section.size)
				refuse("a section record's payload does not match its declared size");
			payload.resize(section.data.size());
			std::memcpy(payload.data(), section.data.data(), section.data.size());
		} else if (section.size != 0) {
			if (section.offset > artifactBytes.size()
					|| section.size > artifactBytes.size() - section.offset)
				refuse("a section record lies outside the input artifact");
			const auto begin = artifactBytes.begin()
					+ static_cast<std::ptrdiff_t>(section.offset);
			payload.assign(begin, begin + section.size);
		}
		payloads.push_back(std::move(payload));
	}

	// 2. Frame every chunk and fold the representation hash over its payloads.
	Fnv1a128 representation;
	std::vector<FramedChunk> framed;
	framed.reserve(payloads.size());
	for (std::size_t i = 0; i < payloads.size(); ++i) {
		representation.update(payloads[i]);
		framed.push_back(frameChunk(ChunkKind::ComponentSection,
component.sections[i].type, payloads[i]));
	}

	ContainerNote note;
	note.kind = ArtifactKind::Component;
	note.sourceHash = Elv::Util::fnv1a128(artifactBytes);
	note.representationHash = representation.finalize();
	note.chunkCount = static_cast<uint32_t>(framed.size());
	const std::vector<std::byte> noteBlob = buildNote(note);

	// 3. Section names.
	std::vector<std::byte> shstrtab;
	const auto addName = [&shstrtab](std::string_view name) {
		const auto at = static_cast<uint32_t>(shstrtab.size());
		for (const char c : name)
			shstrtab.push_back(static_cast<std::byte>(c));
		shstrtab.push_back(std::byte{0});
		return at;
	};
	addName(std::string_view{});
	const uint32_t shstrtabName = addName(".shstrtab");
	const uint32_t noteSectionName = addName(".note.wasmjit");
	std::vector<uint32_t> chunkNames;
	chunkNames.reserve(framed.size());
	for (std::size_t i = 0; i < framed.size(); ++i)
		chunkNames.push_back(addName(".wj.chunk." + std::to_string(i)));

	// 4. Lay the file out before writing it, so no header field is patched later.
	struct Placed {
		uint64_t offset = 0;
		uint64_t size = 0;
	};
	std::vector<Placed> placed(kFixedSectionCount + framed.size());
	std::size_t cursor = kElfHeaderSize;
	for (std::size_t i = 0; i < framed.size(); ++i) {
		cursor = alignTo(cursor, kSectionAlignment);
		placed[kFixedSectionCount + i] = { cursor, framed[i].bytes.size() };
		cursor += framed[i].bytes.size();
	}
	const uint64_t shstrtabOffset = cursor;
	cursor += shstrtab.size();
	const uint64_t noteOffset = alignTo(cursor, 4);
	cursor = noteOffset + noteBlob.size();
	const uint64_t shoff = alignTo(cursor, kSectionAlignment);
	const auto sectionCount = static_cast<uint16_t>(placed.size());

	// 5. Write it: header, chunks, string table, note, section table.
	MemoryDevice out(Elv::Io::Mode::WRITE);
	LittleWriter stream(out);
	stream << uint8_t(0x7F) << uint8_t('E') << uint8_t('L') << uint8_t('F')
		<< kElfClass64 << kElfDataLittle << kElfVersionCurrent
		<< uint8_t(0) << uint8_t(0)
		<< uint8_t(0) << uint8_t(0) << uint8_t(0) << uint8_t(0)
		<< uint8_t(0) << uint8_t(0) << uint8_t(0)
		<< kElfRelocatable << kElfMachineNone << kElfEvCurrent
		<< uint64_t(0) << uint64_t(0) << shoff
		<< uint32_t(0)
		<< uint16_t(kElfHeaderSize) << uint16_t(0) << uint16_t(0)
		<< uint16_t(kSectionHeaderSize) << sectionCount << uint16_t(1);

	for (std::size_t i = 0; i < framed.size(); ++i) {
		padTo(out, placed[kFixedSectionCount + i].offset);
		out.write(framed[i].bytes.data(), 1, framed[i].bytes.size());
	}

	padTo(out, shstrtabOffset);
	out.write(shstrtab.data(), 1, shstrtab.size());
	padTo(out, noteOffset);
	out.write(noteBlob.data(), 1, noteBlob.size());
	padTo(out, shoff);

	const auto writeSectionHeader = [&stream](uint32_t name, uint32_t type,
uint64_t offset, uint64_t size, uint64_t alignment) {
		stream << name << type << uint64_t(0) << uint64_t(0) << offset << size
			<< uint32_t(0) << uint32_t(0) << alignment << uint64_t(0);
	};
	writeSectionHeader(0, kShtNull, 0, 0, 0);
	writeSectionHeader(shstrtabName, kShtStrtab, shstrtabOffset,
shstrtab.size(), 1);
	writeSectionHeader(noteSectionName, kShtNote, noteOffset, noteBlob.size(), 4);
	for (std::size_t i = 0; i < framed.size(); ++i) {
		writeSectionHeader(chunkNames[i], kShtProgbits,
placed[kFixedSectionCount + i].offset,
placed[kFixedSectionCount + i].size, kSectionAlignment);
	}

	return out.getBuffer();
}

ContainerReader::ContainerReader(std::span<const std::byte> bytes)
	: bytes_(bytes)
{
	if (bytes.size() < kElfHeaderSize)
		refuse("truncated ELF header");
	for (std::size_t i = 0; i < sizeof(kElfMagic); ++i)
		if (std::to_integer<uint8_t>(bytes[i]) != kElfMagic[i])
			refuse("not an ELF container");
	if (std::to_integer<uint8_t>(bytes[4]) != kElfClass64)
		refuse("the container is not ELFCLASS64");
	if (std::to_integer<uint8_t>(bytes[5]) != kElfDataLittle)
		refuse("the container is not little-endian");
	if (std::to_integer<uint8_t>(bytes[6]) != kElfVersionCurrent)
		refuse("unknown ELF identification version");
	for (std::size_t i = 7; i < 16; ++i)
		if (bytes[i] != std::byte{0})
			refuse("non-zero ELF identification fields");

	uint16_t type = 0, machine = 0, ehsize = 0, phentsize = 0, phnum = 0;
	uint16_t shentsize = 0, shnum = 0, shstrndx = 0;
	uint32_t version = 0, flags = 0;
	uint64_t entry = 0, phoff = 0, shoff = 0;
	{
		ConstBufferDevice device(bytes.subspan(16, kElfHeaderSize - 16));
		LittleReader stream(device);
		stream >> type >> machine >> version >> entry >> phoff >> shoff >> flags
			>> ehsize >> phentsize >> phnum >> shentsize >> shnum >> shstrndx;
	}
	if (type != kElfRelocatable)
		refuse("the container is not an ET_REL file");
	if (machine != kElfMachineNone)
		refuse("the container's machine type is not EM_NONE");
	if (version != kElfEvCurrent)
		refuse("unknown ELF header version");
	if (entry != 0 || phoff != 0 || phentsize != 0 || phnum != 0)
		refuse("the container declares program headers");
	if (flags != 0)
		refuse("non-zero ELF flags");
	if (ehsize != kElfHeaderSize || shentsize != kSectionHeaderSize)
		refuse("unexpected ELF header or section-header size");
	if (shnum < kFixedSectionCount || shnum > kMaxSectionCount)
		refuse("implausible section count");
	if (shstrndx != 1)
		refuse("the string table is not section 1");
	if (shoff < kElfHeaderSize || shoff > bytes.size()
			|| shnum * kSectionHeaderSize > bytes.size() - shoff)
		refuse("the section table lies outside the file");

	struct ElfSection {
		uint32_t name = 0;
		uint32_t type = 0;
		uint64_t offset = 0;
		uint64_t size = 0;
		uint64_t alignment = 0;
	};
	std::vector<ElfSection> sections(shnum);
	{
		ConstBufferDevice device(bytes.subspan(
static_cast<std::size_t>(shoff), shnum * kSectionHeaderSize));
		LittleReader stream(device);
		for (ElfSection& section : sections) {
			uint64_t sectionFlags = 0, address = 0, entrySize = 0;
			uint32_t link = 0, info = 0;
			stream >> section.name >> section.type >> sectionFlags >> address
					>> section.offset >> section.size >> link >> info
					>> section.alignment >> entrySize;
			if (sectionFlags != 0 || address != 0 || link != 0 || info != 0
					|| entrySize != 0)
				refuse("non-zero reserved section-header fields");
		}
	}

	const ElfSection& nullSection = sections[0];
	if (nullSection.type != kShtNull || nullSection.size != 0
			|| nullSection.offset != 0 || nullSection.name != 0)
		refuse("section 0 is not the SHT_NULL entry");

	const ElfSection& shstrtab = sections[1];
	if (shstrtab.type != kShtStrtab || shstrtab.alignment != 1)
		refuse("section 1 is not the string table");
	if (shstrtab.offset > bytes.size() || shstrtab.size > bytes.size() - shstrtab.offset)
		refuse("the string table lies outside the file");
	const std::span<const std::byte> names = bytes.subspan(
static_cast<std::size_t>(shstrtab.offset),
			static_cast<std::size_t>(shstrtab.size));
	const auto nameAt = [&names](uint32_t offset) {
		if (offset >= names.size())
			refuse("a section name lies outside the string table");
		std::string name;
		for (std::size_t i = offset; i < names.size(); ++i) {
			const char c = static_cast<char>(std::to_integer<uint8_t>(names[i]));
			if (c == '\0')
				return name;
			name.push_back(c);
		}
		refuse("an unterminated section name");
	};
	if (nameAt(shstrtab.name) != ".shstrtab")
		refuse("section 1 is not named .shstrtab");
	const ElfSection& noteSection = sections[2];
	if (noteSection.type != kShtNote || nameAt(noteSection.name) != ".note.wasmjit")
		refuse("section 2 is not the .note.wasmjit section");
	if (noteSection.offset > bytes.size()
			|| noteSection.size > bytes.size() - noteSection.offset)
		refuse("the note lies outside the file");

	// 6. Note: version, kind, flags, hashes and the chunk count.
	{
		if (noteSection.size < 12)
			refuse("truncated note");
		ConstBufferDevice device(bytes.subspan(
static_cast<std::size_t>(noteSection.offset),
				static_cast<std::size_t>(noteSection.size)));
		LittleReader stream(device);
		uint32_t nameSize = 0, descriptorSize = 0, noteType = 0;
		stream >> nameSize >> descriptorSize >> noteType;
		if (noteType != kNoteContainer)
			refuse("unknown note type");
		if (nameSize != kNoteNameSize || descriptorSize != kNoteDescriptorSize)
			refuse("unexpected note name or descriptor size");
		char noteName[kNoteNameSize] = {};
		device.read(noteName, 1, kNoteNameSize);
		if (std::string_view(noteName, kNoteNameSize)
				!= std::string_view("WASMJIT", kNoteNameSize))
			refuse("the note is not a WASMJIT note");
		uint8_t kind = 0;
		uint32_t reserved = 0;
		stream >> note_.major >> note_.minor >> note_.patch >> kind >> note_.flags
				>> note_.sourceHash.high >> note_.sourceHash.low
				>> note_.representationHash.high >> note_.representationHash.low
				>> note_.chunkCount >> reserved;
		if (note_.major != kFormatMajor)
			refuse("unsupported container format major");
		if (note_.minor > kFormatMinor)
			refuse("unsupported container format minor");
		if (kind != static_cast<uint8_t>(ArtifactKind::Component))
			refuse("the container does not hold a component");
		if (note_.flags != 0)
			refuse("non-zero container flags");
		if (reserved != 0)
			refuse("non-zero note reserved field");
		if (note_.chunkCount != shnum - kFixedSectionCount)
			refuse("the note's chunk count disagrees with the section table");
	}

	// 7. Chunk headers, then the representation hash over their payloads.
	const std::size_t chunkCount = shnum - kFixedSectionCount;
	chunks_.reserve(chunkCount);
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.push_back({ 0, kElfHeaderSize });
	ranges.push_back({ shstrtab.offset, shstrtab.offset + shstrtab.size });
	ranges.push_back({ noteSection.offset, noteSection.offset + noteSection.size });
	ranges.push_back({ shoff, shoff + static_cast<uint64_t>(shnum) * kSectionHeaderSize });
	for (std::size_t i = 0; i < chunkCount; ++i) {
		const ElfSection& section = sections[kFixedSectionCount + i];
		if (section.type != kShtProgbits)
			refuse("a chunk section is not SHT_PROGBITS");
		if (section.alignment != kSectionAlignment || section.offset % kSectionAlignment != 0)
			refuse("a chunk section is not 8-byte aligned");
		if (section.size < kChunkHeaderSize)
			refuse("a chunk is shorter than its header");
		if (section.offset > bytes.size()
				|| section.size > bytes.size() - section.offset)
			refuse("a chunk lies outside the file");
		const std::string expected = ".wj.chunk." + std::to_string(i);
		if (nameAt(section.name) != expected)
			refuse("a chunk section is not named " + expected);

		ConstBufferDevice device(bytes.subspan(
static_cast<std::size_t>(section.offset), kChunkHeaderSize));
		LittleReader stream(device);
		uint8_t kind = 0, sectionType = 0;
		uint16_t reserved = 0;
		uint32_t crc32c = 0;
		uint64_t size = 0;
		stream >> kind >> sectionType >> reserved >> crc32c >> size;
		if (kind != static_cast<uint8_t>(ChunkKind::ComponentSection))
			refuse("unknown chunk kind");
		if (reserved != 0)
			refuse("non-zero chunk reserved bytes");
		if (size != section.size - kChunkHeaderSize)
			refuse("a chunk's length disagrees with its section");
		if (sectionType > static_cast<uint8_t>(ComponentSectionType::Value))
			refuse("unknown component section type");

		ContainerChunk chunk;
		chunk.index = static_cast<uint32_t>(i);
		chunk.type = static_cast<ComponentSectionType>(sectionType);
		chunk.offset = section.offset;
		chunk.size = size;
		chunk.crc32c = crc32c;
		chunks_.push_back(chunk);
		ranges.push_back({ section.offset, section.offset + section.size });
	}

	std::sort(ranges.begin(), ranges.end());
	for (std::size_t i = 1; i < ranges.size(); ++i)
		if (ranges[i].first < ranges[i - 1].second)
			refuse("two sections overlap");

	Fnv1a128 representation;
	for (const ContainerChunk& chunk : chunks_)
		representation.update(payload(chunk));
	if (!(representation.finalize() == note_.representationHash))
		refuse("the representation hash does not match");
}

std::span<const std::byte> ContainerReader::payload(const ContainerChunk& chunk) const
{
	if (chunk.offset > bytes_.size()
			|| chunk.size > bytes_.size() - chunk.offset
			|| kChunkHeaderSize > bytes_.size() - chunk.offset - chunk.size)
		refuse("chunk " + std::to_string(chunk.index) + " lies outside the file");
	const auto begin = static_cast<std::size_t>(chunk.offset) + kChunkHeaderSize;
	const auto payloadBytes = bytes_.subspan(begin, static_cast<std::size_t>(chunk.size));
	if (checksumOf(payloadBytes) != chunk.crc32c)
		refuse("chunk " + std::to_string(chunk.index) + " fails its checksum");
	return payloadBytes;
}

bool looksLikeContainer(std::span<const std::byte> bytes) noexcept
{
	if (bytes.size() < sizeof(kElfMagic))
		return false;
	for (std::size_t i = 0; i < sizeof(kElfMagic); ++i)
		if (std::to_integer<uint8_t>(bytes[i]) != kElfMagic[i])
			return false;
	return true;
}

} // namespace Managed

//! The decode half of the container: the one friend `Component` grants.
/**
 * \brief Turns validated chunks back into a `Component` through the parser's
 *        own per-section decoder.
 *
 * This is an experiment-branch seam, not an embedder surface: it exists so the
 * container decoder reuses `Component::parseSectionPayload` instead of growing a
 * second component parser (`docs/proposals/MANAGED_WEBASSEMBLY.md` §4.3).
 */
class ManagedContainerCodec {
public:
/**
 * \brief Decodes and validates a container's chunks.
	 * \param reader An already-validated container.
	 * \param store The store that receives the component's canonical types.
 * \return The decoded component, validated.
 */
static std::unique_ptr<Component> decode(
const Managed::ContainerReader& reader, Store& store)
{
auto component = std::make_unique<Component>();
component->store_ = &store;
component->version = kComponentVersion;
component->layer = kComponentLayer;
for (const Managed::ContainerChunk& chunk : reader.chunks()) {
const std::span<const std::byte> payload = reader.payload(chunk);
std::vector<uint8_t> body(payload.size());
if (!payload.empty())
std::memcpy(body.data(), payload.data(), payload.size());
ComponentSection section;
section.type = chunk.type;
section.size = static_cast<uint32_t>(body.size());
section.offset = 0;
// Retained so a decoded component can be encoded again without the
// source artifact; the parser consumes the copy it is handed.
section.data = body;
component->parseSectionPayload(section, std::move(body), 0);
component->sections.push_back(std::move(section));
}
component->validate();
return component;
}
};

namespace Managed {

std::unique_ptr<Component> decodeComponent(
std::span<const std::byte> containerBytes, Store& store)
{
const ContainerReader reader(containerBytes);
return ManagedContainerCodec::decode(reader, store);
}

} // namespace Managed
} // namespace WASM
