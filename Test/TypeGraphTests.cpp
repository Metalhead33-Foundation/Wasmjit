#include <catch2/catch_all.hpp>

#include "WasmBase/WasmArtifact.hpp"
#include "WasmBase/WasmComponent.hpp"
#include "WasmBase/WasmManagedContainer.hpp"
#include "WasmBase/WasmStore.hpp"
#include "WasmBase/WasmTypeStore.hpp"

#include <Euphemy/Io/EuphConstBufferDevice.hpp>

#include "helper.hpp"

#include <cstddef>
#include <filesystem>
#include <sstream>
#include <memory>
#include <string>
#include <vector>

namespace {

// The file's bytes, the store that owns the artifact's types, and the parsed
// component. Member order is the destruction order.
class Fixture {
public:
	explicit Fixture(const std::string& name)
		: bytes_(readFileBytes(std::string(WASM_TEST_DIR) + name + ".wasm"))
	{
		Euph::Io::ConstBufferDevice device(bytes_);
		artifact_ = WASM::Artifact::parse(device, store_);
	}

	WASM::Store& store() { return store_; }
	WASM::Component& component() { return *artifact_->asComponent(); }

private:
	std::vector<std::byte> bytes_;
	WASM::Store store_;
	std::unique_ptr<WASM::Artifact> artifact_;
};

// A resource is nominal: two resources with the same representation are still
// different resources, so a graph carrying one cannot come back with the same
// identity (TYPE_MODEL §2.2, TM-9).
bool hasResource(const WASM::PortableComponentGraph& graph)
{
	for (const WASM::PortableComponentType& record : graph.records)
		if (record.kind == WASM::TypeKind::ComponentResource)
			return true;
	return false;
}

WASM::ComponentValueType primitive(WASM::PrimitiveValueType type)
{
	WASM::ComponentValueType value;
	value.kind = WASM::ComponentValueType::Kind::Primitive;
	value.primitive = type;
	return value;
}

WASM::ComponentValueType reference(WASM::TypeId id)
{
	WASM::ComponentValueType value;
	value.kind = WASM::ComponentValueType::Kind::TypeId;
	value.typeIndex = id.value;
	return value;
}

} // namespace

TEST_CASE("type graph: a record carries its fields without a TypeId", "[typegraph]")
{
	WASM::TypeStore store;
	std::vector<WASM::ComponentField> fields(2);
	fields[0].name = store.internString("first");
	fields[0].type = primitive(WASM::PrimitiveValueType::String);
	fields[1].name = store.internString("second");
	fields[1].type = primitive(WASM::PrimitiveValueType::U32);
	const WASM::TypeId record = store.addComponentRecord(fields);

	WASM::PortableComponentGraph graph;
	REQUIRE(store.portableComponentGraph(record, graph));
	REQUIRE(graph.records.size() == 1);
	const WASM::PortableComponentType& only = graph.records.back();
	CHECK(only.kind == WASM::TypeKind::ComponentRecord);
	CHECK(only.flags == 0);
	REQUIRE(only.names.size() == 2);
	CHECK(only.names[0] == "first");
	CHECK(only.names[1] == "second");
	REQUIRE(only.children.size() == 2);
	CHECK(only.children[0].kind == WASM::PortableChild::Kind::Primitive);
	CHECK(only.children[0].primitive == WASM::PrimitiveValueType::String);
	CHECK(only.children[1].primitive == WASM::PrimitiveValueType::U32);

	// A primitive stays inline: interning it as a record would change the key.
	CHECK(store.internComponentGraph(graph) == record);
}

