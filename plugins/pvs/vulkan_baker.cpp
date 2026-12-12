#include "plugins/pvs/pvs_plugin.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using pvs_plugin::BakeRequest;

struct Buffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

struct Baker {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    uint32_t family = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool commands = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::array<Buffer, 4> buffers;
    char* message;
    uint32_t message_size;

    ~Baker() {
        if (device) {
            vkDeviceWaitIdle(device);
            vkDestroyFence(device, fence, nullptr);
            vkDestroyCommandPool(device, commands, nullptr);
            vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyPipelineLayout(device, layout, nullptr);
            vkDestroyShaderModule(device, shader, nullptr);
            vkDestroyDescriptorPool(device, descriptors, nullptr);
            vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
            for (const auto& buffer : buffers) {
                vkDestroyBuffer(device, buffer.handle, nullptr);
                vkFreeMemory(device, buffer.memory, nullptr);
            }
            vkDestroyDevice(device, nullptr);
        }
        vkDestroyInstance(instance, nullptr);
    }

    bool fail(const char* operation, VkResult result = VK_ERROR_INITIALIZATION_FAILED) const {
        std::snprintf(message, message_size, "%s (%d)", operation, int(result));
        return false;
    }

    bool check(VkResult result, const char* operation) const {
        return result == VK_SUCCESS || fail(operation, result);
    }

