#include <catch2/catch_all.hpp>

#include "WasmBase/WasmArtifact.hpp"
#include "WasmBase/WasmComponent.hpp"
#include "WasmBase/WasmManagedContainer.hpp"
#include "WasmBase/WasmStore.hpp"

#include <Euphemy/Io/EuphConstBufferDevice.hpp>

#include "helper.hpp"

#include <algorithm>
#include <cstddef>
#include <algorithm>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace {

// A fixture is the file's bytes, the store that owns the artifact's types, and
// the parsed artifact. Member order is the destruction order, so the artifact
// goes before the store it points into.
class Fixture {
public:
	explicit Fixture(const std::string& name)
		: bytes_(readFileBytes(std::string(WASM_TEST_DIR) + name + ".wasm"))
	{
		Euph::Io::ConstBufferDevice device(bytes_);
		artifact_ = WASM::Artifact::parse(device, store_);
	}

	const std::vector<std::byte>& bytes() const { return bytes_; }
	WASM::Artifact& artifact() { return *artifact_; }
	WASM::Component& component() { return *artifact_->asComponent(); }

private:
	std::vector<std::byte> bytes_;
	WASM::Store store_;
	std::unique_ptr<WASM::Artifact> artifact_;
};

uint16_t littleEndian16(const std::vector<std::byte>& bytes, std::size_t at)
{
	REQUIRE(bytes.size() >= at + 2);
	return static_cast<uint16_t>(std::to_integer<uint8_t>(bytes[at]))
			| static_cast<uint16_t>(std::to_integer<uint8_t>(bytes[at + 1]) << 8);
}

// The note is the third section and its descriptor starts 12 + 8 bytes into it;
// locating it by its fixed header keeps the test independent of the offsets.
std::size_t findNote(const std::vector<std::byte>& container)
{
	static const uint8_t signature[12] = { 8, 0, 0, 0, 48, 0, 0, 0, 1, 0, 0, 0 };
	for (std::size_t at = 0; at + sizeof(signature) <= container.size(); ++at) {
		bool match = true;
		for (std::size_t i = 0; i < sizeof(signature); ++i) {
			if (std::to_integer<uint8_t>(container[at + i]) != signature[i]) {
				match = false;
				break;
			}
		}
		if (match)
			return at;
	}
	FAIL("the container carries no WASMJIT note");
	return 0;
}

} // namespace

TEST_CASE("managed container: a packed component decodes to the same model",
"[managed-container]")
{
	for (const char* name : { "component_abi", "component_embed", "component_nested",
				"component_export_surface", "component_coreinline", "component_instanceinline",
				"component_runtime_string_encodings" }) {
		SECTION(name) {
			Fixture fixture(name);
			REQUIRE(fixture.artifact().isComponent());
			WASM::Component& original = fixture.component();

			const std::vector<std::byte> container =
					WASM::Managed::encodeComponent(original, fixture.bytes());
			REQUIRE(WASM::Managed::looksLikeContainer(container));

			const WASM::Managed::ContainerReader reader(container);
			CHECK(reader.note().kind == WASM::ArtifactKind::Component);
			REQUIRE(reader.chunks().size() == original.sections.size());

			WASM::Store store;
			const auto decoded = WASM::Managed::decodeComponent(container, store);
			REQUIRE(decoded != nullptr);

			CHECK(decoded->sections.size() == original.sections.size());
			for (std::size_t i = 0; i < original.sections.size(); ++i) {
				INFO("section " << i);
				CHECK(decoded->sections[i].type == original.sections[i].type);
				// A raw chunk carries the body, so its size survives; a typed chunk
				// replaces the body, so only the type is comparable.
				if (reader.chunks()[i].kind == WASM::Managed::ChunkKind::RawSection)
					CHECK(decoded->sections[i].size == original.sections[i].size);
			}
			CHECK(decoded->coreModules.size() == original.coreModules.size());
			CHECK(decoded->components.size() == original.components.size());
			CHECK(decoded->imports.size() == original.imports.size());
			CHECK(decoded->exports.size() == original.exports.size());
			CHECK(decoded->coreInstances.size() == original.coreInstances.size());
			CHECK(decoded->instances.size() == original.instances.size());
			CHECK(decoded->aliases.size() == original.aliases.size());
			CHECK(decoded->starts.size() == original.starts.size());
			CHECK(decoded->canons.size() == original.canons.size());
			// The string pool is the only place a name can be lost: compare every one.
			const std::size_t imports = std::min(original.imports.size(), decoded->imports.size());
			for (std::size_t i = 0; i < imports; ++i)
				CHECK(decoded->imports[i].name.name == original.imports[i].name.name);
			const std::size_t exports = std::min(original.exports.size(), decoded->exports.size());
			for (std::size_t i = 0; i < exports; ++i)
				CHECK(decoded->exports[i].name.name == original.exports[i].name.name);
			CHECK(decoded->definitions.size() == original.definitions.size());
			CHECK(decoded->componentName() == original.componentName());
			// validate() already ran inside the decoder; a second call is a no-op.
			CHECK_NOTHROW(decoded->validate());
		}
	}
}

