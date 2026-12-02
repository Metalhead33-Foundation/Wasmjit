#include "WasmComponentValidation.hpp"
#include "WasmComponent.hpp"
#include "WasmStore.hpp"
#include <Elvavena/Util/ElvMathUtil.hpp>
#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WASM {

namespace {

[[noreturn]] void fail(const std::string& message)
{
	throw std::runtime_error("component validation: " + message);
}

SortIdx coreSortIndex(CoreSort sort)
{
	SortIdx index;
	index.sort = ComponentSort::Core;
	index.core = CoreSortIdx{sort, 0};
	return index;
}

SortIdx componentSortIndex(ComponentSort sort)
{
	SortIdx index;
	index.sort = sort;
	return index;
}

bool sameSort(const SortIdx& left, const SortIdx& right)
{
	if (left.sort != right.sort)
		return false;
	if (left.sort != ComponentSort::Core)
		return true;
	return left.core && right.core && left.core->sort == right.core->sort;
}

struct ResolvedType;
using TypePtr = std::shared_ptr<const ResolvedType>;
struct ResolvedValueType;
using ValuePtr = std::shared_ptr<const ResolvedValueType>;

struct ResolvedCase {
	std::string label;
	std::optional<ValuePtr> type;
};

struct ResolvedValueType {
	// Owning defined-value type, if this node came from a type index. This is a
	// non-owning backlink: the owning ResolvedType also owns this node.
	const ResolvedType* owner = nullptr;
	enum class Kind : uint8_t {
		Primitive, Record, Variant, List, FixedList, Tuple, Flags, Enum,
		Option, Result, Own, Borrow, Stream, Future, Map
	};
	Kind kind = Kind::Primitive;
	PrimitiveValueType primitive = PrimitiveValueType::Invalid;
	std::vector<std::pair<std::string, ValuePtr>> fields;
	std::vector<ResolvedCase> cases;
	ValuePtr element;
	uint32_t fixedLength = 0;
	std::vector<ValuePtr> tuple;
	std::vector<std::string> labels;
	std::optional<ValuePtr> ok;
	std::optional<ValuePtr> error;
	std::optional<uint32_t> resourceId;
	TypeId resourceTypeId{TypeId::kNone};
	TypePtr resourceType;
	bool resourceAbstract = false;
	std::optional<ValuePtr> streamElement;
	std::optional<ValuePtr> futureElement;
	ValuePtr mapKey;
	ValuePtr mapValue;
};

// Structural equality for resolved value trees. Component value types are
// acyclic, so the recursive comparison terminates; resource leaves compare by
// their nominal identity (pointer or Store TypeId), never by representation.
bool sameResolvedValue(const ValuePtr& left, const ValuePtr& right)
{
	if (!left || !right)
		return left.get() == right.get();
	if (left.get() == right.get())
		return true;
	if (left->kind != right->kind)
		return false;
	switch (left->kind) {
	case ResolvedValueType::Kind::Primitive:
		return left->primitive == right->primitive;
	case ResolvedValueType::Kind::Record:
		if (left->fields.size() != right->fields.size())
			return false;
		for (std::size_t i = 0; i < left->fields.size(); ++i)
			if (left->fields[i].first != right->fields[i].first
					|| !sameResolvedValue(left->fields[i].second,
							right->fields[i].second))
				return false;
		return true;
	case ResolvedValueType::Kind::Variant:
		if (left->cases.size() != right->cases.size())
			return false;
		for (std::size_t i = 0; i < left->cases.size(); ++i) {
			if (left->cases[i].label != right->cases[i].label)
				return false;
			const ValuePtr& leftType = left->cases[i].type ? *left->cases[i].type
					: ValuePtr{};
			const ValuePtr& rightType = right->cases[i].type ? *right->cases[i].type
					: ValuePtr{};
			if (!sameResolvedValue(leftType, rightType))
				return false;
		}
		return true;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
		return left->fixedLength == right->fixedLength
				&& sameResolvedValue(left->element, right->element);
	case ResolvedValueType::Kind::Tuple:
		if (left->tuple.size() != right->tuple.size())
			return false;
		for (std::size_t i = 0; i < left->tuple.size(); ++i)
			if (!sameResolvedValue(left->tuple[i], right->tuple[i]))
				return false;
		return true;
	case ResolvedValueType::Kind::Flags:
	case ResolvedValueType::Kind::Enum:
		return left->labels == right->labels;
	case ResolvedValueType::Kind::Option:
		return sameResolvedValue(left->element, right->element);
	case ResolvedValueType::Kind::Result:
		return left->ok.has_value() == right->ok.has_value()
				&& left->error.has_value() == right->error.has_value()
				&& (!left->ok || sameResolvedValue(*left->ok, *right->ok))
				&& (!left->error || sameResolvedValue(*left->error, *right->error));
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		if (left->resourceId || right->resourceId)
			return left->resourceId == right->resourceId;
		if (!left->resourceTypeId.isNone() || !right->resourceTypeId.isNone())
			return left->resourceTypeId == right->resourceTypeId;
		return left->resourceType.get() == right->resourceType.get();
	case ResolvedValueType::Kind::Stream:
		return left->streamElement.has_value() == right->streamElement.has_value()
				&& (!left->streamElement
						|| sameResolvedValue(*left->streamElement,
								*right->streamElement));
	case ResolvedValueType::Kind::Future:
		return left->futureElement.has_value() == right->futureElement.has_value()
				&& (!left->futureElement
						|| sameResolvedValue(*left->futureElement,
								*right->futureElement));
	case ResolvedValueType::Kind::Map:
		return sameResolvedValue(left->mapKey, right->mapKey)
				&& sameResolvedValue(left->mapValue, right->mapValue);
	}
	return false;
}

struct ResolvedResourceType {
	uint32_t id = 0;
	ValueType rep; // core valtype
	std::optional<ComponentDefinitionRef> destructor;
	bool abstract = false;
};

struct ResolvedFuncType {
	bool isAsync = false;
	std::vector<std::pair<std::string, ValuePtr>> params;
	std::optional<ValuePtr> result;
};

struct ResolvedDecl {
	NameAttributes name;
	SortIdx sort;
	TypePtr type;
	bool coreModule = false;
	uint32_t coreTypeIndex = 0;
	const CoreTypeDef* coreTypeValue = nullptr;
	const Module* coreModuleValue = nullptr;
};

const ResolvedDecl* findDecl(const std::vector<ResolvedDecl>& declarations,
		const std::string& name)
{
	for (const ResolvedDecl& declaration : declarations)
		if (declaration.name.name == name)
			return &declaration;
	return nullptr;
}

struct ResolvedInstanceType {
	std::vector<ResolvedDecl> exports;
};

struct ResolvedComponentType {
	std::vector<ResolvedDecl> imports;
	std::vector<ResolvedDecl> exports;
	// Resources defined by this component are generative: every instantiation
	// must create a fresh identity. Imported/provided resources are absent.
	std::map<uint32_t, TypePtr> generativeResources;
};

struct ResolvedType {
	enum class Kind : uint8_t { Value, Func, Resource, Instance, Component };
	Kind kind = Kind::Value;
	// Parser-assigned Store identity for a defined value/function/resource type;
	// kNone for component/instance types and schemes until the local-index
	// closure in TYPE_MODEL §7.11.2 assigns one.
	mutable TypeId typeId{TypeId::kNone};
	ValuePtr value;
	std::shared_ptr<const ResolvedFuncType> func;
	std::shared_ptr<const ResolvedResourceType> resource;
	std::shared_ptr<const ResolvedInstanceType> instance;
	std::shared_ptr<const ResolvedComponentType> component;
};

struct CoreExportInfo;
using CoreExportMap = std::map<std::string, CoreExportInfo>;

struct CoreExportInfo {
	ComponentDefinitionRef ref;
	SortIdx sort;
	const Module* module = nullptr;
	uint32_t moduleTypeIndex = 0;
	TableType table;
	MemoryType memory;
	GlobalType global;
	uint32_t tagTypeIndex = 0;
	TypeId funcTypeId{TypeId::kNone}; //!< Canonical identity of an exported function's type.
	TypeId tagTypeId{TypeId::kNone}; //!< Canonical identity of an exported tag's type.
	const Module* coreModuleValue = nullptr;
	bool coreModuleType = false;
	std::shared_ptr<const CoreExportMap> instanceExports;
	const CoreTypeDef* coreTypeValue = nullptr;
};

struct Entity {
	ComponentDefinitionRef ref;
	SortIdx sort;
	TypePtr type;
	const Module* coreModule = nullptr;
	const CoreTypeDef* coreType = nullptr;
	const Component* nestedComponent = nullptr;
	std::shared_ptr<const CoreExportMap> coreExports;
	bool coreModuleType = false;
	uint32_t coreTypeIndex = 0;
	uint32_t moduleTypeIndex = 0;
	TableType table;
	MemoryType memory;
	GlobalType global;
	uint32_t tagTypeIndex = 0;
	// CM14: canonical identity of an exported core function/tag, carried
	// through core export aliases and inline export bags.
	TypeId funcTypeId{TypeId::kNone};
	TypeId tagTypeId{TypeId::kNone};
};

struct LocalSpaces {
	std::vector<Entity> coreFuncs;
	std::vector<Entity> coreTables;
	std::vector<Entity> coreMemories;
	std::vector<Entity> coreGlobals;
	std::vector<Entity> coreTags;
	std::vector<Entity> coreTypes;
	std::vector<Entity> coreModules;
	std::vector<Entity> coreInstances;
	std::vector<Entity> funcs;
	std::vector<Entity> values;
	std::vector<Entity> types;
	std::vector<Entity> components;
	std::vector<Entity> instances;

	std::vector<Entity>& componentSpace(ComponentSort sort)
	{
		switch (sort) {
		case ComponentSort::Func: return funcs;
		case ComponentSort::Value: return values;
		case ComponentSort::Type: return types;
		case ComponentSort::Component: return components;
		case ComponentSort::Instance: return instances;
		case ComponentSort::Core: break;
		}
		fail("invalid component sort in an index space");
	}
	const std::vector<Entity>& componentSpace(ComponentSort sort) const
	{
		return const_cast<LocalSpaces&>(*this).componentSpace(sort);
	}

	std::vector<Entity>& coreSpace(CoreSort sort)
	{
		switch (sort) {
		case CoreSort::Func: return coreFuncs;
		case CoreSort::Table: return coreTables;
		case CoreSort::Memory: return coreMemories;
		case CoreSort::Global: return coreGlobals;
		case CoreSort::Tag: return coreTags;
		case CoreSort::Type: return coreTypes;
		case CoreSort::Module: return coreModules;
		case CoreSort::Instance: return coreInstances;
		}
		fail("invalid core sort in an index space");
	}
	const std::vector<Entity>& coreSpace(CoreSort sort) const
	{
		return const_cast<LocalSpaces&>(*this).coreSpace(sort);
	}

	const Entity* find(const SortIdx& index) const
	{
		if (index.sort == ComponentSort::Core) {
			if (!index.core)
				return nullptr;
			const auto& entries = coreSpace(index.core->sort);
			return index.core->index < entries.size()
					? &entries[index.core->index] : nullptr;
		}
		const auto& entries = componentSpace(index.sort);
		return index.index < entries.size() ? &entries[index.index] : nullptr;
	}

	const Entity* require(const SortIdx& index, const char* what) const
	{
		if (index.sort == ComponentSort::Core && !index.core)
			fail(std::string(what) + " has no core sort kind");
		const Entity* entity = find(index);
		if (!entity)
			fail(std::string(what) + " index is out of bounds");
		return entity;
	}

	const Entity* require(const CoreSortIdx& index, const char* what) const
	{
		return require(index.sort, index.index, what);
	}

	const Entity* require(CoreSort sort, uint32_t index, const char* what) const
	{
		const auto& entries = coreSpace(sort);
		if (index >= entries.size())
			fail(std::string(what) + " index is out of bounds");
		return &entries[index];
	}

	const Entity* require(ComponentSort sort, uint32_t index, const char* what) const
	{
		const auto& entries = componentSpace(sort);
		if (index >= entries.size())
			fail(std::string(what) + " index is out of bounds");
		return &entries[index];
	}
};

struct TypeScope {
	const TypeScope* parent = nullptr;
	std::vector<TypePtr> types;
	std::vector<const CoreTypeDef*> coreTypes;
};

struct ValidationScope {
	// CM13b: the enclosing *component* scope, if any. `typeScope.parent` walks
	// the type chain only; this link makes every other index space reachable, so
	// an outer alias can name a func/instance/... as well as a type.
	ValidationScope *parent = nullptr;
	// CM14: true when this scope belongs to a component/instance *type*
	// declarator rather than to a concrete component. An outer alias that only
	// crosses declarator boundaries may carry a resource; one that crosses a
	// component boundary may not.
	bool typeDeclarator = false;
	TypeScope typeScope;
	LocalSpaces spaces;
	std::vector<ResolvedDecl> imports;
	std::vector<ResolvedDecl> exports;
	std::map<std::string, std::string> importNames; // strong name -> original
	std::map<std::string, std::string> exportNames;
};

struct ValidationState {
	uint32_t nextResourceId = 1;
};

// CM15: the names a component/instance type introduces for its own scope.
// Nested declarations are validated against their enclosing type's declarations,
// not only against the outer component's import/export sets; otherwise a type
// export inside an imported instance type looks unnamed.
struct VisibilityScope {
	const std::set<const ResolvedType*>* imports = nullptr;
	const std::set<const ResolvedType*>* exports = nullptr;
};

TypePtr makeType(ValuePtr value)
{
	auto type = std::make_shared<ResolvedType>();
	type->kind = ResolvedType::Kind::Value;
	type->value = std::move(value);
	return type;
}

TypePtr makeType(std::shared_ptr<const ResolvedFuncType> func)
{
	auto type = std::make_shared<ResolvedType>();
	type->kind = ResolvedType::Kind::Func;
	type->func = std::move(func);
	return type;
}

TypePtr makeType(std::shared_ptr<const ResolvedResourceType> resource)
{
	auto type = std::make_shared<ResolvedType>();
	type->kind = ResolvedType::Kind::Resource;
	type->resource = std::move(resource);
	return type;
}

TypePtr makeType(std::shared_ptr<const ResolvedInstanceType> instance)
{
	auto type = std::make_shared<ResolvedType>();
	type->kind = ResolvedType::Kind::Instance;
	type->instance = std::move(instance);
	return type;
}

TypePtr makeType(std::shared_ptr<const ResolvedComponentType> component)
{
	auto type = std::make_shared<ResolvedType>();
	type->kind = ResolvedType::Kind::Component;
	type->component = std::move(component);
	return type;
}

std::string lowerAscii(std::string value)
{
	for (char& c : value)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return value;
}

bool isKebabLabel(const std::string& label)
{
	if (label.empty())
		return false;
	std::size_t start = 0;
	bool first = true;
	while (start <= label.size()) {
		const std::size_t end = label.find('-', start);
		const std::string fragment = label.substr(start,
				end == std::string::npos ? std::string::npos : end - start);
		if (fragment.empty())
			return false;
		if (first) {
			const bool lowerWord = std::islower(static_cast<unsigned char>(fragment[0]))
					&& std::all_of(fragment.begin() + 1, fragment.end(),
							[](char c) { return std::islower(static_cast<unsigned char>(c))
									|| std::isdigit(static_cast<unsigned char>(c)); });
			// CM14: rejected: a one-letter upper-case fragment is not an acronym in an
			// extern name, but it *is* a legal definition label (the corpus accepts a
			// resource named `R`), so the distinction does not belong here.
			const bool upperAcronym = std::isupper(static_cast<unsigned char>(fragment[0]))
					&& std::all_of(fragment.begin() + 1, fragment.end(),
							[](char c) { return std::isupper(static_cast<unsigned char>(c))
									|| std::isdigit(static_cast<unsigned char>(c)); });
			if (!lowerWord && !upperAcronym)
				return false;
			first = false;
		} else {
			const bool word = std::all_of(fragment.begin(), fragment.end(),
					[](char c) { return std::islower(static_cast<unsigned char>(c))
							|| std::isdigit(static_cast<unsigned char>(c)); });
			const bool acronym = std::all_of(fragment.begin(), fragment.end(),
							[](char c) { return std::isupper(static_cast<unsigned char>(c))
									|| std::isdigit(static_cast<unsigned char>(c)); });
			if (!word && !acronym)
				return false;
		}
		if (end == std::string::npos)
			break;
		start = end + 1;
	}
	return true;
}

void checkLabel(const std::string& label, const char* what,
		std::set<std::string>& seen)
{
	if (label.empty())
		fail(std::string(what) + " name cannot be empty");
	if (!isKebabLabel(label))
		fail(std::string(what) + " name `" + label + "` is not in kebab case");
	if (!seen.insert(lowerAscii(label)).second)
		fail(std::string(what) + " name `" + label + "` conflicts with a previous name");
}

bool containsBorrow(const ValuePtr& value);

bool anyBorrow(const std::vector<ValuePtr>& values)
{
	for (const ValuePtr& value : values)
		if (containsBorrow(value))
			return true;
	return false;
}

void appendSchemeU8(std::string& key, uint8_t value)
{
	key.push_back(static_cast<char>(value));
}

void appendSchemeU16(std::string& key, uint16_t value)
{
	for (unsigned i = 0; i < 2; ++i)
		key.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
}

void appendSchemeU32(std::string& key, uint32_t value)
{
	for (unsigned i = 0; i < 4; ++i)
		key.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
}

void appendSchemeString(std::string& key, const std::string& value)
{
	appendSchemeU32(key, static_cast<uint32_t>(value.size()));
	key.append(value);
}

bool limitsEqual(const Limits& left, const Limits& right)
{
	return left.flags == right.flags && left.initial == right.initial
			&& left.maximum == right.maximum;
}

bool coreValueTypeEqual(const ValueType& left, const ValueType& right)
{
	return left.opcode == right.opcode && left.heapType == right.heapType
			&& left.isExact == right.isExact && left.isShared == right.isShared;
}

bool coreTableTypeEqual(const TableType& left, const TableType& right)
{
	return coreValueTypeEqual(left.elementType, right.elementType)
			&& limitsEqual(left.limits, right.limits)
			&& left.initExpr == right.initExpr;
}

bool coreMemoryTypeEqual(const MemoryType& left, const MemoryType& right)
{
	return left.indexType == right.indexType
			&& limitsEqual(left.limits, right.limits);
}

bool coreGlobalTypeEqual(const GlobalType& left, const GlobalType& right)
{
	return coreValueTypeEqual(left.contentType, right.contentType)
			&& left.isMutable == right.isMutable;
}

bool coreExternTypeEqual(const CoreExternType& left, const CoreExternType& right,
		std::span<const TypeId> leftTypes,
		std::span<const TypeId> rightTypes)
{
	if (left.kind != right.kind)
		return false;
	switch (left.kind) {
	case CoreExternType::Kind::Function:
	case CoreExternType::Kind::Tag: {
		if (left.typeIndex < leftTypes.size()
				&& right.typeIndex < rightTypes.size()
				&& !leftTypes[left.typeIndex].isNone()
				&& !rightTypes[right.typeIndex].isNone())
			return leftTypes[left.typeIndex] == rightTypes[right.typeIndex];
		if (left.typeIndex != right.typeIndex)
			return false;
		return left.kind != CoreExternType::Kind::Tag
				|| left.tagAttribute == right.tagAttribute;
	}
	case CoreExternType::Kind::Table:
		return coreTableTypeEqual(left.table, right.table);
	case CoreExternType::Kind::Memory:
		return coreMemoryTypeEqual(left.memory, right.memory);
	case CoreExternType::Kind::Global:
		return coreGlobalTypeEqual(left.global, right.global);
	}
	return false;
}

bool coreRecTypeEqual(const CoreRecType& left, const CoreRecType& right)
{
	return left.isRecGroup == right.isRecGroup
			&& left.typeIds == right.typeIds;
}

bool coreModuleTypeEqual(const CoreTypeDef& left, const CoreTypeDef& right)
{
	if (&left == &right)
		return true;
	if (left.kind != CoreTypeDef::Kind::ModuleType
			|| right.kind != CoreTypeDef::Kind::ModuleType
			|| left.moduleDecls.size() != right.moduleDecls.size())
		return false;
	std::vector<TypeId> leftTypes;
	std::vector<TypeId> rightTypes;
	for (std::size_t i = 0; i < left.moduleDecls.size(); ++i) {
		const CoreModuleDecl& a = left.moduleDecls[i];
		const CoreModuleDecl& b = right.moduleDecls[i];
		if (a.kind != b.kind)
			return false;
		switch (a.kind) {
		case CoreModuleDecl::Kind::Import:
			if (a.import.module != b.import.module
					|| a.import.name != b.import.name
					|| !coreExternTypeEqual(a.import.type, b.import.type,
							leftTypes, rightTypes))
				return false;
			break;
		case CoreModuleDecl::Kind::Type:
			if (!coreRecTypeEqual(a.type, b.type))
				return false;
			leftTypes.insert(leftTypes.end(), a.type.typeIds.begin(),
					a.type.typeIds.end());
			rightTypes.insert(rightTypes.end(), b.type.typeIds.begin(),
					b.type.typeIds.end());
			break;
		case CoreModuleDecl::Kind::Alias:
			if (a.alias.count != b.alias.count
					|| a.alias.index != b.alias.index)
				return false;
			break;
		case CoreModuleDecl::Kind::Export:
			if (a.exportDecl.name != b.exportDecl.name
					|| !coreExternTypeEqual(a.exportDecl.type,
							b.exportDecl.type, leftTypes, rightTypes))
				return false;
			break;
		}
	}
	return true;
}

// CM15: a core module *value* (concrete or module-typed) is checked against a
// declared module type by core subtyping: imports contravariantly (the supplied
// module may import less than the type declares, and the declared import type is
// what the environment provides, so it must be a subtype of what the module
// expects), exports covariantly (the module may export more, with subtypes).
struct CoreDeclEntry {
	CoreExternType type;
	TypeId id{TypeId::kNone};
};

using CoreImportTypeMap =
		std::map<std::pair<std::string, std::string>, CoreDeclEntry>;
using CoreExportTypeMap = std::map<std::string, CoreDeclEntry>;

bool limitsSubtype(const Limits& provided, const Limits& expected)
{
	if (provided.initial < expected.initial)
		return false;
	if (expected.maximum
			&& (!provided.maximum || *provided.maximum > *expected.maximum))
		return false;
	return true;
}

// Core import matching for a memory: the address width, the custom page size and
// the shared flag (limits bit 1) are exact, the limits are subtyped — the
// provided memory may start larger and be capped lower than the import asks for.
bool memorySubtype(const MemoryType& provided, const MemoryType& expected)
{
	return provided.indexType == expected.indexType
			&& provided.pageSize == expected.pageSize
			&& (provided.limits.flags & 0x02) == (expected.limits.flags & 0x02)
			&& limitsSubtype(provided.limits, expected.limits);
}

// Core import matching for a table: the element type and the shared flag are
// exact, the limits are subtyped. The initialiser expression is not part of the
// import's type.
bool tableSubtype(const TableType& provided, const TableType& expected)
{
	return coreValueTypeEqual(provided.elementType, expected.elementType)
			&& provided.isShared == expected.isShared
			&& limitsSubtype(provided.limits, expected.limits);
}

bool coreExternTypeSubtype(const CoreExternType& provided, TypeId providedId,
		const CoreExternType& expected, TypeId expectedId)
{
	if (provided.kind != expected.kind)
		return false;
	switch (provided.kind) {
	case CoreExternType::Kind::Function:
		// Module-local indices are not comparable; the canonical ids are, when
		// both sides have one. Without them the comparison cannot be made, so
		// only the kind is enforced (never a false rejection).
		if (!providedId.isNone() && !expectedId.isNone())
			return providedId == expectedId;
		return true;
	case CoreExternType::Kind::Tag:
		if (!providedId.isNone() && !expectedId.isNone()
				&& providedId != expectedId)
			return false;
		return provided.tagAttribute == expected.tagAttribute;
	case CoreExternType::Kind::Table:
		return tableSubtype(provided.table, expected.table);
	case CoreExternType::Kind::Memory:
		return memorySubtype(provided.memory, expected.memory);
	case CoreExternType::Kind::Global:
		return coreGlobalTypeEqual(provided.global, expected.global);
	}
	return false;
}

CoreSort coreSortOfExtern(CoreExternType::Kind kind)
{
	switch (kind) {
	case CoreExternType::Kind::Function: return CoreSort::Func;
	case CoreExternType::Kind::Table: return CoreSort::Table;
	case CoreExternType::Kind::Memory: return CoreSort::Memory;
	case CoreExternType::Kind::Global: return CoreSort::Global;
	case CoreExternType::Kind::Tag: return CoreSort::Tag;
	}
	return CoreSort::Func;
}

std::vector<TypeId> coreModuleTypeIds(const CoreTypeDef& type)
{
	std::vector<TypeId> ids;
	for (const CoreModuleDecl& decl : type.moduleDecls) {
		if (decl.kind == CoreModuleDecl::Kind::Type)
			ids.insert(ids.end(), decl.type.typeIds.begin(),
					decl.type.typeIds.end());
		else if (decl.kind == CoreModuleDecl::Kind::Alias)
			ids.push_back(TypeId{TypeId::kNone});
	}
	return ids;
}

CoreDeclEntry coreDeclEntry(const CoreExternType& type, TypeId id)
{
	CoreDeclEntry entry;
	entry.type = type;
	entry.id = id;
	return entry;
}

void coreModuleTypeDecls(const CoreTypeDef& type, CoreImportTypeMap& imports,
		CoreExportTypeMap& exports)
{
	const std::vector<TypeId> ids = coreModuleTypeIds(type);
	for (const CoreModuleDecl& decl : type.moduleDecls) {
		if (decl.kind == CoreModuleDecl::Kind::Import) {
			const TypeId id = decl.import.type.typeIndex < ids.size()
					? ids[decl.import.type.typeIndex] : TypeId{TypeId::kNone};
			imports.emplace(std::make_pair(decl.import.module, decl.import.name),
					coreDeclEntry(decl.import.type, id));
		} else if (decl.kind == CoreModuleDecl::Kind::Export) {
			const TypeId id = decl.exportDecl.type.typeIndex < ids.size()
					? ids[decl.exportDecl.type.typeIndex] : TypeId{TypeId::kNone};
			exports.emplace(decl.exportDecl.name,
					coreDeclEntry(decl.exportDecl.type, id));
		}
	}
}

CoreDeclEntry concreteImportEntry(const CoreExternType& type,
		const Module& module)
{
	return coreDeclEntry(type, type.typeIndex < module.typeIds.size()
			? module.typeIds[type.typeIndex] : TypeId{TypeId::kNone});
}

CoreImportTypeMap concreteModuleImports(const Module& module)
{
	CoreImportTypeMap out;
	for (const ImportFunction& import : module.importFunctions) {
		CoreExternType type;
		type.kind = CoreExternType::Kind::Function;
		type.typeIndex = import.typeIdx;
		out.emplace(std::make_pair(import.moduleName, import.fieldName),
				concreteImportEntry(type, module));
	}
	for (const ImportTable& import : module.importTables) {
		CoreExternType type;
		type.kind = CoreExternType::Kind::Table;
		type.table = import.table;
		out.emplace(std::make_pair(import.moduleName, import.fieldName),
				coreDeclEntry(type, TypeId{TypeId::kNone}));
	}
	for (const ImportMemory& import : module.importMemories) {
		CoreExternType type;
		type.kind = CoreExternType::Kind::Memory;
		type.memory = import.memory;
		out.emplace(std::make_pair(import.moduleName, import.fieldName),
				coreDeclEntry(type, TypeId{TypeId::kNone}));
	}
	for (const ImportGlobal& import : module.importGlobals) {
		CoreExternType type;
		type.kind = CoreExternType::Kind::Global;
		type.global = import.global;
		out.emplace(std::make_pair(import.moduleName, import.fieldName),
				coreDeclEntry(type, TypeId{TypeId::kNone}));
	}
	for (const ImportTag& import : module.importTags) {
		CoreExternType type;
		type.kind = CoreExternType::Kind::Tag;
		type.typeIndex = import.typeIdx;
		type.tagAttribute = 0;
		out.emplace(std::make_pair(import.moduleName, import.fieldName),
				concreteImportEntry(type, module));
	}
	return out;
}

CoreDeclEntry coreExportEntry(const CoreExportInfo& info)
{
	CoreDeclEntry entry;
	if (!info.sort.core) {
		entry.type.kind = CoreExternType::Kind::Function;
		entry.id = info.funcTypeId;
		return entry;
	}
	switch (info.sort.core->sort) {
	case CoreSort::Func:
		entry.type.kind = CoreExternType::Kind::Function;
		entry.id = info.funcTypeId;
		break;
	case CoreSort::Table:
		entry.type.kind = CoreExternType::Kind::Table;
		entry.type.table = info.table;
		break;
	case CoreSort::Memory:
		entry.type.kind = CoreExternType::Kind::Memory;
		entry.type.memory = info.memory;
		break;
	case CoreSort::Global:
		entry.type.kind = CoreExternType::Kind::Global;
		entry.type.global = info.global;
		break;
	case CoreSort::Tag:
		entry.type.kind = CoreExternType::Kind::Tag;
		entry.id = info.tagTypeId;
		break;
	default:
		entry.type.kind = CoreExternType::Kind::Function;
		entry.id = info.funcTypeId;
		break;
	}
	return entry;
}

CoreExportTypeMap concreteModuleExportTypes(const CoreExportMap& exports)
{
	CoreExportTypeMap out;
	for (const auto& [name, info] : exports)
		out.emplace(name, coreExportEntry(info));
	return out;
}

bool containsAbstractResource(const ValuePtr& value);
bool containsAbstractResource(const TypePtr& type);

bool containsAbstractResource(const ValuePtr& value)
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		return value->resourceAbstract;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (containsAbstractResource(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type && containsAbstractResource(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return containsAbstractResource(value->element);
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (containsAbstractResource(element))
				return true;
		return false;
	case ResolvedValueType::Kind::Result:
		return (value->ok && containsAbstractResource(*value->ok))
				|| (value->error && containsAbstractResource(*value->error));
	case ResolvedValueType::Kind::Stream:
		return value->streamElement
				&& containsAbstractResource(*value->streamElement);
	case ResolvedValueType::Kind::Future:
		return value->futureElement
				&& containsAbstractResource(*value->futureElement);
	case ResolvedValueType::Kind::Map:
		return containsAbstractResource(value->mapKey)
				|| containsAbstractResource(value->mapValue);
	default:
		return false;
	}
}

//! True when every abstract resource the value mentions already carries a
//! nominal Store identity. Such a value still makes its owning type a *scheme*
//! (the identity is the importer's, not the provider's), but it can also be
//! interned as a closed record, which is what the Canonical ABI needs.
bool abstractResourcesAreNominal(const ValuePtr& value)
{
	if (!value)
		return true;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		return !value->resourceAbstract || !value->resourceTypeId.isNone();
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (!abstractResourcesAreNominal(field.second))
				return false;
		return true;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type && !abstractResourcesAreNominal(*item.type))
				return false;
		return true;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return abstractResourcesAreNominal(value->element);
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (!abstractResourcesAreNominal(element))
				return false;
		return true;
	case ResolvedValueType::Kind::Result:
		return (!value->ok || abstractResourcesAreNominal(*value->ok))
				&& (!value->error || abstractResourcesAreNominal(*value->error));
	case ResolvedValueType::Kind::Stream:
		return !value->streamElement
				|| abstractResourcesAreNominal(*value->streamElement);
	case ResolvedValueType::Kind::Future:
		return !value->futureElement
				|| abstractResourcesAreNominal(*value->futureElement);
	case ResolvedValueType::Kind::Map:
		return abstractResourcesAreNominal(value->mapKey)
				&& abstractResourcesAreNominal(value->mapValue);
	case ResolvedValueType::Kind::Primitive:
	case ResolvedValueType::Kind::Flags:
	case ResolvedValueType::Kind::Enum:
		return true;
	}
	return true;
}

