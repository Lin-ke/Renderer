#include "asset_manager.h"
#include "asset_pack.h"
#include "engine/core/log/Log.h"
#include "engine/core/os/thread_pool.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/main/engine_context.h"
#include "engine/core/utils/profiler.h"
#include "engine/core/utils/profile_probe.h"

#include <algorithm>
#include <array>
#include <cereal/archives/binary.hpp>
#include <cereal/archives/json.hpp>
#include <cereal/types/memory.hpp>
#include <cereal/types/vector.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <ranges>
#include <vector>


namespace fs = std::filesystem;

DEFINE_LOG_TAG(LogAsset, "Asset"); // Define the tag here

namespace {
thread_local bool asset_upload_batch_active = false;

class AssetUploadBatch {
public:
	explicit AssetUploadBatch(bool enabled, bool submit_on_exit = true)
		: owns_batch_(enabled && !asset_upload_batch_active), submit_on_exit_(submit_on_exit) {
		if (owns_batch_) asset_upload_batch_active = true;
	}

	~AssetUploadBatch() {
		if (!owns_batch_) return;
		asset_upload_batch_active = false;
		if (!submit_on_exit_) return;
		if (auto backend = EngineContext::rhi()) {
			EngineContext::run_device_task([backend] { backend->get_immediate_command()->submit_pending(); });
		}
	}

	AssetUploadBatch(const AssetUploadBatch&) = delete;
	AssetUploadBatch& operator=(const AssetUploadBatch&) = delete;

private:
	bool owns_batch_;
	bool submit_on_exit_;
};
}

bool AssetManager::is_upload_batch_active() {
	return asset_upload_batch_active;
}

struct AssetUID {
	UID uid;

	template <class Archive>
	void serialize(Archive &ar) {
		ar(cereal::make_nvp("uid", uid));
	}
};

struct AssetHeader : public AssetUID {
	AssetDeps deps;

	template <class Archive>
	void serialize(Archive &ar) {
		AssetUID::serialize(ar);
		ar(cereal::make_nvp("deps", deps));
	}
};

struct AssetFile : public AssetHeader {
	AssetRef asset;

	template <class Archive>
	void serialize(Archive &ar) {
		AssetHeader::serialize(ar);
		ar(cereal::make_nvp("asset", asset));
	}
};

namespace {
namespace asset_json = CEREAL_RAPIDJSON_NAMESPACE;

class JsonAssetHeaderReader : public asset_json::BaseReaderHandler<asset_json::UTF8<>, JsonAssetHeaderReader> {
public:
    JsonAssetHeaderReader(AssetUID& header, AssetDeps* dependencies) : header_(header), dependencies_(dependencies) {}

    bool Default() { return false; }
    bool StartObject() {
        if (state_ != State::Root) return false;
        state_ = State::UidKey;
        return true;
    }
    bool Key(const char* text, asset_json::SizeType length, bool) {
        const std::string_view key(text, length);
        if (state_ == State::UidKey && key == "uid") {
            state_ = State::UidValue;
            return true;
        }
        if (state_ == State::DepsKey && key == "deps") {
            state_ = State::DepsArray;
            return true;
        }
        return false;
    }
    bool String(const char* text, asset_json::SizeType length, bool) {
        if (state_ == State::UidValue) {
            header_.uid = UID(std::string(text, length));
            state_ = dependencies_ ? State::DepsKey : State::Complete;
            return state_ == State::DepsKey;
        }
        if (state_ != State::DepsValues) return false;
        dependencies_->emplace_back(std::string(text, length));
        return true;
    }
    bool StartArray() {
        if (state_ != State::DepsArray) return false;
        state_ = State::DepsValues;
        return true;
    }
    bool EndArray(asset_json::SizeType) {
        if (state_ == State::DepsValues) state_ = State::Complete;
        return false;
    }
    bool complete() const { return state_ == State::Complete; }

private:
    enum class State { Root, UidKey, UidValue, DepsKey, DepsArray, DepsValues, Complete };
    State state_ = State::Root;
    AssetUID& header_;
    AssetDeps* dependencies_;
};

bool read_json_asset_header(std::istream& stream, AssetUID& header, AssetDeps* dependencies) {
    std::array<char, 4096> buffer;
    asset_json::IStreamWrapper input(stream, buffer.data(), buffer.size());
    JsonAssetHeaderReader handler(header, dependencies);
    asset_json::Reader reader;
    const auto result = reader.Parse(input, handler);
    if (!handler.complete() || result.Code() != asset_json::kParseErrorTermination) return false;

    asset_json::SkipWhitespace(input);
    return input.Peek() == ',' || input.Peek() == '}';
}
} // namespace

