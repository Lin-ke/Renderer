#pragma once

#include <memory>

class EngineContext;
class RemoteInspector;

std::unique_ptr<RemoteInspector> create_runtime_inspector(EngineContext& engine);