//! Type-level form of abstractResourcesAreNominal().
bool abstractResourcesAreNominal(const TypePtr& type)
{
	if (!type)
		return true;
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		return abstractResourcesAreNominal(type->value);
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			if (!abstractResourcesAreNominal(value))
				return false;
		return !type->func->result
				|| abstractResourcesAreNominal(*type->func->result);
	case ResolvedType::Kind::Resource:
		return type->typeId.isNone() == false || !type->resource->abstract;
	case ResolvedType::Kind::Instance:
		for (const ResolvedDecl& declaration : type->instance->exports)
			if (!abstractResourcesAreNominal(declaration.type))
				return false;
		return true;
	case ResolvedType::Kind::Component:
		for (const ResolvedDecl& declaration : type->component->imports)
			if (!abstractResourcesAreNominal(declaration.type))
				return false;
		for (const ResolvedDecl& declaration : type->component->exports)
			if (!abstractResourcesAreNominal(declaration.type))
				return false;
		return true;
	}
	return true;
}


bool containsAbstractResource(const TypePtr& type)
{
	if (!type)
		return false;
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		return containsAbstractResource(type->value);
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			if (containsAbstractResource(value))
				return true;
		return type->func->result
				&& containsAbstractResource(*type->func->result);
	case ResolvedType::Kind::Resource:
		return type->resource->abstract;
	case ResolvedType::Kind::Instance:
		for (const ResolvedDecl& declaration : type->instance->exports)
			if (containsAbstractResource(declaration.type))
				return true;
		return false;
	case ResolvedType::Kind::Component:
		for (const ResolvedDecl& declaration : type->component->imports)
			if (containsAbstractResource(declaration.type))
				return true;
		for (const ResolvedDecl& declaration : type->component->exports)
			if (containsAbstractResource(declaration.type))
				return true;
		return false;
	}
	return false;
}

// CM14: a map value may not carry a handle anywhere inside it. `containsBorrow`
// is not enough — it treats `own`, `stream` and `future` as handle-free.
bool containsHandle(const ValuePtr& value)
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
	case ResolvedValueType::Kind::Stream:
	case ResolvedValueType::Kind::Future:
		return true;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (containsHandle(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type && containsHandle(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return containsHandle(value->element);
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (containsHandle(element))
				return true;
		return false;
	case ResolvedValueType::Kind::Result:
		return (value->ok && containsHandle(*value->ok))
				|| (value->error && containsHandle(*value->error));
	case ResolvedValueType::Kind::Map:
		return containsHandle(value->mapKey) || containsHandle(value->mapValue);
	default:
		return false;
	}
}

// CM14: `flatten_functype` compares against MAX_FLAT_PARAMS (16) and
// MAX_FLAT_RESULTS (1) the number of *core values* a value flattens to, not a
// count of 32-bit words: `flatten_type` maps `u64`/`s64` to one `i64` and `f64`
// to one `f64`, so a 64-bit scalar is one flat value (`9 x u64` is 9, not 18).
// This counts that way (`string`/`list`/`map` 2, records and tuples summed,
// variants one tag plus the widest case). GAP-20 was this function returning 2
// for the 64-bit primitives, which demanded a `memory` option for a bare
// `canon lift` of `func () -> u64`.
uint32_t flatValueCount(const ValuePtr& value)
{
	if (!value)
		return 0;
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		return 1;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Map:
		return 2;
	case ResolvedValueType::Kind::Record: {
		uint32_t total = 0;
		for (const auto& field : value->fields)
			total += flatValueCount(field.second);
		return total;
	}
	case ResolvedValueType::Kind::Tuple: {
		uint32_t total = 0;
		for (const ValuePtr& element : value->tuple)
			total += flatValueCount(element);
		return total;
	}
	case ResolvedValueType::Kind::Variant: {
		uint32_t widest = 0;
		for (const ResolvedCase& item : value->cases)
			if (item.type)
				widest = std::max(widest, flatValueCount(*item.type));
		return 1 + widest;
	}
	case ResolvedValueType::Kind::Option:
		return 1 + flatValueCount(value->element);
	case ResolvedValueType::Kind::Result:
		return 1 + std::max(value->ok ? flatValueCount(*value->ok) : 0,
				value->error ? flatValueCount(*value->error) : 0);
	default:
		return 1;
	}
}

// CM14: a value needs linear memory when the canonical ABI has to place bytes
// there: `string`, `list`/fixed-list and `map`, including when nested.
bool valueNeedsMemory(const ValuePtr& value)
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Map:
		return true;
	case ResolvedValueType::Kind::Primitive:
		return value->primitive == PrimitiveValueType::String;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (valueNeedsMemory(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type && valueNeedsMemory(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (valueNeedsMemory(element))
				return true;
		return false;
	case ResolvedValueType::Kind::Option:
		return valueNeedsMemory(value->element);
	case ResolvedValueType::Kind::Result:
		return (value->ok && valueNeedsMemory(*value->ok))
				|| (value->error && valueNeedsMemory(*value->error));
	default:
		return false;
	}
}

// CM14: a map key must be hashable — scalars other than floats, plus enums and
// flags. `f32`, `list`, `tuple` and `own` are the shapes the corpus rejects.
bool isMapKeyType(const ValuePtr& value)
{
	if (!value)
		return false;
	if (value->kind == ResolvedValueType::Kind::Enum
			|| value->kind == ResolvedValueType::Kind::Flags)
		return true;
	if (value->kind != ResolvedValueType::Kind::Primitive)
		return false;
	switch (value->primitive) {
	case PrimitiveValueType::F32:
	case PrimitiveValueType::F64:
	case PrimitiveValueType::Invalid:
		return false;
	default:
		return true;
	}
}

bool containsBorrow(const ValuePtr& value)
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Borrow:
		return true;
	case ResolvedValueType::Kind::Own:
		return false;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (containsBorrow(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const auto& item : value->cases)
			if (item.type && containsBorrow(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return containsBorrow(value->element);
	case ResolvedValueType::Kind::Tuple:
		return anyBorrow(value->tuple);
	case ResolvedValueType::Kind::Result:
		return (value->ok && containsBorrow(*value->ok))
				|| (value->error && containsBorrow(*value->error));
	case ResolvedValueType::Kind::Stream:
		return value->streamElement && containsBorrow(*value->streamElement);
	case ResolvedValueType::Kind::Future:
		return value->futureElement && containsBorrow(*value->futureElement);
	case ResolvedValueType::Kind::Map:
		return containsBorrow(value->mapKey) || containsBorrow(value->mapValue);
	default:
		return false;
	}
}

// CM14: whether a resolved value type transitively mentions a resource type.
// `outer-alias` uses this: a type that crosses a component boundary may not
// carry a generative resource, however deeply it is nested.
bool valueRefersToResource(const ValuePtr& value)
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		return true;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (valueRefersToResource(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type && valueRefersToResource(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return valueRefersToResource(value->element);
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (valueRefersToResource(element))
				return true;
		return false;
	case ResolvedValueType::Kind::Result:
		return (value->ok && valueRefersToResource(*value->ok))
				|| (value->error && valueRefersToResource(*value->error));
	case ResolvedValueType::Kind::Stream:
		return value->streamElement && valueRefersToResource(*value->streamElement);
	case ResolvedValueType::Kind::Future:
		return value->futureElement && valueRefersToResource(*value->futureElement);
	case ResolvedValueType::Kind::Map:
		return valueRefersToResource(value->mapKey)
				|| valueRefersToResource(value->mapValue);
	default:
		return false;
	}
}

bool typeRefersToResource(const TypePtr& type)
{
	if (!type)
		return false;
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		return valueRefersToResource(type->value);
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			if (valueRefersToResource(value))
				return true;
		return type->func->result && valueRefersToResource(*type->func->result);
	case ResolvedType::Kind::Resource:
		return true;
	case ResolvedType::Kind::Instance:
		for (const ResolvedDecl& declaration : type->instance->exports)
			if (typeRefersToResource(declaration.type))
				return true;
		return false;
	case ResolvedType::Kind::Component:
		for (const ResolvedDecl& declaration : type->component->imports)
			if (typeRefersToResource(declaration.type))
				return true;
		for (const ResolvedDecl& declaration : type->component->exports)
			if (typeRefersToResource(declaration.type))
				return true;
		return false;
	}
	return false;
}
// CM14 `max-value-size`: the Canonical ABI assigns every value type an
// `elem_size` (CanonicalABI.md#element-size) and validation requires it to stay
// below 2^28 for *every* possible context. A 64-bit memory is one such context,
// so pointers are counted at their widest (16 bytes for a two-word
// `string`/`list`/`map`) and a `borrow` at its widest representation.
constexpr uint64_t kMaxValueByteSize = uint64_t{1} << 28;
constexpr uint32_t kMaxAbiPointerSize = 8;

uint64_t alignUp(uint64_t value, uint32_t alignment)
{
	// Forwarder, not a second spelling (`extern/MhLib/docs/REUSE.md` §7.1). A
	// `value` type carries 0 for "no alignment", which `div_ceil` cannot take.
	if (alignment <= 1)
		return value;
	return Elv::Util::div_ceil(value, static_cast<uint64_t>(alignment)) * alignment;
}

uint32_t discriminantSize(std::size_t cases)
{
	// CanonicalABI.md#alignment: the smallest integer covering the cases.
	if (cases <= 0x100)
		return 1;
	if (cases <= 0x10000)
		return 2;
	return 4;
}

uint32_t elementAlignment(const ValuePtr& value)
{
	if (!value)
		return 1;
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		switch (value->primitive) {
		case PrimitiveValueType::Bool:
		case PrimitiveValueType::S8:
		case PrimitiveValueType::U8:
			return 1;
		case PrimitiveValueType::S16:
		case PrimitiveValueType::U16:
			return 2;
		case PrimitiveValueType::S64:
		case PrimitiveValueType::U64:
		case PrimitiveValueType::F64:
			return 8;
		case PrimitiveValueType::String:
			return kMaxAbiPointerSize;
		default:
			return 4;
		}
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::Map:
		return kMaxAbiPointerSize;
	case ResolvedValueType::Kind::FixedList:
		return elementAlignment(value->element);
	case ResolvedValueType::Kind::Record: {
		uint32_t alignment = 1;
		for (const auto& field : value->fields)
			alignment = std::max(alignment, elementAlignment(field.second));
		return alignment;
	}
	case ResolvedValueType::Kind::Tuple: {
		uint32_t alignment = 1;
		for (const ValuePtr& element : value->tuple)
			alignment = std::max(alignment, elementAlignment(element));
		return alignment;
	}
	case ResolvedValueType::Kind::Variant: {
		uint32_t alignment = discriminantSize(value->cases.size());
		for (const ResolvedCase& item : value->cases)
			if (item.type)
				alignment = std::max(alignment, elementAlignment(*item.type));
		return alignment;
	}
	case ResolvedValueType::Kind::Option:
		return std::max<uint32_t>(1, elementAlignment(value->element));
	case ResolvedValueType::Kind::Result:
		return std::max<uint32_t>(
				std::max<uint32_t>(1, value->ok ? elementAlignment(*value->ok) : 1),
				value->error ? elementAlignment(*value->error) : 1);
	case ResolvedValueType::Kind::Enum:
		return discriminantSize(value->labels.size());
	case ResolvedValueType::Kind::Flags:
		if (value->labels.size() <= 8)
			return 1;
		return value->labels.size() <= 16 ? 2 : 4;
	case ResolvedValueType::Kind::Borrow:
		return 8;
	default:
		return 4;
	}
}

uint64_t elementSize(const ValuePtr& value)
{
	if (!value)
		return 0;
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		switch (value->primitive) {
		case PrimitiveValueType::Bool:
		case PrimitiveValueType::S8:
		case PrimitiveValueType::U8:
			return 1;
		case PrimitiveValueType::S16:
		case PrimitiveValueType::U16:
			return 2;
		case PrimitiveValueType::S64:
		case PrimitiveValueType::U64:
		case PrimitiveValueType::F64:
			return 8;
		case PrimitiveValueType::String:
			return 2 * kMaxAbiPointerSize;
		default:
			return 4;
		}
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::Map:
		return 2 * kMaxAbiPointerSize;
	case ResolvedValueType::Kind::FixedList: {
		const uint64_t per = elementSize(value->element);
		if (per == 0)
			return 0;
		if (value->fixedLength > kMaxValueByteSize / per)
			return kMaxValueByteSize;
		return per * value->fixedLength;
	}
	case ResolvedValueType::Kind::Record: {
		uint64_t size = 0;
		for (const auto& field : value->fields) {
			size = alignUp(size, elementAlignment(field.second));
			size += elementSize(field.second);
			if (size >= kMaxValueByteSize)
				return kMaxValueByteSize;
		}
		return alignUp(size, elementAlignment(value));
	}
	case ResolvedValueType::Kind::Tuple: {
		uint64_t size = 0;
		for (const ValuePtr& element : value->tuple) {
			size = alignUp(size, elementAlignment(element));
			size += elementSize(element);
			if (size >= kMaxValueByteSize)
				return kMaxValueByteSize;
		}
		return alignUp(size, elementAlignment(value));
	}
	case ResolvedValueType::Kind::Variant: {
		uint32_t alignment = 1;
		uint64_t payload = 0;
		for (const ResolvedCase& item : value->cases) {
			if (!item.type)
				continue;
			alignment = std::max(alignment, elementAlignment(*item.type));
			payload = std::max(payload, elementSize(*item.type));
		}
		uint64_t size = alignUp(discriminantSize(value->cases.size()), alignment);
		size += payload;
		return alignUp(size, elementAlignment(value));
	}
	case ResolvedValueType::Kind::Option: {
		const uint32_t alignment = elementAlignment(value);
		uint64_t size = alignUp(1, alignment);
		size += elementSize(value->element);
		return alignUp(size, alignment);
	}
	case ResolvedValueType::Kind::Result: {
		const uint32_t alignment = elementAlignment(value);
		uint64_t payload = 0;
		if (value->ok)
			payload = std::max(payload, elementSize(*value->ok));
		if (value->error)
			payload = std::max(payload, elementSize(*value->error));
		return alignUp(alignUp(1, alignment) + payload, alignment);
	}
	case ResolvedValueType::Kind::Enum:
		return discriminantSize(value->labels.size());
	case ResolvedValueType::Kind::Flags:
		if (value->labels.size() <= 8)
			return 1;
		return value->labels.size() <= 16 ? 2 : 4;
	case ResolvedValueType::Kind::Own:
		return 4;
	case ResolvedValueType::Kind::Borrow:
		return 8;
	default:
		return 4;
	}
}

bool valueTypeTooLarge(const ValuePtr& value)
{
	return elementSize(value) >= kMaxValueByteSize;
}

// CM14 `abi`: the direct (non-memory) flattening of a value type. Returns false
// for shapes this validator does not need to compare (variants and anything
// that already mandates a `memory` option); callers only use it to check a core
// function signature against a directly flattened component function.
bool flattenDirectTypes(const ValuePtr& value, std::vector<AbiCoreType>& out,
		unsigned depth = 0)
{
	if (!value || depth > 64)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		switch (value->primitive) {
		case PrimitiveValueType::Bool:
		case PrimitiveValueType::S8:
		case PrimitiveValueType::U8:
		case PrimitiveValueType::S16:
		case PrimitiveValueType::U16:
		case PrimitiveValueType::S32:
		case PrimitiveValueType::U32:
		case PrimitiveValueType::Char:
		case PrimitiveValueType::ErrorContext:
			out.push_back(AbiCoreType::I32);
			return true;
		case PrimitiveValueType::S64:
		case PrimitiveValueType::U64:
			out.push_back(AbiCoreType::I64);
			return true;
		case PrimitiveValueType::F32:
			out.push_back(AbiCoreType::F32);
			return true;
		case PrimitiveValueType::F64:
			out.push_back(AbiCoreType::F64);
			return true;
		default:
			return false;
		}
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (!flattenDirectTypes(field.second, out, depth + 1))
				return false;
		return true;
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (!flattenDirectTypes(element, out, depth + 1))
				return false;
		return true;
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
	case ResolvedValueType::Kind::Stream:
	case ResolvedValueType::Kind::Future:
	case ResolvedValueType::Kind::Enum:
	case ResolvedValueType::Kind::Flags:
		out.push_back(AbiCoreType::I32);
		return true;
	default:
		return false;
	}
}