template <typename T, typename Func>
static auto with_asset_read(const fs::path &path, Func &&func)
		-> std::invoke_result_t<Func, T &&> {
	using ResultT = std::invoke_result_t<Func, T &&>;
    ProfileProbe read_probe(std::is_same_v<T, AssetFile> ? "AssetReadPayload" :
        std::is_same_v<T, AssetHeader> ? "AssetReadDependencies" : "AssetReadUID", UINT64_MAX);

	if (std::ifstream ifs(path, std::ios::binary); !ifs.is_open()) {
		ERR(LogAsset, "Failed to open file: {}", path.string());
		return ResultT{};
	} else {
		try {
			T data_container;
			auto ext = path.extension();
			if (ext == ".binasset") {
				cereal::BinaryInputArchive ar(ifs);
				data_container.serialize(ar);
			} else if (ext == ".asset") {
				if constexpr (std::is_same_v<T, AssetUID> || std::is_same_v<T, AssetHeader>) {
					AssetDeps* dependencies = nullptr;
					if constexpr (std::is_same_v<T, AssetHeader>) dependencies = &data_container.deps;
					if (read_json_asset_header(ifs, data_container, dependencies)) return func(std::move(data_container));

					// The archive also accepts hand-edited files with the metadata fields out of order.
					data_container = {};
					ifs.clear();
					ifs.seekg(0);
				}
				cereal::JSONInputArchive ar(ifs);
				data_container.serialize(ar);
			} else {
				ERR(LogAsset, "Unknown asset format: {}", path.string());
				return ResultT{};
			}
			return func(std::move(data_container));
		} catch (const std::exception &e) {
			ERR(LogAsset, "Asset read error {}: {}", path.string(), e.what());
		}
	}
	return ResultT{};
}

template <typename Func>
static void with_asset_write(const fs::path &path, Func &&func) {
	auto ext = path.extension();
	if (ext != ".binasset" && ext != ".asset") {
		ERR(LogAsset, "Unsupported save format: {}", path.string());
		return;
	}

	if (path.has_parent_path()) {
		std::error_code ec;
		fs::create_directories(path.parent_path(), ec);
	}

	if (std::ofstream ofs(path, std::ios::binary); !ofs.is_open()) {
		ERR(LogAsset, "Failed to open file for writing: {}", path.string());
		return;
	} else {
		AssetFile file_data;
		func(file_data); // 填充数据

		try {
			if (ext == ".binasset") {
				cereal::BinaryOutputArchive ar(ofs);
				file_data.serialize(ar);
			} else if (ext == ".asset") {
				cereal::JSONOutputArchive ar(ofs);
				file_data.serialize(ar);
			}
		} catch (const std::exception &e) {
			ERR(LogAsset, "Asset write error {}: {}", path.string(), e.what());
		}
	}
}

struct AssetManager::LoadTask {
	fs::path disk_path;
	std::once_flag read_once;
	std::promise<AssetRef> promise;
	std::shared_future<AssetRef> future = promise.get_future().share();
};

AssetManager::~AssetManager() {
    std::vector<std::shared_future<void>> loads;
    {
        std::scoped_lock lock(asset_mutex_);
        loads = std::move(active_loads_);
    }
    for (const auto& load : loads) load.wait();
}

void AssetManager::init(const fs::path& game_path, const fs::path& game_pack) {
    engine_path_ = utils::get_engine_path() / "assets";
    game_path_ = game_path.empty() ? engine_path_ : fs::absolute(game_path) / "assets";
    game_pack_.reset();
    const auto scan_loose_assets = [&](const fs::path& path) {
        if (fs::exists(path)) {
            scan_directory(path);
        } else {
            fs::create_directories(path);
            INFO(LogAsset, "Created asset directory: {}", path.string());
        }
    };
    scan_loose_assets(engine_path_);
    if (game_path.empty()) return;

    if (!game_pack.empty()) {
        game_pack_ = AssetPack::open(game_pack);
        if (!game_pack_) WARN(LogAsset, "Could not mount asset pack {}, scanning loose assets", game_pack.string());
    }
    if (game_pack_) {
        std::scoped_lock lock(asset_mutex_);
        for (const auto& [uid, entry] : game_pack_->entries()) {
            register_path_internal(uid, (game_path_ / entry.path).generic_string());
        }
    } else if (game_path_ != engine_path_) {
        scan_loose_assets(game_path_);
    }
}

void AssetManager::tick() {}

AssetDeps AssetManager::peek_asset_deps(const fs::path &path) {
	return with_asset_read<AssetHeader>(path, [](AssetHeader &&header) {
		return header.deps;
	});
}

UID AssetManager::peek_uid_from_file(const fs::path &path) {
	return with_asset_read<AssetUID>(path, [](AssetUID &&uid) {
		return uid.uid;
	});
}

static AssetRef load_from_disk(const fs::path &path) {
	return with_asset_read<AssetFile>(path, [](AssetFile &&file) -> AssetRef {
		return file.asset;
	});
}