TEST_CASE("managed container: encoding the same component twice is byte-identical",
"[managed-container]")
{
	Fixture fixture("component_embed");
	const auto first = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	const auto second = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	CHECK(first == second);
}

TEST_CASE("managed container: the envelope is an ELF64 section table",
"[managed-container]")
{
	Fixture fixture("component_abi");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	REQUIRE(container.size() >= 64);

	CHECK(std::to_integer<uint8_t>(container[0]) == 0x7F);
	CHECK(std::to_integer<uint8_t>(container[1]) == 'E');
	CHECK(std::to_integer<uint8_t>(container[2]) == 'L');
	CHECK(std::to_integer<uint8_t>(container[3]) == 'F');
	CHECK(std::to_integer<uint8_t>(container[4]) == 2); // ELFCLASS64
	CHECK(std::to_integer<uint8_t>(container[5]) == 1); // ELFDATA2LSB
	CHECK(littleEndian16(container, 16) == 1); // ET_REL
	CHECK(littleEndian16(container, 18) == 0); // EM_NONE
	CHECK(littleEndian16(container, 54) == 0); // e_phentsize: no program headers
	CHECK(littleEndian16(container, 56) == 0); // e_phnum
	CHECK(littleEndian16(container, 52) == 64); // e_ehsize
	CHECK(littleEndian16(container, 58) == 64); // e_shentsize
	CHECK(littleEndian16(container, 60) == fixture.component().sections.size() + 3);
	CHECK(littleEndian16(container, 62) == 1); // .shstrtab is section 1
}

TEST_CASE("managed container: a foreign or truncated file is refused", "[managed-container]")
{
	Fixture fixture("component_abi");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());

	CHECK_FALSE(WASM::Managed::looksLikeContainer(fixture.bytes()));
	CHECK_THROWS_WITH(WASM::Managed::ContainerReader(fixture.bytes()),
			Catch::Matchers::ContainsSubstring("not an ELF container"));

	const std::span<const std::byte> shortHead(container.data(), 40);
	CHECK_THROWS_WITH(WASM::Managed::ContainerReader(shortHead),
Catch::Matchers::ContainsSubstring("truncated ELF header"));

	const std::span<const std::byte> cut(container.data(), container.size() - 1);
	CHECK_THROWS(WASM::Managed::ContainerReader(cut));
}

TEST_CASE("managed container: a doctored chunk or note is refused", "[managed-container]")
{
	Fixture fixture("component_abi");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	const WASM::Managed::ContainerReader reader(container);
	REQUIRE_FALSE(reader.chunks().empty());
	const std::size_t chunkAt = static_cast<std::size_t>(reader.chunks()[0].offset);

	SECTION("a flipped payload byte fails the chunk checksum") {
		auto doctored = container;
		REQUIRE(doctored.size() > chunkAt + 16);
		doctored[chunkAt + 16] ^= std::byte{0xFF};
		CHECK_THROWS_WITH(WASM::Managed::ContainerReader(doctored),
Catch::Matchers::ContainsSubstring("fails its checksum"));
	}

	SECTION("an unknown chunk kind is refused") {
		auto doctored = container;
		doctored[chunkAt] = std::byte{200}; // above every known kind
		CHECK_THROWS_WITH(WASM::Managed::ContainerReader(doctored),
Catch::Matchers::ContainsSubstring("unknown chunk kind"));
	}

	SECTION("a chunk length that disagrees with its section is refused") {
		auto doctored = container;
		doctored[chunkAt + 8] = std::byte{2};
		CHECK_THROWS_WITH(WASM::Managed::ContainerReader(doctored),
Catch::Matchers::ContainsSubstring("length disagrees"));
	}

	SECTION("an unknown format major is refused") {
		auto doctored = container;
		const std::size_t noteAt = findNote(doctored);
		doctored[noteAt + 20] = std::byte{9}; // major, low byte
		CHECK_THROWS_WITH(WASM::Managed::ContainerReader(doctored),
Catch::Matchers::ContainsSubstring("unsupported container format major"));
	}
}

