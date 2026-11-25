# Asset System

## Core Mechanism

Assets use **UID-based references** with a **two-phase loading** process, designed for efficient caching, persistent identity, and dependency resolution.

```text
Phase 1: Deserialize          Phase 2: Resolve
┌───────────────┐          ┌───────────────┐
│ JSON (Disk):    │          │ AssetManager    │
│   mesh_deps_    ├─── UID──►│   UID->Ptr lookup │
│   = null        │          │ cereal        │  Load if needed │
│   mesh_deps_uid │          │                 │
│   = ["f150..."] │          │ Result:         │
└───────────────┘          │   mesh_deps_    │
                              │   = [Ptr1,Ptr2] │
                              └───────────────┘
```

**Key insight:** Serialization stores UIDs (`"91727551-..."`), not pointers. Pointers are resolved at load time via `load_asset_deps()`.

## Asset Lifecycle & State

Assets inherit from `Asset` which manages basic states:
- `initialized_`: Indicates if the asset is fully loaded and ready.
- `dirty_`: Indicates if the asset has been modified and needs saving. Default is `true` for newly created assets.

When an asset is loaded via `AssetManager`, its `on_load_asset()` method is called:    
```cpp
void on_load_asset() {
    load_asset_deps(); // 1. Resolves UIDs to actual Asset pointers
    on_load();         // 2. Custom initialization logic (override this!)
    clear_dirty();     // 3. Mark as clean since it matches disk state
}
```

When saved:
```cpp
void on_save_asset() {
    save_asset_deps(); // 1. Collects UIDs from Asset pointers
    on_save();         // 2. Custom save logic
}
```

## ASSET_DEPS Macro

Use `ASSET_DEPS` to automatically handle dependency properties in your `Asset` subclasses:

```cpp
class Material : public Asset {
    ASSET_DEPS(
        (TextureRef, texture_diffuse),              // 单一依赖 (Single reference)
        (TextureRef, texture_normal),
        (std::vector<TextureRef>, texture_2d)       // 数组依赖 (Array of references)
    )

    // 宏自动生成 (Auto-generates):
    // - traverse_deps()：遍历所有依赖 (Dependency walking)
    // - load_asset_deps()：从UID加载指针 (Converts loaded UIDs to strong pointers)
    // - save_asset_deps()：同步指针到UID (Converts strong pointers back to UIDs for saving)
    // - serialize_deps()：序列化UID列表 (JSON serialization logic for cereal)
};
```

**Auto-generates:**
- Properties (e.g., `TextureRef texture_diffuse` and `UID texture_diffuse_uid`)
- `load_asset_deps()` - Converts loaded UIDs to strong pointers
- `save_asset_deps()` - Converts strong pointers back to UIDs for saving
- `serialize_deps(ar)` - JSON serialization logic for cereal
- `traverse_deps(cb)` - Dependency walking

## Critical: Override `on_load()` instead of `on_load_asset()`

To avoid breaking the dependency resolution chain, you should generally override `on_load()` rather than `on_load_asset()`.

**❌ WRONG - Overriding `on_load_asset()` and missing `load_asset_deps()`:**
```cpp
void Model::on_load_asset() override {
    // mesh_deps_ is EMPTY here!
    sync_deps_to_slots();  // Fails: Rebuilds from empty
    on_load();
}
```

**✅ CORRECT - Overriding `on_load()`:**
```cpp
void Model::on_load() override {
    // Dependencies are already loaded by the base on_load_asset()!
    sync_deps_to_slots();
}
```

## Virtual Paths & Path Resolution

Virtual paths (`/Game/...`, `/Engine/...`) abstract physical locations. The mapping is built at runtime by `EngineContext::asset()->init(game_path)` which scans asset directories.     

An optional game asset pack supplies the `/Game` path index and payloads from a single read-only file. The cooker walks the dependencies of a root asset, preserves the native paths and UIDs, and writes records in dependency order. It removes indentation from JSON while preserving value text and writes binary Mesh vertex arrays as contiguous numeric data. The loaders still accept older Mesh archives with compact text vectors. Mounted packs keep the normal dependency scheduling and asset initialization.