// CM14 `annotated-names`/`resources`: every resource used by an export must be
// introduced by a preceding import/export in the same scope. A bag of inline
// exports is an instance type, so its resource-typed exports are the only names
// available to the functions it also exports.
void requireNamedResources(const ValuePtr& value,
		const std::set<uint32_t>& names, unsigned depth = 0)
{
	if (!value || depth > 64)
		return;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		if (!value->resourceId || names.count(*value->resourceId) == 0)
			fail("resource used in function does not have a name in this "
					"context");
		return;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			requireNamedResources(field.second, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type)
				requireNamedResources(*item.type, names, depth + 1);
		return;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		requireNamedResources(value->element, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			requireNamedResources(element, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Result:
		if (value->ok)
			requireNamedResources(*value->ok, names, depth + 1);
		if (value->error)
			requireNamedResources(*value->error, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Stream:
		if (value->streamElement)
			requireNamedResources(*value->streamElement, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Future:
		if (value->futureElement)
			requireNamedResources(*value->futureElement, names, depth + 1);
		return;
	case ResolvedValueType::Kind::Map:
		requireNamedResources(value->mapKey, names, depth + 1);
		requireNamedResources(value->mapValue, names, depth + 1);
		return;
	default:
		return;
	}
}

void validateBagResourceNames(const TypePtr& type,
		const std::set<uint32_t>& names, unsigned depth = 0)
{
	if (!type || depth > 64)
		return;
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		requireNamedResources(type->value, names, depth + 1);
		break;
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			requireNamedResources(value, names, depth + 1);
		if (type->func->result)
			requireNamedResources(*type->func->result, names, depth + 1);
		break;
	case ResolvedType::Kind::Instance:
		for (const ResolvedDecl& declaration : type->instance->exports)
			validateBagResourceNames(declaration.type, names, depth + 1);
		break;
	case ResolvedType::Kind::Component:
		for (const ResolvedDecl& declaration : type->component->imports)
			validateBagResourceNames(declaration.type, names, depth + 1);
		for (const ResolvedDecl& declaration : type->component->exports)
			validateBagResourceNames(declaration.type, names, depth + 1);
		break;
	case ResolvedType::Kind::Resource:
		break; // the export introduces the name itself
	}
}

// CM15: an instance type is a scheme over the abstract resources it declares.
// Every use of it as a value (an import, an export, or a nested instance-type
// export) instantiates those resources freshly, so two imports of the same
// instance type do not share an identity (resources.wast:12885/13424).
void collectAbstractResources(const ValuePtr& value,
		std::map<uint32_t, TypePtr>& out, unsigned depth = 0);

void collectAbstractResources(const TypePtr& type,
		std::map<uint32_t, TypePtr>& out, unsigned depth = 0)
{
	if (!type || depth > 64)
		return;
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		collectAbstractResources(type->value, out, depth + 1);
		break;
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			collectAbstractResources(value, out, depth + 1);
		if (type->func->result)
			collectAbstractResources(*type->func->result, out, depth + 1);
		break;
	case ResolvedType::Kind::Resource:
		if (type->resource->abstract)
			out.emplace(type->resource->id, type);
		break;
	case ResolvedType::Kind::Instance:
		for (const ResolvedDecl& declaration : type->instance->exports)
			collectAbstractResources(declaration.type, out, depth + 1);
		break;
	case ResolvedType::Kind::Component:
		for (const ResolvedDecl& declaration : type->component->imports)
			collectAbstractResources(declaration.type, out, depth + 1);
		for (const ResolvedDecl& declaration : type->component->exports)
			collectAbstractResources(declaration.type, out, depth + 1);
		break;
	}
}

void collectAbstractResources(const ValuePtr& value,
		std::map<uint32_t, TypePtr>& out, unsigned depth)
{
	if (!value || depth > 64)
		return;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		if (value->resourceAbstract && value->resourceId && value->resourceType)
			out.emplace(*value->resourceId, value->resourceType);
		break;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			collectAbstractResources(field.second, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Variant:
		for (const ResolvedCase& item : value->cases)
			if (item.type)
				collectAbstractResources(*item.type, out, depth + 1);
		break;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		collectAbstractResources(value->element, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			collectAbstractResources(element, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Result:
		if (value->ok)
			collectAbstractResources(*value->ok, out, depth + 1);
		if (value->error)
			collectAbstractResources(*value->error, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Stream:
		if (value->streamElement)
			collectAbstractResources(*value->streamElement, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Future:
		if (value->futureElement)
			collectAbstractResources(*value->futureElement, out, depth + 1);
		break;
	case ResolvedValueType::Kind::Map:
		collectAbstractResources(value->mapKey, out, depth + 1);
		collectAbstractResources(value->mapValue, out, depth + 1);
		break;
	default:
		break;
	}
}

class ComponentValidator {
public:
	ComponentValidator(const Component& component, const TypeScope* parent,
			ValidationState& state, ValidationScope* parentScope = nullptr)
		: component_(component), store_(component.store()), parent_(parent), state_(state)
	{
		scope_.typeScope.parent = parent_;
		scope_.parent = parentScope;
	}

	void run();
	ComponentIndexSpaces publicSpaces() const;
	std::shared_ptr<const ResolvedComponentType> signature() const
	{
		return signature_;
	}

private:
	const Component& component_;
	Store& store_;
	const TypeScope* parent_;
	ValidationState& state_;
	ValidationScope scope_;
	std::map<const ComponentTypeDef*, TypePtr> typeCache_;
	std::map<uint32_t, TypePtr> localResources_;
	std::set<const ResolvedType*> importVisibleTypes_;
	std::set<const ResolvedType*> exportVisibleTypes_;
	std::shared_ptr<const ResolvedComponentType> signature_;
	// Canonical component interning: resolved node -> Store TypeId.
	std::unordered_map<const ResolvedValueType*, TypeId> valueTypeIds_;
	std::unordered_map<const ResolvedType*, TypeId> resolvedTypeIds_;
	// Open scheme identity: resolved node -> alpha-equivalent SchemeId.
	std::unordered_map<const ResolvedType*, SchemeId> schemeIds_;

	void processDefinition(const ComponentDefinition& definition);
	void processCoreModule(uint32_t index);
	void processCoreInstance(uint32_t index);
	void processCoreType(uint32_t index);
	void processComponent(uint32_t index);
	void processInstance(uint32_t index);
	void processAlias(const Alias& alias, bool insideType,
			ValidationScope& scope);
	void processType(uint32_t index);
	void processCanon(uint32_t index);
	void processStart(uint32_t index);
	void processImport(uint32_t index);
	void processExport(uint32_t index);
	void processValue(uint32_t index);

	TypePtr resolveTypeDef(const ComponentTypeDef& definition,
			ValidationScope& scope, bool insideType);
	TypePtr resolveValueType(const ComponentValueType& type,
			const ValidationScope& scope);
	ValuePtr resolveValue(const ComponentValueType& type,
			const ValidationScope& scope);
	TypePtr resolveDefinedValueType(ComponentTypeView type,
			const ValidationScope& scope);
	TypePtr resolveFuncType(ComponentTypeView type,
			const ValidationScope& scope);
	TypePtr resolveResourceType(const ResourceType& type,
			ValidationScope& scope, bool insideType);
	TypePtr resolveTypeIndex(uint32_t index, const ValidationScope& scope,
			ResolvedType::Kind expected, const char* what);
	ValuePtr resolveValueIndex(uint32_t index, const ValidationScope& scope,
			const char* what);
	TypePtr buildDeclaredType(const ComponentTypeDef& definition,
			ValidationScope& scope);
	TypeId internValue(const ValuePtr& value);
	TypeId internResolvedType(const TypePtr& type);
	TypePtr cloneExportedType(const TypePtr& type);
	SchemeId internScheme(const TypePtr& type);
	void appendSchemeValue(std::string& key, const ValuePtr& value,
			std::map<uint32_t, uint32_t>& parameters) const;
	void appendSchemeType(std::string& key, const TypePtr& type,
			std::map<uint32_t, uint32_t>& parameters) const;
	void appendSchemeDeclarations(std::string& key,
			const std::vector<ResolvedDecl>& declarations,
			std::map<uint32_t, uint32_t>& parameters) const;
	bool isExternallyVisible(const ResolvedType* type, bool isImport,
			const VisibilityScope& local = {}) const;
	void validateExternalVisibility(const TypePtr& type, bool isImport,
			const ResolvedType* root, const VisibilityScope& local = {});
	void validateExternalValueVisibility(const ValuePtr& value, bool isImport,
			const VisibilityScope& local = {});
	std::vector<ComponentDeclRecord> canonicalDeclarations(
			const std::vector<ResolvedDecl>& declarations);
	ValuePtr substituteValue(const ValuePtr& value,
			const std::map<uint32_t, TypePtr>& resources) const;
	TypePtr substituteType(const TypePtr& type,
			const std::map<uint32_t, TypePtr>& resources) const;
	ResolvedDecl substituteDeclaration(const ResolvedDecl& declaration,
			const std::map<uint32_t, TypePtr>& resources) const;
	std::vector<ResolvedDecl> substituteDeclarations(
			const std::vector<ResolvedDecl>& declarations,
			const std::map<uint32_t, TypePtr>& resources) const;
	void processComponentDecl(const ComponentDecl& declaration,
			ValidationScope& scope);
	void processInstanceDecl(const InstanceDecl& declaration,
			ValidationScope& scope);
	ResolvedDecl resolveExternType(const ExternType& type,
			ValidationScope& scope);
	TypePtr instantiateInstanceType(const TypePtr& type);
	void addImportOrExport(const ResolvedDecl& declaration,
			ValidationScope& scope, bool isImport,
			const ComponentDefinitionRef& ref);
	void addTypeEntity(ValidationScope& scope, const TypePtr& type,
			ComponentDefinitionKind kind, uint32_t index);
	void validateAttributes(const NameAttributes& name, const SortIdx& sort,
			bool isImport);
	void validateFunctionAnnotations(const ResolvedDecl& declaration,
			const ValidationScope& scope, bool isImport);
	void validateCanonOpts(const Canon& canon);
	void validateCanon(const Canon& canon);
	void validateCanonicalAbi();
	//! Rejects a disabled Component Model feature with a named error (CM-20).
	void requireFeature(ComponentFeature feature, const char* what) const
	{
		if (!component_.features().contains(feature))
			fail("component feature `" + std::string(componentFeatureName(feature))
					+ "` is not enabled (" + what + ")");
	}
	void validateCoreTypeDef(const CoreTypeDef& definition,
			ValidationScope& scope);
	void validateCoreExternType(const CoreExternType& type,
			const std::vector<TypeId>& coreTypes,
			const char* what);
	void validateCoreValueType(const ValueType& type,
			const std::vector<TypeId>& coreTypes,
			const char* what);
	CoreExportMap buildCoreExports(const Module& module) const;
	bool coreModuleConforms(const Module& module, const CoreTypeDef& type) const;
	Entity coreEntityFromInfo(const CoreExportInfo& info) const;
	void instantiateComponent(const ComponentInstance& instance,
			ComponentDefinitionRef ref);
	std::shared_ptr<const ResolvedComponentType> buildSignature() const;

	bool typeEqual(const TypePtr& left, const TypePtr& right,
			bool exact = false) const;
	bool typeSubtype(const TypePtr& actual, const TypePtr& expected,
			bool exact = false) const;
	bool valueEqual(const ValuePtr& left, const ValuePtr& right,
			bool exact = false) const;
	bool valueContainsResource(const ValuePtr& value) const;
};
void ComponentValidator::run()
{
	scope_.typeScope.parent = parent_;
	for (const ComponentDefinition& definition : component_.definitions)
		processDefinition(definition);
	// Canonicalise the resolved component graph before publishing the local map.
	for (const TypePtr& type : scope_.typeScope.types)
		internResolvedType(type);
	const auto& instanceEntities =
			scope_.spaces.componentSpace(ComponentSort::Instance);
	for (const Entity& entity : instanceEntities)
		if (entity.type)
			internResolvedType(entity.type);
	for (const Entity& entity : instanceEntities) {
		if (!entity.type || entity.ref.owner != &component_
				|| entity.ref.kind != ComponentDefinitionKind::Instance
				|| entity.ref.index >= component_.instances.size())
			continue;
		const ComponentInstance& instance = component_.instances[entity.ref.index];
		instance.typeId = entity.type->typeId;
		instance.schemeId = SchemeId{SchemeId::kNone};
		if (entity.type->typeId.isNone()) {
			const auto found = schemeIds_.find(entity.type.get());
			if (found != schemeIds_.end())
				instance.schemeId = found->second;
		}
	}
	signature_ = buildSignature();

	// Publish parallel closed and scheme identities. Both vectors mirror the
	// component type index space exactly, including aliases and imported types.
	component_.localTypeIds.clear();
	component_.localSchemeIds.clear();
	component_.localTypeIds.reserve(scope_.typeScope.types.size());
	component_.localSchemeIds.reserve(scope_.typeScope.types.size());
	for (const TypePtr& type : scope_.typeScope.types) {
		component_.localTypeIds.push_back(type
				? type->typeId : TypeId{TypeId::kNone});
		SchemeId scheme{SchemeId::kNone};
		// A type can now carry both identities: an open type whose abstract
		// resources are all nominal is also interned as a closed record (GAP-24),
		// and the scheme stays the alpha-equivalence contract.
		if (type) {
			const auto found = schemeIds_.find(type.get());
			if (found != schemeIds_.end())
				scheme = found->second;
		}
		component_.localSchemeIds.push_back(scheme);
	}
	// The local TypeIds are now published, so the Canonical ABI checks can use
	// the same closed identities the runtime will see.
	validateCanonicalAbi();
}

void ComponentValidator::validateCanonicalAbi()
{
	const TypeStore& store = store_.types().store();
	const auto optionsFor = [](const Canon& canon,
			WASM::CanonicalAbiOptions& options) {
		for (const CanonOpt& opt : canon.opts) {
			switch (opt.kind) {
			case CanonOptKind::Utf8:
				options.stringEncoding =
						WASM::CanonicalAbiOptions::StringEncoding::Utf8;
				break;
			case CanonOptKind::Utf16:
				options.stringEncoding =
						WASM::CanonicalAbiOptions::StringEncoding::Utf16;
				break;
			case CanonOptKind::Latin1Utf16:
				options.stringEncoding =
						WASM::CanonicalAbiOptions::StringEncoding::Latin1Utf16;
				break;
			case CanonOptKind::Memory:
				options.memory = opt.index;
				break;
			case CanonOptKind::Realloc:
				options.realloc = opt.index;
				break;
			case CanonOptKind::PostReturn:
				options.postReturn = opt.index;
				break;
			case CanonOptKind::Async:
				options.async = true;
				break;
			case CanonOptKind::Callback:
				options.callback = opt.index;
				break;
			}
		}
		if (canon.async)
			options.async = *canon.async;
	};
	// A lifted or lowered function's resolved type is not necessarily in the
	// component's local type index space: an `alias export` out of an imported
	// instance carries its own node, which no earlier pass interns. A closed
	// type is interned here so the ABI check sees the identity the loader will;
	// open types are rejected by the caller before this runs.
	const auto canonicalTypeOf = [&](const Canon& canon) -> TypeId {
		if (canon.kind == Canon::Kind::Lift)
			return component_.typeId(canon.typeIndex);
		const Entity* entity = scope_.spaces.require(ComponentSort::Func,
				canon.funcIndex, "canon lower function type");
		if (!entity || !entity->type)
			return TypeId{TypeId::kNone};
		if (!entity->type->typeId.isNone())
			return entity->type->typeId;
		return internResolvedType(entity->type);
	};

	for (const Canon& canon : component_.canons) {
		WASM::CanonicalAbiOptions options;
		optionsFor(canon, options);
		switch (canon.kind) {
		case Canon::Kind::Lift:
		case Canon::Kind::Lower: {
			// CM15: a function type that mentions an abstract resource is an
			// open *scheme*, not a closed Store identity. There is no ABI
			// signature to look up, but every value shape it contains is
			// flattenable (handles are i32), so the shape has already been
			// validated; do not demand a closed identity.
			const TypePtr openType = canon.kind == Canon::Kind::Lift
					? resolveTypeIndex(canon.typeIndex, scope_,
							ResolvedType::Kind::Func, "function type")
					: [&]() -> TypePtr {
						const Entity* entity = scope_.spaces.require(
								ComponentSort::Func, canon.funcIndex,
								"canon lower function");
						return entity ? entity->type : TypePtr{};
					}();
			if (openType && containsAbstractResource(openType))
				break;
			const TypeId type = canonicalTypeOf(canon);
			if (type.isNone())
				fail("canon lift/lower type has no closed identity");
			options.direction = canon.kind == Canon::Kind::Lift
					? WASM::CanonicalAbiOptions::Direction::Lift
					: WASM::CanonicalAbiOptions::Direction::Lower;
			for (const CanonOpt& opt : canon.opts)
				if (opt.kind == CanonOptKind::Memory) {
					const Entity* memory = scope_.spaces.require(CoreSort::Memory,
							opt.index, "memory canonopt");
					if (memory && memory->memory.indexType == MemoryIndexType::I64)
						options.pointerSize = 8;
				}
			if (store.canonicalAbi(type, options) == nullptr)
				fail("canon lift/lower type cannot be flattened by the "
						"Canonical ABI");
			break;
		}
		case Canon::Kind::TaskReturn:
			for (const ComponentValueType& result : canon.results) {
				ComponentValueType resolved = result;
				if (resolved.kind == ComponentValueType::Kind::TypeIndex) {
					const TypeId id = component_.typeId(resolved.typeIndex);
					if (id.isNone())
						fail("task.return result has no closed identity");
					resolved.kind = ComponentValueType::Kind::TypeId;
					resolved.typeIndex = id.value;
				}
				std::vector<AbiCoreType> flat;
				if (!store.canonicalAbiFlatValue(resolved, flat,
						options.pointerSize))
					fail("task.return result cannot be flattened");
			}
			break;
		case Canon::Kind::StreamRead:
		case Canon::Kind::StreamWrite:
		case Canon::Kind::FutureRead:
		case Canon::Kind::FutureWrite: {
			const TypeId type = component_.typeId(canon.typeIndex);
			if (type.isNone())
				continue; // already reported by validateCanon()
			const ComponentTypeView view = store.componentType(type);
			if (view.hasStreamElement()) {
				WASM::CanonicalAbiLayout layout;
				if (!store.canonicalAbiLayoutValue(view.streamElement(), options,
						layout))
					fail("stream/future element type has no Canonical ABI layout");
				if (options.memory
						== WASM::CanonicalAbiOptions::kNoIndex)
					fail("stream/future copy requires a memory canonopt");
			}
			break;
		}
		default:
			break;
		}
	}
}

ComponentIndexSpaces ComponentValidator::publicSpaces() const
{
	ComponentIndexSpaces out;
	auto copy = [](const std::vector<Entity>& from, auto& to) {
		to.reserve(from.size());
		for (const Entity& entity : from)
			to.push_back(entity.ref);
	};
	copy(scope_.spaces.coreFuncs, out.coreFuncs);
	copy(scope_.spaces.coreTables, out.coreTables);
	copy(scope_.spaces.coreMemories, out.coreMemories);
	copy(scope_.spaces.coreGlobals, out.coreGlobals);
	copy(scope_.spaces.coreTags, out.coreTags);
	copy(scope_.spaces.coreTypes, out.coreTypes);
	copy(scope_.spaces.coreModules, out.coreModules);
	copy(scope_.spaces.coreInstances, out.coreInstances);
	copy(scope_.spaces.funcs, out.funcs);
	copy(scope_.spaces.values, out.values);
	copy(scope_.spaces.types, out.types);
	copy(scope_.spaces.components, out.components);
	copy(scope_.spaces.instances, out.instances);
	return out;
}

TypePtr ComponentValidator::resolveTypeIndex(uint32_t index,
		const ValidationScope& scope, ResolvedType::Kind expected,
		const char* what)
{
	if (index >= scope.typeScope.types.size())
		fail("type index out of bounds");
	const TypePtr& type = scope.typeScope.types[index];
	if (type->kind != expected)
		fail(std::string("type index is not a ") + what);
	return type;
}

ValuePtr ComponentValidator::resolveValueIndex(uint32_t index,
		const ValidationScope& scope, const char* what)
{
	const Entity* entity = scope.spaces.require(ComponentSort::Value, index, what);
	if (!entity->type || entity->type->kind != ResolvedType::Kind::Value)
		fail(std::string(what) + " is not a value");
	return entity->type->value;
}

void ComponentValidator::addTypeEntity(ValidationScope& scope,
		const TypePtr& type, ComponentDefinitionKind kind, uint32_t index)
{
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_, kind, index};
	entity.sort = componentSortIndex(ComponentSort::Type);
	entity.type = type;
	scope.spaces.types.push_back(std::move(entity));
}
TypePtr ComponentValidator::resolveValueType(const ComponentValueType& type,
		const ValidationScope& scope)
{
	if (type.kind == ComponentValueType::Kind::TypeIndex)
		return resolveTypeIndex(type.typeIndex, scope, ResolvedType::Kind::Value,
				"defined type");
	if (type.kind == ComponentValueType::Kind::TypeId)
		fail("canonical value reference cannot be resolved in a local scope");
	if (type.primitive == PrimitiveValueType::Invalid)
		fail("invalid primitive value type");
	auto value = std::make_shared<ResolvedValueType>();
	value->kind = ResolvedValueType::Kind::Primitive;
	value->primitive = type.primitive;
	return makeType(value);
}

ValuePtr ComponentValidator::resolveValue(const ComponentValueType& type,
		const ValidationScope& scope)
{
	return resolveValueType(type, scope)->value;
}

TypePtr ComponentValidator::resolveDefinedValueType(ComponentTypeView type,
		const ValidationScope& scope)
{
	auto value = std::make_shared<ResolvedValueType>();
	value->primitive = type.primitive();
	value->fixedLength = type.fixedLength();
	for (const StringId label : type.labels())
		value->labels.emplace_back(store_.types().store().string(label));

	switch (type.kind()) {
	case TypeKind::ComponentPrimitive:
		if (type.primitive() == PrimitiveValueType::Invalid)
			fail("invalid primitive value type");
		value->kind = ResolvedValueType::Kind::Primitive;
		break;
	case TypeKind::ComponentRecord: {
		const auto fields = type.fields();
		if (fields.empty())
			fail("record type must have at least one field");
		std::set<std::string> labels;
		for (const ComponentField& field : fields) {
			const std::string name(store_.types().store().string(field.name));
			checkLabel(name, "record field", labels);
			value->fields.emplace_back(name, resolveValue(field.type, scope));
		}
		value->kind = ResolvedValueType::Kind::Record;
		break;
	}
	case TypeKind::ComponentVariant: {
		const auto cases = type.cases();
		if (cases.empty())
			fail("variant type must have at least one case");
		std::set<std::string> labels;
		for (const ComponentCase& item : cases) {
			const std::string name(store_.types().store().string(item.label));
			checkLabel(name, "variant case", labels);
			ResolvedCase resolved;
			resolved.label = name;
			if (item.hasType)
				resolved.type = resolveValue(item.type, scope);
			value->cases.push_back(std::move(resolved));
		}
		value->kind = ResolvedValueType::Kind::Variant;
		break;
	}
	case TypeKind::ComponentList:
		value->kind = ResolvedValueType::Kind::List;
		value->element = resolveValue(type.element(), scope);
		break;
	case TypeKind::ComponentFixedList:
		if (type.fixedLength() == 0)
			fail("fixed-length list length must be larger than 0");
		value->kind = ResolvedValueType::Kind::FixedList;
		value->element = resolveValue(type.element(), scope);
		break;
	case TypeKind::ComponentTuple: {
		const auto elements = type.tuple();
		if (elements.empty())
			fail("tuple type must have at least one type");
		value->kind = ResolvedValueType::Kind::Tuple;
		for (const ComponentValueType& element : elements)
			value->tuple.push_back(resolveValue(element, scope));
		break;
	}
	case TypeKind::ComponentFlags: {
		const auto labels = type.labels();
		if (labels.empty())
			fail("flags must have at least one entry");
		if (labels.size() > 32)
			fail("cannot have more than 32 flags");
		std::set<std::string> seen;
		for (const StringId label : labels)
			checkLabel(std::string(store_.types().store().string(label)),
					"flag", seen);
		value->kind = ResolvedValueType::Kind::Flags;
		break;
	}
	case TypeKind::ComponentEnum: {
		const auto labels = type.labels();
		if (labels.empty())
			fail("enum type must have at least one variant");
		std::set<std::string> seen;
		for (const StringId label : labels)
			checkLabel(std::string(store_.types().store().string(label)),
					"enum tag", seen);
		value->kind = ResolvedValueType::Kind::Enum;
		break;
	}
	case TypeKind::ComponentOption:
		value->kind = ResolvedValueType::Kind::Option;
		value->element = resolveValue(type.element(), scope);
		break;
	case TypeKind::ComponentResult:
		value->kind = ResolvedValueType::Kind::Result;
		if (type.hasResultOk())
			value->ok = resolveValue(type.resultOk(), scope);
		if (type.hasResultError())
			value->error = resolveValue(type.resultError(), scope);
		break;
	case TypeKind::ComponentOwn:
	case TypeKind::ComponentBorrow: {
		const TypePtr resource = resolveTypeIndex(type.typeRef(), scope,
				ResolvedType::Kind::Resource, "resource type");
		value->resourceId = resource->resource->id;
		value->resourceTypeId = resource->typeId;
		value->resourceType = resource;
		value->resourceAbstract = resource->resource->abstract;
		value->kind = type.kind() == TypeKind::ComponentOwn
				? ResolvedValueType::Kind::Own : ResolvedValueType::Kind::Borrow;
		break;
	}
	case TypeKind::ComponentStream: {
		if (type.hasStreamElement()) {
			const TypePtr elementType = resolveValueType(type.streamElement(), scope);
			const ValuePtr element = elementType->value;
			if (element->kind == ResolvedValueType::Kind::Primitive
					&& element->primitive == PrimitiveValueType::Char)
				fail("stream element type cannot be char");
			if (containsBorrow(element))
				fail("stream element type cannot contain a borrow");
			value->streamElement = element;
		}
		value->kind = ResolvedValueType::Kind::Stream;
		break;
	}
	case TypeKind::ComponentFuture:
		if (type.hasStreamElement()) {
			const TypePtr elementType = resolveValueType(type.streamElement(), scope);
			const ValuePtr element = elementType->value;
			if (containsBorrow(element))
				fail("future element type cannot contain a borrow");
			value->futureElement = element;
		}
		value->kind = ResolvedValueType::Kind::Future;
		break;
	case TypeKind::ComponentMap:
		value->kind = ResolvedValueType::Kind::Map;
		value->mapKey = resolveValue(type.mapKey(), scope);
		value->mapValue = resolveValue(type.mapValue(), scope);
		if (!isMapKeyType(value->mapKey))
			fail("invalid map key type");
		if (containsHandle(value->mapValue))
			fail("map value type cannot contain a handle");
		break;
	default:
		fail("component defined-value record has a non-value kind");
	}
	const TypePtr resolved = makeType(value);
	value->owner = resolved.get();
	// CM14 `max-value-size`: every defined value type must have an `elem_size`
	// below 2^28 (CanonicalABI.md#element-size); the check is on the whole type,
	// so a sum of individually small leaves cannot slip through.
	if (valueTypeTooLarge(value))
		fail("value type exceeds maximum byte size");
	return resolved;
}
TypePtr ComponentValidator::resolveFuncType(ComponentTypeView type,
		const ValidationScope& scope)
{
	auto func = std::make_shared<ResolvedFuncType>();
	func->isAsync = (type.flags() & TypeFlagAsync) != 0;
	if (func->isAsync)
		requireFeature(ComponentFeature::Async, "async function type");
	std::set<std::string> labels;
	for (const ComponentFuncParam& param : type.params()) {
		const std::string name(store_.types().store().string(param.name));
		checkLabel(name, "function parameter", labels);
		func->params.emplace_back(name, resolveValue(param.type, scope));
	}
	const auto results = type.results();
	if (!results.empty()) {
		const ValuePtr result = resolveValue(results.front(), scope);
		if (containsBorrow(result))
			fail("function result type cannot contain a borrow");
		func->result = result;
	}
	return makeType(func);
}

TypePtr ComponentValidator::resolveResourceType(const ResourceType& type,
		ValidationScope& scope, bool insideType)
{
	if (insideType)
		fail("resource type definitions are not allowed inside component/instance types");
	if (type.rep.opcode != ValueTypeCode::I32
			&& type.rep.opcode != ValueTypeCode::I64)
		fail("resource representation type must be i32 or i64");
	auto resource = std::make_shared<ResolvedResourceType>();
	resource->id = state_.nextResourceId++;
	resource->rep = type.rep;
	resource->abstract = false;
	if (type.destructor) {
		const Entity* dtor = scope.spaces.require(CoreSort::Func,
				*type.destructor, "resource destructor");
		resource->destructor = dtor->ref;
	}
	const TypePtr resolved = makeType(resource);
	localResources_.emplace(resource->id, resolved);
	return resolved;
}

TypePtr ComponentValidator::resolveTypeDef(const ComponentTypeDef& definition,
		ValidationScope& scope, bool insideType)
{
	const auto cached = typeCache_.find(&definition);
	if (cached != typeCache_.end())
		return cached->second;

	TypePtr type;
	switch (definition.kind) {
	case ComponentTypeDef::Kind::DefinedValue:
		type = resolveDefinedValueType(
				store_.types().store().componentType(definition.id), scope);
		break;
	case ComponentTypeDef::Kind::Func:
		type = resolveFuncType(
				store_.types().store().componentType(definition.id), scope);
		break;
	case ComponentTypeDef::Kind::Component:
	case ComponentTypeDef::Kind::Instance:
		type = buildDeclaredType(definition, scope);
		break;
	case ComponentTypeDef::Kind::Resource:
		type = resolveResourceType(definition.resource(), scope, insideType);
		break;
	}
	// Defined value/function/resource definitions already have a Store id from
	// the parser. Component/instance types and schemes stay kNone until their
	// declaration payloads are canonicalised.
	if (definition.kind != ComponentTypeDef::Kind::Component
			&& definition.kind != ComponentTypeDef::Kind::Instance)
		type->typeId = definition.id;
	typeCache_.emplace(&definition, type);
	return type;
}

TypePtr ComponentValidator::buildDeclaredType(
		const ComponentTypeDef& definition, ValidationScope& scope)
{
	ValidationScope local;
	local.typeScope.parent = &scope.typeScope;
	local.parent = &scope;
	local.typeDeclarator = true;

	if (definition.kind == ComponentTypeDef::Kind::Component) {
		for (const ComponentDecl& declaration : definition.componentDecls())
			processComponentDecl(declaration, local);
		auto result = std::make_shared<ResolvedComponentType>();
		result->imports = local.imports;
		result->exports = local.exports;
		return makeType(result);
	}

	if (definition.kind == ComponentTypeDef::Kind::Instance) {
		for (const InstanceDecl& declaration : definition.instanceDecls())
			processInstanceDecl(declaration, local);
		auto result = std::make_shared<ResolvedInstanceType>();
		result->exports = local.exports;
		return makeType(result);
	}

	fail("buildDeclaredType called for a non-declaring type");
}

ValuePtr ComponentValidator::substituteValue(const ValuePtr& value,
		const std::map<uint32_t, TypePtr>& resources) const
{
	if (!value)
		return {};
	auto out = std::make_shared<ResolvedValueType>(*value);
	switch (value->kind) {
	case ResolvedValueType::Kind::Record:
		out->fields.clear();
		out->fields.reserve(value->fields.size());
		for (const auto& [name, field] : value->fields)
			out->fields.emplace_back(name, substituteValue(field, resources));
		break;
	case ResolvedValueType::Kind::Variant:
		out->cases.clear();
		out->cases.reserve(value->cases.size());
		for (const ResolvedCase& item : value->cases) {
			ResolvedCase replacement;
			replacement.label = item.label;
			if (item.type)
				replacement.type = substituteValue(*item.type, resources);
			out->cases.push_back(std::move(replacement));
		}
		break;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		out->element = substituteValue(value->element, resources);
		break;
	case ResolvedValueType::Kind::Tuple:
		out->tuple.clear();
		out->tuple.reserve(value->tuple.size());
		for (const ValuePtr& element : value->tuple)
			out->tuple.push_back(substituteValue(element, resources));
		break;
	case ResolvedValueType::Kind::Result:
		if (value->ok)
			out->ok = substituteValue(*value->ok, resources);
		if (value->error)
			out->error = substituteValue(*value->error, resources);
		break;
	case ResolvedValueType::Kind::Stream:
		if (value->streamElement)
			out->streamElement = substituteValue(*value->streamElement, resources);
		break;
	case ResolvedValueType::Kind::Future:
		if (value->futureElement)
			out->futureElement = substituteValue(*value->futureElement, resources);
		break;
	case ResolvedValueType::Kind::Map:
		out->mapKey = substituteValue(value->mapKey, resources);
		out->mapValue = substituteValue(value->mapValue, resources);
		break;
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		if (value->resourceId) {
			const auto found = resources.find(*value->resourceId);
			if (found != resources.end() && found->second
					&& found->second->kind == ResolvedType::Kind::Resource) {
				out->resourceId = found->second->resource->id;
				out->resourceTypeId = found->second->typeId;
				out->resourceType = found->second;
				out->resourceAbstract = found->second->resource->abstract;
			}
		}
		break;
	default:
		break;
	}
	return out;
}

TypePtr ComponentValidator::substituteType(const TypePtr& type,
		const std::map<uint32_t, TypePtr>& resources) const
{
	if (!type)
		return {};
	if (type->kind == ResolvedType::Kind::Resource) {
		const auto found = resources.find(type->resource->id);
		return found != resources.end() ? found->second : type;
	}

	auto out = std::make_shared<ResolvedType>(*type);
	out->typeId = TypeId{TypeId::kNone};
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		out->value = substituteValue(type->value, resources);
		break;
	case ResolvedType::Kind::Func: {
		auto func = std::make_shared<ResolvedFuncType>(*type->func);
		func->params.clear();
		func->params.reserve(type->func->params.size());
		for (const auto& [name, value] : type->func->params)
			func->params.emplace_back(name, substituteValue(value, resources));
		if (type->func->result)
			func->result = substituteValue(*type->func->result, resources);
		out->func = std::move(func);
		break;
	}
	case ResolvedType::Kind::Instance: {
		auto instance = std::make_shared<ResolvedInstanceType>(*type->instance);
		instance->exports = substituteDeclarations(type->instance->exports,
				resources);
		out->instance = std::move(instance);
		break;
	}
	case ResolvedType::Kind::Component: {
		auto component = std::make_shared<ResolvedComponentType>(*type->component);
		component->imports = substituteDeclarations(type->component->imports,
				resources);
		component->exports = substituteDeclarations(type->component->exports,
				resources);
		out->component = std::move(component);
		break;
	}
	case ResolvedType::Kind::Resource:
		break;
	}
	return out;
}

ResolvedDecl ComponentValidator::substituteDeclaration(
		const ResolvedDecl& declaration,
		const std::map<uint32_t, TypePtr>& resources) const
{
	ResolvedDecl out = declaration;
	if (declaration.type)
		out.type = substituteType(declaration.type, resources);
	return out;
}

std::vector<ResolvedDecl> ComponentValidator::substituteDeclarations(
		const std::vector<ResolvedDecl>& declarations,
		const std::map<uint32_t, TypePtr>& resources) const
{
	std::vector<ResolvedDecl> out;
	out.reserve(declarations.size());
	for (const ResolvedDecl& declaration : declarations)
		out.push_back(substituteDeclaration(declaration, resources));
	return out;
}

TypePtr ComponentValidator::instantiateInstanceType(const TypePtr& type)
{
	if (!type || type->kind != ResolvedType::Kind::Instance)
		return type;
	std::map<uint32_t, TypePtr> abstractResources;
	collectAbstractResources(type, abstractResources);
	if (abstractResources.empty())
		return type;
	std::map<uint32_t, TypePtr> substitutions;
	for (const auto& [id, original] : abstractResources) {
		if (!original || original->kind != ResolvedType::Kind::Resource)
			continue;
		auto resource = std::make_shared<ResolvedResourceType>(
				*original->resource);
		resource->id = state_.nextResourceId++;
		resource->abstract = true;
		const TypePtr fresh = makeType(resource);
		ComponentResourcePayload payload;
		payload.rep.opcode = ValueTypeCode::I32;
		payload.rep.heapType = 0;
		payload.abstract = true;
		fresh->typeId = store_.types().store().addComponentResource(payload);
		substitutions.emplace(id, fresh);
	}
	return substituteType(type, substitutions);
}

void ComponentValidator::appendSchemeValue(std::string& key,
		const ValuePtr& value,
		std::map<uint32_t, uint32_t>& parameters) const
{
	if (!value) {
		appendSchemeU8(key, 0);
		return;
	}
	appendSchemeU8(key, static_cast<uint8_t>(value->kind) + 1);
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		appendSchemeU8(key, static_cast<uint8_t>(value->primitive));
		break;
	case ResolvedValueType::Kind::Record:
		appendSchemeU32(key, static_cast<uint32_t>(value->fields.size()));
		for (const auto& [name, field] : value->fields) {
			appendSchemeString(key, name);
			appendSchemeValue(key, field, parameters);
		}
		break;
	case ResolvedValueType::Kind::Variant:
		appendSchemeU32(key, static_cast<uint32_t>(value->cases.size()));
		for (const ResolvedCase& item : value->cases) {
			appendSchemeString(key, item.label);
			appendSchemeU8(key, item.type ? 1 : 0);
			if (item.type)
				appendSchemeValue(key, *item.type, parameters);
		}
		break;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		appendSchemeValue(key, value->element, parameters);
		if (value->kind == ResolvedValueType::Kind::FixedList)
			appendSchemeU32(key, value->fixedLength);
		break;
	case ResolvedValueType::Kind::Tuple:
		appendSchemeU32(key, static_cast<uint32_t>(value->tuple.size()));
		for (const ValuePtr& element : value->tuple)
			appendSchemeValue(key, element, parameters);
		break;
	case ResolvedValueType::Kind::Flags:
	case ResolvedValueType::Kind::Enum:
		appendSchemeU32(key, static_cast<uint32_t>(value->labels.size()));
		for (const std::string& label : value->labels)
			appendSchemeString(key, label);
		break;
	case ResolvedValueType::Kind::Result:
		appendSchemeU8(key, value->ok ? 1 : 0);
		if (value->ok)
			appendSchemeValue(key, *value->ok, parameters);
		appendSchemeU8(key, value->error ? 1 : 0);
		if (value->error)
			appendSchemeValue(key, *value->error, parameters);
		break;
	case ResolvedValueType::Kind::Map:
		appendSchemeValue(key, value->mapKey, parameters);
		appendSchemeValue(key, value->mapValue, parameters);
		break;
	case ResolvedValueType::Kind::Stream:
		appendSchemeU8(key, value->streamElement ? 1 : 0);
		if (value->streamElement)
			appendSchemeValue(key, *value->streamElement, parameters);
		break;
	case ResolvedValueType::Kind::Future:
		appendSchemeU8(key, value->futureElement ? 1 : 0);
		if (value->futureElement)
			appendSchemeValue(key, *value->futureElement, parameters);
		break;
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow: {
		if (value->resourceAbstract && value->resourceId) {
			const auto inserted = parameters.emplace(*value->resourceId,
					static_cast<uint32_t>(parameters.size()));
			appendSchemeU8(key, 1);
			appendSchemeU32(key, inserted.first->second);
		} else {
			appendSchemeU8(key, 0);
			appendSchemeU32(key, value->resourceTypeId.value);
		}
		break;
	}
	}
}

void ComponentValidator::appendSchemeDeclarations(std::string& key,
		const std::vector<ResolvedDecl>& declarations,
		std::map<uint32_t, uint32_t>& parameters) const
{
	appendSchemeU32(key, static_cast<uint32_t>(declarations.size()));
	for (const ResolvedDecl& declaration : declarations) {
		appendSchemeString(key, declaration.name.name);
		appendSchemeU16(key, static_cast<uint16_t>(declaration.sort.sort));
		appendSchemeU16(key, declaration.sort.core
				? static_cast<uint16_t>(declaration.sort.core->sort) : 0);
		appendSchemeU8(key, declaration.coreModule ? 1 : 0);
		appendSchemeU8(key, declaration.type ? 1 : 0);
		if (declaration.type)
			appendSchemeType(key, declaration.type, parameters);
	}
}

void ComponentValidator::appendSchemeType(std::string& key,
		const TypePtr& type,
		std::map<uint32_t, uint32_t>& parameters) const
{
	if (!type) {
		appendSchemeU8(key, 0);
		return;
	}
	appendSchemeU8(key, static_cast<uint8_t>(type->kind) + 1);
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		appendSchemeValue(key, type->value, parameters);
		break;
	case ResolvedType::Kind::Func:
		appendSchemeU8(key, type->func->isAsync ? 1 : 0);
		appendSchemeU32(key,
				static_cast<uint32_t>(type->func->params.size()));
		for (const auto& [name, value] : type->func->params) {
			appendSchemeString(key, name);
			appendSchemeValue(key, value, parameters);
		}
		appendSchemeU8(key, type->func->result ? 1 : 0);
		if (type->func->result)
			appendSchemeValue(key, *type->func->result, parameters);
		break;
	case ResolvedType::Kind::Resource:
		if (type->resource->abstract) {
			const auto inserted = parameters.emplace(type->resource->id,
					static_cast<uint32_t>(parameters.size()));
			appendSchemeU8(key, 1);
			appendSchemeU32(key, inserted.first->second);
		} else {
			appendSchemeU8(key, 0);
			appendSchemeU32(key, type->typeId.value);
		}
		break;
	case ResolvedType::Kind::Instance:
		appendSchemeDeclarations(key, type->instance->exports, parameters);
		break;
	case ResolvedType::Kind::Component:
		appendSchemeDeclarations(key, type->component->imports, parameters);
		appendSchemeDeclarations(key, type->component->exports, parameters);
		break;
	}
}

SchemeId ComponentValidator::internScheme(const TypePtr& type)
{
	std::string key;
	std::map<uint32_t, uint32_t> parameters;
	appendSchemeType(key, type, parameters);
	return store_.types().store().internScheme(std::move(key),
			static_cast<uint32_t>(parameters.size()));
}

bool ComponentValidator::isExternallyVisible(const ResolvedType* type,
		bool isImport, const VisibilityScope& local) const
{
	if (!type)
		return false;
	if (local.imports && local.imports->count(type))
		return true;
	if (!isImport && local.exports && local.exports->count(type))
		return true;
	if (importVisibleTypes_.count(type))
		return true;
	return !isImport && exportVisibleTypes_.count(type);
}

void ComponentValidator::validateExternalValueVisibility(const ValuePtr& value,
		bool isImport, const VisibilityScope& local)
{
	if (!value)
		return;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		if (!isExternallyVisible(value->resourceType.get(), isImport, local))
			fail("resource type used by an import/export has no external name");
		break;
	case ResolvedValueType::Kind::Record:
	case ResolvedValueType::Kind::Variant:
	case ResolvedValueType::Kind::Enum:
	case ResolvedValueType::Kind::Flags:
		if (!isExternallyVisible(value->owner, isImport, local))
			fail("named structural type used by an import/export has no external name");
		if (value->kind == ResolvedValueType::Kind::Record) {
			for (const auto& field : value->fields)
				validateExternalValueVisibility(field.second, isImport, local);
			break;
		}
		if (value->kind == ResolvedValueType::Kind::Variant) {
			for (const ResolvedCase& item : value->cases)
				if (item.type)
					validateExternalValueVisibility(*item.type, isImport, local);
		}
		break;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		validateExternalValueVisibility(value->element, isImport, local);
		break;
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			validateExternalValueVisibility(element, isImport, local);
		break;
	case ResolvedValueType::Kind::Result:
		if (value->ok)
			validateExternalValueVisibility(*value->ok, isImport, local);
		if (value->error)
			validateExternalValueVisibility(*value->error, isImport, local);
		break;
	case ResolvedValueType::Kind::Stream:
		if (value->streamElement)
			validateExternalValueVisibility(*value->streamElement, isImport, local);
		break;
	case ResolvedValueType::Kind::Future:
		if (value->futureElement)
			validateExternalValueVisibility(*value->futureElement, isImport, local);
		break;
	case ResolvedValueType::Kind::Map:
		validateExternalValueVisibility(value->mapKey, isImport, local);
		validateExternalValueVisibility(value->mapValue, isImport, local);
		break;
	default:
		break;
	}
}