const AssetPackEntry* AssetManager::find_packed_asset(const UID& uid) const {
    if (!game_pack_) return nullptr;
    const auto& entries = game_pack_->entries();
    auto found = entries.find(uid);
    return found == entries.end() ? nullptr : &found->second;
}

static void read_archive(std::istream& input, bool json, AssetFile& file) {
    if (json) {
        cereal::JSONInputArchive archive(input);
        file.serialize(archive);
    } else {
        cereal::BinaryInputArchive archive(input);
        file.serialize(archive);
    }
}

static void compact_asset_json(std::string& json) {
    // Preserve literal numbers and transform strings when removing archive indentation.
    auto next = json.begin();
    bool quoted = false;
    bool escaped = false;
    for (char value : json) {
        if (!quoted && (value == ' ' || value == '\t' || value == '\r' || value == '\n')) continue;
        *next++ = value;
        if (value == '"' && !escaped) quoted = !quoted;
        escaped = quoted && !escaped && value == '\\';
    }
    json.erase(next, json.end());
}

bool AssetManager::cook_game_pack(const std::string& root_path, const fs::path& output) {
    if (game_pack_) return false;
    AssetPackWriter pack(output);
    if (!pack.is_open()) return false;

    std::unordered_set<UID> visiting, written;
    const auto cook = [&](auto&& visit, const UID& uid) -> bool {
        if (uid.is_empty() || written.contains(uid)) return true;
        fs::path path;
        {
            std::scoped_lock lock(asset_mutex_);
            const auto found = uid_to_path_.find(uid);
            if (found == uid_to_path_.end()) {
                ERR(LogAsset, "Asset {} has no path while cooking {}", uid.to_string(), root_path);
                return false;
            }
            path = found->second;
        }
        const auto relative_path = path.lexically_relative(game_path_);
        // Engine assets remain available through the engine asset directory.
        if (relative_path.empty() || *relative_path.begin() == "..") return true;
        if (!visiting.insert(uid).second) return false;

        const bool json = path.extension() == ".asset";
        std::ifstream input(path, std::ios::binary);
        if (!input) return false;
        std::string bytes(std::istreambuf_iterator<char>{input}, {});
        if (bytes.empty()) return false;
        AssetFile file;
        try {
            AssetPackBuffer buffer({bytes.data(), bytes.size()});
            std::istream archive_input(&buffer);
            read_archive(archive_input, json, file);
        } catch (const std::exception& error) {
            ERR(LogAsset, "Could not read asset {} to cook it: {}", path.string(), error.what());
            return false;
        }
        if (!file.asset || file.uid != uid || file.asset->get_uid() != uid) return false;
        for (const auto& child : file.deps) {
            if (!visit(visit, child)) return false;
        }

        auto& output = pack.output();
        const auto start = output.tellp();
        if (!json && file.asset->get_asset_type() == AssetType::Mesh) {
            try {
                if (auto mesh = std::dynamic_pointer_cast<Mesh>(file.asset)) mesh->prepare_cluster_geometry();
                cereal::BinaryOutputArchive archive(output);
                file.serialize(archive);
            } catch (const std::exception& error) {
                ERR(LogAsset, "Could not cook asset {}: {}", path.string(), error.what());
                return false;
            }
        } else {
            if (json) compact_asset_json(bytes);
            output.write(bytes.data(), bytes.size());
        }
        const auto size = output.tellp() - start;
        if (!output || size <= 0 || !pack.add(uid, {relative_path, std::move(file.deps),
                static_cast<uint64_t>(start), static_cast<uint64_t>(size)})) return false;
        visiting.erase(uid);
        written.insert(uid);
        return true;
    };
    const auto root = get_uid_by_path(root_path);
    return !root.is_empty() && cook(cook, root) && pack.finish();
}

void AssetManager::perform_save_to_disk(AssetRef asset, const fs::path &phys_path) {
	PROFILE_SCOPE("AssetManager::save_to_disk");
	if (!asset) {
		return;
	}

	with_asset_write(phys_path, [&](AssetFile &file_data) {
		file_data.uid = asset->get_uid();
        std::unordered_set<UID> dep_uids;
		asset->traverse_deps([&](AssetRef dep) {
			if (dep) {
                UID uid = dep->get_uid();
                if (!dep_uids.contains(uid)) {
                    dep_uids.insert(uid);
                    file_data.deps.push_back(uid);
                }
            }
		});
		file_data.asset = asset;

		INFO(LogAsset, "Saved asset {} to {}", file_data.uid.to_string(), phys_path.string());
	});

	register_asset(asset, phys_path.generic_string());
}