```text
/Game/models/hero.asset ──────┐
                              ├──► AssetManager scans ──► UID -> Path map  
/Engine/shaders/pbr.hlsl ─────┘
```

### Loading Assets

**Notice:** All loading and saving operations should be accessed via `EngineContext::asset()`.

```cpp
// Option 1: Load by virtual path (Preferred for user-facing code)
auto scene = EngineContext::asset()->load_asset<Scene>("/Game/scene.asset");

// Option 2: Look up UID, then load
UID uid = EngineContext::asset()->get_uid_by_path("/Game/scene.asset");
auto scene = EngineContext::asset()->load_asset<Scene>(uid);

// Option 3: Async Load (Returns futures)
auto load_tasks = EngineContext::asset()->enqueue_load_task(uid);
```
The thread pool discovers dependencies and reads payloads concurrently. A payload becomes ready when its header is read and its dependencies have finished reading. Each load starts with up to three payload slots during discovery. Workers become available to read more payloads as the outstanding header queue shrinks. JSON metadata scans stop after `uid` for path discovery and after `deps` for dependency discovery. Edited JSON with a different field order uses the full archive reader. Initialization follows the declared dependency order. A load originating on a pool worker reads inline so a worker can complete a load without waiting for another worker. `load_asset` blocks until dependency resolution and `on_load()` finish. `enqueue_load_task` can prefetch deserialized assets before a later `load_asset` call.

During a blocking dependency load, workers can decode BC textures and embedded HDR images while reading assets. Up to 64 MiB of decoded data can be held by the preparation queue. Textures that initially had to wait for this budget get another parallel preparation pass once the streaming uploads finish. Ready meshes, predecoded textures and baked cubemaps without dependencies are queued for batched Device initialization. This can overlap header discovery and reads on unrelated branches. Other assets initialize in dependency order. Texture and mesh uploads within the same load share an immediate command list. DX12 submits a batch after 30 uploads or after recording at least 64 MiB of native staging data. `load_asset` queues the remaining batch before returning. It waits for a submission slot when all slots are still in use.

### Generating UIDs for Source Assets

When importing a *new* source file (FBX, PNG) rather than loading an existing `.asset` file, use `UID::from_hash()` to ensure deterministic UUIDs:

```cpp
std::string source_path = "/Engine/models/hero.fbx";
UID model_uid = UID::from_hash(source_path); // Deterministic!

auto model = std::make_shared<Model>();
model->set_uid(model_uid);
EngineContext::asset()->save_asset(model, source_path + ".asset");
```

## Non-Asset Components

Entities and Components hold asset references but aren't `Asset` subclasses themselves.

```cpp
class MeshRendererComponent : public Component {
    ASSET_DEPS((ModelRef, model_))

    void on_init() {
        // Safe to use model_ here, because entity ensures load_asset_deps() is called first
        model_->get_submesh_count();
    }
};
```

**Critical Ordering in Scene:**
```cpp
scene->load_asset_deps();     // 1. Resolve all UIDs to pointers
init_scene_components(scene); // 2. Call on_init() across entities
```

## API Summary

```cpp
// AssetManager via EngineContext
auto* asset_mgr = EngineContext::asset();

asset_mgr->init("/path/to/project");
asset_mgr->load_asset<T>(uid);
asset_mgr->load_asset<T>("/Game/path.asset");
asset_mgr->enqueue_load_task(uid);
asset_mgr->save_asset(asset, "/Game/path.asset");
asset_mgr->get_physical_path("/Game/...");

// Asset state
asset->is_dirty();
asset->mark_dirty();
asset->is_initialized();
```

## Compact math loading

Legacy binary math-vector arrays load through a buffered reader and `from_chars` numeric conversion. New binary Mesh files mark their raw vertex layout before the first array. JSON continues to use compact text vectors.

The asset pack cooker writes static Mesh cluster data in the same binary mesh record. When LOD simplification produces a hierarchy, the record adds a versioned section with cluster tables and selection errors. The base cluster table and all cooked levels reference the same position array. Older records continue to load their original geometry.

The Sun Temple loading optimization, compatibility checks and measured results are recorded in [load_optimization](../doc/optimization/load_optimization/README.md).