void ComponentValidator::validateExternalVisibility(const TypePtr& type,
		bool isImport, const ResolvedType* root, const VisibilityScope& local)
{
	if (!type)
		return;
	if (type.get() == root) {
		// CM14: the declaration's *own* type is exempt from having another
		// external name (it is the thing being exported), but its contents are
		// not. Returning here exempted the whole closure, so `(export "t"
		// (type $L))` never examined `$L`'s reference to the unexported `$Rec`
		// — the entire `external-visibility` corpus batch.
		switch (type->kind) {
		case ResolvedType::Kind::Value:
			validateExternalValueVisibility(type->value, isImport, local);
			break;
		case ResolvedType::Kind::Func:
			for (const auto& [name, value] : type->func->params)
				validateExternalValueVisibility(value, isImport, local);
			if (type->func->result)
				validateExternalValueVisibility(*type->func->result, isImport,
						local);
			break;
		case ResolvedType::Kind::Instance:
		case ResolvedType::Kind::Component:
			// The nested declarations are validated in their own scope below
			// and again when their type definition was built.
			break;
		case ResolvedType::Kind::Resource:
			break; // the exported resource is the externally named type
		}
		return;
	}
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		validateExternalValueVisibility(type->value, isImport, local);
		break;
	case ResolvedType::Kind::Func:
		for (const auto& [name, value] : type->func->params)
			validateExternalValueVisibility(value, isImport, local);
		if (type->func->result)
			validateExternalValueVisibility(*type->func->result, isImport, local);
		break;
	case ResolvedType::Kind::Resource:
		if (!isExternallyVisible(type.get(), isImport, local))
			fail("resource type used by an import/export has no external name");
		break;
	case ResolvedType::Kind::Instance: {
		// CM15: an instance type's exports introduce the names its own
		// declarations may use. Those names do not leak to the outer component,
		// which is why a bag carrying a function whose type names an enclosing
		// record is still an invalid outer export.
		std::set<const ResolvedType*> localExports;
		for (const ResolvedDecl& declaration : type->instance->exports)
			if (declaration.sort.sort == ComponentSort::Type
					&& declaration.type)
				localExports.insert(declaration.type.get());
		const VisibilityScope inner{nullptr, &localExports};
		for (const ResolvedDecl& declaration : type->instance->exports)
			validateExternalVisibility(declaration.type, false,
					declaration.type.get(), inner);
		break;
	}
	case ResolvedType::Kind::Component: {
		// A component type keeps its directions: nested imports see only the
		// type's imports, nested exports see both (Binary.md; 11911).
		std::set<const ResolvedType*> localImports;
		std::set<const ResolvedType*> localExports;
		for (const ResolvedDecl& declaration : type->component->imports)
			if (declaration.sort.sort == ComponentSort::Type
					&& declaration.type)
				localImports.insert(declaration.type.get());
		localExports = localImports;
		for (const ResolvedDecl& declaration : type->component->exports)
			if (declaration.sort.sort == ComponentSort::Type
					&& declaration.type)
				localExports.insert(declaration.type.get());
		const VisibilityScope inner{&localImports, &localExports};
		for (const ResolvedDecl& declaration : type->component->imports)
			validateExternalVisibility(declaration.type, true,
					declaration.type.get(), inner);
		for (const ResolvedDecl& declaration : type->component->exports)
			validateExternalVisibility(declaration.type, false,
					declaration.type.get(), inner);
		break;
	}
	}
}

TypePtr ComponentValidator::cloneExportedType(const TypePtr& type)
{
	if (!type)
		return {};
	auto out = std::make_shared<ResolvedType>(*type);
	if (out->kind == ResolvedType::Kind::Value && out->value) {
		auto value = std::make_shared<ResolvedValueType>(*out->value);
		value->owner = out.get();
		out->value = std::move(value);
	}
	return out;
}

TypeId ComponentValidator::internValue(const ValuePtr& value)
{
	if (!value)
		return TypeId{TypeId::kNone};
	const auto found = valueTypeIds_.find(value.get());
	if (found != valueTypeIds_.end())
		return found->second;

	TypeStore& store = store_.types().store();
	const auto canon = [this](const ValuePtr& child) {
		ComponentValueType out;
		out.kind = ComponentValueType::Kind::TypeId;
		out.typeIndex = internValue(child).value;
		return out;
	};

	TypeId id{TypeId::kNone};
	switch (value->kind) {
	case ResolvedValueType::Kind::Primitive:
		id = store.addComponentPrimitive(value->primitive);
		break;
	case ResolvedValueType::Kind::Record: {
		std::vector<ComponentField> fields;
		fields.reserve(value->fields.size());
		for (const auto& [name, fieldType] : value->fields) {
			ComponentField field;
			field.name = store.internString(name);
			field.type = canon(fieldType);
			fields.push_back(field);
		}
		id = store.addComponentRecord(fields);
		break;
	}
	case ResolvedValueType::Kind::Variant: {
		std::vector<ComponentCase> cases;
		cases.reserve(value->cases.size());
		for (const ResolvedCase& item : value->cases) {
			ComponentCase out;
			out.label = store.internString(item.label);
			out.hasType = item.type.has_value();
			if (item.type)
				out.type = canon(*item.type);
			cases.push_back(out);
		}
		id = store.addComponentVariant(cases);
		break;
	}
	case ResolvedValueType::Kind::List:
		id = store.addComponentList(canon(value->element));
		break;
	case ResolvedValueType::Kind::FixedList:
		id = store.addComponentFixedList(canon(value->element), value->fixedLength);
		break;
	case ResolvedValueType::Kind::Tuple: {
		std::vector<ComponentValueType> elements;
		elements.reserve(value->tuple.size());
		for (const ValuePtr& element : value->tuple)
			elements.push_back(canon(element));
		id = store.addComponentTuple(elements);
		break;
	}
	case ResolvedValueType::Kind::Flags:
	case ResolvedValueType::Kind::Enum: {
		std::vector<StringId> labels;
		labels.reserve(value->labels.size());
		for (const std::string& label : value->labels)
			labels.push_back(store.internString(label));
		id = store.addComponentLabels(
				value->kind == ResolvedValueType::Kind::Flags
						? TypeKind::ComponentFlags : TypeKind::ComponentEnum,
				labels);
		break;
	}
	case ResolvedValueType::Kind::Option:
		id = store.addComponentOption(canon(value->element));
		break;
	case ResolvedValueType::Kind::Result:
		id = store.addComponentResult(
				value->ok ? canon(*value->ok) : ComponentValueType{},
				value->error ? canon(*value->error) : ComponentValueType{},
				value->ok.has_value(), value->error.has_value());
		break;
	case ResolvedValueType::Kind::Map:
		id = store.addComponentMap(canon(value->mapKey), canon(value->mapValue));
		break;
	case ResolvedValueType::Kind::Stream:
		id = store.addComponentStream(TypeKind::ComponentStream,
				value->streamElement ? canon(*value->streamElement) : ComponentValueType{},
				value->streamElement.has_value());
		break;
	case ResolvedValueType::Kind::Future:
		id = store.addComponentStream(TypeKind::ComponentFuture,
				value->futureElement ? canon(*value->futureElement) : ComponentValueType{},
				value->futureElement.has_value());
		break;
	case ResolvedValueType::Kind::Own:
		id = store.addComponentTypeRefCanonical(TypeKind::ComponentOwn,
				value->resourceTypeId);
		break;
	case ResolvedValueType::Kind::Borrow:
		id = store.addComponentTypeRefCanonical(TypeKind::ComponentBorrow,
				value->resourceTypeId);
		break;
	}
	valueTypeIds_.emplace(value.get(), id);
	return id;
}

std::vector<ComponentDeclRecord> ComponentValidator::canonicalDeclarations(
		const std::vector<ResolvedDecl>& declarations)
{
	TypeStore& store = store_.types().store();
	std::vector<ComponentDeclRecord> out;
	out.reserve(declarations.size());
	for (const ResolvedDecl& declaration : declarations) {
		ComponentDeclRecord record;
		record.name = store.internString(declaration.name.name);
		record.sort = static_cast<uint16_t>(declaration.sort.sort);
		if (declaration.sort.core)
			record.coreSort = static_cast<uint16_t>(declaration.sort.core->sort);
		if (declaration.type)
			record.type = internResolvedType(declaration.type);
		out.push_back(record);
	}
	return out;
}

TypeId ComponentValidator::internResolvedType(const TypePtr& type)
{
	if (!type)
		return TypeId{TypeId::kNone};
	const auto found = resolvedTypeIds_.find(type.get());
	if (found != resolvedTypeIds_.end())
		return found->second;

	// An open type is a scheme, not a closed Store identity. Abstract resource
	// parameters make a value/func/instance/component type open; they are
	// serialized as placeholders so alpha-equivalent schemes share a SchemeId.
	if (type->kind != ResolvedType::Kind::Resource
			&& containsAbstractResource(type)) {
		if (schemeIds_.find(type.get()) == schemeIds_.end())
			schemeIds_.emplace(type.get(), internScheme(type));
		// The scheme is not the only thing a caller needs. An imported resource
		// type already has a nominal identity in *this* component's index space
		// (`instantiateInstanceType` mints one), and the Canonical ABI flattens a
		// handle to one `i32` whatever that identity is — so the record can be
		// interned as well, and must be: without it a `canon lower` of a method on
		// an imported resource has no type to resolve and no host can satisfy a
		// `wasi:io` import (GAP-24).
		if (!abstractResourcesAreNominal(type)) {
			resolvedTypeIds_.emplace(type.get(), TypeId{TypeId::kNone});
			return TypeId{TypeId::kNone};
		}
	}

	// Guard recursive declaration graphs: a cycle gets no closed id rather than
	// recursing forever.
	resolvedTypeIds_.emplace(type.get(), TypeId{TypeId::kNone});

	TypeStore& store = store_.types().store();
	TypeId id{TypeId::kNone};
	switch (type->kind) {
	case ResolvedType::Kind::Value:
		id = internValue(type->value);
		break;
	case ResolvedType::Kind::Func: {
		std::vector<ComponentFuncParam> params;
		params.reserve(type->func->params.size());
		for (const auto& [name, value] : type->func->params) {
			ComponentFuncParam param;
			param.name = store.internString(name);
			param.type.kind = ComponentValueType::Kind::TypeId;
			param.type.typeIndex = internValue(value).value;
			params.push_back(param);
		}
		std::vector<ComponentValueType> results;
		if (type->func->result) {
			ComponentValueType result;
			result.kind = ComponentValueType::Kind::TypeId;
			result.typeIndex = internValue(*type->func->result).value;
			results.push_back(result);
		}
		id = store.addComponentFunc(params, results, type->func->isAsync);
		break;
	}
	case ResolvedType::Kind::Resource:
		id = type->typeId;
		break;
	case ResolvedType::Kind::Instance:
		id = store.addComponentInstance(
				canonicalDeclarations(type->instance->exports));
		break;
	case ResolvedType::Kind::Component: {
		std::vector<ComponentDeclRecord> declarations =
				canonicalDeclarations(type->component->imports);
		const std::vector<ComponentDeclRecord> exports =
				canonicalDeclarations(type->component->exports);
		declarations.insert(declarations.end(), exports.begin(), exports.end());
		id = store.addComponentComponent(declarations);
		break;
	}
	}
	if (!id.isNone())
		type->typeId = id;
	resolvedTypeIds_.insert_or_assign(type.get(), id);
	return id;
}