struct AssetManager::LoadGraph : std::enable_shared_from_this<LoadGraph> {
    struct Node {
        fs::path path;
        AssetDeps dependencies;
        std::vector<UID> dependents;
        std::promise<AssetRef> result;
        std::shared_future<AssetRef> future = result.get_future().share();
        size_t unresolved_dependencies = 0;
        bool complete = false;
    };

    enum class JobType { Header, Payload };
    struct Job {
        UID uid;
        fs::path path;
        JobType type;
    };
    struct UploadPreparation {
        AssetRef asset;
        uint64_t bytes;
    };

    LoadGraph(AssetManager& manager, ThreadPool* pool, UID root, bool prepare_uploads)
        : manager(manager), pool(pool), root(std::move(root)), prepare_uploads(prepare_uploads),
          workers(pool ? pool->worker_count() : 1) {}

    Node* discover(const UID& uid) {
        if (uid.is_empty()) return nullptr;
        if (auto found = nodes.find(uid); found != nodes.end()) return &found->second;

        fs::path path;
        {
            std::scoped_lock lock(manager.asset_mutex_);
            auto found = manager.uid_to_path_.find(uid);
            if (found == manager.uid_to_path_.end() || found->second.empty()) return nullptr;
            path = found->second;
        }
        auto& node = nodes.try_emplace(uid).first->second;
        node.path = std::move(path);
        ready_headers.push_back(uid);
        return &node;
    }

    void finish_header(const UID& uid, const AssetDeps& dependencies) {
        std::scoped_lock lock(mutex);
        auto& node = nodes.at(uid);
        for (const auto& dependency : dependencies) {
            auto* child = discover(dependency);
            if (!child) continue;
            node.dependencies.push_back(dependency);
            if (!child->complete) {
                ++node.unresolved_dependencies;
                child->dependents.push_back(uid);
            }
        }
        if (node.unresolved_dependencies == 0) ready_payloads.push_back(uid);
        --running_headers;
        if (running_headers == 0 && ready_headers.empty()) {
            ProfileSession::instance().end_operation(dependency_scan);
            state_changed.notify_all();
        }
    }

    void finish_payload(const UID& uid, AssetRef asset) {
        std::scoped_lock lock(mutex);
        auto& node = nodes.at(uid);
        node.complete = true;
        if (prepare_uploads && uid != root && node.dependencies.empty()) {
            if (manager.is_ready_for_upload(asset)) {
                ready_uploads.push_back(asset);
                if (ready_uploads.size() == min_upload_batch) state_changed.notify_all();
            } else if (const auto* texture = dynamic_cast<const Texture*>(asset.get()); texture && !texture->is_initialized()) {
                if (const auto bytes = texture->upload_preparation_size()) deferred_uploads.push_back({asset, bytes});
            }
        }
        node.result.set_value(std::move(asset));
        --running_payloads;
        for (const auto& parent : node.dependents) {
            if (--nodes.at(parent).unresolved_dependencies == 0) ready_payloads.push_front(parent);
        }
        if (uid == root) {
            done.set_value();
            state_changed.notify_all();
        }
    }

    void execute(const Job& job) {
        if (job.type == JobType::Header) {
            if (const auto* entry = manager.find_packed_asset(job.uid)) {
                finish_header(job.uid, entry->dependencies);
            } else {
                finish_header(job.uid, manager.peek_asset_deps(job.path));
            }
        } else {
            std::optional<ProfileProbe> root_read;
            if (job.uid == root) root_read.emplace("AssetReadRootPayload", UINT64_MAX);
            finish_payload(job.uid, manager.read_load_payload(job.uid, job.path, prepare_uploads && job.uid != root));
        }
    }

    std::vector<Job> take_jobs() {
        std::scoped_lock lock(mutex);
        std::vector<Job> jobs;
        const size_t pending_headers = running_headers + ready_headers.size();
        const size_t initial_payload_slots = std::min<size_t>(3, workers > 1 ? workers - 1 : 1);
        // Reserve workers for outstanding headers and give their slots to payload readers as discovery drains.
        const size_t payload_limit = workers - std::min(pending_headers, workers - initial_payload_slots);
        const auto has_slot = [&] { return running_headers + running_payloads < workers; };
        while (has_slot() && running_payloads < payload_limit && !ready_payloads.empty()) {
            const auto uid = ready_payloads.front();
            ready_payloads.pop_front();
            ++running_payloads;
            jobs.push_back({uid, nodes.at(uid).path, JobType::Payload});
        }
        while (has_slot() && !ready_headers.empty()) {
            // Follow newly discovered edges before scanning more sibling headers so leaves can start reading sooner.
            const auto uid = ready_headers.back();
            ready_headers.pop_back();
            ++running_headers;
            jobs.push_back({uid, nodes.at(uid).path, JobType::Header});
        }
        if (!running_headers && !running_payloads && ready_headers.empty() && ready_payloads.empty() &&
            !nodes.at(root).complete) {
            ERR(LogAsset, "Circular dependency while loading asset {}", root.to_string());
            for (auto& [uid, node] : nodes) {
                if (node.complete) continue;
                node.complete = true;
                node.result.set_value(nullptr);
            }
            done.set_value();
            state_changed.notify_all();
        }
        return jobs;
    }

