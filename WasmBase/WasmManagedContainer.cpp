#include "WasmManagedContainer.hpp"

#include "WasmComponent.hpp"
#include "WasmSafety.hpp"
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

// ---------------------------------------------------------------------------
// Stage 2: typed record tables (`docs/proposals/MANAGED_WEBASSEMBLY.md` §10.6)
//
// Every typed payload is `recordCount`, `poolSize`, the pool, then the rows.
// A string is an (offset, length) pair into the pool, so one bound check covers
// one string and no row carries an inline LEB.
// ---------------------------------------------------------------------------

// Fills a typed chunk's string pool while the rows are being written.
struct PoolWriter {
	std::string bytes;

	void add(LittleWriter& stream, std::string_view text)
	{
		stream << static_cast<uint32_t>(bytes.size())
			<< static_cast<uint32_t>(text.size());
		bytes.append(text);
	}
};

// Assembles the envelope around an already written row block.
std::vector<std::byte> typedPayload(uint32_t count, const PoolWriter& pool,
	const std::vector<std::byte>& rows)
{
	MemoryDevice device(Elv::Io::Mode::WRITE);
	LittleWriter stream(device);
	stream << count << static_cast<uint32_t>(pool.bytes.size());
	if (!pool.bytes.empty())
		device.write(pool.bytes.data(), 1, pool.bytes.size());
	if (!rows.empty())
		device.write(rows.data(), 1, rows.size());
	return device.getBuffer();
}

void writeSortIdx(LittleWriter& stream, const SortIdx& sort)
{
	stream << static_cast<uint8_t>(sort.sort);
	if (sort.sort == ComponentSort::Core) {
		const CoreSortIdx core = sort.core.value_or(CoreSortIdx{});
		stream << static_cast<uint8_t>(core.sort) << core.index;
	}
	stream << sort.index;
}

void writeCoreSortIdx(LittleWriter& stream, const CoreSortIdx& sort)
{
	stream << static_cast<uint8_t>(sort.sort) << sort.index;
}

void writeNameAttributes(LittleWriter& stream, PoolWriter& pool,
	const NameAttributes& name)
{
	stream << name.tag;
	pool.add(stream, name.name);
	stream << static_cast<uint32_t>(name.attributes.size());
	for (const Attribute& attribute : name.attributes) {
		stream << static_cast<uint8_t>(attribute.kind);
		pool.add(stream, attribute.text);
	}
}

std::vector<std::byte> encodeCoreInstances(const std::vector<CoreInstance>& records)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const CoreInstance& record : records) {
		rows << static_cast<uint8_t>(record.kind);
		if (record.kind == CoreInstance::Kind::Instantiate) {
			rows << record.moduleIndex << static_cast<uint32_t>(record.args.size());
			for (const CoreInstantiateArg& arg : record.args) {
				pool.add(rows, arg.name);
				rows << arg.instanceIndex;
			}
		} else {
			rows << static_cast<uint32_t>(record.exports.size());
			for (const CoreInlineExport& exportDecl : record.exports) {
				pool.add(rows, exportDecl.name);
				writeCoreSortIdx(rows, exportDecl.sortIndex);
			}
		}
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
		rowsDevice.getBuffer());
}

std::vector<std::byte> encodeInstances(const std::vector<ComponentInstance>& records)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const ComponentInstance& record : records) {
		rows << static_cast<uint8_t>(record.kind);
		if (record.kind == ComponentInstance::Kind::Instantiate) {
			rows << record.componentIndex
				<< static_cast<uint32_t>(record.args.size());
			for (const InstantiateArg& arg : record.args) {
				pool.add(rows, arg.name);
				writeSortIdx(rows, arg.sortIndex);
			}
		} else {
			rows << static_cast<uint32_t>(record.exports.size());
			for (const InlineExport& exportDecl : record.exports) {
				writeNameAttributes(rows, pool, exportDecl.name);
				writeSortIdx(rows, exportDecl.sortIndex);
			}
		}
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
		rowsDevice.getBuffer());
}

std::vector<std::byte> encodeAliases(const std::vector<Alias>& records)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const Alias& record : records) {
		writeSortIdx(rows, record.sort);
		rows << static_cast<uint8_t>(record.kind);
		switch (record.kind) {
		case Alias::Kind::Export:
		case Alias::Kind::CoreExport:
			rows << record.instanceIndex;
			pool.add(rows, record.name);
			break;
		case Alias::Kind::Outer:
			rows << record.outerCount << record.index;
			break;
		}
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
		rowsDevice.getBuffer());
}

std::vector<std::byte> encodeStarts(const std::vector<Start>& records)
{
	const PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const Start& record : records) {
		rows << record.funcIndex << static_cast<uint32_t>(record.args.size());
		for (const uint32_t arg : record.args)
			rows << arg;
		rows << record.resultCount;
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
		rowsDevice.getBuffer());
}

// A component value type: kind, then its index or its primitive code.
void writeComponentValueType(LittleWriter& stream, const ComponentValueType& type)
{
	stream << static_cast<uint8_t>(type.kind);
	if (type.kind == ComponentValueType::Kind::Primitive)
		stream << static_cast<uint8_t>(type.primitive);
	else
		stream << type.typeIndex;
}

void writeValueBound(LittleWriter& stream, const ValueBound& bound)
{
	stream << static_cast<uint8_t>(bound.kind);
	if (bound.kind == ValueBound::Kind::Eq)
		stream << bound.valueIndex;
	else
		writeComponentValueType(stream, bound.type);
}

void writeTypeBound(LittleWriter& stream, const TypeBound& bound)
{
	stream << static_cast<uint8_t>(bound.kind) << bound.typeIndex;
}

void writeExternType(LittleWriter& stream, const ExternType& type)
{
	stream << static_cast<uint8_t>(type.kind);
	switch (type.kind) {
	case ExternType::Kind::Value:
		writeValueBound(stream, type.value);
		break;
	case ExternType::Kind::Type:
		writeTypeBound(stream, type.typeBound);
		break;
	default:
		stream << type.typeIndex;
		break;
	}
}

