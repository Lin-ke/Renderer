#pragma once

#include "engine/function/asset/asset.h"
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <streambuf>
#include <unordered_map>

class AssetPackBuffer final : public std::streambuf {
public:
    explicit AssetPackBuffer(std::span<const char> bytes);
};

struct AssetPackEntry {
    std::filesystem::path path;
    AssetDeps dependencies;
    uint64_t offset = 0;
    uint64_t size = 0;
};

class AssetPack {
public:
    static std::shared_ptr<const AssetPack> open(const std::filesystem::path& path);

    const auto& entries() const { return entries_; }
    std::span<const char> payload(const AssetPackEntry& entry) const;
    bool is_json(const AssetPackEntry& entry) const;

private:
    std::shared_ptr<const char> mapping_;
    std::unordered_map<UID, AssetPackEntry> entries_;
    bool preserves_archive_format_ = false;
};

class AssetPackWriter {
public:
    explicit AssetPackWriter(const std::filesystem::path& destination);
    ~AssetPackWriter();

    bool is_open() const { return output_.good() && output_.is_open(); }
    std::ofstream& output() { return output_; }
    bool add(UID uid, AssetPackEntry entry);
    bool finish();

private:
    std::filesystem::path destination_;
    std::filesystem::path temporary_;
    std::ofstream output_;
    std::vector<std::pair<UID, AssetPackEntry>> entries_;
};