bool isSemverComponent(const std::string& text)
{
	if (text.empty())
		return false;
	for (char c : text)
		if (!std::isalnum(static_cast<unsigned char>(c))
				&& c != '-' && c != '.')
			return false;
	return true;
}

bool isSemver(const std::string& text, bool requirePatch)
{
	const std::size_t pre = text.find_first_of("-+");
	const std::string core = text.substr(0, pre);
	std::size_t dots = 0;
	std::size_t start = 0;
	while (start <= core.size()) {
		const std::size_t end = core.find('.', start);
		const std::string part = core.substr(start,
				end == std::string::npos ? std::string::npos : end - start);
		if (part.empty()
				|| !std::all_of(part.begin(), part.end(),
						[](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
			return false;
		if (end == std::string::npos)
			break;
		++dots;
		start = end + 1;
	}
	if (requirePatch ? dots != 2 : dots > 2)
		return false;
	if (pre != std::string::npos
			&& !isSemverComponent(text.substr(pre + 1)))
		return false;
	return true;
}

bool isInterfaceName(const std::string& name)
{
	const std::size_t colon = name.find(':');
	if (colon == std::string::npos || colon == 0)
		return false;
	const std::size_t slash = name.find('/', colon + 1);
	if (slash == std::string::npos || slash == colon + 1
			|| slash + 1 >= name.size())
		return false;
	const std::size_t at = name.find('@', slash + 1);
	if (at != std::string::npos) {
		if (at == slash + 1 || at + 1 >= name.size())
			return false;
		// CM14: an interface version is a full semver (`1` and `0.2` are both
		// rejected by the corpus); only a plain-name version suffix is allowed to
		// omit the patch component.
		if (!isSemver(name.substr(at + 1), true))
			return false;
	}
	// CM14: the three segments are kebab labels (the namespace may be dotted).
	// Checking only the structure accepted `WaSi:http/types`, `wasi:HtTp/types`
	// and `wasi:http/TyPeS`, all of which the corpus rejects. A one-letter
	// upper-case fragment is not an acronym *here*: `A:b/c`, `ns-A:b/c`,
	// `ns:A/b` and `ns:pkg-A/b` are invalid interface names. The same shape is a
	// legal definition label (a resource may be named `R`), so this rule stays
	// in the extern-name path rather than in `isKebabLabel`.
	// A one-letter upper-case *word* is not an acronym, unless a dashed digit
	// word follows it: the corpus rejects `A:b/c`, `ns-A:b/c`, `ns:A/b` and
	// `ns:pkg-A/b`, but accepts `ns-1-a:b-1-c/D-2` (`D-2`), so the next word is
	// what makes the difference.
	const auto segment = [](const std::string& piece) {
		const auto next = [&](std::size_t from) {
			const std::size_t dash = piece.find('-', from);
			return dash == std::string::npos
					? std::string() : piece.substr(dash + 1, piece.find('-', dash + 1) - dash - 1);
		};
		for (std::size_t start = 0; start <= piece.size();) {
			const std::size_t end = piece.find('-', start);
			const std::string fragment = piece.substr(start,
					end == std::string::npos ? std::string::npos : end - start);
			if (fragment.size() == 1
					&& std::isupper(static_cast<unsigned char>(fragment[0]))) {
				const std::string following = next(start + fragment.size());
				if (following.empty()
						|| !std::all_of(following.begin(), following.end(),
								[](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
					return false;
			}
			if (end == std::string::npos)
				break;
			start = end + 1;
		}
		return isKebabLabel(piece);
	};
	if (!segment(name.substr(0, colon)))
		return false;
	const std::string namespacePart = name.substr(colon + 1, slash - colon - 1);
	for (std::size_t start = 0;;) {
		const std::size_t dot = namespacePart.find('.', start);
		const std::string piece = namespacePart.substr(start,
				dot == std::string::npos ? std::string::npos : dot - start);
		if (!segment(piece))
			return false;
		if (dot == std::string::npos)
			break;
		start = dot + 1;
	}
	const std::size_t interfaceEnd = at == std::string::npos ? name.size() : at;
	return segment(name.substr(slash + 1, interfaceEnd - slash - 1));
}

// Decomposed `plainname` (Explainer.md "External names"). The Component Model
// allows a constructor/method/static annotation and, for 0.3.1, a getter/setter
// marker around it. Keeping the parsed form in one place lets name validation,
// annotation validation and strong-uniqueness agree.
struct ParsedPlainName {
	enum class Kind : uint8_t {
		Plain, Interface, Constructor,
		Get, Set, Method, MethodGet, MethodSet, Static, StaticGet, StaticSet
	};
	Kind kind = Kind::Plain;
	std::string resource; // method/static/constructor resource label
	std::string field;    // getter/setter/method/static field label
	bool valid = true;

	bool annotated() const { return kind != Kind::Plain && kind != Kind::Interface; }
	bool isMethod() const { return kind == Kind::Method || kind == Kind::MethodGet || kind == Kind::MethodSet; }
	bool isStatic() const { return kind == Kind::Static || kind == Kind::StaticGet || kind == Kind::StaticSet; }
	bool isGet() const { return kind == Kind::Get || kind == Kind::MethodGet || kind == Kind::StaticGet; }
	bool isSet() const { return kind == Kind::Set || kind == Kind::MethodSet || kind == Kind::StaticSet; }
};

ParsedPlainName parsePlainName(const std::string& name)
{
	ParsedPlainName parsed;
	if (name.empty()) {
		parsed.valid = false;
		return parsed;
	}
	if (name[0] != '[') {
		parsed.kind = name.find(':') != std::string::npos
				? ParsedPlainName::Kind::Interface : ParsedPlainName::Kind::Plain;
		return parsed;
	}

	std::size_t position = 0;
	std::string annotation;
	const auto readAnnotation = [&](std::string& out) {
		if (position >= name.size() || name[position] != '[')
			return false;
		const std::size_t close = name.find(']', position + 1);
		if (close == std::string::npos)
			return false;
		out = name.substr(position, close - position + 1);
		position = close + 1;
		return true;
	};
	if (!readAnnotation(annotation)) {
		parsed.valid = false;
		return parsed;
	}

	const auto splitResourceField = [&](const std::string& rest) {
		const std::size_t dot = rest.find('.');
		if (dot == std::string::npos || rest.find('.', dot + 1) != std::string::npos)
			return false;
		parsed.resource = rest.substr(0, dot);
		parsed.field = rest.substr(dot + 1);
		return isKebabLabel(parsed.resource) && isKebabLabel(parsed.field);
	};

	if (annotation == "[constructor]") {
		parsed.kind = ParsedPlainName::Kind::Constructor;
		parsed.field = name.substr(position);
		parsed.resource = parsed.field;
		if (!isKebabLabel(parsed.field))
			parsed.valid = false;
		return parsed;
	}
	if (annotation == "[get]" || annotation == "[set]") {
		parsed.kind = annotation == "[get]" ? ParsedPlainName::Kind::Get
				: ParsedPlainName::Kind::Set;
		parsed.field = name.substr(position);
		if (!isKebabLabel(parsed.field))
			parsed.valid = false;
		return parsed;
	}
	if (annotation != "[method]" && annotation != "[static]") {
		parsed.valid = false;
		return parsed;
	}

	const bool method = annotation == "[method]";
	ParsedPlainName::Kind kind = method ? ParsedPlainName::Kind::Method
			: ParsedPlainName::Kind::Static;
	std::string second;
	if (position < name.size() && name[position] == '[') {
		if (!readAnnotation(second)) {
			parsed.valid = false;
			return parsed;
		}
		if (second == "[get]")
			kind = method ? ParsedPlainName::Kind::MethodGet
					: ParsedPlainName::Kind::StaticGet;
		else if (second == "[set]")
			kind = method ? ParsedPlainName::Kind::MethodSet
					: ParsedPlainName::Kind::StaticSet;
		else {
			parsed.valid = false;
			return parsed;
		}
	}
	parsed.kind = kind;
	if (!splitResourceField(name.substr(position)))
		parsed.valid = false;
	return parsed;
}

std::string canonicalLabel(const std::string& text)
{
	std::string out;
	out.reserve(text.size());
	for (char c : text)
		if (c != '-')
			out.push_back(static_cast<char>(
					std::tolower(static_cast<unsigned char>(c))));
	return out;
}

// Explainer.md "strongly-unique": canonicalize by removing hyphens, lowering
// acronyms, collapsing `[...]*l.l` to `l`, and stripping every annotation
// except `[constructor]` and `[set]`.
std::string strongName(const std::string& name)
{
	const ParsedPlainName parsed = parsePlainName(name);
	if (!parsed.valid)
		return canonicalLabel(name);
	const std::string resource = canonicalLabel(parsed.resource);
	const std::string field = canonicalLabel(parsed.field);
	if ((parsed.isMethod() || parsed.isStatic()) && !resource.empty()
			&& resource == field)
		return field;
	switch (parsed.kind) {
	case ParsedPlainName::Kind::Constructor:
		return "[constructor]" + field;
	case ParsedPlainName::Kind::Set:
	case ParsedPlainName::Kind::MethodSet:
	case ParsedPlainName::Kind::StaticSet:
		return "[set]" + (parsed.isMethod() || parsed.isStatic()
				? resource + "." + field : field);
	case ParsedPlainName::Kind::Method:
	case ParsedPlainName::Kind::MethodGet:
	case ParsedPlainName::Kind::Static:
	case ParsedPlainName::Kind::StaticGet:
		return resource + "." + field;
	case ParsedPlainName::Kind::Get:
		return field;
	default:
		return canonicalLabel(name);
	}
}

void validateExternName(const std::string& name)
{
	if (name.empty())
		throw std::runtime_error(
				"component validation: import/export name cannot be empty");
	const ParsedPlainName parsed = parsePlainName(name);
	if (!parsed.valid)
		throw std::runtime_error(
				"component validation: malformed annotated name `" + name + "`");
	if (parsed.kind == ParsedPlainName::Kind::Interface) {
		if (!isInterfaceName(name))
			throw std::runtime_error(
					"component validation: invalid interface name `" + name + "`");
		return;
	}
	if (parsed.annotated())
		return; // parsePlainName already validated both labels
	if (!isKebabLabel(name))
		throw std::runtime_error(
				"component validation: invalid plain name `" + name + "`");
}


void validateVersionSuffix(const NameAttributes& name, const std::string& suffix)
{
	const std::size_t at = name.name.find('@');
	if (at == std::string::npos || at + 1 >= name.name.size())
		throw std::runtime_error("component validation: versionsuffix requires an interface version");
	const std::string version = name.name.substr(at + 1) + suffix;
	if (!isSemver(version, true))
		throw std::runtime_error("component validation: versionsuffix does not form a valid semver");
}

void ComponentValidator::validateAttributes(const NameAttributes& name,
		const SortIdx& sort, bool isImport)
{
	validateExternName(name.name);
	std::set<Attribute::Kind> seen;
	for (const Attribute& attribute : name.attributes) {
		if (!seen.insert(attribute.kind).second)
			fail("import/export attribute appears more than once");
		if (attribute.kind == Attribute::Kind::Implements) {
			if (sort.sort != ComponentSort::Instance)
				fail("`implements` is only valid on instance imports/exports");
			if (name.name.find(':') != std::string::npos)
				fail("`implements` requires a plain import/export name");
			if (!isInterfaceName(attribute.text))
				fail("`implements` value is not a valid interface name");
		} else if (attribute.kind == Attribute::Kind::VersionSuffix) {
			validateVersionSuffix(name, attribute.text);
		} else if (attribute.kind == Attribute::Kind::ExternalId
				&& attribute.text.empty()) {
			fail("`external-id` cannot be empty");
		}
	}
	(void)isImport;
}

void ComponentValidator::validateFunctionAnnotations(
		const ResolvedDecl& declaration, const ValidationScope& scope,
		bool isImport)
{
	const ParsedPlainName parsed = parsePlainName(declaration.name.name);
	if (!parsed.valid)
		fail("malformed annotated name `" + declaration.name.name + "`");
	if (!parsed.annotated())
		return;
	if (declaration.sort.sort != ComponentSort::Func || !declaration.type
			|| declaration.type->kind != ResolvedType::Kind::Func)
		fail("resource name annotations are only valid on function imports/exports");
	const ResolvedFuncType& func = *declaration.type->func;
	if ((parsed.isGet() || parsed.isSet()) && func.isAsync)
		fail("getter/setter names must not be async");

	const std::vector<ResolvedDecl>& declarations = isImport
			? scope.imports : scope.exports;
	const auto findNamed = [&](const std::string& name) -> const ResolvedDecl* {
		for (const ResolvedDecl& candidate : declarations)
			if (candidate.name.name == name)
				return &candidate;
		return nullptr;
	};

	const ResolvedDecl* resource = nullptr;
	if (parsed.kind == ParsedPlainName::Kind::Constructor
			|| parsed.isMethod() || parsed.isStatic()) {
		const ResolvedDecl* candidate = findNamed(parsed.resource);
		if (candidate != nullptr && candidate->sort.sort == ComponentSort::Type
				&& candidate->type
				&& candidate->type->kind == ResolvedType::Kind::Resource)
			resource = candidate;
		if (resource == nullptr)
			fail("annotated function name `" + declaration.name.name +
					"` does not name a preceding resource import/export");
	}

	const auto sameResource = [&](const ValuePtr& value) {
		if (!value || !resource || !resource->type)
			return false;
		if (value->resourceType.get() == resource->type.get())
			return true;
		return !value->resourceTypeId.isNone()
				&& value->resourceTypeId == resource->type->typeId;
	};

	if (parsed.isMethod()) {
		if (func.params.empty() || func.params.front().first != "self"
				|| !func.params.front().second
				|| func.params.front().second->kind
						!= ResolvedValueType::Kind::Borrow
				|| !sameResource(func.params.front().second))
			fail("method annotation requires a first `self: borrow " +
					parsed.resource + "` parameter");
	}

	if (parsed.kind == ParsedPlainName::Kind::Constructor) {
		if (!func.result)
			fail("constructor annotation requires a result");
		const ValuePtr& result = *func.result;
		const auto ownMatches = [&](const ValuePtr& value) {
			return value && value->kind == ResolvedValueType::Kind::Own
					&& sameResource(value);
		};
		if (!ownMatches(result)
				&& !(result->kind == ResolvedValueType::Kind::Result
						&& result->ok && ownMatches(*result->ok)))
			fail("constructor annotation result must be `own " +
					parsed.resource + "` or `(result (own " + parsed.resource + "))`");
	}

	const auto propertyType = [](const ValuePtr& result) -> ValuePtr {
		if (result && result->kind == ResolvedValueType::Kind::Result)
			return result->ok ? *result->ok : ValuePtr{};
		return result;
	};

	if (parsed.isGet()) {
		const std::size_t expectedParams = parsed.isMethod() ? 1u : 0u;
		if (func.params.size() != expectedParams)
			fail("getter name requires no parameters" +
					std::string(parsed.isMethod() ? " besides self" : ""));
		if (!func.result)
			fail("getter name requires a result type");
		if (!propertyType(*func.result))
			fail("getter result must carry a value type");
	}

	if (parsed.isSet()) {
		std::string getterName;
		if (parsed.kind == ParsedPlainName::Kind::Set)
			getterName = "[get]" + parsed.field;
		else if (parsed.kind == ParsedPlainName::Kind::MethodSet)
			getterName = "[method][get]" + parsed.resource + "." + parsed.field;
		else
			getterName = "[static][get]" + parsed.resource + "." + parsed.field;
		const ResolvedDecl* getter = findNamed(getterName);
		if (getter == nullptr || getter->sort.sort != ComponentSort::Func
				|| !getter->type || getter->type->kind != ResolvedType::Kind::Func)
			fail("setter name `" + declaration.name.name +
					"` requires a preceding matching getter");
		const ResolvedFuncType& getterFunc = *getter->type->func;
		const ValuePtr property = getterFunc.result
				? propertyType(*getterFunc.result) : ValuePtr{};
		if (!property)
			fail("matching getter has no property type");
		if (parsed.isMethod()) {
			if (func.params.size() != 2)
				fail("setter method must take `self` and one value parameter");
			if (!sameResolvedValue(func.params[1].second, property))
				fail("setter parameter type must match the getter property type");
		} else {
			if (func.params.size() != 1)
				fail("setter name requires exactly one parameter");
			if (!sameResolvedValue(func.params[0].second, property))
				fail("setter parameter type must match the getter property type");
		}
		if (func.result) {
			const ValuePtr& result = *func.result;
			if (result->kind != ResolvedValueType::Kind::Result || result->ok)
				fail("setter result must be empty or `(result (error ...))`");
		}
	}
}

void ComponentValidator::addImportOrExport(const ResolvedDecl& declaration,
		ValidationScope& scope, bool isImport, const ComponentDefinitionRef& ref)
{
	if (declaration.name.name.empty())
		fail("import/export name cannot be empty");
	auto& names = isImport ? scope.importNames : scope.exportNames;
	const std::string strong = strongName(declaration.name.name);
	const auto previous = names.find(strong);
	if (previous != names.end())
		fail(std::string(isImport ? "import" : "export") + " name `" +
				declaration.name.name + "` conflicts with previous name `" +
				previous->second + "`");
	names.emplace(strong, declaration.name.name);
	validateAttributes(declaration.name, declaration.sort, isImport);
	validateFunctionAnnotations(declaration, scope, isImport);

	if (declaration.sort.sort == ComponentSort::Type && declaration.type) {
		if (isImport)
			importVisibleTypes_.insert(declaration.type.get());
		else
			exportVisibleTypes_.insert(declaration.type.get());
	}
	if (declaration.type)
		validateExternalVisibility(declaration.type, isImport,
				declaration.sort.sort == ComponentSort::Type
						? declaration.type.get() : nullptr);

	Entity entity;
	entity.ref = ref;
	entity.sort = declaration.sort;
	entity.type = declaration.type;
	entity.coreModule = declaration.coreModuleValue;
	entity.coreType = declaration.coreTypeValue;
	entity.coreModuleType = declaration.coreModule
			|| (declaration.sort.sort == ComponentSort::Core
					&& declaration.sort.core
					&& declaration.sort.core->sort == CoreSort::Module);
	entity.coreTypeIndex = declaration.coreTypeIndex;

	if (declaration.sort.sort == ComponentSort::Core) {
		if (!declaration.sort.core)
			fail("core import/export has no core sort kind");
		scope.spaces.coreSpace(declaration.sort.core->sort).push_back(entity);
	} else {
		scope.spaces.componentSpace(declaration.sort.sort).push_back(entity);
	}

	if (declaration.sort.sort == ComponentSort::Type) {
		if (!declaration.type)
			fail("type import/export does not have a type");
		scope.typeScope.types.push_back(declaration.type);
	}
	if (isImport)
		scope.imports.push_back(declaration);
	else
		scope.exports.push_back(declaration);
}

ResolvedDecl ComponentValidator::resolveExternType(const ExternType& type,
		ValidationScope& scope)
{
	ResolvedDecl declaration;
	switch (type.kind) {
	case ExternType::Kind::CoreModule: {
		if (type.typeIndex >= scope.typeScope.coreTypes.size())
			fail("core type index out of bounds");
		const CoreTypeDef& coreType = *scope.typeScope.coreTypes[type.typeIndex];
		if (coreType.kind != CoreTypeDef::Kind::ModuleType)
			fail("core type index is not a module type");
		declaration.sort = coreSortIndex(CoreSort::Module);
		declaration.coreModule = true;
		declaration.coreTypeIndex = type.typeIndex;
		declaration.coreTypeValue = &coreType;
		break;
	}
	case ExternType::Kind::Func:
		declaration.sort = componentSortIndex(ComponentSort::Func);
		declaration.type = resolveTypeIndex(type.typeIndex, scope,
				ResolvedType::Kind::Func, "function type");
		break;
	case ExternType::Kind::Value:
		requireFeature(ComponentFeature::Values, "value import/export");
		declaration.sort = componentSortIndex(ComponentSort::Value);
		if (type.value.kind == ValueBound::Kind::Eq) {
			declaration.type = makeType(resolveValueIndex(type.value.valueIndex,
					scope, "value import/export"));
		} else {
			declaration.type = resolveValueType(type.value.type, scope);
		}
		break;
	case ExternType::Kind::Type:
		declaration.sort = componentSortIndex(ComponentSort::Type);
		if (type.typeBound.kind == TypeBound::Kind::Eq) {
			if (type.typeBound.typeIndex >= scope.typeScope.types.size())
				fail("type index out of bounds");
			declaration.type = scope.typeScope.types[type.typeBound.typeIndex];
		} else {
			auto resource = std::make_shared<ResolvedResourceType>();
			resource->id = state_.nextResourceId++;
			resource->abstract = true;
			const TypePtr type = makeType(resource);
			ComponentResourcePayload payload;
			payload.rep.opcode = ValueTypeCode::I32;
			payload.rep.heapType = 0;
			payload.abstract = true;
			type->typeId = store_.types().store()
					.addComponentResource(payload);
			declaration.type = type;
		}
		break;
	case ExternType::Kind::Component:
		requireFeature(ComponentFeature::ComponentImports, "component import/export");
		declaration.sort = componentSortIndex(ComponentSort::Component);
		declaration.type = resolveTypeIndex(type.typeIndex, scope,
				ResolvedType::Kind::Component, "component type");
		break;
	case ExternType::Kind::Instance:
		declaration.sort = componentSortIndex(ComponentSort::Instance);
		// CM15: an instance type is a scheme; each use as a value instantiates
		// its abstract resources freshly (see `instantiateInstanceType`).
		declaration.type = instantiateInstanceType(resolveTypeIndex(
				type.typeIndex, scope, ResolvedType::Kind::Instance,
				"instance type"));
		break;
	}
	return declaration;
}
void ComponentValidator::processComponentDecl(const ComponentDecl& declaration,
		ValidationScope& scope)
{
	switch (declaration.kind) {
	case ComponentDecl::Kind::Import: {
		// CM14: the import name is validated here because `validateExternName`
		// had exactly one caller; a component-level import that is not kebab
		// case (or not a well-formed `wasi:` interface name) was accepted.
		validateExternName(declaration.import().name.name);
		ResolvedDecl resolved = resolveExternType(declaration.import().type, scope);
		resolved.name = declaration.import().name;
		const ComponentDefinitionRef ref{&component_, ComponentDefinitionKind::Import,
				static_cast<uint32_t>(scope.imports.size())};
		addImportOrExport(resolved, scope, true, ref);
		break;
	}
	case ComponentDecl::Kind::Export: {
		validateExternName(declaration.exportDecl().name.name);
		ResolvedDecl resolved = resolveExternType(declaration.exportDecl().type, scope);
		resolved.name = declaration.exportDecl().name;
		const ComponentDefinitionRef ref{&component_, ComponentDefinitionKind::Export,
				static_cast<uint32_t>(scope.exports.size())};
		addImportOrExport(resolved, scope, false, ref);
		break;
	}
	case ComponentDecl::Kind::CoreType: {
		validateCoreTypeDef(declaration.coreType(), scope);
		const uint32_t index = static_cast<uint32_t>(scope.typeScope.coreTypes.size());
		scope.typeScope.coreTypes.push_back(&declaration.coreType());
		Entity entity;
		entity.ref = ComponentDefinitionRef{&component_, ComponentDefinitionKind::CoreType, index};
		entity.sort = coreSortIndex(CoreSort::Type);
		entity.coreType = &declaration.coreType();
		scope.spaces.coreTypes.push_back(std::move(entity));
		break;
	}
	case ComponentDecl::Kind::Type: {
		TypePtr type = resolveTypeDef(declaration.type(), scope, true);
		const uint32_t index = static_cast<uint32_t>(scope.typeScope.types.size());
		scope.typeScope.types.push_back(type);
		addTypeEntity(scope, type, ComponentDefinitionKind::Type, index);
		break;
	}
	case ComponentDecl::Kind::Alias:
		processAlias(declaration.alias(), true, scope);
		break;
	}
}

void ComponentValidator::processInstanceDecl(const InstanceDecl& declaration,
		ValidationScope& scope)
{
	switch (declaration.kind) {
	case InstanceDecl::Kind::CoreType: {
		validateCoreTypeDef(declaration.coreType(), scope);
		const uint32_t index = static_cast<uint32_t>(scope.typeScope.coreTypes.size());
		scope.typeScope.coreTypes.push_back(&declaration.coreType());
		Entity entity;
		entity.ref = ComponentDefinitionRef{&component_, ComponentDefinitionKind::CoreType, index};
		entity.sort = coreSortIndex(CoreSort::Type);
		entity.coreType = &declaration.coreType();
		scope.spaces.coreTypes.push_back(std::move(entity));
		break;
	}
	case InstanceDecl::Kind::Type: {
		TypePtr type = resolveTypeDef(declaration.type(), scope, true);
		const uint32_t index = static_cast<uint32_t>(scope.typeScope.types.size());
		scope.typeScope.types.push_back(type);
		addTypeEntity(scope, type, ComponentDefinitionKind::Type, index);
		break;
	}
	case InstanceDecl::Kind::Export: {
		ResolvedDecl resolved = resolveExternType(declaration.exportDecl().type, scope);
		resolved.name = declaration.exportDecl().name;
		const ComponentDefinitionRef ref{&component_, ComponentDefinitionKind::Export,
				static_cast<uint32_t>(scope.exports.size())};
		addImportOrExport(resolved, scope, false, ref);
		break;
	}
	case InstanceDecl::Kind::Alias:
		processAlias(declaration.alias(), true, scope);
		break;
	}
}

void ComponentValidator::processAlias(const Alias& alias, bool insideType,
		ValidationScope& scope)
{
	if (alias.sort.sort == ComponentSort::Core && !alias.sort.core)
		fail("alias has no core sort kind");

	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_, ComponentDefinitionKind::Alias, 0};

	switch (alias.kind) {
	case Alias::Kind::Export: {
		if (insideType && alias.sort.sort != ComponentSort::Instance
				&& alias.sort.sort != ComponentSort::Type)
			fail("export alias declarators may only alias instance or type");
		if (alias.sort.sort == ComponentSort::Value)
			requireFeature(ComponentFeature::Values, "value alias");
		if (alias.sort.sort == ComponentSort::Component)
			requireFeature(ComponentFeature::ComponentImports, "component alias");
		const Entity* target = scope.spaces.require(ComponentSort::Instance,
				alias.instanceIndex, "alias export");
		if (!target->type || target->type->kind != ResolvedType::Kind::Instance)
			fail("alias export target is not an instance");
		const ResolvedDecl* exportDecl = findDecl(target->type->instance->exports,
				alias.name);
		if (!exportDecl)
			fail("alias export name not found in instance");
		if (!sameSort(exportDecl->sort, alias.sort))
			fail("alias export sort does not match the exported definition");
		entity.type = exportDecl->type;
		// CM15: a core module exported by an instance (or a component instance)
		// carries its type/definition metadata through the alias; without it the
		// alias is "not a core module" when used as an instantiate target.
		entity.coreModule = exportDecl->coreModuleValue;
		entity.coreType = exportDecl->coreTypeValue;
		entity.coreModuleType = exportDecl->coreModule;
		entity.coreTypeIndex = exportDecl->coreTypeIndex;
		break;
	}
	case Alias::Kind::CoreExport: {
		if (insideType)
			fail("core export aliases are not allowed in declarations");
		const Entity* target = scope.spaces.require(CoreSort::Instance,
				alias.instanceIndex, "core export alias");
		if (!target->coreExports)
			fail("core export alias target has no exports");
		const auto found = target->coreExports->find(alias.name);
		if (found == target->coreExports->end())
			fail("core export alias name not found");
		if (!sameSort(found->second.sort, alias.sort))
			fail("core export alias sort does not match the exported definition");
		entity = coreEntityFromInfo(found->second);
		entity.ref = ComponentDefinitionRef{&component_,
				ComponentDefinitionKind::Alias, 0};
		if (alias.sort.core->sort == CoreSort::Type && entity.coreType)
			scope.typeScope.coreTypes.push_back(entity.coreType);
		break;
	}
	case Alias::Kind::Outer: {
		const bool coreType = alias.sort.sort == ComponentSort::Core
				&& alias.sort.core->sort == CoreSort::Type;
		if (!coreType && alias.sort.sort != ComponentSort::Type) {
			// CM14: a declarator may only outer-alias a `core type` or `type`;
			// the wider CM13b form is for concrete component scopes only.
			if (insideType)
				fail("outer alias declarators may only alias core type or type");
			// CM13b: an outer alias may name *any* sort of an enclosing scope,
			// not just `(core type)` / `(type)`. Those two live in the type
			// chain (handled below, unchanged); every other sort is resolved
			// against the enclosing component scopes that `parent` links.
			ValidationScope* outer = &scope;
			for (uint32_t i = 0; i < alias.outerCount; ++i) {
				if (!outer->parent)
					fail("outer alias count exceeds the enclosing scope chain");
				outer = outer->parent;
			}
			const auto& space = alias.sort.sort == ComponentSort::Core
					? outer->spaces.coreSpace(alias.sort.core->sort)
					: outer->spaces.componentSpace(alias.sort.sort);
			if (alias.index >= space.size())
				fail("outer alias index out of bounds");
			Entity aliased = space[alias.index];
			aliased.ref = ComponentDefinitionRef{&component_,
					ComponentDefinitionKind::Alias, 0};
			if (alias.sort.sort == ComponentSort::Core)
				scope.spaces.coreSpace(alias.sort.core->sort).push_back(std::move(aliased));
			else
				scope.spaces.componentSpace(alias.sort.sort).push_back(std::move(aliased));
			return;
		}
		const TypeScope* target = &scope.typeScope;
		// CM14: only a *component* boundary makes a type non-substitutable. A
		// declarator boundary is fine (a resource may be named through it), which
		// is what separates outer-alias.wast's valid type-declarator cases from
		// the rejected `(component (component (alias outer 2 0 ...)))` shapes.
		const ValidationScope* walker = &scope;
		uint32_t componentBoundaries = 0;
		for (uint32_t i = 0; i < alias.outerCount; ++i) {
			if (!target->parent || !walker->parent)
				fail("outer alias count exceeds the enclosing scope chain");
			if (!walker->typeDeclarator)
				++componentBoundaries;
			target = target->parent;
			walker = walker->parent;
		}
		if (coreType) {
			if (alias.index >= target->coreTypes.size())
				fail("outer alias core type index out of bounds");
			entity.coreType = target->coreTypes[alias.index];
			scope.typeScope.coreTypes.push_back(entity.coreType);
			entity.sort = alias.sort;
			scope.spaces.coreSpace(CoreSort::Type).push_back(std::move(entity));
			return;
		}
		if (alias.index >= target->types.size())
			fail("outer alias type index out of bounds");
		entity.type = target->types[alias.index];
		if (componentBoundaries > 0 && typeRefersToResource(entity.type))
			fail("outer alias type transitively refers to resources");
		break;
	}
	}

	if (alias.sort.sort == ComponentSort::Type && entity.type) {
		const bool importVisible =
				importVisibleTypes_.count(entity.type.get()) != 0;
		const bool exportVisible =
				exportVisibleTypes_.count(entity.type.get()) != 0;
		entity.type = cloneExportedType(entity.type);
		if (importVisible)
			importVisibleTypes_.insert(entity.type.get());
		if (exportVisible)
			exportVisibleTypes_.insert(entity.type.get());
	}

	entity.sort = alias.sort;
	if (alias.sort.sort == ComponentSort::Core) {
		const CoreSort core = alias.sort.core->sort;
		scope.spaces.coreSpace(core).push_back(std::move(entity));
	} else {
		scope.spaces.componentSpace(alias.sort.sort).push_back(std::move(entity));
		if (alias.sort.sort == ComponentSort::Type) {
			if (!scope.spaces.types.back().type)
				fail("type alias has no type");
			scope.typeScope.types.push_back(scope.spaces.types.back().type);
		}
	}
}
void ComponentValidator::processDefinition(const ComponentDefinition& definition)
{
	switch (definition.kind) {
	case ComponentDefinitionKind::CoreModule:
		processCoreModule(definition.index);
		break;
	case ComponentDefinitionKind::CoreInstance:
		processCoreInstance(definition.index);
		break;
	case ComponentDefinitionKind::CoreType:
		processCoreType(definition.index);
		break;
	case ComponentDefinitionKind::Component:
		processComponent(definition.index);
		break;
	case ComponentDefinitionKind::Instance:
		processInstance(definition.index);
		break;
	case ComponentDefinitionKind::Alias:
		processAlias(component_.aliases[definition.index], false, scope_);
		break;
	case ComponentDefinitionKind::Type:
		processType(definition.index);
		break;
	case ComponentDefinitionKind::Canon:
		processCanon(definition.index);
		break;
	case ComponentDefinitionKind::Start:
		requireFeature(ComponentFeature::Values, "component start");
		processStart(definition.index);
		break;
	case ComponentDefinitionKind::Import:
		processImport(definition.index);
		break;
	case ComponentDefinitionKind::Export:
		processExport(definition.index);
		break;
	case ComponentDefinitionKind::Value:
		requireFeature(ComponentFeature::Values, "component value");
		processValue(definition.index);
		break;
	}
}

void ComponentValidator::processCoreModule(uint32_t index)
{
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::CoreModule, index};
	entity.sort = coreSortIndex(CoreSort::Module);
	entity.coreModule = component_.coreModules[index].get();
	entity.coreModuleType = true;
	// CM14: a concrete core module may not import the same `module`/`field`
	// twice. The module-type path checks this in `validateCoreTypeDef`; the
	// instantiated-module path had no equivalent, so `(import "" "" (func))`
	// twice was accepted.
	{
		const Module& module = *entity.coreModule;
		std::set<std::pair<std::string, std::string>> seen;
		const auto want = [&](const std::string& moduleName,
				const std::string& fieldName) {
			if (!seen.emplace(moduleName, fieldName).second)
				fail("duplicate import name `" + moduleName + ":" + fieldName + "`");
		};
		for (const ImportFunction& import : module.importFunctions)
			want(import.moduleName, import.fieldName);
		for (const ImportTable& import : module.importTables)
			want(import.moduleName, import.fieldName);
		for (const ImportMemory& import : module.importMemories)
			want(import.moduleName, import.fieldName);
		for (const ImportGlobal& import : module.importGlobals)
			want(import.moduleName, import.fieldName);
		for (const ImportTag& import : module.importTags)
			want(import.moduleName, import.fieldName);
	}
	scope_.spaces.coreModules.push_back(std::move(entity));
}

void ComponentValidator::processCoreType(uint32_t index)
{
	const CoreTypeDef& definition = component_.coreTypes[index];
	validateCoreTypeDef(definition, scope_);
	const uint32_t coreTypeIndex = static_cast<uint32_t>(
			scope_.typeScope.coreTypes.size());
	scope_.typeScope.coreTypes.push_back(&definition);
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::CoreType, index};
	entity.sort = coreSortIndex(CoreSort::Type);
	entity.coreType = &definition;
	entity.coreTypeIndex = coreTypeIndex;
	scope_.spaces.coreTypes.push_back(std::move(entity));
}

void ComponentValidator::processType(uint32_t index)
{
	const ComponentTypeDef& definition = component_.types[index];
	const TypePtr type = resolveTypeDef(definition, scope_, false);
	const uint32_t typeIndex = static_cast<uint32_t>(
			scope_.typeScope.types.size());
	scope_.typeScope.types.push_back(type);
	addTypeEntity(scope_, type, ComponentDefinitionKind::Type, index);
	(void)typeIndex;
}

void ComponentValidator::processValue(uint32_t index)
{
	const ValueDecl& value = component_.values[index];
	const TypePtr type = resolveValueType(value.type, scope_);
	if (type->kind != ResolvedType::Kind::Value)
		fail("value definition does not have a defined value type");
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::Value, index};
	entity.sort = componentSortIndex(ComponentSort::Value);
	entity.type = type;
	scope_.spaces.values.push_back(std::move(entity));
}

void ComponentValidator::processImport(uint32_t index)
{
	const ImportDecl& import = component_.imports[index];
	if (import.type.kind == ExternType::Kind::Value)
		requireFeature(ComponentFeature::Values, "value import");
	if (import.type.kind == ExternType::Kind::Component)
		requireFeature(ComponentFeature::ComponentImports, "component import");
	ResolvedDecl declaration = resolveExternType(import.type, scope_);
	declaration.name = import.name;
	const ComponentDefinitionRef ref{&component_,
			ComponentDefinitionKind::Import, index};
	addImportOrExport(declaration, scope_, true, ref);
}

void ComponentValidator::processExport(uint32_t index)
{
	const ComponentExport& exportDecl = component_.exports[index];
	if (exportDecl.sortIndex.sort == ComponentSort::Value)
		requireFeature(ComponentFeature::Values, "value export");
	if (exportDecl.sortIndex.sort == ComponentSort::Component)
		requireFeature(ComponentFeature::ComponentImports, "component export");
	const Entity* target = scope_.spaces.require(exportDecl.sortIndex, "export");
	ResolvedDecl declaration;
	declaration.name = exportDecl.name;
	declaration.sort = exportDecl.sortIndex;
	if (exportDecl.sortIndex.sort == ComponentSort::Core) {
		declaration.coreModule = target->coreModuleType;
		declaration.coreTypeIndex = target->coreTypeIndex;
		declaration.coreTypeValue = target->coreType;
		declaration.coreModuleValue = target->coreModule;
		declaration.type = target->type;
	} else if (exportDecl.sortIndex.sort == ComponentSort::Type
			&& target->type) {
		// The export introduces a new externally-visible type index. Keep it
		// distinct from the local definition so visibility cannot leak backward:
		// a function that still names the definition is rejected, while one that
		// names the exported index is accepted (external-visibility.wast). The
		// clone keeps the resource's nominal id, which is why two exports of the
		// same `$r` remain two labels for one type (resources.wast).
		declaration.type = cloneExportedType(target->type);
	} else {
		declaration.type = target->type;
	}

	if (exportDecl.type) {
		const ResolvedDecl ascribed = resolveExternType(*exportDecl.type, scope_);
		if (!sameSort(ascribed.sort, declaration.sort))
			fail("export type ascription sort does not match the exported definition");
		if (declaration.sort.sort == ComponentSort::Core
				&& declaration.sort.core->sort == CoreSort::Module) {
			if (!ascribed.coreModule || !ascribed.coreTypeValue)
				fail("export type ascription is not a core module type");
			// An embedded core module has no parsed module type; the ascription
			// supplies the only type information we have.
			if (declaration.coreTypeValue
					&& !coreModuleTypeEqual(*declaration.coreTypeValue,
							*ascribed.coreTypeValue))
				fail("core module export type does not match its ascription");
			declaration.coreTypeValue = ascribed.coreTypeValue;
			declaration.coreTypeIndex = ascribed.coreTypeIndex;
		} else if (!declaration.type || !ascribed.type
				|| !typeSubtype(declaration.type, ascribed.type)) {
			fail("export type ascription does not match the exported definition");
		}
		// CM14: when present, the ascription *is* the export's type (Explainer.md
		// “type ascription”). This is what lets `(export "f" (func $f) (func
		// (result (own $R'))))` name a resource the definition type cannot.
		if (declaration.sort.sort != ComponentSort::Core && ascribed.type)
			declaration.type = ascribed.type;
	}

	const ComponentDefinitionRef ref{&component_,
			ComponentDefinitionKind::Export, index};
	// `addImportOrExport` pushes into a scope space, which may be the very space
	// `target` points into; keep a copy so a reallocation cannot dangle it.
	const Entity exportedTarget = *target;
	addImportOrExport(declaration, scope_, false, ref);
	if (exportDecl.sortIndex.sort == ComponentSort::Core) {
		auto& space = scope_.spaces.coreSpace(exportDecl.sortIndex.core->sort);
		Entity& exported = space.back();
		exported.coreModule = exportedTarget.coreModule;
		exported.coreModuleType = exportedTarget.coreModuleType;
		exported.moduleTypeIndex = exportedTarget.moduleTypeIndex;
		exported.table = exportedTarget.table;
		exported.memory = exportedTarget.memory;
		exported.global = exportedTarget.global;
		exported.tagTypeIndex = exportedTarget.tagTypeIndex;
		exported.funcTypeId = exportedTarget.funcTypeId;
		exported.tagTypeId = exportedTarget.tagTypeId;
		exported.coreExports = exportedTarget.coreExports;
		exported.coreType = exportedTarget.coreType
				? exportedTarget.coreType : declaration.coreTypeValue;
		if (exportDecl.sortIndex.core->sort == CoreSort::Type
				&& exported.coreType)
			scope_.typeScope.coreTypes.push_back(exported.coreType);
	}
}

void ComponentValidator::processComponent(uint32_t index)
{
	const Component& nested = *component_.components[index];
	ComponentValidator validator(nested, &scope_.typeScope, state_, &scope_);
	validator.run();
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::Component, index};
	entity.sort = componentSortIndex(ComponentSort::Component);
	entity.nestedComponent = &nested;
	entity.type = makeType(validator.signature());
	scope_.spaces.components.push_back(std::move(entity));
}

std::shared_ptr<const ResolvedComponentType> ComponentValidator::buildSignature() const
{
	auto signature = std::make_shared<ResolvedComponentType>();
	signature->imports = scope_.imports;
	signature->exports = scope_.exports;
	signature->generativeResources = localResources_;
	return signature;
}
CoreExportMap ComponentValidator::buildCoreExports(const Module& module) const
{
	CoreExportMap exports;
	for (const Export& exportDecl : module.exports) {
		CoreExportInfo info;
		info.module = &module;
		info.ref = ComponentDefinitionRef{nullptr, ComponentDefinitionKind::CoreModule, 0};
		switch (exportDecl.kind) {
		case ExternalKind::Function: {
			info.sort = coreSortIndex(CoreSort::Func);
			if (exportDecl.index < module.importFunctions.size()) {
				info.moduleTypeIndex = module.importFunctions[exportDecl.index].typeIdx;
			} else {
				const uint32_t internal = exportDecl.index -
						static_cast<uint32_t>(module.importFunctions.size());
				if (internal >= module.internalFunctionTypeIndices.size())
					fail("core module function export index is out of bounds");
				info.moduleTypeIndex = module.internalFunctionTypeIndices[internal];
			}
			// CM14: the module-local index is not comparable across modules; the
			// canonical `TypeId` is, because the store interns signatures.
			if (info.moduleTypeIndex < module.typeIds.size())
				info.funcTypeId = module.typeIds[info.moduleTypeIndex];
			break;
		}
		case ExternalKind::Table: {
			info.sort = coreSortIndex(CoreSort::Table);
			if (exportDecl.index < module.importTables.size()) {
				info.table = module.importTables[exportDecl.index].table;
			} else {
				const uint32_t internal = exportDecl.index -
						static_cast<uint32_t>(module.importTables.size());
				if (internal >= module.tables.size())
					fail("core module table export index is out of bounds");
				info.table = module.tables[internal];
			}
			break;
		}
		case ExternalKind::Memory: {
			info.sort = coreSortIndex(CoreSort::Memory);
			if (exportDecl.index < module.importMemories.size()) {
				info.memory = module.importMemories[exportDecl.index].memory;
			} else {
				const uint32_t internal = exportDecl.index -
						static_cast<uint32_t>(module.importMemories.size());
				if (internal >= module.memories.size())
					fail("core module memory export index is out of bounds");
				info.memory = module.memories[internal];
			}
			break;
		}
		case ExternalKind::Global: {
			info.sort = coreSortIndex(CoreSort::Global);
			if (exportDecl.index < module.importGlobals.size()) {
				info.global = module.importGlobals[exportDecl.index].global;
			} else {
				const uint32_t internal = exportDecl.index -
						static_cast<uint32_t>(module.importGlobals.size());
				if (internal >= module.globals.size())
					fail("core module global export index is out of bounds");
				info.global = module.globals[internal].type;
			}
			break;
		}
		case ExternalKind::Tag: {
			info.sort = coreSortIndex(CoreSort::Tag);
			if (exportDecl.index < module.importTags.size()) {
				info.tagTypeIndex = module.importTags[exportDecl.index].typeIdx;
			} else {
				const uint32_t internal = exportDecl.index -
						static_cast<uint32_t>(module.importTags.size());
				if (internal >= module.tags.size())
					fail("core module tag export index is out of bounds");
				info.tagTypeIndex = module.tags[internal].typeIdx;
			}
			if (info.tagTypeIndex < module.typeIds.size())
				info.tagTypeId = module.typeIds[info.tagTypeIndex];
			break;
		}
		default:
			fail("core module export has an unsupported kind");
		}
		exports.emplace(exportDecl.name, std::move(info));
	}
	return exports;
}

bool ComponentValidator::coreModuleConforms(const Module& module,
		const CoreTypeDef& type) const
{
	CoreImportTypeMap declaredImports;
	CoreExportTypeMap declaredExports;
	coreModuleTypeDecls(type, declaredImports, declaredExports);
	// Contravariant imports: every import the concrete module has must be
	// declared, and the declared (provided) type must be a subtype of what the
	// module expects. A declared import the module does not use is ignored.
	const CoreImportTypeMap actualImports = concreteModuleImports(module);
	for (const auto& [key, actual] : actualImports) {
		const auto found = declaredImports.find(key);
		if (found == declaredImports.end())
			return false;
		if (!coreExternTypeSubtype(found->second.type, found->second.id,
				actual.type, actual.id))
			return false;
	}
	// Covariant exports: every declared export must be present, and the
	// module's export must be a subtype of the declared one.
	const CoreExportTypeMap actualExports =
			concreteModuleExportTypes(buildCoreExports(module));
	for (const auto& [name, declared] : declaredExports) {
		const auto found = actualExports.find(name);
		if (found == actualExports.end())
			return false;
		if (!coreExternTypeSubtype(found->second.type, found->second.id,
				declared.type, declared.id))
			return false;
	}
	return true;
}

Entity ComponentValidator::coreEntityFromInfo(const CoreExportInfo& info) const
{
	Entity entity;
	entity.ref = info.ref;
	entity.sort = info.sort;
	entity.coreModule = info.coreModuleValue ? info.coreModuleValue : info.module;
	entity.coreModuleType = info.coreModuleType;
	entity.coreExports = info.instanceExports;
	entity.coreType = info.coreTypeValue;
	entity.moduleTypeIndex = info.moduleTypeIndex;
	entity.table = info.table;
	entity.memory = info.memory;
	entity.global = info.global;
	entity.tagTypeIndex = info.tagTypeIndex;
	entity.funcTypeId = info.funcTypeId;
	entity.tagTypeId = info.tagTypeId;
	return entity;
}
void ComponentValidator::processCoreInstance(uint32_t index)
{
	const CoreInstance& instance = component_.coreInstances[index];
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::CoreInstance, index};
	entity.sort = coreSortIndex(CoreSort::Instance);

	if (instance.kind == CoreInstance::Kind::Instantiate) {
		const Entity* moduleEntity = scope_.spaces.require(CoreSort::Module,
				instance.moduleIndex, "core instantiate module");
		if (!moduleEntity->coreModule) {
			if (!moduleEntity->coreType
					|| moduleEntity->coreType->kind
							!= CoreTypeDef::Kind::ModuleType)
				fail("core instantiate target is not a concrete module");
			// CM15: a module *type* is a valid instantiate target when the
			// module value comes from an import or an export alias. Validate the
			// supplied core instances against its imported declarations and
			// synthesize the export map from its exported declarations.
			CoreImportTypeMap declaredImports;
			CoreExportTypeMap declaredExports;
			coreModuleTypeDecls(*moduleEntity->coreType, declaredImports,
					declaredExports);
			std::map<std::string, uint32_t> args;
			for (const CoreInstantiateArg& arg : instance.args) {
				if (!args.emplace(arg.name, arg.instanceIndex).second)
					fail("duplicate core instantiate argument `" + arg.name + "`");
				scope_.spaces.require(CoreSort::Instance, arg.instanceIndex,
						"core instantiate argument");
			}
			for (const auto& [key, declared] : declaredImports) {
				const auto arg = args.find(key.first);
				if (arg == args.end())
					fail("core instantiate is missing argument for module `" +
							key.first + "`");
				const Entity* instanceEntity = scope_.spaces.require(
						CoreSort::Instance, arg->second,
						"core instantiate argument");
				if (!instanceEntity->coreExports)
					fail("core instantiate argument has no exports");
				const auto field = instanceEntity->coreExports->find(key.second);
				if (field == instanceEntity->coreExports->end())
					fail("core instantiate argument does not export `" +
							key.second + "`");
				const CoreDeclEntry provided = coreExportEntry(field->second);
				if (!coreExternTypeSubtype(provided.type, provided.id,
						declared.type, declared.id))
					fail("core instantiate argument has an incompatible `" +
							key.second + "` type");
			}
			for (const auto& arg : args) {
				bool known = false;
				for (const auto& [key, value] : declaredImports)
					if (key.first == arg.first) {
						known = true;
						break;
					}
				if (!known)
					fail("unknown core instantiate argument `" + arg.first + "`");
			}
			auto exports = std::make_shared<CoreExportMap>();
			for (const auto& [name, declared] : declaredExports) {
				CoreExportInfo info;
				info.sort = coreSortIndex(coreSortOfExtern(declared.type.kind));
				info.table = declared.type.table;
				info.memory = declared.type.memory;
				info.global = declared.type.global;
				if (declared.type.kind == CoreExternType::Kind::Function)
					info.funcTypeId = declared.id;
				if (declared.type.kind == CoreExternType::Kind::Tag)
					info.tagTypeId = declared.id;
				exports->emplace(name, std::move(info));
			}
			entity.coreExports = exports;
			entity.coreModuleType = true;
			scope_.spaces.coreInstances.push_back(std::move(entity));
			return;
		}
		const Module& module = *moduleEntity->coreModule;

		std::map<std::string, uint32_t> args;
		for (const CoreInstantiateArg& arg : instance.args) {
			if (!args.emplace(arg.name, arg.instanceIndex).second)
				fail("duplicate core instantiate argument `" + arg.name + "`");
			scope_.spaces.require(CoreSort::Instance, arg.instanceIndex,
					"core instantiate argument");
		}

		std::set<std::string> importModules;
		auto check = [&](const std::string& moduleName,
				const std::string& fieldName, CoreSort sort) -> const CoreExportInfo& {
			importModules.insert(moduleName);
			const auto arg = args.find(moduleName);
			if (arg == args.end())
				fail("core instantiate is missing argument for module `" +
						moduleName + "`");
			const Entity* instanceEntity = scope_.spaces.require(CoreSort::Instance,
					arg->second, "core instantiate argument");
			if (!instanceEntity->coreExports)
				fail("core instantiate argument has no exports");
			const auto field = instanceEntity->coreExports->find(fieldName);
			if (field == instanceEntity->coreExports->end())
				fail("core instantiate argument does not export `" + fieldName + "`");
			if (field->second.sort.sort != ComponentSort::Core
					|| !field->second.sort.core
					|| field->second.sort.core->sort != sort)
				fail("core instantiate argument export has the wrong sort");
			return field->second;
		};

		for (const ImportFunction& import : module.importFunctions) {
			const CoreExportInfo& exported =
					check(import.moduleName, import.fieldName, CoreSort::Func);
			if (import.typeIdx >= module.typeIds.size())
				fail("core instantiate argument function type index is out of bounds");
			const TypeId expected = module.typeIds[import.typeIdx];
			if (!exported.funcTypeId.isNone() && !expected.isNone()
					&& exported.funcTypeId != expected)
				fail("core instantiate argument has an incompatible function type");
		}
		// CM14: the sort matching above says nothing about the *type*. An argument
		// whose table/memory/global has the right sort but a different shape was
		// accepted; the corpus calls that out as an instantiation error.
		// CM22: the comparison is core *import subtyping*, not equality — a
		// supplied memory or table may declare a larger minimum and a smaller
		// maximum than the import asks for (an adapter imports `(memory 0)` and is
		// handed a 36-page memory).
		for (const ImportTable& import : module.importTables) {
			const TableType& provided = check(import.moduleName,
					import.fieldName, CoreSort::Table).table;
			if (!tableSubtype(provided, import.table))
				fail("core instantiate argument has an incompatible table type");
		}
		for (const ImportMemory& import : module.importMemories) {
			const MemoryType& provided = check(import.moduleName,
					import.fieldName, CoreSort::Memory).memory;
			if (!memorySubtype(provided, import.memory))
				fail("core instantiate argument has an incompatible memory type");
		}
		for (const ImportGlobal& import : module.importGlobals)
			if (!coreGlobalTypeEqual(
						check(import.moduleName, import.fieldName, CoreSort::Global).global,
						import.global))
				fail("core instantiate argument has an incompatible global type");
		for (const ImportTag& import : module.importTags) {
			const CoreExportInfo& exported =
					check(import.moduleName, import.fieldName, CoreSort::Tag);
			if (import.typeIdx >= module.typeIds.size())
				fail("core instantiate argument tag type index is out of bounds");
			const TypeId expected = module.typeIds[import.typeIdx];
			if (!exported.tagTypeId.isNone() && !expected.isNone()
					&& exported.tagTypeId != expected)
				fail("core instantiate argument has an incompatible tag type");
		}

		for (const auto& arg : args)
			if (importModules.find(arg.first) == importModules.end())
				fail("unknown core instantiate argument `" + arg.first + "`");

		entity.coreModule = &module;
		entity.coreExports = std::make_shared<const CoreExportMap>(
				buildCoreExports(module));
	} else {
		auto exports = std::make_shared<CoreExportMap>();
		for (const CoreInlineExport& exportDecl : instance.exports) {
			const Entity* target = scope_.spaces.require(exportDecl.sortIndex,
					"core instance inline export");
			CoreExportInfo info;
			info.ref = target->ref;
			info.sort = target->sort;
			info.module = target->coreModule;
			info.moduleTypeIndex = target->moduleTypeIndex;
			info.table = target->table;
			info.memory = target->memory;
			info.global = target->global;
			info.tagTypeIndex = target->tagTypeIndex;
			// CM14: a re-exported core function/tag keeps its canonical type
			// identity. Dropping it made the instantiate check above skip the
			// `funcTypeId`/`tagTypeId` comparison for inline export bags, so
			// `(import "" "f" (func))` accepted a `(param i32)` export.
			info.funcTypeId = target->funcTypeId;
			info.tagTypeId = target->tagTypeId;
			info.coreModuleValue = target->coreModule;
			info.coreModuleType = target->coreModuleType;
			info.instanceExports = target->coreExports;
			info.coreTypeValue = target->coreType;
			if (!exports->emplace(exportDecl.name, std::move(info)).second)
				fail("duplicate core instance export `" + exportDecl.name + "`");
		}
		entity.coreExports = exports;
	}

	scope_.spaces.coreInstances.push_back(std::move(entity));
}
void ComponentValidator::processInstance(uint32_t index)
{
	const ComponentDefinitionRef ref{&component_,
			ComponentDefinitionKind::Instance, index};
	instantiateComponent(component_.instances[index], ref);
}