std::vector<std::byte> encodeImports(const std::vector<ImportDecl>& records)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const ImportDecl& record : records) {
		writeNameAttributes(rows, pool, record.name);
		writeExternType(rows, record.type);
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
			rowsDevice.getBuffer());
}

std::vector<std::byte> encodeExports(const std::vector<ComponentExport>& records)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const ComponentExport& record : records) {
		writeNameAttributes(rows, pool, record.name);
		writeSortIdx(rows, record.sortIndex);
		if (record.type) {
			rows << uint8_t(1);
			writeExternType(rows, *record.type);
		} else {
			rows << uint8_t(0);
		}
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
			rowsDevice.getBuffer());
}

// A core value type as it appears inside a canon: opcode, heap index, flags.
void writeCanonValueType(LittleWriter& stream, const ValueType& type)
{
	stream << static_cast<uint8_t>(type.opcode) << type.heapType
			<< static_cast<uint8_t>(type.isExact ? 1 : 0)
			<< static_cast<uint8_t>(type.isShared ? 1 : 0);
}

std::vector<std::byte> encodeCanons(const std::vector<Canon>& records)
{
	const PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const Canon& record : records) {
		rows << static_cast<uint8_t>(record.kind) << record.coreFuncIndex
				<< record.funcIndex << record.typeIndex << record.coreTypeIndex
				<< record.tableIndex << record.memoryIndex << record.contextIndex;
		writeCanonValueType(rows, record.contextType);
		rows << static_cast<uint32_t>(record.opts.size());
		for (const CanonOpt& opt : record.opts)
			rows << static_cast<uint8_t>(opt.kind) << opt.index;
		rows << static_cast<uint32_t>(record.results.size());
		for (const ComponentValueType& result : record.results)
			writeComponentValueType(rows, result);
		rows << static_cast<uint8_t>(record.async ? 1 : 0);
		if (record.async)
			rows << static_cast<uint8_t>(*record.async ? 1 : 0);
		rows << static_cast<uint8_t>(record.shared ? 1 : 0);
		if (record.shared)
			rows << static_cast<uint8_t>(*record.shared ? 1 : 0);
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
			rowsDevice.getBuffer());
}

std::vector<std::byte> encodeValues(const std::vector<ValueDecl>& records)
{
	const PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const ValueDecl& record : records) {
		if (record.encoded.size() != record.encodedLength)
			refuse("a value record's payload disagrees with its declared length");
		writeComponentValueType(rows, record.type);
		rows << record.encodedLength;
		if (!record.encoded.empty())
			rowsDevice.write(record.encoded.data(), 1, record.encoded.size());
	}
	return typedPayload(static_cast<uint32_t>(records.size()), pool,
			rowsDevice.getBuffer());
}

// A type section is syntax: it names children by local index, so it is only
// encodable when the parser interned every definition (the two AST-bearing
// kinds, component and instance, keep their declaration lists instead).
bool canEncodeTypes(const Component& component)
{
	for (const ComponentTypeDef& definition : component.types) {
		if (definition.id.isNone())
			return false;
		if (definition.kind != ComponentTypeDef::Kind::DefinedValue
				&& definition.kind != ComponentTypeDef::Kind::Func
				&& definition.kind != ComponentTypeDef::Kind::Resource)
			return false;
	}
	return true;
}

void writePortableType(LittleWriter& stream, PoolWriter& pool,
		const PortableComponentType& record)
{
	stream << static_cast<uint16_t>(record.kind) << record.flags
			<< static_cast<uint8_t>(record.primitive) << record.length;
	stream << static_cast<uint32_t>(record.names.size());
	for (const std::string& name : record.names)
		pool.add(stream, name);
	stream << static_cast<uint32_t>(record.children.size());
	for (const PortableChild& child : record.children)
		stream << static_cast<uint8_t>(child.kind)
				<< static_cast<uint8_t>(child.primitive) << child.index;
	stream << record.paramCount;
	stream << static_cast<uint8_t>(record.representation.opcode)
			<< record.representation.heapType
			<< static_cast<uint8_t>(record.representation.isExact ? 1 : 0)
			<< static_cast<uint8_t>(record.representation.isShared ? 1 : 0)
			<< static_cast<uint8_t>(record.hasDestructor ? 1 : 0)
			<< record.destructor
			<< static_cast<uint8_t>(record.abstract ? 1 : 0);
}

std::vector<std::byte> encodeTypes(const Component& component, const TypeStore& store)
{
	PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const ComponentTypeDef& definition : component.types) {
		// Syntax mode: a child is a local type index, which is what the section
		// writes. A definition reduces to one record because nothing is expanded.
		PortableComponentGraph graph;
		if (!store.portableComponentGraph(definition.id, graph, PortableMode::Syntax))
			refuse("a type definition has no portable syntax record");
		if (graph.records.size() != 1)
			refuse("a type definition does not reduce to one record");
		writePortableType(rows, pool, graph.records.front());
	}
	return typedPayload(static_cast<uint32_t>(component.types.size()), pool,
			rowsDevice.getBuffer());
}

// A core type section is syntax as well, and its payload is index-based
// (`Subtype` names supertypes and the continuation's function type by local
// index), so it needs no registry accessor at all — only the parser AST, which
// `releaseParserAst()` clears after validation.
bool canEncodeCoreTypes(const Component& component)
{
	for (const CoreTypeDef& definition : component.coreTypes) {
		if (definition.kind != CoreTypeDef::Kind::RecType)
			return false; // a module type keeps its declaration list
		if (definition.recType.subtypes.empty())
			return false; // validated: the AST is gone
	}
	return true;
}

void writeStorageType(LittleWriter& stream, const StorageType& storage)
{
	stream << static_cast<uint8_t>(storage.isPacked ? 1 : 0);
	writeCanonValueType(stream, storage.val);
}

void writeFieldType(LittleWriter& stream, const FieldType& field)
{
	writeStorageType(stream, field.storageType);
	stream << static_cast<uint8_t>(field.isMutable ? 1 : 0);
}