TEST_CASE("type graph: a named child is emitted before the type that names it",
		"[typegraph]")
{
	WASM::TypeStore store;
	const WASM::TypeId list = store.addComponentList(primitive(WASM::PrimitiveValueType::U8));
	const WASM::TypeId record = store.addComponentRecord(
			std::vector<WASM::ComponentField>{
					{ store.internString("bytes"), reference(list) } });

	WASM::PortableComponentGraph graph;
	REQUIRE(store.portableComponentGraph(record, graph));
	REQUIRE(graph.records.size() == 2);
	CHECK(graph.records[0].kind == WASM::TypeKind::ComponentList);
	CHECK(graph.records[0].children.size() == 1);
	CHECK(graph.records[0].children[0].primitive == WASM::PrimitiveValueType::U8);
	CHECK(graph.records[1].kind == WASM::TypeKind::ComponentRecord);
	REQUIRE(graph.records[1].children.size() == 1);
	CHECK(graph.records[1].children[0].kind == WASM::PortableChild::Kind::Record);
	CHECK(graph.records[1].children[0].index == 0);

	CHECK(store.internComponentGraph(graph) == record);
}

TEST_CASE("type graph: a shared child is carried once", "[typegraph]")
{
	WASM::TypeStore store;
	const WASM::TypeId list = store.addComponentList(primitive(WASM::PrimitiveValueType::U16));
	const WASM::TypeId record = store.addComponentRecord(
std::vector<WASM::ComponentField>{
					{ store.internString("a"), reference(list) },
					{ store.internString("b"), reference(list) } });

	WASM::PortableComponentGraph graph;
	REQUIRE(store.portableComponentGraph(record, graph));
	CHECK(graph.records.size() == 2);
	CHECK(graph.records[1].children[0].index == 0);
	CHECK(graph.records[1].children[1].index == 0);
	CHECK(store.internComponentGraph(graph) == record);
}

TEST_CASE("type graph: a function keeps its parameter/result split", "[typegraph]")
{
	WASM::TypeStore store;
	std::vector<WASM::ComponentFuncParam> params(1);
	params[0].name = store.internString("count");
	params[0].type = primitive(WASM::PrimitiveValueType::U32);
	const std::vector<WASM::ComponentValueType> results{
			primitive(WASM::PrimitiveValueType::String) };
	const WASM::TypeId function = store.addComponentFunc(params, results, false);

	WASM::PortableComponentGraph graph;
	REQUIRE(store.portableComponentGraph(function, graph));
	REQUIRE(graph.records.size() == 1);
	const WASM::PortableComponentType& only = graph.records.back();
	CHECK(only.kind == WASM::TypeKind::ComponentFunc);
	CHECK(only.paramCount == 1);
	REQUIRE(only.children.size() == 2);
	CHECK(only.children[0].primitive == WASM::PrimitiveValueType::U32);
	CHECK(only.children[1].primitive == WASM::PrimitiveValueType::String);
	REQUIRE(only.names.size() == 2);
	CHECK(only.names[0] == "count");

	CHECK(store.internComponentGraph(graph) == function);
}

TEST_CASE("type graph: a core type is not a component type", "[typegraph]")
{
	WASM::TypeStore store;
	WASM::CanonicalType type;
	type.kind = WASM::CanonTypeKind::Func;
	const WASM::TypeId core = store.appendCore(type);

	WASM::PortableComponentGraph graph;
	CHECK_FALSE(store.portableComponentGraph(core, graph));
	CHECK(graph.records.empty());
	CHECK(store.internComponentGraph(graph).isNone());
}

TEST_CASE("type graph: every validated component type graphs and rebuilds",
"[typegraph]")
{
	std::size_t rebuilt = 0;
	std::size_t nominal = 0;
	for (const char* name : { "component_abi", "component_embed", "component_export_surface",
"component_coreinline", "component_instanceinline", "component_nested",
"component_runtime_string_encodings" }) {
		SECTION(name) {
			Fixture fixture(name);
			WASM::Component& component = fixture.component();
			component.validate();
			WASM::TypeStore& store = fixture.store().types().store();
			// A component may legitimately define no type of its own.

			std::size_t closed = 0;
			for (const WASM::TypeId id : component.localTypeIds) {
				// kNone is an open type: its identity is a scheme, not a record.
				if (id.isNone())
					continue;
				++closed;
				INFO(name << " type " << id.value);
				WASM::PortableComponentGraph graph;
				REQUIRE(store.portableComponentGraph(id, graph));
				REQUIRE(!graph.records.empty());
				CHECK(graph.records.back().kind == store.record(id).kind);
				for (const WASM::PortableComponentType& record : graph.records)
					for (const WASM::PortableChild& child : record.children)
						if (child.kind == WASM::PortableChild::Kind::Record)
							CHECK(child.index < graph.records.size());
				if (hasResource(graph)) {
					++nominal;
					continue;
				}
				CHECK(store.internComponentGraph(graph) == id);
				++rebuilt;
			}
			// Every closed type either rebuilt to its own identity or carried a
			// resource, which is nominal and cannot.
			CHECK(rebuilt + nominal == closed);
			WARN("rebuilt " << rebuilt << " types; " << nominal
				<< " carried a nominal resource and were not rebuilt");
		}
	}
}