void ComponentValidator::instantiateComponent(const ComponentInstance& instance,
		ComponentDefinitionRef ref)
{
	Entity entity;
	entity.ref = ref;
	entity.sort = componentSortIndex(ComponentSort::Instance);
	auto instanceType = std::make_shared<ResolvedInstanceType>();

	if (instance.kind == ComponentInstance::Kind::Instantiate) {
		const Entity* componentEntity = scope_.spaces.require(
				ComponentSort::Component, instance.componentIndex,
				"component instantiate target");
		if (!componentEntity->type
				|| componentEntity->type->kind != ResolvedType::Kind::Component)
			fail("component instantiate target is not a component");
		const ResolvedComponentType& signature = *componentEntity->type->component;

		std::map<uint32_t, TypePtr> substitutions;
		for (const auto& [id, original] : signature.generativeResources) {
			if (!original || original->kind != ResolvedType::Kind::Resource)
				continue;
			auto resource = std::make_shared<ResolvedResourceType>(
					*original->resource);
			resource->id = state_.nextResourceId++;
			const TypePtr fresh = makeType(resource);
			ComponentResourcePayload payload;
			payload.rep = resource->rep;
			payload.abstract = resource->abstract;
			fresh->typeId = store_.types().store()
					.addComponentResource(payload);
			substitutions.emplace(id, fresh);
		}
		std::map<std::string, const InstantiateArg*> args;
		for (const InstantiateArg& arg : instance.args) {
			if (arg.sortIndex.sort == ComponentSort::Value)
				requireFeature(ComponentFeature::Values, "value instantiate argument");
			if (arg.sortIndex.sort == ComponentSort::Component)
				requireFeature(ComponentFeature::ComponentImports,
						"component instantiate argument");
			if (!args.emplace(arg.name, &arg).second)
				fail("duplicate component instantiate argument `" + arg.name + "`");
			scope_.spaces.require(arg.sortIndex, "component instantiate argument");
		}

		for (const ResolvedDecl& import : signature.imports) {
			const auto found = args.find(import.name.name);
			if (found == args.end())
				fail("component instantiate is missing argument `" +
						import.name.name + "`");
			const Entity* actual = scope_.spaces.require(
					found->second->sortIndex, "component instantiate argument");
			if (!sameSort(actual->sort, import.sort))
				fail("component instantiate argument `" + import.name.name +
						"` has the wrong sort");
			if (import.sort.sort == ComponentSort::Core
					&& import.sort.core->sort == CoreSort::Module) {
				if (!actual->coreModule && !actual->coreType)
					fail("component instantiate argument is not a core module");
				if (!import.coreTypeValue)
					fail("component instantiate argument `" + import.name.name +
							"` has an incompatible core module type");
				// CM15: a concrete module is checked by core subtyping against
				// the declared module type (not equality); a module-typed value is
				// compared structurally.
				if (actual->coreModule) {
					if (!coreModuleConforms(*actual->coreModule,
							*import.coreTypeValue))
						fail("component instantiate argument `" + import.name.name +
								"` has an incompatible core module type");
				} else if (!coreModuleTypeEqual(*import.coreTypeValue,
						*actual->coreType)) {
					fail("component instantiate argument `" + import.name.name +
							"` has an incompatible core module type");
				}
			} else {
				// CM14: the imports of the callee are a *type scheme*; a function
				// argument only matches once the abstract resources already bound
				// by earlier arguments are substituted into its type. Before the
				// substitution `own $U` matched the callee's parameter `own $T`
				// through the abstract-resource wildcard, so ten `resources`
				// cases were accepted although the resources differed.
				const bool abstractResourceParameter = import.type
						&& import.type->kind == ResolvedType::Kind::Resource
						&& import.type->resource->abstract;
				const TypePtr expected = abstractResourceParameter
						? import.type
						: substituteType(import.type, substitutions);
				if (!actual->type || !import.type
						|| !typeSubtype(actual->type, expected,
								!abstractResourceParameter)) {
					fail("component instantiate argument `" + import.name.name +
							"` has an incompatible type");
				}
			}
			if (import.type && import.type->kind == ResolvedType::Kind::Resource
					&& import.type->resource->abstract) {
				if (!actual->type
						|| actual->type->kind != ResolvedType::Kind::Resource)
					fail("type argument `" + import.name.name +
							"` does not provide a resource");
				// CM14: `(type (eq $a))` names a resource the same import list already
				// introduced. The first binding establishes it; every later use must be
				// the *same* resource, which is what the corpus calls “resource types
				// are not the same”. `emplace` silently kept the first binding, so the
				// mismatch was never noticed.
				const auto bound = substitutions.find(import.type->resource->id);
				if (bound == substitutions.end()) {
					substitutions.emplace(import.type->resource->id, actual->type);
				} else if (!bound->second || !bound->second->resource
						|| bound->second->resource->id != actual->type->resource->id) {
					fail("resource types are not the same");
				}
			}
		}
		// CM15: superfluous arguments are ignored and argument names are
		// uninterpreted (not even kebab-case checked); only the imports of the
		// callee drive the checks (Binary.md, instantiation.wast).

		instanceType->exports = substituteDeclarations(signature.exports,
				substitutions);
	} else {
		std::set<std::string> names;
		// CM14: a bag of exports is validated as the *synthesized instance
		// type* it denotes (annotated-names.wast). A concrete resource export
		// denotes a fresh abstract type there, so it does not name the
		// component-level definition a function was built from.
		ValidationScope bagScope;
		std::set<uint32_t> bagResources;
		for (const InlineExport& exportDecl : instance.exports) {
			if (exportDecl.sortIndex.sort == ComponentSort::Value)
				requireFeature(ComponentFeature::Values, "value bag export");
			if (exportDecl.sortIndex.sort == ComponentSort::Component)
				requireFeature(ComponentFeature::ComponentImports,
						"component bag export");
			if (!names.insert(exportDecl.name.name).second)
				fail("duplicate inline instance export `" + exportDecl.name.name + "`");
			validateAttributes(exportDecl.name, exportDecl.sortIndex, false);
			const Entity* target = scope_.spaces.require(exportDecl.sortIndex,
					"inline instance export");
			ResolvedDecl declaration;
			declaration.name = exportDecl.name;
			declaration.sort = exportDecl.sortIndex;
			declaration.type = target->type;
			declaration.coreModule = target->coreModuleType;
			declaration.coreTypeIndex = target->coreTypeIndex;

			ResolvedDecl synthesized = declaration;
			if (exportDecl.sortIndex.sort == ComponentSort::Type && target->type
					&& target->type->kind == ResolvedType::Kind::Resource
					&& !target->type->resource->abstract) {
				auto resource = std::make_shared<ResolvedResourceType>(
						*target->type->resource);
				resource->id = state_.nextResourceId++;
				resource->abstract = true;
				const TypePtr exported = makeType(resource);
				ComponentResourcePayload payload;
				payload.rep.opcode = ValueTypeCode::I32;
				payload.rep.heapType = 0;
				payload.abstract = true;
				exported->typeId = store_.types().store()
						.addComponentResource(payload);
				synthesized.type = exported;
			}
			if (synthesized.sort.sort == ComponentSort::Type
					&& synthesized.type
					&& synthesized.type->kind == ResolvedType::Kind::Resource)
				bagResources.insert(synthesized.type->resource->id);
			validateFunctionAnnotations(synthesized, bagScope, false);
			validateBagResourceNames(synthesized.type, bagResources);
			bagScope.exports.push_back(synthesized);
			// The synthesized type exists only to check the bag as an instance
			// type; the instance's own export index still aliases the definition,
			// so aliases out of it see the component-level type.
			instanceType->exports.push_back(std::move(declaration));
		}
	}

	entity.type = makeType(instanceType);
	scope_.spaces.instances.push_back(std::move(entity));
}

