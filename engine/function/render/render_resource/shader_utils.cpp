#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/core/log/Log.h"
#include "engine/core/utils/path_utils.h"

#include <fstream>

DEFINE_LOG_TAG(LogShaderUtils, "ShaderUtils");

namespace render {

std::vector<uint8_t> ShaderUtils::load_builtin_shader(std::string_view name, std::string_view entry) {
    const auto filename = std::string(name) + "." + std::string(entry) + ".cso";
    const auto shader_path = utils::get_executable_directory() / "shaders" / filename;
    std::ifstream file(shader_path, std::ios::binary | std::ios::ate);
    if (file) {
        const auto size = file.tellg();
        if (size > 0) {
            std::vector<uint8_t> code(static_cast<size_t>(size));
            file.seekg(0);
            if (file.read(reinterpret_cast<char*>(code.data()), code.size())) return code;
        }
    }
    ERR(LogShaderUtils, "Cannot read built-in shader '{}'. Build the shaders target with xmake.", shader_path.string());
    return {};
}

} // namespace render