void writeSubtype(LittleWriter& stream, const Subtype& subtype)
{
	stream << static_cast<uint8_t>(subtype.isFinal ? 1 : 0)
			<< static_cast<uint8_t>(subtype.isShared ? 1 : 0);
	stream << static_cast<uint32_t>(subtype.supertypeIndices.size());
	for (const uint32_t index : subtype.supertypeIndices)
		stream << index;
	stream << static_cast<uint8_t>(subtype.descriptorIndex ? 1 : 0)
			<< subtype.descriptorIndex.value_or(0)
			<< static_cast<uint8_t>(subtype.describesIndex ? 1 : 0)
			<< subtype.describesIndex.value_or(0);
	stream << static_cast<uint8_t>(subtype.composite.index());
	if (const FuncType* func = std::get_if<FuncType>(&subtype.composite)) {
		stream << static_cast<uint32_t>(func->params.size());
		for (const StorageType& storage : func->params)
			writeStorageType(stream, storage);
		stream << static_cast<uint32_t>(func->results.size());
		for (const StorageType& storage : func->results)
			writeStorageType(stream, storage);
	} else if (const StructType* structure = std::get_if<StructType>(&subtype.composite)) {
		stream << static_cast<uint32_t>(structure->fields.size());
		for (const FieldType& field : structure->fields)
			writeFieldType(stream, field);
	} else if (const ArrayType* array = std::get_if<ArrayType>(&subtype.composite)) {
		writeFieldType(stream, array->elementType);
	} else {
		stream << std::get<ContType>(subtype.composite).functionTypeIndex;
	}
}

std::vector<std::byte> encodeCoreTypes(const Component& component)
{
	const PoolWriter pool;
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const CoreTypeDef& definition : component.coreTypes) {
		rows << static_cast<uint8_t>(definition.kind)
				<< static_cast<uint8_t>(definition.recType.isRecGroup ? 1 : 0)
				<< static_cast<uint32_t>(definition.recType.subtypes.size());
		for (const Subtype& subtype : definition.recType.subtypes)
			writeSubtype(rows, subtype);
	}
	return typedPayload(static_cast<uint32_t>(component.coreTypes.size()), pool,
			rowsDevice.getBuffer());
}

// Which sections have a typed form, and only when the component holds exactly
// one section of that kind (the typed chunk carries no per-section count).
ChunkKind typedKindFor(ComponentSectionType type, bool unique)
{
	// One nested component per section, in file order, so this kind needs no
	// uniqueness rule: the writer keeps a cursor (`NestedComponents`).
	// One core module per section, in file order: the writer keeps a cursor
	if (type == ComponentSectionType::CoreModule)
		return ChunkKind::Modules;
	if (type == ComponentSectionType::NestedComponent)
		return ChunkKind::NestedComponents;
	if (!unique)
		return ChunkKind::RawSection;
	switch (type) {
	case ComponentSectionType::CoreInstance: return ChunkKind::CoreInstances;
	case ComponentSectionType::Instance: return ChunkKind::Instances;
	case ComponentSectionType::Alias: return ChunkKind::Aliases;
	case ComponentSectionType::Start: return ChunkKind::Starts;
	case ComponentSectionType::Canon: return ChunkKind::Canons;
	case ComponentSectionType::Value: return ChunkKind::Values;
	case ComponentSectionType::Type: return ChunkKind::TypeDefs;
	case ComponentSectionType::CoreType: return ChunkKind::CoreTypes;
	case ComponentSectionType::Import: return ChunkKind::Imports;
	case ComponentSectionType::Export: return ChunkKind::Exports;
	default: return ChunkKind::RawSection;
	}
}

// A typed chunk opened for reading: its pool, its rows and its record count.
struct TypedTable {
	uint32_t count = 0;
	std::string pool;
	std::span<const std::byte> rows;
};

TypedTable openTyped(std::span<const std::byte> payload)
{
	if (payload.size() < 8)
		refuse("a typed chunk is shorter than its header");
	ConstBufferDevice header(payload.first(8));
	LittleReader stream(header);
	TypedTable table;
	uint32_t poolSize = 0;
	stream >> table.count >> poolSize;
	if (poolSize > payload.size() - 8)
		refuse("a typed chunk's string pool lies outside the chunk");
	const auto poolBytes = payload.subspan(8, poolSize);
	table.pool.assign(reinterpret_cast<const char*>(poolBytes.data()), poolSize);
	table.rows = payload.subspan(8 + poolSize);
	// Every record is at least one byte, so a larger count is a lie.
	if (table.count > table.rows.size())
		refuse("a typed chunk's record count exceeds its rows");
	return table;
}

// Every element is at least one byte, so a count larger than the chunk's rows
// is a lie — the check that stops a truncated chunk from spinning a loop.
void checkCount(uint32_t count, const TypedTable& table)
{
	if (count > table.rows.size())
		refuse("a typed chunk's count exceeds its rows");
}

std::string readString(const TypedTable& table, LittleReader& stream)
{
	uint32_t offset = 0, length = 0;
	stream >> offset >> length;
	if (offset > table.pool.size() || length > table.pool.size() - offset)
		refuse("a string lies outside its chunk's pool");
	return table.pool.substr(offset, length);
}

SortIdx readSortIdx(LittleReader& stream)
{
	SortIdx sort;
	uint8_t tag = 0;
	stream >> tag;
	sort.sort = static_cast<ComponentSort>(tag);
	if (sort.sort == ComponentSort::Core) {
		CoreSortIdx core;
		uint8_t coreTag = 0;
		stream >> coreTag >> core.index;
		core.sort = static_cast<CoreSort>(coreTag);
		sort.core = core;
	}
	stream >> sort.index;
	return sort;
}

CoreSortIdx readCoreSortIdx(LittleReader& stream)
{
	CoreSortIdx sort;
	uint8_t tag = 0;
	stream >> tag >> sort.index;
	sort.sort = static_cast<CoreSort>(tag);
	return sort;
}