void ComponentValidator::validateCanonOpts(const Canon& canon)
{
	bool encoding = false;
	bool memory = false;
	bool realloc = false;
	bool postReturn = false;
	bool async = false;
	bool callback = false;
	uint32_t callbackIndex = ~uint32_t{0};
	for (const CanonOpt& opt : canon.opts) {
		switch (opt.kind) {
		case CanonOptKind::Utf8:
		case CanonOptKind::Utf16:
		case CanonOptKind::Latin1Utf16:
			if (encoding)
				fail("duplicate string encoding canonopt");
			encoding = true;
			break;
		case CanonOptKind::Memory:
			if (memory)
				fail("duplicate memory canonopt");
			memory = true;
			{
				const Entity* memoryEntity = scope_.spaces.require(CoreSort::Memory,
						opt.index, "memory canonopt");
				if (memoryEntity
						&& memoryEntity->memory.indexType == MemoryIndexType::I64)
					requireFeature(ComponentFeature::Memory64,
							"64-bit memory canonopt");
			}
			break;
		case CanonOptKind::Realloc:
			if (realloc)
				fail("duplicate realloc canonopt");
			realloc = true;
			scope_.spaces.require(CoreSort::Func, opt.index, "realloc canonopt");
			break;
		case CanonOptKind::PostReturn:
			if (postReturn)
				fail("duplicate post-return canonopt");
			postReturn = true;
			scope_.spaces.require(CoreSort::Func, opt.index, "post-return canonopt");
			break;
		case CanonOptKind::Async:
			if (async)
				fail("duplicate async canonopt");
			async = true;
			break;
		case CanonOptKind::Callback:
			if (callback)
				fail("duplicate callback canonopt");
			callback = true;
			callbackIndex = opt.index;
			scope_.spaces.require(CoreSort::Func, opt.index, "callback canonopt");
			break;
		}
	}

	// CM16: the `async` option is legal only with an async function type, so it
	// is checked after `validateCanon` resolves the type. These rules do not
	// need the type and can be enforced here.
	const bool asyncRequested = async
			|| (canon.async.has_value() && *canon.async);
	if (asyncRequested)
		requireFeature(ComponentFeature::Async, "async canonopt");
	if (postReturn && asyncRequested)
		fail("`post-return` cannot be used with `async`");
	if (callback && !asyncRequested)
		fail("`callback` requires `async`");
	if (callback && canon.kind != Canon::Kind::Lift)
		fail("`callback` is only allowed on `canon lift`");
	if (callback) {
		const Entity* callbackFunc = scope_.spaces.require(CoreSort::Func,
				callbackIndex, "callback canonopt");
		if (callbackFunc && callbackFunc->coreModule
				&& callbackFunc->moduleTypeIndex
						< callbackFunc->coreModule->typeIds.size()) {
			const FuncType type = callbackFunc->coreModule->funcTypeAt(
					callbackFunc->moduleTypeIndex);
			const auto isI32 = [](const StorageType& storage) {
				return !storage.isPacked
						&& storage.val.opcode == ValueTypeCode::I32;
			};
			if (type.params.size() != 3 || type.results.size() != 1
					|| !isI32(type.params[0]) || !isI32(type.params[1])
					|| !isI32(type.params[2]) || !isI32(type.results[0]))
				fail("the `callback` function must have type "
						"(param i32 i32 i32) (result i32)");
		}
	}
}

void ComponentValidator::validateCanon(const Canon& canon)
{
	// CM-20: proposals are gated before any structural interpretation, so a
	// disabled feature is a named policy error rather than a later runtime
	// refusal.
	switch (canon.kind) {
	case Canon::Kind::BackpressureInc:
	case Canon::Kind::BackpressureDec:
	case Canon::Kind::TaskReturn:
	case Canon::Kind::TaskCancel:
	case Canon::Kind::ContextGet:
	case Canon::Kind::ContextSet:
	case Canon::Kind::SubtaskCancel:
	case Canon::Kind::SubtaskDrop:
	case Canon::Kind::StreamNew:
	case Canon::Kind::StreamRead:
	case Canon::Kind::StreamWrite:
	case Canon::Kind::StreamCancelRead:
	case Canon::Kind::StreamCancelWrite:
	case Canon::Kind::StreamDropReadable:
	case Canon::Kind::StreamDropWritable:
	case Canon::Kind::StreamForward:
	case Canon::Kind::FutureNew:
	case Canon::Kind::FutureRead:
	case Canon::Kind::FutureWrite:
	case Canon::Kind::FutureCancelRead:
	case Canon::Kind::FutureCancelWrite:
	case Canon::Kind::FutureDropReadable:
	case Canon::Kind::FutureDropWritable:
	case Canon::Kind::FutureForward:
	case Canon::Kind::WaitableSetNew:
	case Canon::Kind::WaitableSetWait:
	case Canon::Kind::WaitableSetPoll:
	case Canon::Kind::WaitableSetDrop:
	case Canon::Kind::WaitableJoin:
		requireFeature(ComponentFeature::Async, "async canon built-in");
		break;
	case Canon::Kind::ErrorContextNew:
	case Canon::Kind::ErrorContextDebugMessage:
	case Canon::Kind::ErrorContextDrop:
		requireFeature(ComponentFeature::ErrorContext, "error-context built-in");
		break;
	case Canon::Kind::ThreadIndex:
	case Canon::Kind::ThreadNewIndirect:
	case Canon::Kind::ThreadResumeLater:
	case Canon::Kind::ThreadSuspend:
	case Canon::Kind::ThreadYield:
	case Canon::Kind::ThreadSuspendThenResume:
	case Canon::Kind::ThreadYieldThenResume:
	case Canon::Kind::ThreadSuspendThenPromote:
	case Canon::Kind::ThreadYieldThenPromote:
	case Canon::Kind::ThreadSpawnRef:
	case Canon::Kind::ThreadSpawnIndirect:
	case Canon::Kind::ThreadAvailableParallelism:
		requireFeature(ComponentFeature::Threads, "thread canon built-in");
		break;
	default:
		break;
	}
	validateCanonOpts(canon);
	switch (canon.kind) {
	case Canon::Kind::Lift:
	case Canon::Kind::Lower: {
		const Entity* coreFunc = nullptr;
		TypePtr funcType;
		if (canon.kind == Canon::Kind::Lift) {
			coreFunc = scope_.spaces.require(CoreSort::Func, canon.coreFuncIndex,
					"canon lift core function");
			funcType = resolveTypeIndex(canon.typeIndex, scope_,
					ResolvedType::Kind::Func, "function type");
		} else {
			const Entity* funcEntity = scope_.spaces.require(ComponentSort::Func,
					canon.funcIndex, "canon lower function");
			funcType = funcEntity ? funcEntity->type : TypePtr{};
		}
		bool hasMemory = false;
		for (const CanonOpt& opt : canon.opts)
			if (opt.kind == CanonOptKind::Memory)
				hasMemory = true;
		if (funcType && funcType->func) {
			// CM16: the async option is only legal with an async function type.
			const bool asyncRequested = [&] {
				bool requested = canon.async.has_value() && *canon.async;
				for (const CanonOpt& opt : canon.opts)
					if (opt.kind == CanonOptKind::Async)
						requested = true;
				return requested;
			}();
			if (asyncRequested && !funcType->func->isAsync)
				fail("the `async` canonical option requires an async function type");
			// CanonicalABI `flatten_functype`: MAX_FLAT_PARAMS = 16 and
			// MAX_FLAT_RESULTS = 1, counted in core values (see
			// `flatValueCount`). Async lowering uses MAX_FLAT_ASYNC_PARAMS
			// (4) and always passes results through a pointer. A `string`/
			// `list`/`map` anywhere also needs memory.
			uint32_t flatParams = 0;
			bool needsMemory = false;
			for (const auto& [name, value] : funcType->func->params) {
				flatParams += flatValueCount(value);
				if (valueNeedsMemory(value))
					needsMemory = true;
			}
			const uint32_t flatResults = funcType->func->result
					? flatValueCount(*funcType->func->result) : 0;
			if (funcType->func->result
					&& valueNeedsMemory(*funcType->func->result))
				needsMemory = true;
			if (asyncRequested) {
				if (canon.kind == Canon::Kind::Lift && flatResults > 16)
					needsMemory = true;
				if (canon.kind == Canon::Kind::Lift && flatParams > 16)
					needsMemory = true;
				if (canon.kind == Canon::Kind::Lower && flatResults > 0)
					needsMemory = true;
			} else if (flatParams > 16 || flatResults > 1) {
				needsMemory = true;
			}
			if (needsMemory && !hasMemory)
				fail("canonical option `memory` is required");
			// CM16/CM19: `$callee` must have exactly `flatten_functype`'s core
			// signature. The previous rule only checked the direct synchronous
			// case; the Store's derived signature covers spilling and async.
			WASM::CanonicalAbiOptions abiOptions;
			for (const CanonOpt& opt : canon.opts) {
				switch (opt.kind) {
				case CanonOptKind::Utf8:
					abiOptions.stringEncoding =
							WASM::CanonicalAbiOptions::StringEncoding::Utf8;
					break;
				case CanonOptKind::Utf16:
					abiOptions.stringEncoding =
							WASM::CanonicalAbiOptions::StringEncoding::Utf16;
					break;
				case CanonOptKind::Latin1Utf16:
					abiOptions.stringEncoding =
							WASM::CanonicalAbiOptions::StringEncoding::Latin1Utf16;
					break;
				case CanonOptKind::Memory:
					abiOptions.memory = opt.index;
					break;
				case CanonOptKind::Realloc:
					abiOptions.realloc = opt.index;
					break;
				case CanonOptKind::PostReturn:
					abiOptions.postReturn = opt.index;
					break;
				case CanonOptKind::Async:
					abiOptions.async = true;
					break;
				case CanonOptKind::Callback:
					abiOptions.callback = opt.index;
					break;
				}
			}
			abiOptions.direction = canon.kind == Canon::Kind::Lift
					? WASM::CanonicalAbiOptions::Direction::Lift
					: WASM::CanonicalAbiOptions::Direction::Lower;
			for (const CanonOpt& opt : canon.opts)
				if (opt.kind == CanonOptKind::Memory) {
					const Entity* memory = scope_.spaces.require(CoreSort::Memory,
							opt.index, "memory canonopt");
					if (memory && memory->memory.indexType == MemoryIndexType::I64)
						abiOptions.pointerSize = 8;
				}
			const TypeId abiType = canon.kind == Canon::Kind::Lift
					? component_.typeId(canon.typeIndex) : funcType->typeId;
			if (canon.kind == Canon::Kind::Lift && coreFunc
					&& coreFunc->coreModule
					&& coreFunc->moduleTypeIndex
							< coreFunc->coreModule->typeIds.size()
					&& !abiType.isNone()) {
				const WASM::CanonicalAbiSignature* signature =
						store_.types().store().canonicalAbi(abiType, abiOptions);
				if (signature) {
					const FuncType actual = coreFunc->coreModule->funcTypeAt(
							coreFunc->moduleTypeIndex);
					const auto asAbi = [](const StorageType& type)
							-> std::optional<AbiCoreType> {
						if (type.isPacked)
							return AbiCoreType::I32;
						switch (type.val.opcode) {
						case ValueTypeCode::I32: return AbiCoreType::I32;
						case ValueTypeCode::I64: return AbiCoreType::I64;
						case ValueTypeCode::F32: return AbiCoreType::F32;
						case ValueTypeCode::F64: return AbiCoreType::F64;
						default: return std::nullopt;
						}
					};
					std::vector<AbiCoreType> actualParams;
					std::vector<AbiCoreType> actualResults;
					bool matches = true;
					for (const StorageType& param : actual.params) {
						const auto abi = asAbi(param);
						if (!abi)
							matches = false;
						else
							actualParams.push_back(*abi);
					}
					for (const StorageType& result : actual.results) {
						const auto abi = asAbi(result);
						if (!abi)
							matches = false;
						else
							actualResults.push_back(*abi);
					}
					if (matches && (actualParams != signature->coreParams
							|| actualResults != signature->coreResults))
						matches = false;
					if (!matches)
						fail("core function type does not match the flattened "
								"component function type");
				}
			}
		}
		break;
	}
	case Canon::Kind::ResourceNew:
	case Canon::Kind::ResourceDrop:
	case Canon::Kind::ResourceRep: {
		const TypePtr resource = resolveTypeIndex(canon.typeIndex, scope_,
				ResolvedType::Kind::Resource, "resource type");
		// CM14: `resource.new`/`resource.rep` need a *concrete* resource. `(sub
		// resource)` has no representation (the corpus: “not a local resource”),
		// while a resource aliased from a nested component’s export and one
		// defined beside the builtin are both concrete and legal. `drop` only
		// needs the handle table, so an abstract aliased export may still be
		// dropped (CM15, resources.wast “though it can still be dropped”).
		if (canon.kind != Canon::Kind::ResourceDrop
				&& (!resource || !resource->resource
						|| resource->resource->abstract))
			fail("canonical resource builtin requires a concrete resource");
		// CM14: `resource.new`/`resource.rep` additionally need the resource to
		// be *local* — defined here, or threaded back through an instantiation
		// argument.
		if (canon.kind != Canon::Kind::ResourceDrop
				&& localResources_.count(resource->resource->id) == 0)
			fail("canonical resource builtin requires a local resource");
		break;
	}
	case Canon::Kind::TaskReturn:
		for (const ComponentValueType& result : canon.results) {
			const ValuePtr value = resolveValue(result, scope_);
			// CM14 `validate-task-return`: the corpus's own wording for a result
			// that carries a borrowed handle, directly or nested.
			if (containsBorrow(value))
				fail("`task.return` result cannot contain a `borrow` type");
		}
		break;
	case Canon::Kind::StreamNew:
	case Canon::Kind::StreamRead:
	case Canon::Kind::StreamWrite:
	case Canon::Kind::StreamCancelRead:
	case Canon::Kind::StreamCancelWrite:
	case Canon::Kind::StreamDropReadable:
	case Canon::Kind::StreamDropWritable:
	case Canon::Kind::StreamForward: {
		const TypePtr type = resolveTypeIndex(canon.typeIndex, scope_,
				ResolvedType::Kind::Value, "stream type");
		if (type->value->kind != ResolvedValueType::Kind::Stream)
			fail("canon stream builtin does not refer to a stream type");
		break;
	}
	case Canon::Kind::FutureNew:
	case Canon::Kind::FutureRead:
	case Canon::Kind::FutureWrite:
	case Canon::Kind::FutureCancelRead:
	case Canon::Kind::FutureCancelWrite:
	case Canon::Kind::FutureDropReadable:
	case Canon::Kind::FutureDropWritable:
	case Canon::Kind::FutureForward: {
		const TypePtr type = resolveTypeIndex(canon.typeIndex, scope_,
				ResolvedType::Kind::Value, "future type");
		if (type->value->kind != ResolvedValueType::Kind::Future)
			fail("canon future builtin does not refer to a future type");
		break;
	}
	case Canon::Kind::WaitableSetWait:
	case Canon::Kind::WaitableSetPoll:
		scope_.spaces.require(CoreSort::Memory, canon.memoryIndex,
				"waitable-set memory");
		break;
	case Canon::Kind::ThreadNewIndirect:
	case Canon::Kind::ThreadSpawnRef:
	case Canon::Kind::ThreadSpawnIndirect:
		if (canon.coreTypeIndex >= scope_.typeScope.coreTypes.size())
			fail("canon thread core type index out of bounds");
		if (canon.kind == Canon::Kind::ThreadNewIndirect
				|| canon.kind == Canon::Kind::ThreadSpawnIndirect)
			scope_.spaces.require(CoreSort::Table, canon.tableIndex,
					"canon thread table");
		{
			const CoreTypeDef* definition =
					scope_.typeScope.coreTypes[canon.coreTypeIndex];
			if (definition == nullptr
					|| definition->kind != CoreTypeDef::Kind::RecType
					|| definition->recType.typeIds.empty())
				fail("canon thread core type is not a function type");
			const CoreTypeView view = store_.types().store().coreType(
					definition->recType.typeIds.front());
			if (view.kind() != CanonTypeKind::Func)
				fail("canon thread core type is not a function type");
			const auto params = view.funcParams();
			const auto results = view.funcResults();
			if (params.size() != 2 || results.size() != 1)
				fail("canon thread core type has the wrong shape");
		}
		break;
	default:
		break;
	}
}

