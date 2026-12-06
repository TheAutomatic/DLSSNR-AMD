// Capture program for build_aco_records.py: creates each network SPIR-V's compute pipeline on RADV and nothing else
// (no memory, no submission; under the amdgpu noop drm-shim no GPU is needed). Run with LD_PRELOAD of
// outer_aco/capture_dump.so and CAPTURE_DUMP=<dir>, which keeps every pipeline's RADV binary.
// The device is made like windows/src/core/nrvk.hpp's (cooperative matrix, float8 where the device has it, 16/8-bit
// storage, f16, int8, memory model, subgroup size control, sync2, BDA, explicit-layout LDS), and each pipeline layout
// comes from the module itself: set 0's bindings as declared and a push range of exactly the module's push block (the
// host's push structs match the blocks), so RADV compiles what the host makes it compile. Subgroup size 32.
//   network_aco_capture a.spv [b.spv ...]   prints "<file> OK <ms>" or "<file> FAILED <VkResult>" per file
// Build: g++ -std=c++17 -O2 -I<Vulkan-Headers>/include network_aco_capture.cpp -o network_aco_capture -l:libvulkan.so.1
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) throw std::runtime_error(std::string(#x) + " = " + std::to_string(int(r_))); } while (0)

static std::vector<uint32_t> slurp(const char* p) {
    std::ifstream f(p, std::ios::binary);
    std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> w(b.size() / 4); std::memcpy(w.data(), b.data(), w.size() * 4); return w;
}

// set-0 bindings -> descriptor type
static std::map<uint32_t, VkDescriptorType> reflect(const std::vector<uint32_t>& w) {
    std::map<uint32_t, uint32_t> binding, set; std::map<uint32_t, std::pair<uint32_t, uint32_t>> ptr;   // id -> (storage, type)
    std::map<uint32_t, uint32_t> op, image_sampled, array_elem; std::map<uint32_t, bool> buffer_block;
    std::vector<std::pair<uint32_t, uint32_t>> vars;   // (ptr type, id)
    for (size_t i = 5; i < w.size();) {
        const uint32_t n = w[i] >> 16, o = w[i] & 0xffff; const uint32_t* a = &w[i + 1];
        if (n == 0) break;
        if (o == 71 && a[1] == 33) binding[a[0]] = a[2];
        else if (o == 71 && a[1] == 34) set[a[0]] = a[2];
        else if (o == 71 && a[1] == 3) buffer_block[a[0]] = true;
        else if (o == 32) ptr[a[0]] = {a[1], a[2]};
        else if (o == 25) { op[a[0]] = o; image_sampled[a[0]] = a[6]; }
        else if (o == 27 || o == 26 || o == 30) op[a[0]] = o;
        else if (o == 28 || o == 29) { op[a[0]] = o; array_elem[a[0]] = a[1]; }
        else if (o == 59) vars.push_back({a[0], a[1]});
        i += n;
    }
    std::map<uint32_t, VkDescriptorType> r;
    for (auto [pt, id] : vars) {
        if (!binding.count(id) || set[id] != 0) continue;
        auto [sc, t] = ptr[pt];
        while (op[t] == 28 || op[t] == 29) t = array_elem[t];
        VkDescriptorType d = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (sc == 12) d = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (sc == 2) d = buffer_block[t] ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else if (op[t] == 27) d = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == 25) d = image_sampled[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == 26) d = VK_DESCRIPTOR_TYPE_SAMPLER;
        r[binding[id]] = d;
    }
    return r;
}

// The push-constant block's size: max over members of offset + size (Offset / ArrayStride decorations).
static uint32_t push_size(const std::vector<uint32_t>& w) {
    std::map<uint32_t, std::vector<uint32_t>> st;          // struct id -> member type ids
    std::map<uint32_t, std::map<uint32_t, uint32_t>> moff; // struct id -> member -> offset
    std::map<uint32_t, uint32_t> scalar, stride, constant; // type id -> bytes; array id -> stride; constant id -> value
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> vec, arr, ptr; // vector (comp, n), array (elem, length id), pointer (sc, type)
    std::vector<std::pair<uint32_t, uint32_t>> vars;
    for (size_t i = 5; i < w.size();) {
        const uint32_t n = w[i] >> 16, o = w[i] & 0xffff; const uint32_t* a = &w[i + 1];
        if (n == 0) break;
        if (o == 21 || o == 22) scalar[a[0]] = a[1] / 8;
        else if (o == 23) vec[a[0]] = {a[1], a[2]};
        else if (o == 28) arr[a[0]] = {a[1], a[2]};
        else if (o == 30) st[a[0]] = std::vector<uint32_t>(a + 1, a + n - 1);
        else if (o == 43) constant[a[1]] = a[2];
        else if (o == 32) ptr[a[0]] = {a[1], a[2]};
        else if (o == 72 && a[2] == 35) moff[a[0]][a[1]] = a[3];
        else if (o == 71 && a[1] == 6) stride[a[0]] = a[2];
        else if (o == 59) vars.push_back({a[0], a[1]});
        i += n;
    }
    std::function<uint32_t(uint32_t)> size = [&](uint32_t t) -> uint32_t {
        if (scalar.count(t)) return scalar[t];
        if (vec.count(t)) return size(vec[t].first) * vec[t].second;
        if (arr.count(t)) return (stride.count(t) ? stride[t] : size(arr[t].first)) * constant[arr[t].second];
        if (st.count(t)) {
            uint32_t m = 0;
            for (uint32_t k = 0; k < st[t].size(); ++k) m = std::max(m, moff[t][k] + size(st[t][k]));
            return m;
        }
        return 0;
    };
    for (auto [pt, id] : vars) {
        (void)id;
        auto [sc, t] = ptr[pt];
        if (sc == 9) return size(t);   // PushConstant
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::vector<const char*> files(argv + 1, argv + argc);
    try {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.pApplicationName = "spvc"; app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
        VkInstance inst; CK(vkCreateInstance(&ici, nullptr, &inst));
        uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
        std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices(inst, &n, pds.data());
        // The discrete GPU with the most device-local memory; without one (the drm-shim's Phoenix is an APU) the device
        // with the most.
        VkPhysicalDevice pd{}; VkDeviceSize best = 0; bool best_discrete = false;
        for (auto p : pds) {
            VkPhysicalDeviceProperties pp0; vkGetPhysicalDeviceProperties(p, &pp0);
            const bool discrete = pp0.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
            if (best_discrete && !discrete) continue;
            VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(p, &mp);
            for (uint32_t i = 0; i < mp.memoryHeapCount; ++i)
                if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
                    (mp.memoryHeaps[i].size > best || (discrete && !best_discrete))) {
                    best = mp.memoryHeaps[i].size; pd = p; best_discrete = discrete;
                }
        }
        if (!pd) throw std::runtime_error("no Vulkan device");
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2}; p2.pNext = &drv;
        vkGetPhysicalDeviceProperties2(pd, &p2);
        // float8 only where the device has it (RDNA4); RDNA3's network keeps its e4m3 values in FP16 and RADV offers no
        // VK_EXT_shader_float8 on gfx11
        uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> have(ne); vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, have.data());
        const bool float8 = std::any_of(have.begin(), have.end(), [](const VkExtensionProperties& e) {
            return !std::strcmp(e.extensionName, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME); });
        std::printf("device %s, %s %s, float8 %s\n", p2.properties.deviceName, drv.driverName, drv.driverInfo, float8 ? "on" : "off");

        VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR}; coop.cooperativeMatrix = VK_TRUE;
        VkPhysicalDeviceShaderFloat8FeaturesEXT fp8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
        fp8.shaderFloat8 = VK_TRUE; fp8.shaderFloat8CooperativeMatrix = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES}; f11.storageBuffer16BitAccess = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.storageBuffer8BitAccess = VK_TRUE; f12.shaderFloat16 = VK_TRUE; f12.shaderInt8 = VK_TRUE; f12.vulkanMemoryModel = VK_TRUE;
        f12.bufferDeviceAddress = VK_TRUE;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES}; f13.subgroupSizeControl = VK_TRUE; f13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wml{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
        wml.workgroupMemoryExplicitLayout = wml.workgroupMemoryExplicitLayout8BitAccess = wml.workgroupMemoryExplicitLayout16BitAccess = VK_TRUE;
        coop.pNext = float8 ? static_cast<void*>(&fp8) : static_cast<void*>(&f11);
        fp8.pNext = &f11; f11.pNext = &f12; f12.pNext = &f13; f13.pNext = &wml;
        std::vector<const char*> exts = {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME};
        if (float8) exts.insert(exts.begin() + 1, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
        float pr = 1.f; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueCount = 1; qi.pQueuePriorities = &pr;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; di.pNext = &coop; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
        di.enabledExtensionCount = uint32_t(exts.size()); di.ppEnabledExtensionNames = exts.data();
        VkDevice dev; CK(vkCreateDevice(pd, &di, nullptr, &dev));

        int failed = 0;
        for (const char* f : files) {
            const auto code = slurp(f);
            const auto b = reflect(code);
            std::vector<VkDescriptorSetLayoutBinding> lb;
            for (auto [k, t] : b) lb.push_back({k, t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; dli.bindingCount = uint32_t(lb.size()); dli.pBindings = lb.data();
            VkDescriptorSetLayout dsl; CK(vkCreateDescriptorSetLayout(dev, &dli, nullptr, &dsl));
            const uint32_t ps = push_size(code);
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, ps};
            VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pli.setLayoutCount = 1; pli.pSetLayouts = &dsl;
            pli.pushConstantRangeCount = ps ? 1 : 0; pli.pPushConstantRanges = &pcr;
            VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &pli, nullptr, &pl));
            VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize = code.size() * 4; smi.pCode = code.data();
            VkShaderModule m; CK(vkCreateShaderModule(dev, &smi, nullptr, &m));
            VkPipelineShaderStageRequiredSubgroupSizeCreateInfo req{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
            req.requiredSubgroupSize = 32;
            VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; cpi.stage.pNext = &req;
            cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; cpi.stage.module = m; cpi.stage.pName = "main"; cpi.layout = pl;
            std::printf("%s compiling (%zu bindings, push %u bytes)\n", f, b.size(), ps);
            const auto t0 = std::chrono::steady_clock::now();
            VkPipeline p{}; const VkResult r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &p);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (r == VK_SUCCESS) std::printf("%s OK %.1f ms\n", f, ms); else { std::printf("%s FAILED %d\n", f, int(r)); ++failed; }
            if (p) vkDestroyPipeline(dev, p, nullptr);
            vkDestroyShaderModule(dev, m, nullptr); vkDestroyPipelineLayout(dev, pl, nullptr); vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
        }
        vkDestroyDevice(dev, nullptr);
        return failed ? 1 : 0;
    } catch (const std::exception& e) { std::printf("ERROR %s\n", e.what()); return 1; }
}
