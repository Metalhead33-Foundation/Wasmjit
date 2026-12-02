#include "WasmBase/WasmArtifact.hpp"
#include "WasmBase/WasmComponent.hpp"
#include "WasmBase/WasmManagedContainer.hpp"
#include "WasmBase/WasmStore.hpp"

#include <Euphemy/Io/EuphConstBufferDevice.hpp>
#include <Euphemy/Io/EuphFile.hpp>

#include <cstddef>
#include <cstdio>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// `MWA-3`: the tool `verify` and `inspect` promised. Three verbs and no state:
// `pack` turns an artifact into a container, `inspect` prints what the container
// says about itself, and `verify` decodes it and lets the engine validate the
// result. The tool owns no format knowledge the library does not have — every
// refusal it can print is one the container reader raises.
namespace {

std::vector<std::byte> readWholeFile(const std::string& path)
{
	Euph::Io::File file(path.c_str(), Elv::Io::Mode::READ);
	std::vector<std::byte> bytes(static_cast<std::size_t>(file.size()));
	if (!bytes.empty())
		bytes.resize(file.read(bytes.data(), 1, bytes.size()));
	return bytes;
}

void writeWholeFile(const std::string& path, std::span<const std::byte> bytes)
{
	Euph::Io::File file(path.c_str(), Elv::Io::Mode::WRITE);
	if (!bytes.empty())
		(void)file.write(bytes.data(), 1, bytes.size());
}

const char* kindName(WASM::Managed::ChunkKind kind)
{
	switch (kind) {
	case WASM::Managed::ChunkKind::RawSection: return "CRAW";
	case WASM::Managed::ChunkKind::CoreInstances: return "CCIN";
	case WASM::Managed::ChunkKind::Instances: return "CINS";
	case WASM::Managed::ChunkKind::Aliases: return "CALI";
	case WASM::Managed::ChunkKind::Starts: return "CSTA";
	case WASM::Managed::ChunkKind::Imports: return "CIMP";
	case WASM::Managed::ChunkKind::Exports: return "CEXP";
	case WASM::Managed::ChunkKind::Canons: return "CCAN";
	case WASM::Managed::ChunkKind::Values: return "CVAL";
	case WASM::Managed::ChunkKind::NestedComponents: return "CSUB";
	case WASM::Managed::ChunkKind::TypeDefs: return "CTYP";
	case WASM::Managed::ChunkKind::CoreTypes: return "CREC";
	case WASM::Managed::ChunkKind::Modules: return "CMOD";
	}
	return "?";
}

void printHash(const char* label, const Elv::Util::Hash128& hash)
{
	std::printf("%-20s %016llx%016llx\n", label,
			static_cast<unsigned long long>(hash.high),
			static_cast<unsigned long long>(hash.low));
}

int inspect(const std::string& path)
{
	const std::vector<std::byte> bytes = readWholeFile(path);
	const WASM::Managed::ContainerReader reader(bytes);
	const WASM::Managed::ContainerNote& note = reader.note();
	std::printf("format               %u.%u.%u\n", note.major, note.minor, note.patch);
	std::printf("kind                 %s\n",
			note.kind == WASM::ArtifactKind::Component ? "component" : "core module");
	printHash("source hash", note.sourceHash);
	printHash("representation hash", note.representationHash);
	std::printf("chunks               %u\n", note.chunkCount);
	std::printf("\n%-4s %-6s %-18s %8s\n", "idx", "kind", "section", "bytes");
	for (const WASM::Managed::ContainerChunk& chunk : reader.chunks())
		std::printf("%-4u %-6s %-18d %8zu\n", chunk.index, kindName(chunk.kind),
				static_cast<int>(chunk.type), reader.payload(chunk).size());
	return 0;
}

int verify(const std::string& path)
{
	const std::vector<std::byte> bytes = readWholeFile(path);
	const WASM::Managed::ContainerReader reader(bytes);
	if (reader.note().kind != WASM::ArtifactKind::Component) {
		std::fprintf(stderr, "wasmjit-managed: a core module container is not "
				"decodable yet (its chunk ids are the next step)\n");
		return 1;
	}
	WASM::Store store;
	const std::unique_ptr<WASM::Component> component =
			WASM::Managed::decodeComponent(bytes, store);
	if (!component) {
		std::fprintf(stderr, "wasmjit-managed: the container decoded to nothing\n");
		return 1;
	}
	std::printf("ok: %zu chunks, %zu sections, %zu type definitions\n",
			reader.chunks().size(), component->sections.size(), component->types.size());
	return 0;
}

int pack(const std::string& input, const std::string& output)
{
	const std::vector<std::byte> bytes = readWholeFile(input);
	WASM::Store store;
	Euph::Io::ConstBufferDevice device(bytes);
	std::shared_ptr<WASM::Artifact> artifact = WASM::Artifact::parse(device, store);
	if (!artifact || !artifact->asComponent()) {
		std::fprintf(stderr, "wasmjit-managed: '%s' is not a component; a core "
				"module is carried inside one today\n", input.c_str());
		return 1;
	}
	const std::vector<std::byte> container =
			WASM::Managed::encodeComponent(*artifact->asComponent(), bytes);
	writeWholeFile(output, container);
	std::printf("packed %zu bytes into %zu bytes\n", bytes.size(), container.size());
	return 0;
}

void usage(std::ostream& out)
{
	out << "usage: wasmjit-managed <verb> [args]\n"
		   "  pack <in.wasm> <out.mwa>  pack a component (docs/proposals/"
		   "MANAGED_WEBASSEMBLY.md)\n"
		   "  inspect <in.mwa>          print the container's note and chunk table\n"
		   "  verify <in.mwa>           decode the container and validate the result\n";
}

} // namespace

int main(int argc, char** argv)
{
	try {
		if (argc < 2) {
			usage(std::cerr);
			return 2;
		}
		const std::string_view verb(argv[1]);
		if (verb == "inspect" && argc == 3)
			return inspect(argv[2]);
		if (verb == "verify" && argc == 3)
			return verify(argv[2]);
		if (verb == "pack" && argc == 4)
			return pack(argv[2], argv[3]);
		if (verb == "--help" || verb == "-h") {
			usage(std::cout);
			return 0;
		}
		usage(std::cerr);
		return 2;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "wasmjit-managed: %s\n", error.what());
		return 1;
	}
}