NameAttributes readNameAttributes(const TypedTable& table, LittleReader& stream)
{
	NameAttributes name;
	stream >> name.tag;
	name.name = readString(table, stream);
	uint32_t count = 0;
	stream >> count;
	checkCount(count, table);
	name.attributes.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		Attribute attribute;
		uint8_t kind = 0;
		stream >> kind;
		attribute.kind = static_cast<Attribute::Kind>(kind);
		attribute.text = readString(table, stream);
		name.attributes.push_back(std::move(attribute));
	}
	return name;
}

// Every row decoder finishes by refusing trailing bytes, so a doctored count is
// caught before the model is built.
void expectRowsEnd(ConstBufferDevice& device, const TypedTable& table)
{
	if (static_cast<std::size_t>(device.tell()) != table.rows.size())
		refuse("a typed chunk has trailing bytes");
}

std::vector<CoreInstance> decodeCoreInstances(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<CoreInstance> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		CoreInstance record;
		uint8_t kind = 0;
		stream >> kind;
		if (kind == 0x00) {
			record.kind = CoreInstance::Kind::Instantiate;
			uint32_t count = 0;
			stream >> record.moduleIndex >> count;
			checkCount(count, table);
			record.args.reserve(count);
			for (uint32_t a = 0; a < count; ++a) {
				CoreInstantiateArg arg;
				arg.name = readString(table, stream);
				stream >> arg.instanceIndex;
				record.args.push_back(std::move(arg));
			}
		} else if (kind == 0x01) {
			record.kind = CoreInstance::Kind::InlineExports;
			uint32_t count = 0;
			stream >> count;
			checkCount(count, table);
			record.exports.reserve(count);
			for (uint32_t e = 0; e < count; ++e) {
				CoreInlineExport exportDecl;
				exportDecl.name = readString(table, stream);
				exportDecl.sortIndex = readCoreSortIdx(stream);
				record.exports.push_back(std::move(exportDecl));
			}
		} else {
			refuse("invalid core instance kind in a typed chunk");
		}
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

std::vector<ComponentInstance> decodeInstances(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<ComponentInstance> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		ComponentInstance record;
		uint8_t kind = 0;
		stream >> kind;
		if (kind == 0x00) {
			record.kind = ComponentInstance::Kind::Instantiate;
			uint32_t count = 0;
			stream >> record.componentIndex >> count;
			checkCount(count, table);
			record.args.reserve(count);
			for (uint32_t a = 0; a < count; ++a) {
				InstantiateArg arg;
				arg.name = readString(table, stream);
				arg.sortIndex = readSortIdx(stream);
				record.args.push_back(std::move(arg));
			}
		} else if (kind == 0x01) {
			record.kind = ComponentInstance::Kind::InlineExports;
			uint32_t count = 0;
			stream >> count;
			checkCount(count, table);
			record.exports.reserve(count);
			for (uint32_t e = 0; e < count; ++e) {
				InlineExport exportDecl;
				exportDecl.name = readNameAttributes(table, stream);
				exportDecl.sortIndex = readSortIdx(stream);
				record.exports.push_back(std::move(exportDecl));
			}
		} else {
			refuse("invalid instance kind in a typed chunk");
		}
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

std::vector<Alias> decodeAliases(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<Alias> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		Alias record;
		record.sort = readSortIdx(stream);
		uint8_t kind = 0;
		stream >> kind;
		switch (kind) {
		case 0x00:
		case 0x01:
			record.kind = kind == 0x00 ? Alias::Kind::Export : Alias::Kind::CoreExport;
			stream >> record.instanceIndex;
			record.name = readString(table, stream);
			break;
		case 0x02:
			record.kind = Alias::Kind::Outer;
			stream >> record.outerCount >> record.index;
			break;
		default:
			refuse("invalid alias kind in a typed chunk");
		}
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

std::vector<Start> decodeStarts(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<Start> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		Start record;
		uint32_t count = 0;
		stream >> record.funcIndex >> count;
		checkCount(count, table);
		record.args.reserve(count);
		for (uint32_t a = 0; a < count; ++a) {
			uint32_t arg = 0;
			stream >> arg;
			record.args.push_back(arg);
		}
		stream >> record.resultCount;
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

ComponentValueType readComponentValueType(LittleReader& stream)
{
	ComponentValueType type;
	uint8_t kind = 0;
	stream >> kind;
	if (kind > static_cast<uint8_t>(ComponentValueType::Kind::TypeId))
		refuse("invalid component value-type kind in a typed chunk");
	type.kind = static_cast<ComponentValueType::Kind>(kind);
	if (type.kind == ComponentValueType::Kind::Primitive) {
		uint8_t primitive = 0;
		stream >> primitive;
		type.primitive = static_cast<PrimitiveValueType>(primitive);
	} else {
		stream >> type.typeIndex;
	}
	return type;
}

ValueBound readValueBound(LittleReader& stream)
{
	ValueBound bound;
	uint8_t kind = 0;
	stream >> kind;
	if (kind > static_cast<uint8_t>(ValueBound::Kind::Type))
		refuse("invalid value-bound kind in a typed chunk");
	bound.kind = static_cast<ValueBound::Kind>(kind);
	if (bound.kind == ValueBound::Kind::Eq)
		stream >> bound.valueIndex;
	else
		bound.type = readComponentValueType(stream);
	return bound;
}

TypeBound readTypeBound(LittleReader& stream)
{
	TypeBound bound;
	uint8_t kind = 0;
	stream >> kind;
	if (kind > static_cast<uint8_t>(TypeBound::Kind::SubResource))
		refuse("invalid type-bound kind in a typed chunk");
	bound.kind = static_cast<TypeBound::Kind>(kind);
	stream >> bound.typeIndex;
	return bound;
}

ExternType readExternType(LittleReader& stream)
{
	ExternType type;
	uint8_t kind = 0;
	stream >> kind;
	if (kind > static_cast<uint8_t>(ExternType::Kind::Instance))
		refuse("invalid extern-type kind in a typed chunk");
	type.kind = static_cast<ExternType::Kind>(kind);
	switch (type.kind) {
	case ExternType::Kind::Value:
		type.value = readValueBound(stream);
		break;
	case ExternType::Kind::Type:
		type.typeBound = readTypeBound(stream);
		break;
	default:
		stream >> type.typeIndex;
		break;
	}
	return type;
}

std::vector<ImportDecl> decodeImports(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<ImportDecl> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		ImportDecl record;
		record.name = readNameAttributes(table, stream);
		record.type = readExternType(stream);
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

std::vector<ComponentExport> decodeExports(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<ComponentExport> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		ComponentExport record;
		record.name = readNameAttributes(table, stream);
		record.sortIndex = readSortIdx(stream);
		uint8_t hasType = 0;
		stream >> hasType;
		if (hasType > 1)
			refuse("invalid export type tag in a typed chunk");
		if (hasType == 1)
			record.type = readExternType(stream);
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

ValueType readCanonValueType(LittleReader& stream)
{
	ValueType type;
	uint8_t opcode = 0, exact = 0, shared = 0;
	stream >> opcode >> type.heapType >> exact >> shared;
	if (exact > 1 || shared > 1)
		refuse("invalid value-type flags in a typed chunk");
	type.opcode = static_cast<ValueTypeCode>(opcode);
	type.isExact = exact == 1;
	type.isShared = shared == 1;
	return type;
}

std::vector<Canon> decodeCanons(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<Canon> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		Canon record;
		uint8_t kind = 0;
		stream >> kind;
		// The last enumerator is the async thread built-ins; nothing above it exists.
		if (kind > static_cast<uint8_t>(Canon::Kind::ThreadAvailableParallelism))
			refuse("invalid canon kind in a typed chunk");
		record.kind = static_cast<Canon::Kind>(kind);
		stream >> record.coreFuncIndex >> record.funcIndex >> record.typeIndex
				>> record.coreTypeIndex >> record.tableIndex >> record.memoryIndex
				>> record.contextIndex;
		record.contextType = readCanonValueType(stream);
		uint32_t count = 0;
		stream >> count;
		checkCount(count, table);
		record.opts.reserve(count);
		for (uint32_t o = 0; o < count; ++o) {
			CanonOpt opt;
			uint8_t optKind = 0;
			stream >> optKind >> opt.index;
			if (optKind > static_cast<uint8_t>(CanonOptKind::Callback))
				refuse("invalid canon option in a typed chunk");
			opt.kind = static_cast<CanonOptKind>(optKind);
			record.opts.push_back(opt);
		}
		stream >> count;
		checkCount(count, table);
		record.results.reserve(count);
		for (uint32_t r = 0; r < count; ++r)
			record.results.push_back(readComponentValueType(stream));
		uint8_t present = 0, value = 0;
		stream >> present;
		if (present > 1)
			refuse("invalid canon async flag in a typed chunk");
		if (present == 1) {
			stream >> value;
			if (value > 1)
				refuse("invalid canon async flag in a typed chunk");
			record.async = value == 1;
		}
		stream >> present;
		if (present > 1)
			refuse("invalid canon shared flag in a typed chunk");
		if (present == 1) {
			stream >> value;
			if (value > 1)
				refuse("invalid canon shared flag in a typed chunk");
			record.shared = value == 1;
		}
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

std::vector<ValueDecl> decodeValues(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<ValueDecl> records;
	records.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		ValueDecl record;
		record.type = readComponentValueType(stream);
		stream >> record.encodedLength;
		// One byte per element, so the row block bounds the payload.
		checkCount(record.encodedLength, table);
		record.encoded.resize(record.encodedLength);
		if (record.encodedLength != 0)
			device.read(record.encoded.data(), 1, record.encodedLength);
		records.push_back(std::move(record));
	}
	expectRowsEnd(device, table);
	return records;
}

PortableComponentType readPortableType(const TypedTable& table, LittleReader& stream)
{
	PortableComponentType record;
	uint16_t kind = 0;
	uint8_t primitive = 0;
	stream >> kind >> record.flags >> primitive >> record.length;
	if (kind <= static_cast<uint16_t>(TypeKind::CoreImport)
			|| kind > static_cast<uint16_t>(TypeKind::ComponentResource))
		refuse("invalid component type kind in a typed chunk");
	record.kind = static_cast<TypeKind>(kind);
	record.primitive = static_cast<PrimitiveValueType>(primitive);

	uint32_t count = 0;
	stream >> count;
	checkCount(count, table);
	record.names.reserve(count);
	for (uint32_t i = 0; i < count; ++i)
		record.names.push_back(readString(table, stream));

	stream >> count;
	checkCount(count, table);
	record.children.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		PortableChild child;
		uint8_t tag = 0, childPrimitive = 0;
		stream >> tag >> childPrimitive >> child.index;
		if (tag > static_cast<uint8_t>(PortableChild::Kind::LocalIndex))
			refuse("invalid child slot in a typed chunk");
		child.kind = static_cast<PortableChild::Kind>(tag);
		child.primitive = static_cast<PrimitiveValueType>(childPrimitive);
		record.children.push_back(child);
	}

	stream >> record.paramCount;
	uint8_t opcode = 0, exact = 0, shared = 0, hasDestructor = 0, abstract = 0;
	stream >> opcode >> record.representation.heapType >> exact >> shared
			>> hasDestructor >> record.destructor >> abstract;
	if (exact > 1 || shared > 1 || hasDestructor > 1 || abstract > 1)
		refuse("invalid value-type flags in a typed chunk");
	record.representation.opcode = static_cast<ValueTypeCode>(opcode);
	record.representation.isExact = exact == 1;
	record.representation.isShared = shared == 1;
	record.hasDestructor = hasDestructor == 1;
	record.abstract = abstract == 1;
	return record;
}

// A type definition carries the definition kind the AST needs; the record kind
// alone cannot tell a `func` from a `type` (both are `func` records at the top
// level of a defined value type only by syntax).
bool definitionKindOf(TypeKind kind, ComponentTypeDef::Kind& out)
{
	switch (kind) {
	case TypeKind::ComponentFunc:
		out = ComponentTypeDef::Kind::Func;
		return true;
	case TypeKind::ComponentResource:
		out = ComponentTypeDef::Kind::Resource;
		return true;
	case TypeKind::ComponentComponent:
	case TypeKind::ComponentInstance:
		return false;
	default:
		out = ComponentTypeDef::Kind::DefinedValue;
		return true;
	}
}

std::vector<ComponentTypeDef> decodeTypes(const TypedTable& table, TypeStore& store)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<ComponentTypeDef> definitions;
	definitions.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		PortableComponentType record = readPortableType(table, stream);
		ComponentTypeDef definition;
		if (!definitionKindOf(record.kind, definition.kind))
			refuse("a component or instance type needs its declaration grammar");
		if (definition.kind == ComponentTypeDef::Kind::Resource) {
			// The validator resolves a resource from its AST payload, so rebuild it.
			ResourceType resource;
			resource.rep = record.representation;
			if (record.hasDestructor)
				resource.destructor = record.destructor;
			definition.declarations = resource;
		}
		PortableComponentGraph graph;
		graph.records.push_back(std::move(record));
		definition.id = store.internComponentGraph(graph);
		if (definition.id.isNone())
			refuse("a type record does not rebuild");
		definitions.push_back(std::move(definition));
	}
	expectRowsEnd(device, table);
	return definitions;
}

StorageType readStorageType(LittleReader& stream)
{
	StorageType storage;
	uint8_t packed = 0;
	stream >> packed;
	if (packed > 1)
		refuse("invalid storage flag in a typed chunk");
	storage.isPacked = packed == 1;
	storage.val = readCanonValueType(stream);
	return storage;
}

FieldType readFieldType(LittleReader& stream)
{
	FieldType field;
	field.storageType = readStorageType(stream);
	uint8_t mutability = 0;
	stream >> mutability;
	if (mutability > 1)
		refuse("invalid field mutability in a typed chunk");
	field.isMutable = mutability == 1;
	return field;
}

Subtype readSubtype(const TypedTable& table, LittleReader& stream)
{
	Subtype subtype{};
	uint8_t isFinal = 0, isShared = 0, hasDescriptor = 0, hasDescribes = 0, tag = 0;
	stream >> isFinal >> isShared;
	if (isFinal > 1 || isShared > 1)
		refuse("invalid subtype flags in a typed chunk");
	subtype.isFinal = isFinal == 1;
	subtype.isShared = isShared == 1;

	uint32_t count = 0, index = 0;
	stream >> count;
	checkCount(count, table);
	subtype.supertypeIndices.reserve(count);
	for (uint32_t i = 0; i < count; ++i) {
		stream >> index;
		subtype.supertypeIndices.push_back(index);
	}
	stream >> hasDescriptor >> index;
	if (hasDescriptor > 1)
		refuse("invalid descriptor flag in a typed chunk");
	if (hasDescriptor == 1)
		subtype.descriptorIndex = index;
	stream >> hasDescribes >> index;
	if (hasDescribes > 1)
		refuse("invalid describes flag in a typed chunk");
	if (hasDescribes == 1)
		subtype.describesIndex = index;

	stream >> tag;
	switch (tag) {
	case 0: {
		FuncType func;
		stream >> count;
		checkCount(count, table);
		func.params.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
			func.params.push_back(readStorageType(stream));
		stream >> count;
		checkCount(count, table);
		func.results.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
			func.results.push_back(readStorageType(stream));
		subtype.composite = std::move(func);
		break;
	}
	case 1: {
		StructType structure;
		stream >> count;
		checkCount(count, table);
		structure.fields.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
			structure.fields.push_back(readFieldType(stream));
		subtype.composite = std::move(structure);
		break;
	}
	case 2: {
		ArrayType array;
		array.elementType = readFieldType(stream);
		subtype.composite = array;
		break;
	}
	case 3: {
		ContType cont;
		stream >> cont.functionTypeIndex;
		subtype.composite = cont;
		break;
	}
	default:
		refuse("invalid composite type tag in a typed chunk");
	}
	return subtype;
}

std::vector<CoreTypeDef> decodeCoreTypes(const TypedTable& table)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	std::vector<CoreTypeDef> definitions;
	definitions.reserve(table.count);
	for (uint32_t i = 0; i < table.count; ++i) {
		CoreTypeDef definition;
		uint8_t kind = 0, isRecGroup = 0;
		stream >> kind >> isRecGroup;
		if (kind > static_cast<uint8_t>(CoreTypeDef::Kind::ModuleType) || isRecGroup > 1)
			refuse("invalid core type kind in a typed chunk");
		definition.kind = static_cast<CoreTypeDef::Kind>(kind);
		if (definition.kind != CoreTypeDef::Kind::RecType)
			refuse("a core module type needs its declaration grammar");
		definition.recType.isRecGroup = isRecGroup == 1;
		uint32_t count = 0;
		stream >> count;
		if (count == 0 || count > table.rows.size())
			refuse("a core type definition has no member in a typed chunk");
		definition.recType.subtypes.reserve(count);
		for (uint32_t m = 0; m < count; ++m)
			definition.recType.subtypes.push_back(readSubtype(table, stream));
		definitions.push_back(std::move(definition));
	}
	expectRowsEnd(device, table);
	return definitions;
}

std::unique_ptr<Module> decodeModule(const TypedTable& table, WASM::Store& store,
			std::vector<std::byte>& image)
{
	ConstBufferDevice device(table.rows);
	LittleReader stream(device);
	MemoryDevice rebuilt(Elv::Io::Mode::WRITE);
	static const uint8_t preamble[8] = { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 };
	rebuilt.write(preamble, 1, sizeof(preamble));
	for (uint32_t i = 0; i < table.count; ++i) {
		uint8_t id = 0;
		uint32_t size = 0;
		stream >> id >> size;
		// One byte per element, so the chunk bounds every section body.
		checkCount(size, table);
		rebuilt.write(&id, 1, 1);
		// The size is a LEB128 in a core module, so encode it as one.
		uint32_t left = size;
		do {
			uint8_t byte = static_cast<uint8_t>(left & 0x7F);
			left >>= 7;
			if (left != 0)
				byte |= 0x80;
			rebuilt.write(&byte, 1, 1);
		} while (left != 0);
		if (size != 0) {
			std::vector<std::byte> body(size);
			device.read(body.data(), 1, size);
			rebuilt.write(body.data(), 1, size);
		}
	}
	expectRowsEnd(device, table);
	image = rebuilt.getBuffer();
	ConstBufferDevice moduleDevice(image);
	return Module::parseNested(moduleDevice, image.size(), store);
}

// Appends one typed chunk to a component, mirroring the parser's
// `definitions` bookkeeping for that section kind.
void applyTypedChunk(ChunkKind kind, std::span<const std::byte> payload,
		Component& component, ComponentSection& section)
{
	const TypedTable table = openTyped(payload);
	switch (kind) {
	case ChunkKind::CoreInstances: {
		std::vector<CoreInstance> records = decodeCoreInstances(table);
		for (CoreInstance& record : records) {
			component.coreInstances.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::CoreInstance,
				static_cast<uint32_t>(component.coreInstances.size() - 1) });
		}
		break;
	}
	case ChunkKind::Instances: {
		std::vector<ComponentInstance> records = decodeInstances(table);
		for (ComponentInstance& record : records) {
			component.instances.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Instance,
				static_cast<uint32_t>(component.instances.size() - 1) });
		}
		break;
	}
	case ChunkKind::Aliases: {
		std::vector<Alias> records = decodeAliases(table);
		for (Alias& record : records) {
			component.aliases.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Alias,
				static_cast<uint32_t>(component.aliases.size() - 1) });
		}
		break;
	}
	case ChunkKind::Starts: {
		std::vector<Start> records = decodeStarts(table);
		for (Start& record : records) {
			component.starts.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Start,
				static_cast<uint32_t>(component.starts.size() - 1) });
		}
		break;
	}
	case ChunkKind::Imports: {
		std::vector<ImportDecl> records = decodeImports(table);
		for (ImportDecl& record : records) {
			component.imports.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Import,
				static_cast<uint32_t>(component.imports.size() - 1) });
		}
		break;
	}
	case ChunkKind::Exports: {
		std::vector<ComponentExport> records = decodeExports(table);
		for (ComponentExport& record : records) {
			component.exports.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Export,
				static_cast<uint32_t>(component.exports.size() - 1) });
		}
		break;
	}
	case ChunkKind::Canons: {
		std::vector<Canon> records = decodeCanons(table);
		for (Canon& record : records) {
			component.canons.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Canon,
				static_cast<uint32_t>(component.canons.size() - 1) });
		}
		break;
	}
	case ChunkKind::Values: {
		std::vector<ValueDecl> records = decodeValues(table);
		for (ValueDecl& record : records) {
			component.values.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Value,
				static_cast<uint32_t>(component.values.size() - 1) });
		}
		break;
	}
	case ChunkKind::NestedComponents:
		refuse("a nested component chunk is decoded by the container codec");
	case ChunkKind::TypeDefs: {
		std::vector<ComponentTypeDef> records = decodeTypes(table,
				component.store().types().store());
		for (ComponentTypeDef& record : records) {
			component.types.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::Type,
				static_cast<uint32_t>(component.types.size() - 1) });
		}
		break;
	}
	case ChunkKind::CoreTypes: {
		std::vector<CoreTypeDef> records = decodeCoreTypes(table);
		for (CoreTypeDef& record : records) {
			component.coreTypes.push_back(std::move(record));
			component.definitions.push_back({ ComponentDefinitionKind::CoreType,
				static_cast<uint32_t>(component.coreTypes.size() - 1) });
		}
		break;
	}
	case ChunkKind::Modules: {
		// Keep the rebuilt module image: a core module retains no bytes of its
		// own, and a re-encode without the source artifact needs them.
		std::vector<std::byte> image;
		component.coreModules.push_back(decodeModule(table, component.store(), image));
		section.size = static_cast<uint32_t>(image.size());
		section.data.assign(reinterpret_cast<const uint8_t*>(image.data()),
				reinterpret_cast<const uint8_t*>(image.data()) + image.size());
		component.definitions.push_back({ ComponentDefinitionKind::CoreModule,
			static_cast<uint32_t>(component.coreModules.size() - 1) });
		break;
	}
	case ChunkKind::RawSection:
		refuse("a raw chunk reached the typed decoder");
	}
}
} // namespace