    void dispatch() {
        for (auto& job : take_jobs()) {
            pool->enqueue([graph = shared_from_this(), job = std::move(job)] {
                graph->execute(job);
                graph->dispatch();
            });
        }
    }

    void start() {
        dependency_scan = ProfileSession::instance().begin_operation("AssetResolveDependencies");
        dependency_scan.context = ProfileSession::context();
        if (pool) {
            dispatch();
        } else {
            // Calls from a pool worker drain their graph inline.
            for (auto jobs = take_jobs(); !jobs.empty(); jobs = take_jobs())
                for (const auto& job : jobs) execute(job);
        }
    }

    void stream_uploads() {
        if (!prepare_uploads) return;
        std::vector<AssetRef> batch;
        batch.reserve(max_upload_batch);
        while (true) {
            {
                std::unique_lock lock(mutex);
                if (!nodes.at(root).complete && ready_uploads.size() < min_upload_batch) {
                    ProfileProbe probe("AssetWaitReads", UINT64_MAX);
                    state_changed.wait(lock, [&] {
                        return nodes.at(root).complete || ready_uploads.size() >= min_upload_batch;
                    });
                }
                if (ready_uploads.empty()) break;
                while (!ready_uploads.empty() && batch.size() < max_upload_batch) {
                    batch.push_back(std::move(ready_uploads.front()));
                    ready_uploads.pop_front();
                }
            }
            manager.initialize_upload_batch(batch);
            batch.clear();
        }
        prepare_deferred_uploads(batch);
    }

    void prepare_deferred_uploads(std::vector<AssetRef>& batch) {
        if (deferred_uploads.empty()) return;
        ProfileProbe probe("AssetPrepareDeferredUploads", UINT64_MAX);
        std::ranges::sort(deferred_uploads, std::greater<>{}, &UploadPreparation::bytes);
        std::vector<std::future<void>> jobs;
        jobs.reserve(workers);
        for (size_t next = 0; next < deferred_uploads.size();) {
            uint64_t bytes = 0;
            while (next < deferred_uploads.size() && jobs.size() < workers) {
                const auto& upload = deferred_uploads[next];
                if (upload.bytes > Texture::prepared_upload_budget - bytes) break;
                bytes += upload.bytes;
                batch.push_back(upload.asset);
                jobs.push_back(pool->enqueue([asset = upload.asset] {
                    auto& texture = static_cast<Texture&>(*asset);
                    std::unique_lock lock(texture.init_mutex_, std::try_to_lock);
                    if (lock && !texture.is_initialized() && !texture.prepared_device_upload_)
                        texture.prepare_device_upload();
                }));
                ++next;
            }
            for (auto& job : jobs) job.wait();
            manager.initialize_upload_batch(batch);
            batch.clear();
            jobs.clear();
        }
    }

    std::vector<std::shared_future<AssetRef>> ordered_futures() {
        std::unique_lock lock(mutex);
        state_changed.wait(lock, [&] { return running_headers == 0 && ready_headers.empty(); });

        std::unordered_set<UID> seen;
        std::vector<std::shared_future<AssetRef>> ordered;
        ordered.reserve(nodes.size());
        const auto append = [&](auto&& visit, const UID& uid) -> void {
            if (!seen.insert(uid).second) return;
            const auto& node = nodes.at(uid);
            for (const auto& dependency : node.dependencies) visit(visit, dependency);
            ordered.push_back(node.future);
        };
        append(append, root);
        return ordered;
    }

    AssetManager& manager;
    ThreadPool* pool;
    const UID root;
    const bool prepare_uploads;
    const size_t workers;
    static constexpr size_t min_upload_batch = 8;
    static constexpr size_t max_upload_batch = 32;
    std::mutex mutex;
    std::condition_variable state_changed;
    std::unordered_map<UID, Node> nodes;
    std::vector<UID> ready_headers;
    std::deque<UID> ready_payloads;
    std::deque<AssetRef> ready_uploads;
    std::vector<UploadPreparation> deferred_uploads;
    size_t running_headers = 0, running_payloads = 0;
    ProfileSpan dependency_scan;
    std::promise<void> done;
};

