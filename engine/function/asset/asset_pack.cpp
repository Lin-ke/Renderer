#include "asset_pack.h"

#include <array>
#include <limits>
#include <windows.h>

namespace fs = std::filesystem;

namespace {
constexpr auto magic = std::to_array("RPACK02");
constexpr auto binary_only_magic = std::to_array("RPACK01");
constexpr size_t header_size = magic.size() + 2 * sizeof(uint64_t);
constexpr size_t uid_size = sizeof(uuids::uuid);
constexpr size_t minimum_entry_size = uid_size + 4 * sizeof(uint64_t) + 1;

void write_value(std::ostream& stream, uint64_t value) {
    stream.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

bool read_value(std::istream& stream, uint64_t& value) {
    return static_cast<bool>(stream.read(reinterpret_cast<char*>(&value), sizeof(value)));
}

bool is_asset_path(const fs::path& path) {
    if (path.empty() || path.has_root_path()) return false;
    for (const auto& part : path) {
        if (part == ".." || part == ".") return false;
    }
    const auto extension = path.extension();
    return extension == ".asset" || extension == ".binasset";
}
}

AssetPackBuffer::AssetPackBuffer(std::span<const char> bytes) {
    // streambuf requires mutable pointer types even for a read-only get area.
    auto* first = const_cast<char*>(bytes.data());
    setg(first, first, first + bytes.size());
}

std::shared_ptr<const AssetPack> AssetPack::open(const fs::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};

    LARGE_INTEGER size{};
    HANDLE mapping = nullptr;
    if (GetFileSizeEx(file, &size) && size.QuadPart >= static_cast<int64_t>(header_size) &&
        static_cast<uint64_t>(size.QuadPart) <= std::numeric_limits<size_t>::max()) {
        mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    }
    CloseHandle(file);
    if (!mapping) return {};
    auto* bytes = static_cast<const char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(mapping);
    if (!bytes) return {};

    auto pack = std::make_shared<AssetPack>();
    pack->mapping_ = std::shared_ptr<const char>(bytes, [](const char* view) { UnmapViewOfFile(view); });
    const auto file_size = static_cast<uint64_t>(size.QuadPart);
    AssetPackBuffer header({bytes, header_size});
    std::istream header_input(&header);
    std::array<char, magic.size()> identifier{};
    uint64_t index_offset{}, count{};
    if (!header_input.read(identifier.data(), identifier.size()) ||
        (identifier != magic && identifier != binary_only_magic) ||
        !read_value(header_input, index_offset) || !read_value(header_input, count) ||
        index_offset < header_size || index_offset > file_size || !count ||
        count > (file_size - index_offset) / minimum_entry_size) return {};

    pack->preserves_archive_format_ = identifier == magic;
    AssetPackBuffer index({bytes + index_offset, static_cast<size_t>(file_size - index_offset)});
    std::istream input(&index);
    pack->entries_.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        UID uid;
        uid.read(input, true);
        AssetPackEntry entry;
        uint64_t path_length{}, dependency_count{};
        if (uid.is_empty() || !read_value(input, entry.offset) || !read_value(input, entry.size) ||
            !read_value(input, path_length) || !read_value(input, dependency_count) ||
            entry.offset < header_size || entry.offset > index_offset || !entry.size ||
            entry.size > index_offset - entry.offset || !path_length ||
            path_length > static_cast<uint64_t>(index.in_avail())) return {};
        std::u8string relative_path(static_cast<size_t>(path_length), u8'\0');
        if (!input.read(reinterpret_cast<char*>(relative_path.data()), path_length) ||
            relative_path.find(u8'\0') != std::u8string::npos ||
            dependency_count > static_cast<uint64_t>(index.in_avail()) / uid_size) return {};

        try {
            entry.path = fs::path(relative_path);
        } catch (const fs::filesystem_error&) {
            return {};
        }
        if (!is_asset_path(entry.path)) return {};
        entry.dependencies.resize(static_cast<size_t>(dependency_count));
        for (auto& dependency : entry.dependencies) dependency.read(input, true);
        if (!input || !pack->entries_.emplace(std::move(uid), std::move(entry)).second) return {};
    }
    if (index.in_avail() != 0) return {};
    return pack;
}

std::span<const char> AssetPack::payload(const AssetPackEntry& entry) const {
    return {mapping_.get() + entry.offset, static_cast<size_t>(entry.size)};
}

bool AssetPack::is_json(const AssetPackEntry& entry) const {
    return preserves_archive_format_ && entry.path.extension() == ".asset";
}

AssetPackWriter::AssetPackWriter(const fs::path& destination)
    : destination_(destination), temporary_(destination) {
    temporary_ += ".tmp." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(GetCurrentThreadId());
    output_.open(temporary_, std::ios::binary);
    output_.write(magic.data(), magic.size());
    write_value(output_, 0);
    write_value(output_, 0);
}

AssetPackWriter::~AssetPackWriter() {
    output_.close();
    std::error_code error;
    fs::remove(temporary_, error);
}

bool AssetPackWriter::add(UID uid, AssetPackEntry entry) {
    if (!output_ || uid.is_empty() || !entry.size || !is_asset_path(entry.path)) return false;
    entries_.emplace_back(std::move(uid), std::move(entry));
    return true;
}

bool AssetPackWriter::finish() {
    if (!output_ || entries_.empty()) return false;
    const auto index_offset = static_cast<uint64_t>(output_.tellp());
    for (const auto& [uid, entry] : entries_) {
        const auto path = entry.path.generic_u8string();
        uid.write(output_, true);
        write_value(output_, entry.offset);
        write_value(output_, entry.size);
        write_value(output_, path.size());
        write_value(output_, entry.dependencies.size());
        output_.write(reinterpret_cast<const char*>(path.data()), path.size());
        for (const auto& dependency : entry.dependencies) dependency.write(output_, true);
    }
    output_.seekp(magic.size());
    write_value(output_, index_offset);
    write_value(output_, entries_.size());
    output_.close();
    return output_.good() && MoveFileExW(temporary_.c_str(), destination_.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