// The corpus is the real oracle: the seven fixtures own a handful of component
// types between them, while the corpus owns the ones with resources, variants,
// tuples and nested declarations.
TEST_CASE("type graph: the corpus graphs and rebuilds every closed type",
		"[typegraph][component-corpus]")
{
	const std::filesystem::path root =
			std::filesystem::path(WASM_TESTSUITE_DIR) / "component-corpus";
	const std::filesystem::path manifest = root / "manifest.tsv";
	if (!std::filesystem::exists(manifest))
		SKIP("the component corpus was not generated (CM-9a needs wasm-tools at build time)");

	std::vector<std::string> accepted;
	{
		std::istringstream stream(readTextFile(manifest.string()));
		std::string line;
		while (std::getline(stream, line)) {
			const std::size_t tab = line.find('\t');
			const std::size_t next = tab == std::string::npos ? line.size()
					: line.find('\t', tab + 1);
			if (line.compare(0, 6, "accept") == 0)
				accepted.push_back(line.substr(tab + 1, next - tab - 1));
		}
	}
	REQUIRE(!accepted.empty());

	std::size_t components = 0, graphs = 0, rebuilt = 0, nominal = 0;
	std::size_t open = 0, invalid = 0;
	for (const std::string& artifactName : accepted) {
		const std::vector<std::byte> bytes =
				readFileBytes((root / artifactName).string());
		WASM::Store store;
		Euph::Io::ConstBufferDevice device(bytes);
		std::shared_ptr<WASM::Artifact> artifact;
		try {
			artifact = WASM::Artifact::parse(device, store);
		} catch (const std::exception&) {
			continue; // the verdict test owns parse disagreements, not this one
		}
		if (!artifact || !artifact->asComponent())
			continue;
		WASM::Component& component = *artifact->asComponent();
		try {
			component.validate();
		} catch (const std::exception&) {
			++invalid; // CM-11's subject: the corpus is not all validatable yet
			continue;
		}
		++components;
		WASM::TypeStore& types = store.types().store();
		for (const WASM::TypeId id : component.localTypeIds) {
			if (id.isNone()) {
				++open;
				continue;
			}
			INFO(artifactName << " type " << id.value);
			WASM::PortableComponentGraph graph;
			REQUIRE(types.portableComponentGraph(id, graph));
			++graphs;
			if (hasResource(graph)) {
				// Nominal identity cannot survive a structural rebuild, but the shape
				// must: rebuild it and graph the result again.
				++nominal;
				const WASM::TypeId rebuiltId = types.internComponentGraph(graph);
				REQUIRE_FALSE(rebuiltId.isNone());
				CHECK(types.record(rebuiltId).kind == types.record(id).kind);
				WASM::PortableComponentGraph again;
				REQUIRE(types.portableComponentGraph(rebuiltId, again));
				CHECK(again.records.size() == graph.records.size());
				continue;
			}
			CHECK(types.internComponentGraph(graph) == id);
			++rebuilt;
		}
	}

	REQUIRE(components > 0);
	CHECK(graphs > 0);
	CHECK(rebuilt + nominal == graphs);
	WARN("corpus: " << components << " components, " << graphs << " closed types, "
			<< rebuilt << " rebuilt, " << nominal << " nominal, " << open << " open, "
			<< invalid << " not yet validatable");
}