AssetRef AssetManager::read_load_payload(const UID& uid, const fs::path& path, bool prepare_uploads) {
    std::shared_ptr<LoadTask> task;
    {
        std::scoped_lock lock(asset_mutex_);
        if (auto cached = assets_.find(uid); cached != assets_.end()) return cached->second;
        if (auto pending = pending_assets_.find(uid); pending != pending_assets_.end()) {
            task = pending->second;
        } else {
            task = std::make_shared<LoadTask>();
            task->disk_path = path;
            pending_assets_.emplace(uid, task);
        }
    }

    std::call_once(task->read_once, [&] {
        AssetRef loaded;
        if (const auto* entry = find_packed_asset(uid)) {
            ProfileProbe probe("AssetReadPackedPayload", UINT64_MAX);
            AssetPackBuffer buffer(game_pack_->payload(*entry));
            std::istream stream(&buffer);
            try {
                AssetFile file;
                read_archive(stream, game_pack_->is_json(*entry), file);
                if (file.uid == uid) loaded = std::move(file.asset);
            } catch (const std::exception& error) {
                ERR(LogAsset, "Packed asset read error {}: {}", task->disk_path.string(), error.what());
            }
        } else {
            loaded = load_from_disk(task->disk_path);
        }
        if (prepare_uploads && loaded && loaded->get_asset_type() == AssetType::Texture) {
            if (auto* texture = dynamic_cast<Texture*>(loaded.get())) texture->prepare_device_upload();
        }
        std::scoped_lock lock(asset_mutex_);
        if (auto cached = assets_.find(uid); cached != assets_.end()) {
            loaded = cached->second;
        } else if (loaded) {
            assets_.emplace(uid, loaded);
        }
        task->promise.set_value(std::move(loaded));
        pending_assets_.erase(uid);
    });
    return task->future.get();
}

std::vector<std::shared_future<AssetRef>> AssetManager::enqueue_load_task(UID uid) {
    auto graph = begin_load(uid, false);
    return graph ? graph->ordered_futures() : std::vector<std::shared_future<AssetRef>>{};
}