TEST_CASE("managed container: a decoded component encodes again without the source artifact",
"[managed-container]")
{
	Fixture fixture("component_embed");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());

	WASM::Store store;
	const auto decoded = WASM::Managed::decodeComponent(container, store);
	REQUIRE(decoded != nullptr);

	const auto again = WASM::Managed::encodeComponent(*decoded, std::span<const std::byte>{});
	const WASM::Managed::ContainerReader first(container);
	const WASM::Managed::ContainerReader second(again);
	REQUIRE(first.chunks().size() == second.chunks().size());

	for (std::size_t i = 0; i < first.chunks().size(); ++i) {
		INFO("chunk " << i);
		const auto before = first.payload(first.chunks()[i]);
		const auto after = second.payload(second.chunks()[i]);
		CHECK(first.chunks()[i].type == second.chunks()[i].type);
		REQUIRE(before.size() == after.size());
		CHECK(std::equal(before.begin(), before.end(), after.begin()));
	}
}

TEST_CASE("managed container: record-only sections are typed, whatever the fixture",
		"[managed-container]")
{
	for (const char* name : { "component_export_surface", "component_coreinline",
				"component_wasi_clock", "component_runtime_string_encodings" }) {
		SECTION(name) {
			Fixture fixture(name);
			const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
			const WASM::Managed::ContainerReader reader(container);

			// The encoder types a section only when the component holds one of its kind;
			// a second section of the same kind stays raw, so the rule is the assertion.
			std::vector<std::size_t> counts(13, 0);
			for (const auto& chunk : reader.chunks())
				++counts[static_cast<std::size_t>(chunk.type)];

			// A type section is typed only when every definition is one the parser
			// interned; a component or instance type keeps its declaration AST.
			bool typesTyped = true;
			for (const auto& definition : fixture.component().types)
				typesTyped = typesTyped && !definition.id.isNone()
						&& definition.kind != WASM::ComponentTypeDef::Kind::Component
						&& definition.kind != WASM::ComponentTypeDef::Kind::Instance;

			// A core type section is typed only when every definition is a recursive
			// group that still carries its parser AST.
			bool coreTypesTyped = true;
			for (const auto& definition : fixture.component().coreTypes)
				coreTypesTyped = coreTypesTyped
						&& definition.kind == WASM::CoreTypeDef::Kind::RecType
						&& !definition.recType.subtypes.empty();

			std::size_t typed = 0;
			for (const auto& chunk : reader.chunks()) {
				INFO("section " << int(chunk.type) << " kind " << int(chunk.kind));
				const bool unique = counts[static_cast<std::size_t>(chunk.type)] == 1;
				const auto expected = [unique](WASM::Managed::ChunkKind kind) {
					return unique ? kind : WASM::Managed::ChunkKind::RawSection;
				};
				switch (chunk.type) {
				case WASM::ComponentSectionType::CoreInstance:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::CoreInstances));
					break;
				case WASM::ComponentSectionType::Instance:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Instances));
					break;
				case WASM::ComponentSectionType::Alias:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Aliases));
					break;
				case WASM::ComponentSectionType::Start:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Starts));
					break;
				case WASM::ComponentSectionType::Import:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Imports));
					break;
				case WASM::ComponentSectionType::Export:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Exports));
					break;
				case WASM::ComponentSectionType::Canon:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Canons));
					break;
				case WASM::ComponentSectionType::Value:
					CHECK(chunk.kind == expected(WASM::Managed::ChunkKind::Values));
					break;
				case WASM::ComponentSectionType::CoreModule:
					// One module per section, so this kind never needs the uniqueness rule.
					CHECK(chunk.kind == WASM::Managed::ChunkKind::Modules);
					break;
				case WASM::ComponentSectionType::CoreType:
					CHECK(chunk.kind == (unique && coreTypesTyped
							? WASM::Managed::ChunkKind::CoreTypes
							: WASM::Managed::ChunkKind::RawSection));
					break;
				case WASM::ComponentSectionType::Type:
					CHECK(chunk.kind == (unique && typesTyped
							? WASM::Managed::ChunkKind::TypeDefs
							: WASM::Managed::ChunkKind::RawSection));
					break;
				default:
					CHECK(chunk.kind == WASM::Managed::ChunkKind::RawSection);
					break;
				}
				if (chunk.kind == WASM::Managed::ChunkKind::RawSection)
					continue;
				++typed;
				// A typed payload is a table, not the section body.
				CHECK(reader.payload(chunk).size()
						!= fixture.component().sections[chunk.index].size);
			}
			CHECK(typed > 0);
		}
	}
}