// A type section is syntax: its children are local type indices. The parser
// interns DefinedValue/Func/Resource definitions before validation, so a fresh
// component still carries them with local-index children.
TEST_CASE("type graph: a pre-validation definition graphs as syntax", "[typegraph]")
{
	std::size_t checked = 0;
	for (const char* name : { "component_abi", "component_export_surface",
				"component_coreinline", "component_runtime_string_encodings" }) {
		INFO(name);
		Fixture fixture(name);
		WASM::Component& component = fixture.component();
		WASM::TypeStore& store = fixture.store().types().store();
		for (const WASM::ComponentTypeDef& definition : component.types) {
			// A component or instance type keeps its declaration AST instead.
			if (definition.id.isNone())
				continue;
			INFO(name << " definition " << definition.id.value);
			WASM::PortableComponentGraph graph;
			REQUIRE(store.portableComponentGraph(definition.id, graph,
					WASM::PortableMode::Syntax));
			++checked;

			// Rebuilding a syntax graph does not intern (a local index must not be),
			// so the oracle is the shape, not the identity.
			const WASM::TypeId rebuilt = store.internComponentGraph(graph);
			REQUIRE_FALSE(rebuilt.isNone());
			WASM::PortableComponentGraph again;
			REQUIRE(store.portableComponentGraph(rebuilt, again, WASM::PortableMode::Syntax));
			REQUIRE(again.records.size() == graph.records.size());
			for (std::size_t i = 0; i < graph.records.size(); ++i) {
				CHECK(again.records[i].kind == graph.records[i].kind);
				REQUIRE(again.records[i].children.size() == graph.records[i].children.size());
				CHECK(again.records[i].names == graph.records[i].names);
				for (std::size_t c = 0; c < graph.records[i].children.size(); ++c) {
					CHECK(again.records[i].children[c].kind
							== graph.records[i].children[c].kind);
					CHECK(again.records[i].children[c].index
							== graph.records[i].children[c].index);
				}
			}
		}
	}
	CHECK(checked > 0);
}

// The end-to-end oracle for every chunk kind at once: pack a component the way
// the codec does and decode it back into a fresh store, which re-validates it.
TEST_CASE("type graph: the corpus packs and unpacks", "[typegraph][component-corpus]")
{
	const std::filesystem::path root =
			std::filesystem::path(WASM_TESTSUITE_DIR) / "component-corpus";
	const std::filesystem::path manifest = root / "manifest.tsv";
	if (!std::filesystem::exists(manifest))
		SKIP("the component corpus was not generated");

	std::vector<std::string> accepted;
	{
		std::istringstream stream(readTextFile(manifest.string()));
		std::string line;
		while (std::getline(stream, line)) {
			const std::size_t tab = line.find('\t');
			const std::size_t next = tab == std::string::npos ? line.size()
					: line.find('\t', tab + 1);
			if (line.compare(0, 6, "accept") == 0)
				accepted.push_back(line.substr(tab + 1, next - tab - 1));
		}
	}
	REQUIRE(!accepted.empty());

	std::size_t packed = 0, unpacked = 0;
	std::vector<std::string> failures;
	for (const std::string& artifactName : accepted) {
		const std::vector<std::byte> bytes =
				readFileBytes((root / artifactName).string());
		WASM::Store store;
		Euph::Io::ConstBufferDevice device(bytes);
		std::shared_ptr<WASM::Artifact> artifact;
		try {
			artifact = WASM::Artifact::parse(device, store);
		} catch (const std::exception&) {
			continue;
		}
		if (!artifact || !artifact->asComponent())
			continue;
		std::vector<std::byte> container;
		try {
			container = WASM::Managed::encodeComponent(*artifact->asComponent(), bytes);
		} catch (const std::exception& error) {
			failures.push_back(artifactName + " pack: " + error.what());
			continue;
		}
		++packed;
		try {
			WASM::Store decoded;
			WASM::Managed::decodeComponent(container, decoded);
			++unpacked;
		} catch (const std::exception& error) {
			failures.push_back(artifactName + " unpack: " + error.what());
		}
	}

	for (const std::string& failure : failures)
		WARN(failure);
	WARN("corpus: " << packed << " packed, " << unpacked << " unpacked and re-validated");
	REQUIRE(packed > 0);
	CHECK(failures.empty());
	CHECK(unpacked == packed);
}
