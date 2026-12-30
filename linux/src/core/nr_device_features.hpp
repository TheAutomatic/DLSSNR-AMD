#pragma once
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "nr_device_chain_sizes.hpp"
#include "nr_gpu_arch_ids.hpp"

namespace nr {
// Own only the additions and the prefix that needs editing. The remainder, including
// structures introduced after our headers, belongs to the caller until vkCreateDevice returns.
class Int4Device {
    using Binary = VkPhysicalDevicePipelineBinaryFeaturesKHR;
    using Maintenance = VkPhysicalDeviceMaintenance5FeaturesKHR;
    using Core14 = VkPhysicalDeviceVulkan14Features;
    using Node = std::unique_ptr<void, decltype(&std::free)>;
    static constexpr auto binary_type = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR;
    static constexpr auto maintenance_type = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR;
    static constexpr auto core14_type = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
    Binary binary{binary_type, nullptr, VK_TRUE};
    Maintenance maintenance{maintenance_type, nullptr, VK_TRUE};
    std::vector<Node> copies;
    std::vector<const char*> names;

    // Read only the common header until the type is known. Use byte copies for
    // differently typed nodes even when the compiler inlines the entire walk.
    static VkBaseInStructure header(const void* p) {
        VkBaseInStructure h;
        std::memcpy(&h, p, sizeof h);
        return h;
    }
    static size_t field(VkStructureType t) {
        switch (t) {
        case binary_type: return offsetof(Binary, pipelineBinaries);
        case maintenance_type: return offsetof(Maintenance, maintenance5);
        case core14_type: return offsetof(Core14, maintenance5);
        default: return 0;
        }
    }
    void copy_through(const void* last) {
        unsigned char* prev = nullptr;
        for (auto p = info.pNext; p; ) {
            const auto h = header(p);
            const size_t size = nr_device_chain_size(h.sType);
            if (!size) throw std::runtime_error("unknown device pNext sType " + std::to_string(h.sType));
            Node node(std::malloc(size), std::free);
            if (!node) throw std::bad_alloc();
            auto* bytes = static_cast<unsigned char*>(node.get());
            copies.push_back(std::move(node));
            std::memcpy(bytes, p, size);
            if (const size_t offset = field(h.sType)) {
                const VkBool32 enabled = VK_TRUE;
                std::memcpy(bytes + offset, &enabled, sizeof enabled);
            }
            if (prev) {
                const void* link = bytes;
                std::memcpy(prev + offsetof(VkBaseInStructure, pNext), &link, sizeof link);
            } else info.pNext = bytes;
            if (p == last) break;   // keep the original successor
            prev = bytes;
            p = h.pNext;
        }
    }
    void enable_features() {
        bool have_binary = false, have_maintenance = false;
        const void* last = nullptr;
        auto slow = info.pNext;
        bool advance = false;
        for (auto p = info.pNext; p; ) {
            const auto h = header(p);
            have_binary |= h.sType == binary_type;
            have_maintenance |= h.sType == maintenance_type || h.sType == core14_type;
            if (const size_t offset = field(h.sType)) {
                VkBool32 enabled;
                std::memcpy(&enabled, static_cast<const unsigned char*>(p) + offset, sizeof enabled);
                if (!enabled) last = p;
            }
            p = h.pNext;
            if (advance) slow = header(slow).pNext;
            advance = !advance;
            if (p && p == slow) throw std::runtime_error("cyclic device pNext");
        }
        if (last) copy_through(last);
        // pNext on feature structs is void* even on the read-only device input chain.
        if (!have_maintenance) {
            maintenance.pNext = const_cast<void*>(info.pNext);
            info.pNext = &maintenance;
        }
        if (!have_binary) {
            binary.pNext = const_cast<void*>(info.pNext);
            info.pNext = &binary;
        }
    }
    void add_extension(const char* name) {
        for (const char* n : names) if (!std::strcmp(n, name)) return;
        names.push_back(name);
    }
public:
    VkDeviceCreateInfo info;
    Int4Device(const Int4Device&) = delete;
    Int4Device& operator=(const Int4Device&) = delete;
    Int4Device(VkPhysicalDevice phys, const VkDeviceCreateInfo& ci,
               PFN_vkEnumerateDeviceExtensionProperties enumerate, PFN_vkGetPhysicalDeviceFeatures2 query) : info(ci) {
        if (!enumerate || !query) throw std::runtime_error("Vulkan device feature queries unavailable");
        uint32_t count = 0;
        auto check = [](VkResult r) {
            if (r != VK_SUCCESS) throw std::runtime_error("vkEnumerateDeviceExtensionProperties returned " + std::to_string(r));
        };
        check(enumerate(phys, nullptr, &count, nullptr));
        std::vector<VkExtensionProperties> have(count);
        if (count) check(enumerate(phys, nullptr, &count, have.data()));
        for (const auto name : {VK_KHR_PIPELINE_BINARY_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME}) {
            bool offered = false;
            for (uint32_t i = 0; i < count; ++i) offered |= !std::strcmp(have[i].extensionName, name);
            if (!offered) throw std::runtime_error(std::string(name) + " was not listed by Vulkan");
        }
        Maintenance m5{maintenance_type};
        Binary pb{binary_type, &m5};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &pb};
        query(phys, &f2);
        if (!pb.pipelineBinaries) throw std::runtime_error("Vulkan reported pipelineBinaries = 0");
        if (!m5.maintenance5) throw std::runtime_error("Vulkan reported maintenance5 = 0");
        enable_features();
        for (uint32_t i = 0; i < ci.enabledExtensionCount; ++i) names.push_back(ci.ppEnabledExtensionNames[i]);
        add_extension(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
        add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        if (names.size() != ci.enabledExtensionCount) {
            info.enabledExtensionCount = uint32_t(names.size());
            info.ppEnabledExtensionNames = names.data();
        }
    }
};
} // namespace nr