    bool init_device() {
        VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        if (!check(vkCreateInstance(&instance_info, nullptr, &instance), "vkCreateInstance")) return false;
        uint32_t count = 0;
        if (!check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "vkEnumeratePhysicalDevices") || !count)
            return fail("No Vulkan physical device");
        std::vector<VkPhysicalDevice> devices(count);
        if (!check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "vkEnumeratePhysicalDevices")) return false;
        int best = 0;
        for (const auto candidate : devices) {
            VkPhysicalDeviceProperties info{};
            vkGetPhysicalDeviceProperties(candidate, &info);
            const int rank = info.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                info.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (rank <= best) continue;
            uint32_t family_count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, nullptr);
            std::vector<VkQueueFamilyProperties> families(family_count);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, families.data());
            for (uint32_t i = 0; i < family_count; ++i) {
                if (!(families[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
                family = i;
                physical = candidate;
                properties = info;
                best = rank;
                break;
            }
        }
        if (!physical) return fail("No Vulkan compute queue");
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        device_info.queueCreateInfoCount = 1;
        device_info.pQueueCreateInfos = &queue_info;
        if (!check(vkCreateDevice(physical, &device_info, nullptr, &device), "vkCreateDevice")) return false;
        vkGetDeviceQueue(device, family, 0, &queue);
        return true;
    }

    bool create_buffer(Buffer& buffer, VkDeviceSize size, const void* data) const {
        if (size > properties.limits.maxStorageBufferRange) return fail("PVS buffer exceeds Vulkan storage range");
        buffer.size = size;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (!check(vkCreateBuffer(device, &info, nullptr, &buffer.handle), "vkCreateBuffer")) return false;
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, buffer.handle, &requirements);
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        for (; type < memory.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1u << type)) &&
                (memory.memoryTypes[type].propertyFlags & flags) == flags) break;
        }
        if (type == memory.memoryTypeCount) return fail("No host-coherent Vulkan storage memory");
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = requirements.size;
        alloc.memoryTypeIndex = type;
        if (!check(vkAllocateMemory(device, &alloc, nullptr, &buffer.memory), "vkAllocateMemory") ||
            !check(vkBindBufferMemory(device, buffer.handle, buffer.memory, 0), "vkBindBufferMemory")) return false;
        if (data) {
            void* mapped = nullptr;
            if (!check(vkMapMemory(device, buffer.memory, 0, size, 0, &mapped), "vkMapMemory (input)")) return false;
            std::memcpy(mapped, data, size_t(size));
            vkUnmapMemory(device, buffer.memory);
        }
        return true;
    }

    bool init_pipeline(const BakeRequest& request) {
        std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
        for (uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set_info.bindingCount = uint32_t(bindings.size());
        set_info.pBindings = bindings.data();
        if (!check(vkCreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout), "vkCreateDescriptorSetLayout")) return false;
        const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uint32_t(bindings.size())};
        VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool_info.maxSets = 1;
        pool_info.poolSizeCount = 1;
        pool_info.pPoolSizes = &pool_size;
        if (!check(vkCreateDescriptorPool(device, &pool_info, nullptr, &descriptors), "vkCreateDescriptorPool")) return false;
        VkDescriptorSetAllocateInfo set_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        set_alloc.descriptorPool = descriptors;
        set_alloc.descriptorSetCount = 1;
        set_alloc.pSetLayouts = &set_layout;
        if (!check(vkAllocateDescriptorSets(device, &set_alloc, &set), "vkAllocateDescriptorSets")) return false;
        const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(uint32_t)};
        VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout_info.setLayoutCount = 1;
        layout_info.pSetLayouts = &set_layout;
        layout_info.pushConstantRangeCount = 1;
        layout_info.pPushConstantRanges = &constants;
        if (!check(vkCreatePipelineLayout(device, &layout_info, nullptr, &layout), "vkCreatePipelineLayout")) return false;
        VkShaderModuleCreateInfo shader_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shader_info.codeSize = size_t(request.spirv_words) * sizeof(uint32_t);
        shader_info.pCode = request.spirv;
        if (!check(vkCreateShaderModule(device, &shader_info, nullptr, &shader), "vkCreateShaderModule")) return false;
        VkComputePipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_COMPUTE_BIT, shader, "main", nullptr};
        pipeline_info.layout = layout;
        if (!check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline),
                "vkCreateComputePipelines")) return false;
        VkCommandPoolCreateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        command_info.queueFamilyIndex = family;
        command_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        if (!check(vkCreateCommandPool(device, &command_info, nullptr, &commands), "vkCreateCommandPool")) return false;
        VkCommandBufferAllocateInfo command_alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        command_alloc.commandPool = commands;
        command_alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        command_alloc.commandBufferCount = 1;
        const VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        return check(vkAllocateCommandBuffers(device, &command_alloc, &command), "vkAllocateCommandBuffers") &&
            check(vkCreateFence(device, &fence_info, nullptr, &fence), "vkCreateFence");
    }

    bool bake(const BakeRequest& request) {
        if (!init_device() || !init_pipeline(request)) return false;
        const uint32_t words = (request.target_count - 1) / 32 + 1;
        if (words > properties.limits.maxComputeWorkGroupCount[0]) return fail("Too many PVS targets");
        const auto output_size = VkDeviceSize(words) * request.cell_count * sizeof(uint32_t);
        const pvs_plugin::Polygon empty{};
        if (!create_buffer(buffers[0], VkDeviceSize(request.cell_count) * sizeof(pvs_plugin::Bounds), request.cells) ||
            !create_buffer(buffers[1], VkDeviceSize(request.target_count) * sizeof(pvs_plugin::Bounds), request.targets) ||
            !create_buffer(buffers[2], VkDeviceSize(std::max(1u, request.polygon_count)) * sizeof(pvs_plugin::Polygon),
                request.polygon_count ? request.polygons : &empty) ||
            !create_buffer(buffers[3], output_size, nullptr)) return false;
        std::array<VkDescriptorBufferInfo, 4> info{};
        std::array<VkWriteDescriptorSet, 4> writes{};
        for (uint32_t i = 0; i < writes.size(); ++i) {
            info[i] = {buffers[i].handle, 0, buffers[i].size};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &info[i], nullptr};
        }
        vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);

        constexpr uint32_t batch_cells = 32;
        for (uint32_t start = 0; start < request.cell_count;) {
            const uint32_t count = std::min(batch_cells, request.cell_count - start);
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (!check(vkBeginCommandBuffer(command, &begin), "vkBeginCommandBuffer")) return false;
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
            const std::array constants{request.target_count, request.polygon_count, words, start};
            vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants.data());
            vkCmdDispatch(command, words, count, 1);
            const VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                buffers[3].handle, VkDeviceSize(start) * words * sizeof(uint32_t), VkDeviceSize(count) * words * sizeof(uint32_t)};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                0, nullptr, 1, &barrier, 0, nullptr);
            if (!check(vkEndCommandBuffer(command), "vkEndCommandBuffer")) return false;
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            if (!check(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit") ||
                !check(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences") ||
                !check(vkResetFences(device, 1, &fence), "vkResetFences")) return false;
            start += count;
        }
        void* mapped = nullptr;
        if (!check(vkMapMemory(device, buffers[3].memory, 0, output_size, 0, &mapped), "vkMapMemory (result)")) return false;
        std::memcpy(request.hidden_words, mapped, size_t(output_size));
        vkUnmapMemory(device, buffers[3].memory);
        std::snprintf(message, message_size, "%s", properties.deviceName);
        return true;
    }
};

} // namespace

extern "C" __declspec(dllexport) bool bake_pvs_v1(const BakeRequest* request, char* message, uint32_t message_size) {
    if (!message || !message_size) return false;
    Baker baker{.message = message, .message_size = message_size};
    if (!request || request->version != pvs_plugin::abi_version || !request->spirv || !request->spirv_words ||
        !request->cells || !request->cell_count || !request->targets || !request->target_count ||
        (request->polygon_count && !request->polygons) || !request->hidden_words) return baker.fail("Invalid PVS bake request");
    return baker.bake(*request);
}