void ComponentValidator::processCanon(uint32_t index)
{
	const Canon& canon = component_.canons[index];
	validateCanon(canon);
	Entity entity;
	entity.ref = ComponentDefinitionRef{&component_,
			ComponentDefinitionKind::Canon, index};
	if (canon.kind == Canon::Kind::Lift) {
		entity.sort = componentSortIndex(ComponentSort::Func);
		entity.type = resolveTypeIndex(canon.typeIndex, scope_,
				ResolvedType::Kind::Func, "canon lift function type");
		scope_.spaces.funcs.push_back(std::move(entity));
	} else {
		entity.sort = coreSortIndex(CoreSort::Func);
		scope_.spaces.coreFuncs.push_back(std::move(entity));
	}
}

void ComponentValidator::processStart(uint32_t index)
{
	const Start& start = component_.starts[index];
	const Entity* function = scope_.spaces.require(ComponentSort::Func,
			start.funcIndex, "start function");
	if (!function->type || function->type->kind != ResolvedType::Kind::Func)
		fail("start function is not a function");
	const ResolvedFuncType& func = *function->type->func;
	if (start.args.size() != func.params.size())
		fail("start argument count does not match the function parameters");
	for (std::size_t i = 0; i < start.args.size(); ++i) {
		const ValuePtr value = resolveValueIndex(start.args[i], scope_,
				"start argument");
		if (!valueEqual(value, func.params[i].second))
			fail("start argument type does not match the function parameter");
	}
	const uint32_t resultCount = func.result ? 1u : 0u;
	if (start.resultCount != resultCount)
		fail("start result count does not match the function result");
}
bool ComponentValidator::valueEqual(const ValuePtr& left,
		const ValuePtr& right, bool exact) const
{
	if (left.get() == right.get())
		return true;
	if (!left || !right || left->kind != right->kind)
		return false;
	switch (left->kind) {
	case ResolvedValueType::Kind::Primitive:
		return left->primitive == right->primitive;
	case ResolvedValueType::Kind::Record:
		if (left->fields.size() != right->fields.size())
			return false;
		for (std::size_t i = 0; i < left->fields.size(); ++i)
			if (left->fields[i].first != right->fields[i].first
					|| !valueEqual(left->fields[i].second,
							right->fields[i].second, exact))
				return false;
		return true;
	case ResolvedValueType::Kind::Variant:
		if (left->cases.size() != right->cases.size())
			return false;
		for (std::size_t i = 0; i < left->cases.size(); ++i) {
			if (left->cases[i].label != right->cases[i].label
					|| left->cases[i].type.has_value() != right->cases[i].type.has_value())
				return false;
			if (left->cases[i].type
					&& !valueEqual(*left->cases[i].type, *right->cases[i].type,
							exact))
				return false;
		}
		return true;
	case ResolvedValueType::Kind::List:
		return valueEqual(left->element, right->element, exact);
	case ResolvedValueType::Kind::FixedList:
		return left->fixedLength == right->fixedLength
				&& valueEqual(left->element, right->element, exact);
	case ResolvedValueType::Kind::Tuple:
		if (left->tuple.size() != right->tuple.size())
			return false;
		for (std::size_t i = 0; i < left->tuple.size(); ++i)
			if (!valueEqual(left->tuple[i], right->tuple[i], exact))
				return false;
		return true;
	case ResolvedValueType::Kind::Flags:
	case ResolvedValueType::Kind::Enum:
		return left->labels == right->labels;
	case ResolvedValueType::Kind::Option:
		return valueEqual(left->element, right->element, exact);
	case ResolvedValueType::Kind::Result:
		if (left->ok.has_value() != right->ok.has_value()
				|| left->error.has_value() != right->error.has_value())
			return false;
		return (!left->ok || valueEqual(*left->ok, *right->ok, exact))
				&& (!left->error || valueEqual(*left->error, *right->error, exact));
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		// `exact` is the instantiation path: an abstract resource is a
		// *parameter*, and once it has been substituted by the argument the
		// comparison is nominal. Everywhere else an abstract resource on either
		// side is a wildcard (it has no representation to compare).
		return left->resourceId == right->resourceId
				|| (!exact && (left->resourceAbstract || right->resourceAbstract));
	case ResolvedValueType::Kind::Stream:
		return left->streamElement.has_value() == right->streamElement.has_value()
				&& (!left->streamElement
						|| valueEqual(*left->streamElement, *right->streamElement,
								exact));
	case ResolvedValueType::Kind::Future:
		return left->futureElement.has_value() == right->futureElement.has_value()
				&& (!left->futureElement
						|| valueEqual(*left->futureElement,
								*right->futureElement, exact));
	case ResolvedValueType::Kind::Map:
		return valueEqual(left->mapKey, right->mapKey, exact)
				&& valueEqual(left->mapValue, right->mapValue, exact);
	}
	return false;
}

bool ComponentValidator::valueContainsResource(const ValuePtr& value) const
{
	if (!value)
		return false;
	switch (value->kind) {
	case ResolvedValueType::Kind::Own:
	case ResolvedValueType::Kind::Borrow:
		return true;
	case ResolvedValueType::Kind::Record:
		for (const auto& field : value->fields)
			if (valueContainsResource(field.second))
				return true;
		return false;
	case ResolvedValueType::Kind::Variant:
		for (const auto& item : value->cases)
			if (item.type && valueContainsResource(*item.type))
				return true;
		return false;
	case ResolvedValueType::Kind::List:
	case ResolvedValueType::Kind::FixedList:
	case ResolvedValueType::Kind::Option:
		return valueContainsResource(value->element);
	case ResolvedValueType::Kind::Tuple:
		for (const ValuePtr& element : value->tuple)
			if (valueContainsResource(element))
				return true;
		return false;
	case ResolvedValueType::Kind::Result:
		return (value->ok && valueContainsResource(*value->ok))
				|| (value->error && valueContainsResource(*value->error));
	case ResolvedValueType::Kind::Stream:
		return value->streamElement && valueContainsResource(*value->streamElement);
	case ResolvedValueType::Kind::Future:
		return value->futureElement && valueContainsResource(*value->futureElement);
	case ResolvedValueType::Kind::Map:
		return valueContainsResource(value->mapKey)
				|| valueContainsResource(value->mapValue);
	default:
		return false;
	}
}
bool ComponentValidator::typeEqual(const TypePtr& left,
		const TypePtr& right, bool exact) const
{
	if (left.get() == right.get())
		return true;
	if (!left || !right || left->kind != right->kind)
		return false;
	switch (left->kind) {
	case ResolvedType::Kind::Value:
		return valueEqual(left->value, right->value, exact);
	case ResolvedType::Kind::Resource:
		return left->resource->id == right->resource->id
				|| (!exact
						&& (left->resource->abstract || right->resource->abstract));
	case ResolvedType::Kind::Func: {
		const ResolvedFuncType& a = *left->func;
		const ResolvedFuncType& b = *right->func;
		if (a.isAsync != b.isAsync || a.params.size() != b.params.size()
				|| a.result.has_value() != b.result.has_value())
			return false;
		for (std::size_t i = 0; i < a.params.size(); ++i)
			if (a.params[i].first != b.params[i].first
					|| !valueEqual(a.params[i].second, b.params[i].second, exact))
				return false;
		return !a.result || valueEqual(*a.result, *b.result, exact);
	}
	case ResolvedType::Kind::Instance: {
		const auto& a = left->instance->exports;
		const auto& b = right->instance->exports;
		if (a.size() != b.size())
			return false;
		for (const ResolvedDecl& declaration : a) {
			const ResolvedDecl* other = findDecl(b, declaration.name.name);
			if (!other || !sameSort(declaration.sort, other->sort))
				return false;
			if (declaration.coreModule != other->coreModule)
				return false;
			if (static_cast<bool>(declaration.type)
					!= static_cast<bool>(other->type))
				return false;
			// CM15: abstract resources nested in an instance/component *type* are
			// that type's parameters, so alpha-equivalence applies to them even on
			// the `exact` instantiation path (resources.wast:26864). Only the
			// callee's substituted resources are nominal.
			if (declaration.type
					&& !typeEqual(declaration.type, other->type, false))
				return false;
		}
		return true;
	}
	case ResolvedType::Kind::Component: {
		const ResolvedComponentType& a = *left->component;
		const ResolvedComponentType& b = *right->component;
		if (a.imports.size() != b.imports.size()
				|| a.exports.size() != b.exports.size())
			return false;
		auto equalLists = [&](const std::vector<ResolvedDecl>& xs,
				const std::vector<ResolvedDecl>& ys) {
			for (const ResolvedDecl& declaration : xs) {
				const ResolvedDecl* other = findDecl(ys, declaration.name.name);
				if (!other || !sameSort(declaration.sort, other->sort)
						|| declaration.coreModule != other->coreModule)
					return false;
				if (static_cast<bool>(declaration.type)
						!= static_cast<bool>(other->type))
					return false;
				if (declaration.type
						&& !typeEqual(declaration.type, other->type, false))
					return false;
			}
			return true;
		};
		return equalLists(a.imports, b.imports)
				&& equalLists(a.exports, b.exports);
	}
	}
	return false;
}

bool ComponentValidator::typeSubtype(const TypePtr& actual,
		const TypePtr& expected, bool exact) const
{
	if (typeEqual(actual, expected, exact))
		return true;
	if (!actual || !expected || actual->kind != expected->kind)
		return false;
	if (actual->kind == ResolvedType::Kind::Instance) {
		for (const ResolvedDecl& expectedExport : expected->instance->exports) {
			const ResolvedDecl* actualExport = findDecl(
					actual->instance->exports, expectedExport.name.name);
			if (!actualExport || !sameSort(actualExport->sort, expectedExport.sort))
				return false;
			// CM15: nested abstract resources are type parameters here too.
			if (expectedExport.type && (!actualExport->type
					|| !typeSubtype(actualExport->type, expectedExport.type,
							false)))
				return false;
		}
		return true;
	}
	if (actual->kind == ResolvedType::Kind::Component) {
		// A component subtype imports less: an expected import may be absent in
		// the actual type. When both name it, the expected type must be a
		// subtype of the actual import (contravariance). The old loop required
		// every expected import to be present with an identical type.
		for (const ResolvedDecl& expectedImport : expected->component->imports) {
			const ResolvedDecl* actualImport = findDecl(
					actual->component->imports, expectedImport.name.name);
			if (!actualImport)
				continue;
			if (!sameSort(actualImport->sort, expectedImport.sort))
				return false;
			if (expectedImport.type && (!actualImport->type
					|| !typeSubtype(expectedImport.type, actualImport->type,
							false)))
				return false;
		}
		for (const ResolvedDecl& expectedExport : expected->component->exports) {
			const ResolvedDecl* actualExport = findDecl(
					actual->component->exports, expectedExport.name.name);
			if (!actualExport || !sameSort(actualExport->sort, expectedExport.sort))
				return false;
			if (expectedExport.type && (!actualExport->type
					|| !typeSubtype(actualExport->type, expectedExport.type,
							false)))
				return false;
		}
		return true;
	}
	return false;
}
void ComponentValidator::validateCoreValueType(const ValueType& type,
		const std::vector<TypeId>& coreTypes, const char* what)
{
	if (type.opcode == ValueTypeCode::Ref || type.opcode == ValueTypeCode::RefNull) {
		if (type.heapType >= 0) {
			const auto index = static_cast<std::size_t>(type.heapType);
			if (index >= coreTypes.size())
				fail(std::string(what) + " heap type index out of bounds");
			if (coreTypes[index].isNone())
				fail(std::string(what) + " heap type does not name a core type");
		}
	}
}

void ComponentValidator::validateCoreExternType(const CoreExternType& type,
		const std::vector<TypeId>& coreTypes, const char* what)
{
	switch (type.kind) {
	case CoreExternType::Kind::Function:
		if (type.typeIndex >= coreTypes.size())
			fail(std::string(what) + " function type index out of bounds");
		if (coreTypes[type.typeIndex].isNone()
				|| store_.types().canonicalType(coreTypes[type.typeIndex]).kind()
						!= CanonTypeKind::Func)
			fail(std::string(what) + " function type index is not a function type");
		break;
	case CoreExternType::Kind::Tag:
		if (type.typeIndex >= coreTypes.size())
			fail(std::string(what) + " tag type index out of bounds");
		if (coreTypes[type.typeIndex].isNone()
				|| store_.types().canonicalType(coreTypes[type.typeIndex]).kind()
						!= CanonTypeKind::Func)
			fail(std::string(what) + " tag type index is not a function type");
		break;
	case CoreExternType::Kind::Table:
	case CoreExternType::Kind::Memory:
	case CoreExternType::Kind::Global:
		break;
	}
}

void ComponentValidator::validateCoreTypeDef(const CoreTypeDef& definition,
		ValidationScope& scope)
{
	// CM14: a core module *type* has its own declaration rules, which had no home
	// here at all — duplicate import/export names were accepted and a memory
	// could declare more pages than the 65536-page maximum.
	if (definition.kind == CoreTypeDef::Kind::ModuleType) {
		std::set<std::string> importNames;
		std::set<std::string> exportNames;
		for (const CoreModuleDecl& decl : definition.moduleDecls) {
			if (decl.kind == CoreModuleDecl::Kind::Import) {
				const std::string key =
						decl.import.module + "" + decl.import.name;
				if (!importNames.insert(key).second)
					fail("duplicate import name `" + decl.import.module + "` `" +
							decl.import.name + "`");
				if (decl.import.type.kind == CoreExternType::Kind::Memory
						&& decl.import.type.memory.limits.initial > 65536)
					fail("memory size must be at most 65536 pages");
			} else if (decl.kind == CoreModuleDecl::Kind::Export) {
				if (!exportNames.insert(decl.exportDecl.name).second)
					fail("export name `" + decl.exportDecl.name +
							"` already defined");
			}
		}
		// No early return: the shared validation below also rejects module types
		// that name absent core types (see `component_invalid_coremodule_type`).
	}
	std::vector<const Subtype*> outer;
	std::vector<TypeId> outerIds;
	for (const CoreTypeDef* coreType : scope.typeScope.coreTypes) {
		if (coreType->kind == CoreTypeDef::Kind::RecType) {
			// Prior groups were validated (and their parser scratch cleared)
			// before they entered the scope; their TypeIds occupy the slots.
			for (TypeId id : coreType->recType.typeIds) {
				outer.push_back(nullptr);
				outerIds.push_back(id);
			}
		} else {
			outer.push_back(nullptr);
			outerIds.push_back(TypeId{TypeId::kNone});
		}
	}

	auto validateStorage = [&](const StorageType& storage,
			const std::vector<TypeId>& slots, const char* what) {
		if (!storage.isPacked)
			validateCoreValueType(storage.val, slots, what);
	};
	auto validateRec = [&](const CoreRecType& rec,
			std::vector<const Subtype*>& slots, std::vector<TypeId>& ids,
			const char* what) {
		if (rec.subtypes.empty()) {
			// A second visit (for example through an alias) sees only the
			// canonical group; append placeholders and ids without re-interning.
			for (TypeId id : rec.typeIds) {
				slots.push_back(nullptr);
				ids.push_back(id);
			}
			return;
		}

		std::vector<const Subtype*> all = slots;
		for (const Subtype& subtype : rec.subtypes)
			all.push_back(&subtype);
		// Current-group refs are legal but have no ids until interning; reserve
		// non-none placeholders so validation only rejects genuinely absent slots.
		std::vector<TypeId> checkIds = ids;
		checkIds.resize(ids.size() + rec.subtypes.size(), TypeId{0});
		for (const Subtype& subtype : rec.subtypes) {
			for (uint32_t parent : subtype.supertypeIndices)
				if (parent >= all.size())
					fail(std::string(what) + " supertype index out of bounds");
			const CompositeDefinition& composite = subtype.composite;
			if (std::holds_alternative<FuncType>(composite)) {
				const FuncType& func = std::get<FuncType>(composite);
				for (const StorageType& param : func.params)
					validateStorage(param, checkIds, what);
				for (const StorageType& result : func.results)
					validateStorage(result, checkIds, what);
			} else if (std::holds_alternative<StructType>(composite)) {
				const StructType& object = std::get<StructType>(composite);
				for (const FieldType& field : object.fields)
					validateStorage(field.storageType, checkIds, what);
			} else if (std::holds_alternative<ArrayType>(composite)) {
				const ArrayType& array = std::get<ArrayType>(composite);
				validateStorage(array.elementType.storageType, checkIds, what);
			}
		}

		const uint32_t groupFirst = static_cast<uint32_t>(ids.size());
		const uint32_t count = static_cast<uint32_t>(rec.subtypes.size());
		std::vector<Subtype> scratch(groupFirst);
		scratch.insert(scratch.end(), rec.subtypes.begin(), rec.subtypes.end());
		const TypeGroup group{LocalTypeIdx{groupFirst}, count};
		rec.typeIds = store_.types().internGroup(scratch, group, ids);
		for (uint32_t i = 0; i < count; ++i) {
			slots.push_back(nullptr);
			ids.push_back(rec.typeIds[i]);
		}
		// The validated component retains only the canonical TypeIds.
		rec.subtypes.clear();
	};

	if (definition.kind == CoreTypeDef::Kind::RecType) {
		std::vector<const Subtype*> slots = outer;
		std::vector<TypeId> ids = outerIds;
		validateRec(definition.recType, slots, ids, "core type");
		return;
	}

	std::vector<const Subtype*> localSlots;
	std::vector<TypeId> localIds;
	for (const CoreModuleDecl& declaration : definition.moduleDecls) {
		switch (declaration.kind) {
		case CoreModuleDecl::Kind::Import:
			validateCoreExternType(declaration.import.type, localIds,
					"core module import");
			break;
		case CoreModuleDecl::Kind::Export:
			validateCoreExternType(declaration.exportDecl.type, localIds,
					"core module export");
			break;
		case CoreModuleDecl::Kind::Type:
			validateRec(declaration.type, localSlots, localIds, "core module type");
			break;
		case CoreModuleDecl::Kind::Alias: {
			// CM15: a module type has its own type index space (level 0).
			// `outer 0` names one of this module type's declared types; `outer
			// n` (n >= 1) leaves the module type first, so it walks n-1 enclosing
			// component scopes. The old loop walked n component scopes, which
			// rejected the valid `outer 1` in binary.wast:43061.
			if (declaration.alias.count == 0) {
				if (declaration.alias.index >= localIds.size())
					fail("core module type alias index out of bounds");
				localSlots.push_back(nullptr);
				localIds.push_back(localIds[declaration.alias.index]);
				break;
			}
			const TypeScope* target = &scope.typeScope;
			for (uint32_t i = 1; i < declaration.alias.count; ++i) {
				if (!target->parent)
					fail("core module type alias count exceeds the enclosing scope chain");
				target = target->parent;
			}
			if (declaration.alias.index >= target->coreTypes.size())
				fail("core module type alias index out of bounds");
			const CoreTypeDef* aliased = target->coreTypes[declaration.alias.index];
			// Binary.md: a module type may not define or alias another module
			// type.
			if (aliased && aliased->kind == CoreTypeDef::Kind::ModuleType)
				fail("core module type alias cannot name a module type");
			if (aliased && aliased->kind == CoreTypeDef::Kind::RecType) {
				for (TypeId id : aliased->recType.typeIds) {
					localSlots.push_back(nullptr);
					localIds.push_back(id);
				}
			} else {
				localSlots.push_back(nullptr);
				localIds.push_back(TypeId{TypeId::kNone});
			}
			break;
		}
		}
	}
}
} // namespace

const std::vector<ComponentDefinitionRef>& ComponentIndexSpaces::space(
		ComponentSort sort) const
{
	switch (sort) {
	case ComponentSort::Func: return funcs;
	case ComponentSort::Value: return values;
	case ComponentSort::Type: return types;
	case ComponentSort::Component: return components;
	case ComponentSort::Instance: return instances;
	case ComponentSort::Core: break;
	}
	throw std::logic_error("ComponentIndexSpaces::space called for core sort");
}

const std::vector<ComponentDefinitionRef>& ComponentIndexSpaces::space(
		CoreSort sort) const
{
	switch (sort) {
	case CoreSort::Func: return coreFuncs;
	case CoreSort::Table: return coreTables;
	case CoreSort::Memory: return coreMemories;
	case CoreSort::Global: return coreGlobals;
	case CoreSort::Tag: return coreTags;
	case CoreSort::Type: return coreTypes;
	case CoreSort::Module: return coreModules;
	case CoreSort::Instance: return coreInstances;
	}
	throw std::logic_error("ComponentIndexSpaces::space called for invalid core sort");
}

std::optional<ComponentDefinitionRef> ComponentIndexSpaces::resolve(
		const SortIdx& sortIndex) const
{
	if (sortIndex.sort == ComponentSort::Core) {
		if (!sortIndex.core)
			return std::nullopt;
		return resolve(*sortIndex.core);
	}
	return resolve(sortIndex.sort, sortIndex.index);
}

std::optional<ComponentDefinitionRef> ComponentIndexSpaces::resolve(
		const CoreSortIdx& sortIndex) const
{
	return resolve(sortIndex.sort, sortIndex.index);
}

std::optional<ComponentDefinitionRef> ComponentIndexSpaces::resolve(
		ComponentSort sort, uint32_t index) const
{
	if (sort == ComponentSort::Core)
		return std::nullopt;
	const auto& entries = space(sort);
	if (index >= entries.size())
		return std::nullopt;
	return entries[index];
}

std::optional<ComponentDefinitionRef> ComponentIndexSpaces::resolve(
		CoreSort sort, uint32_t index) const
{
	const auto& entries = space(sort);
	if (index >= entries.size())
		return std::nullopt;
	return entries[index];
}

std::size_t ComponentIndexSpaces::size(ComponentSort sort) const
{
	return sort == ComponentSort::Core ? 0 : space(sort).size();
}

std::size_t ComponentIndexSpaces::size(CoreSort sort) const
{
	return space(sort).size();
}

ComponentIndexSpaces buildComponentIndexSpaces(const Component& component)
{
	ValidationState state;
	ComponentValidator validator(component, nullptr, state);
	validator.run();
	return validator.publicSpaces();
}

void validateComponent(const Component& component)
{
	ValidationState state;
	ComponentValidator validator(component, nullptr, state);
	validator.run();
}

void Component::releaseParserAst() const
{
	// The canonical Store records and Component::localTypeIds are the identity.
	// The parser declaration vectors and value-type syntax payloads are not
	// needed after validation, so drop them (TYPE_MODEL TM-10).
	for (ComponentTypeDef& type : types)
		type.declarations = std::monostate{};
	for (CoreTypeDef& type : coreTypes)
		type.recType.subtypes.clear();
	for (const std::unique_ptr<Component>& nested : components)
		if (nested)
			nested->releaseParserAst();
}

void Component::validate() const
{
	if (validated_)
		return;
	validateComponent(*this);
	// Snapshot the spaces while the AST is still present; buildIndexSpaces()
	// must not require a second parse now that releaseParserAst() has run.
	indexSpaces_ = buildComponentIndexSpaces(*this);
	releaseParserAst();
	validated_ = true;
}

ComponentIndexSpaces Component::buildIndexSpaces() const
{
	if (validated_ && indexSpaces_)
		return *indexSpaces_;
	return buildComponentIndexSpaces(*this);
}

} // namespace WASM