// A core module stops being an opaque blob and becomes its sections: each one
// length-prefixed and bounded by the chunk, in file order. The preamble is not
// stored — it is implied — and the decoder rebuilds the byte stream and hands it
// to the engine's own module parser, so the two cannot disagree.
std::vector<std::byte> encodeModule(const Module& module,
		std::span<const std::byte> artifactBytes)
{
	MemoryDevice rowsDevice(Elv::Io::Mode::WRITE);
	LittleWriter rows(rowsDevice);
	for (const Section& section : module.sections) {
		if (section.offset > artifactBytes.size()
				|| section.size > artifactBytes.size() - section.offset)
			refuse("a core module section lies outside its own bytes");
		rows << static_cast<uint8_t>(section.type) << section.size;
		if (section.size != 0)
			rowsDevice.write(artifactBytes.data() + section.offset, 1, section.size);
	}
	const PoolWriter pool;
	return typedPayload(static_cast<uint32_t>(module.sections.size()), pool,
			rowsDevice.getBuffer());
}

// Assembles the ELF64 dialect around already framed chunks. Everything
// artifact-specific is in `framed` and in the note: a component and a core
// module differ only in their chunk kinds and in `kind`.
std::vector<std::byte> assembleContainer(std::vector<FramedChunk> framed,
		ArtifactKind kind, const Elv::Util::Hash128& sourceHash,
		const Elv::Util::Hash128& representationHash)
{
	ContainerNote note;
	note.kind = kind;
	note.sourceHash = sourceHash;
	note.representationHash = representationHash;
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

	// 1b. A kind with a typed form is only encoded when the component holds
	//     exactly one section of it; two sections of one kind stay raw.
	std::size_t nestedCursor = 0;
	std::size_t moduleCursor = 0;
	std::vector<std::size_t> sectionCounts(
			static_cast<std::size_t>(ComponentSectionType::Value) + 1, 0);
	for (const ComponentSection& section : component.sections)
		++sectionCounts[static_cast<std::size_t>(section.type)];

	// 2. Frame every chunk and fold the representation hash over its payloads.
	Fnv1a128 representation;
	std::vector<FramedChunk> framed;
	framed.reserve(payloads.size());
	for (std::size_t i = 0; i < payloads.size(); ++i) {
		const ComponentSectionType type = component.sections[i].type;
		ChunkKind kind = typedKindFor(type,
				sectionCounts[static_cast<std::size_t>(type)] == 1);
		// A type section is only typed when every definition is one the parser
		// interned; a component or instance type keeps its declaration AST.
		if (kind == ChunkKind::TypeDefs && !canEncodeTypes(component))
			kind = ChunkKind::RawSection;
		// Likewise a core type section: only a recursive group still carrying its
		// parser AST is encodable.
		if (kind == ChunkKind::CoreTypes && !canEncodeCoreTypes(component))
			kind = ChunkKind::RawSection;
		std::vector<std::byte> payload;
		switch (kind) {
		case ChunkKind::CoreInstances:
			payload = encodeCoreInstances(component.coreInstances);
			break;
		case ChunkKind::Instances:
			payload = encodeInstances(component.instances);
			break;
		case ChunkKind::Aliases:
			payload = encodeAliases(component.aliases);
			break;
		case ChunkKind::Starts:
			payload = encodeStarts(component.starts);
			break;
		case ChunkKind::Imports:
			payload = encodeImports(component.imports);
			break;
		case ChunkKind::Exports:
			payload = encodeExports(component.exports);
			break;
		case ChunkKind::Canons:
			payload = encodeCanons(component.canons);
			break;
		case ChunkKind::Values:
			payload = encodeValues(component.values);
			break;
		case ChunkKind::TypeDefs:
			payload = encodeTypes(component, component.store().types().store());
			break;
		case ChunkKind::CoreTypes:
			payload = encodeCoreTypes(component);
			break;
		case ChunkKind::Modules:
			if (moduleCursor >= component.coreModules.size())
				refuse("a core module section has no parsed module");
			// A module parsed from this section's payload keeps payload-relative
			// section offsets, so the payload is what its bytes are sliced from.
			payload = encodeModule(*component.coreModules[moduleCursor++],
				std::span<const std::byte>(payloads[i].data(), payloads[i].size()));
			break;
		case ChunkKind::NestedComponents:
			if (nestedCursor >= component.components.size())
				refuse("a nested component section has no parsed component");
			// A nested component was parsed from this section's payload, so its
			// section offsets are relative to that payload, not to the file.
			payload = encodeComponent(*component.components[nestedCursor++],
				std::span<const std::byte>(payloads[i].data(), payloads[i].size()));
			break;
		case ChunkKind::RawSection:
			payload = std::move(payloads[i]);
			break;
		}
		representation.update(payload);
		framed.push_back(frameChunk(kind, type, payload));
	}

	return assembleContainer(std::move(framed), ArtifactKind::Component,
			Elv::Util::fnv1a128(artifactBytes), representation.finalize());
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
		if (kind > kMaxChunkKind)
			refuse("unknown chunk kind " + std::to_string(kind));
		if (reserved != 0)
			refuse("non-zero chunk reserved bytes");
		if (size != section.size - kChunkHeaderSize)
			refuse("a chunk's length disagrees with its section");
		if (sectionType > static_cast<uint8_t>(ComponentSectionType::Value))
			refuse("unknown component section type");

		ContainerChunk chunk;
		chunk.index = static_cast<uint32_t>(i);
		chunk.kind = static_cast<ChunkKind>(kind);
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
			const Managed::ContainerReader& reader, Store& store, unsigned depth)
	{
		if (depth > kMaxComponentNesting)
			Managed::refuse("nested container depth exceeds the limit");
		auto component = std::make_unique<Component>();
		component->store_ = &store;
		component->version = kComponentVersion;
		component->layer = kComponentLayer;
		for (const Managed::ContainerChunk& chunk : reader.chunks()) {
			const std::span<const std::byte> payload = reader.payload(chunk);
			ComponentSection section;
			section.type = chunk.type;
			section.size = static_cast<uint32_t>(payload.size());
			section.offset = 0;
			if (chunk.kind == Managed::ChunkKind::RawSection) {
				std::vector<uint8_t> body(payload.size());
				if (!payload.empty())
					std::memcpy(body.data(), payload.data(), payload.size());
				// Retained so a decoded component can be encoded again without the
				// source artifact; the parser consumes the copy it is handed.
				section.data = body;
				component->parseSectionPayload(section, std::move(body), 0);
			} else if (chunk.kind == Managed::ChunkKind::NestedComponents) {
				const Managed::ContainerReader nested(payload);
				component->components.push_back(decode(nested, store, depth + 1));
				component->definitions.push_back({ ComponentDefinitionKind::Component,
					static_cast<uint32_t>(component->components.size() - 1) });
			} else {
				Managed::applyTypedChunk(chunk.kind, payload, *component, section);
			}
			component->sections.push_back(std::move(section));
		}
		// A nested component is validated by the tree: it may hold an outer
		// alias that only resolves against its parent, so validating it alone
		// would reject a component the artifact itself accepts.
		if (depth == 0)
			component->validate();
		return component;
	}
};

namespace Managed {

std::unique_ptr<Component> decodeComponent(
		std::span<const std::byte> containerBytes, Store& store)
{
	const ContainerReader reader(containerBytes);
	return ManagedContainerCodec::decode(reader, store, 0);
}

} // namespace Managed
} // namespace WASM