TEST_CASE("managed container: a nested component is its own container",
		"[managed-container]")
{
	Fixture fixture("component_nested");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	const WASM::Managed::ContainerReader reader(container);

	std::size_t nested = 0;
	for (const auto& chunk : reader.chunks()) {
		if (chunk.kind != WASM::Managed::ChunkKind::NestedComponents)
			continue;
		++nested;
		const auto payload = reader.payload(chunk);
		// The chunk is a whole container, not a component body.
		CHECK(WASM::Managed::looksLikeContainer(payload));
		const WASM::Managed::ContainerReader inner(payload);
		CHECK(inner.note().kind == WASM::ArtifactKind::Component);
		CHECK_FALSE(inner.chunks().empty());
	}
	CHECK(nested > 0);
}

TEST_CASE("managed container: a mutated container is refused, never fatal",
		"[managed-container]")
{
	Fixture fixture("component_export_surface");
	const auto container = WASM::Managed::encodeComponent(fixture.component(), fixture.bytes());
	REQUIRE(container.size() > 128);

	// MWA-3's hostile-input seed: every single-byte flip and a truncation sweep.
	// The property is precise rather than blanket: a flip **inside a chunk payload**
	// is always refused (checksum, then representation hash), while a flip in
	// padding or in an advisory note field may survive — those bytes are not part
	// of the representation, and pretending otherwise would be the wrong assertion.
	const WASM::Managed::ContainerReader reader(container);
	std::vector<std::pair<std::size_t, std::size_t>> payloads;
	for (const auto& chunk : reader.chunks())
		payloads.push_back({ static_cast<std::size_t>(chunk.offset) + 16,
				static_cast<std::size_t>(chunk.offset) + 16 + chunk.size });

	std::size_t insideRejected = 0, insideAccepted = 0, outsideAccepted = 0;
	for (std::size_t at = 0; at < container.size(); ++at) {
		bool inside = false;
		for (const auto& range : payloads)
			inside = inside || (at >= range.first && at < range.second);
		auto mutated = container;
		mutated[at] ^= std::byte{0x01};
		bool ok = false;
		try {
			const WASM::Managed::ContainerReader changed(mutated);
			WASM::Store store;
			WASM::Managed::decodeComponent(mutated, store);
			ok = true;
		} catch (const std::exception&) {
			ok = false;
		}
		if (inside) {
			if (ok)
				++insideAccepted;
			else
				++insideRejected;
		} else if (ok) {
			++outsideAccepted;
		}
	}
	CHECK(insideAccepted == 0);
	CHECK(insideRejected > 0);
	// Informational: the bytes that are not part of the representation.
	WARN("accepted outside payloads: " << outsideAccepted << " of " << container.size());
	for (std::size_t length = 0; length < container.size(); length += 97) {
		const std::span<const std::byte> cut(container.data(), length);
		INFO("truncated at " << length);
		CHECK_THROWS(WASM::Managed::ContainerReader(cut));
	}
}