std::shared_ptr<AssetManager::LoadGraph> AssetManager::begin_load(UID uid, bool prepare_uploads) {
    auto* pool = EngineContext::get_thread_role() == EngineContext::ThreadRole::Worker
        ? nullptr : EngineContext::thread_pool();
    auto graph = std::make_shared<LoadGraph>(*this, pool, uid, prepare_uploads && pool && EngineContext::rhi());
    if (!graph->discover(uid)) return {};
    {
        std::scoped_lock lock(asset_mutex_);
        std::erase_if(active_loads_, [](const auto& load) {
            return load.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        active_loads_.push_back(graph->done.get_future().share());
    }
    graph->start();
    return graph;
}

AssetRef AssetManager::load_asset_blocking(UID uid) {
	PROFILE_SCOPE("AssetManager::load_asset_blocking");
	if (uid.is_empty()) {
		return nullptr;
	}

	AssetRef result;
	{
		std::scoped_lock lock(asset_mutex_);
		if (auto cached = assets_.find(uid); cached != assets_.end()) {
			result = cached->second;
		}
	}
	if (result) {
		if (!result->is_initialized()) {
			initialize_loaded_asset(result);
		}
		return result;
	}

    if (auto graph = begin_load(uid, true)) {
        graph->stream_uploads();
        const auto futures = graph->ordered_futures();
		AssetUploadBatch upload_batch(futures.size() > 1);
		for (const auto& future : futures) {
			const auto& asset = future.get();
			if (!asset) continue;
			if (asset->get_uid() == uid) result = asset;

			if (!asset->is_initialized()) initialize_loaded_asset(asset);
		}
	}
	if (result == nullptr) {
		ERR(LogAsset, "Failed to load asset UID: {}, See logs above.", uid.to_string());
	}
	return result;
}

bool AssetManager::is_ready_for_upload(const AssetRef& asset) {
    if (!asset || asset->is_initialized()) return false;
    if (asset->get_asset_type() == AssetType::Mesh) return true;
    const auto* texture = dynamic_cast<const Texture*>(asset.get());
    return texture && texture->prepared_device_upload_;
}

void AssetManager::initialize_upload_batch(const std::vector<AssetRef>& ready) {
    if (!std::ranges::any_of(ready, is_ready_for_upload)) return;

    ProfileProbe probe("AssetInitializeUploadBatch", UINT64_MAX);
    EngineContext::run_device_task([&] {
        AssetUploadBatch batch(true, false);
        for (const auto& asset : ready) {
            if (is_ready_for_upload(asset)) initialize_loaded_asset(asset, false);
        }
    });
}

void AssetManager::initialize_loaded_asset(const AssetRef &asset, bool wait_for_initialization) {
    ProfileProbe probe("AssetInitialize", UINT64_MAX);
	if (asset->is_initialized()) {
		return;
	}
	std::unique_lock lock(asset->init_mutex_, std::defer_lock);
	if (wait_for_initialization) lock.lock();
	else if (!lock.try_lock()) return;
	if (!asset->is_initialized()) {
		asset->on_load_asset();
		asset->mark_initialized();
	}
}

AssetRef AssetManager::get_asset_immediate(UID uid) {
	std::scoped_lock lock(asset_mutex_);
	if (auto it = assets_.find(uid); it != assets_.end() && it->second->is_initialized()) {
		return it->second;
	}
	return nullptr;
}

void AssetManager::unload_asset(UID uid) {
	std::scoped_lock lock(asset_mutex_);
	assets_.erase(uid);
}

size_t AssetManager::unload_unused() {
	std::scoped_lock lock(asset_mutex_);
	size_t count = 0;
	for (auto it = assets_.begin(); it != assets_.end(); ) {
		// use_count == 1 means only the cache holds a reference
		if (it->second.use_count() == 1) {
			it = assets_.erase(it);
			++count;
		} else {
			++it;
		}
	}
	return count;
}

void AssetManager::scan_directory(const fs::path &dir_path) {
	std::vector<fs::path> paths;
	for (auto &entry : fs::recursive_directory_iterator(dir_path)) {
		if (entry.is_regular_file()) {
			auto ext = entry.path().extension();
			if (ext == ".asset" || ext == ".binasset") {
				paths.push_back(entry.path());
			}
		}
	}

	auto *pool = EngineContext::get_thread_role() == EngineContext::ThreadRole::Worker
		? nullptr : EngineContext::thread_pool();
	std::vector<std::pair<UID, std::string>> results(paths.size());
	std::vector<std::future<void>> futures;

	for (size_t i = 0; i < paths.size(); ++i) {
		auto task = [this, &results, i, p = paths[i]]() {
			results[i] = { peek_uid_from_file(p), p.generic_string() };
		};
		if (pool) {
			futures.push_back(pool->enqueue(std::move(task)));
		} else {
			task();
		}
	}
	for (auto &f : futures) {
		f.wait();
	}

	for (const auto &[uid, path_str] : results) {
		if (!uid.is_empty()) {
			register_path(uid, path_str);
		}
	}
}

void AssetManager::register_path_internal(UID uid, const std::string &path) {
	if (auto it = uid_to_path_.find(uid); it != uid_to_path_.end()) {
		path_to_uid_.erase(it->second);
	}
	uid_to_path_[uid] = path;
	path_to_uid_[path] = uid;
}

void AssetManager::register_path(UID uid, const std::string &path) {
	std::scoped_lock lock(asset_mutex_);
	register_path_internal(uid, path);
}

void AssetManager::register_asset(AssetRef asset, const std::string &path) {
	if (!asset) {
		return;
	}
	std::scoped_lock lock(asset_mutex_);
	register_path_internal(asset->get_uid(), path);
	asset->mark_initialized();
	assets_[asset->get_uid()] = asset;
}

void AssetManager::collect_save_dependencies_recursive(AssetRef asset, std::vector<AssetRef> &sorted_assets, std::unordered_set<UID> &visited,
		std::unordered_set<UID> &visiting) {
	if (!asset) {
		return;
	}
	UID uid = asset->get_uid();
	if (uid.is_empty()) {
		// Auto-generate UID for dependencies without one
		asset->set_uid(UID::generate());
		uid = asset->get_uid();
		INFO(LogAsset, "Auto-generated UID {} for {} dependency", uid.to_string(), asset->get_asset_type_name());
	}
	if (visited.count(uid)) {
		return;
	}

    if (visiting.count(uid)) {
        ERR(LogAsset, "Circular dependency detected involving asset: {}", uid.to_string());
        return; 
    }

    visiting.insert(uid);
	
	asset->traverse_deps([&](AssetRef dep_asset) {
			if (dep_asset) {
				// INFO(LogAsset, "Asset {} depends on {}", uid.to_string(), dep_asset->get_uid().to_string());
			}
			collect_save_dependencies_recursive(dep_asset, sorted_assets, visited, visiting);
	});

    visiting.erase(uid);
    visited.insert(uid);
	sorted_assets.push_back(asset);
}

static std::string type_to_ext(AssetType type) {
    switch (type) {
        case AssetType::Model:
        case AssetType::Scene:
        case AssetType::Prefab:
            return ".asset";
        default:
            return ".binasset";
    }
}

void AssetManager::save_asset(AssetRef asset, const std::string &virtual_path) {
	PROFILE_SCOPE("AssetManager::save_asset");
	if (!asset) {
		return;
	}

	// Auto-generate UID if the asset doesn't have one
	if (asset->get_uid().is_empty()) {
		asset->set_uid(UID::generate());
	}

	// 1. Resolve Target Path
	fs::path v_path(virtual_path);
	auto physical_path_opt = get_physical_path(v_path.generic_string());
	if (!physical_path_opt) {
		ERR(LogAsset, "Invalid virtual path for saving: {}", virtual_path);
		return;
	}
	fs::path root_phys_path = *physical_path_opt;

	// Register root asset immediately to ensure dependencies can resolve it if needed
	register_asset(asset, root_phys_path.generic_string());

	// 2. Collect Dependencies (Snapshot)
	std::vector<AssetRef> sorted_assets;
	std::unordered_set<UID> visited_uids;
    std::unordered_set<UID> visiting_uids;
	collect_save_dependencies_recursive(asset, sorted_assets, visited_uids, visiting_uids);

	INFO(LogAsset, "Saving asset {} ({}) to {} with {} dependencies.", 
         asset->get_uid().to_string(), 
         asset->get_asset_type_name(),
         virtual_path,
         sorted_assets.size() - 1);

	// 3. Save dependencies, then the root asset.
	for (auto &asset_to_save : sorted_assets) {
		fs::path save_path;
		bool is_new = false;

		if (asset_to_save == asset) {
			save_path = root_phys_path;
			INFO(LogAsset, "Root asset {} save_path: {}, is_dirty: {}", 
			     asset_to_save->get_uid().to_string(), save_path.string(), asset_to_save->is_dirty());
		} else {
			// Look up existing path for dependencies
			std::scoped_lock lock(asset_mutex_);
			auto it = uid_to_path_.find(asset_to_save->get_uid());
			if (it != uid_to_path_.end()) {
				save_path = it->second;
			} else {
				// New asset dependency
				is_new = true;
				// Generate path relative to root asset's directory
				fs::path parent_dir = root_phys_path.parent_path();
				std::string ext = type_to_ext(asset_to_save->get_asset_type());
				save_path = parent_dir / (asset_to_save->get_uid().to_string() + ext);
				INFO(LogAsset, "Auto-generating path for new dependency {}: {}", asset_to_save->get_uid().to_string(), save_path.string());
			}
		}

		// Check if save is needed
		if (!is_new && !asset_to_save->is_dirty()) {
			INFO(LogAsset, "Skipping save for {} ({}): is_new={}, is_dirty={}", 
			     asset_to_save->get_uid().to_string(), 
			     asset_to_save->get_asset_type_name(),
			     is_new, 
			     asset_to_save->is_dirty());
			continue;
		}
		INFO(LogAsset, "Will save {} ({}) to {}", 
		     asset_to_save->get_uid().to_string(), 
		     asset_to_save->get_asset_type_name(),
		     save_path.string());

		// Call on_save_asset to sync internal state before saving
		asset_to_save->on_save_asset();

		perform_save_to_disk(asset_to_save, save_path);
		asset_to_save->clear_dirty();
	}
}

std::optional<fs::path> AssetManager::get_physical_path(std::string_view virtual_path) {
	// This function now assumes virtual_path is a generic string
	if (is_virtual_path(virtual_path)) {
		if (virtual_path.starts_with(virtual_game_path_.generic_string())) {
			fs::path p(virtual_path);
			return game_path_ / fs::relative(p, virtual_game_path_);
		}
		if (virtual_path.starts_with(virtual_engine_path_.generic_string())) {
			fs::path p(virtual_path);
			return engine_path_ / fs::relative(p, virtual_engine_path_);
		}
	}
	return std::nullopt;
}

UID AssetManager::get_uid_by_path(const std::string &path_str) {
	auto generic_path = fs::path(path_str).generic_string();
	{
		std::scoped_lock lock(asset_mutex_);
		if (auto it = path_to_uid_.find(generic_path); it != path_to_uid_.end()) {
			return it->second;
		}
	}
	// Try resolve physical
	if (auto phys = get_physical_path(generic_path)) {
		std::string phys_str = phys->generic_string();
		{
			std::scoped_lock lock(asset_mutex_);
			if (auto it = path_to_uid_.find(phys_str); it != path_to_uid_.end()) {
				// Register the virtual path if it was used but not yet mapped
				if (!path_to_uid_.contains(generic_path)) {
					path_to_uid_[generic_path] = it->second;
				}
				return it->second;
			}
		}
	}
	return UID::empty();
}

bool AssetManager::is_virtual_path(std::string_view path) const {
	return path.starts_with(virtual_engine_path_.generic_string()) || path.starts_with(virtual_game_path_.generic_string());
}

std::optional<fs::path> AssetManager::get_virtual_path(const fs::path &real_path) {
	auto try_map = [&](const fs::path &base, const fs::path &v_base) -> std::optional<fs::path> {
		auto rel = fs::relative(real_path, base);
		if (!rel.empty() && rel.generic_string().find("..") == std::string::npos) {
			return v_base / rel;
		}
		return std::nullopt;
	};

	if (auto p = try_map(engine_path_, virtual_engine_path_)) {
		return p;
	}
	if (auto p = try_map(game_path_, virtual_game_path_)) {
		return p;
	}
	return std::nullopt;
}
