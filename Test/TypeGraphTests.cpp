#include <catch2/catch_all.hpp>

#include "WasmBase/WasmArtifact.hpp"
#include "WasmBase/WasmComponent.hpp"
#include "WasmBase/WasmStore.hpp"
#include "WasmBase/WasmTypeStore.hpp"

#include <Euphemy/Io/EuphConstBufferDevice.hpp>

#include "helper.hpp"

#include <cstddef>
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
