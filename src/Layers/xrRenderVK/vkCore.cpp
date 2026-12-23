// See vkCore.h.
#include "vkCore.h"
#include "vkHeap.h"

#include <type_traits>

#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#ifdef XR_NGX
#include "../../../sdk/DLSS/include/nvsdk_ngx_vk.h"
#endif

#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include <vk_mem_alloc.h>

namespace xrvk
{
    namespace
    {
        void stderr_log(const char *line)
        {
            fprintf(stderr, "%s\n", line);
        }
        LogFn g_log = stderr_log;
        Core *g_core = nullptr;
        VkInstance g_instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT g_messenger = VK_NULL_HANDLE;
        bool g_validation = false;
        bool half_precision_shaders = false;
        std::vector<VkPhysicalDevice> g_phys;

        VKAPI_ATTR VkBool32 VKAPI_CALL on_debug(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                                const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
        {
            // A broken state repeats every draw: each message id is logged 5 times, then every 1000th time
            // with its count, so a long run keeps the distinct problems readable.
            static std::mutex lock;
            static std::unordered_map<int32_t, uint64_t> seen;
            uint64_t n;
            {
                std::lock_guard<std::mutex> g(lock);
                n = ++seen[data ? data->messageIdNumber : 0];
            }
            if (n > 5 && n % 1000)
                return VK_FALSE;
            const char *tag = severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "! vk validation error" : "~ vk validation";
            log("%s (x%llu): %s", tag, (unsigned long long)n, data && data->pMessage ? data->pMessage : "");
            return VK_FALSE;
        }

        bool has_extension(const std::vector<VkExtensionProperties> &list, const char *name)
        {
            for (const auto &e : list)
                if (!strcmp(e.extensionName, name))
                    return true;
            return false;
        }

        std::vector<VkExtensionProperties> device_extensions(VkPhysicalDevice p)
        {
            uint32_t n = 0;
            vkEnumerateDeviceExtensionProperties(p, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> v(n);
            vkEnumerateDeviceExtensionProperties(p, nullptr, &n, v.data());
            return v;
        }
    } // namespace

    void set_log(LogFn fn)
    {
        g_log = fn ? fn : stderr_log;
    }

    void log(const char *fmt, ...)
    {
        char buf[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        g_log(buf);
    }

    void fail(const char *fmt, ...)
    {
        char buf[2048];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        log("! vk: FATAL: %s", buf);
        abort();
    }

    const char *result_name(VkResult r)
    {
        switch (r)
        {
#define XRVK_NAME(x) \
    case x:          \
        return #x;
            XRVK_NAME(VK_SUCCESS)
            XRVK_NAME(VK_NOT_READY)
            XRVK_NAME(VK_TIMEOUT)
            XRVK_NAME(VK_INCOMPLETE)
            XRVK_NAME(VK_SUBOPTIMAL_KHR)
            XRVK_NAME(VK_ERROR_OUT_OF_HOST_MEMORY)
            XRVK_NAME(VK_ERROR_OUT_OF_DEVICE_MEMORY)
            XRVK_NAME(VK_ERROR_INITIALIZATION_FAILED)
            XRVK_NAME(VK_ERROR_DEVICE_LOST)
            XRVK_NAME(VK_ERROR_MEMORY_MAP_FAILED)
            XRVK_NAME(VK_ERROR_LAYER_NOT_PRESENT)
            XRVK_NAME(VK_ERROR_EXTENSION_NOT_PRESENT)
            XRVK_NAME(VK_ERROR_FEATURE_NOT_PRESENT)
            XRVK_NAME(VK_ERROR_INCOMPATIBLE_DRIVER)
            XRVK_NAME(VK_ERROR_TOO_MANY_OBJECTS)
            XRVK_NAME(VK_ERROR_FORMAT_NOT_SUPPORTED)
            XRVK_NAME(VK_ERROR_FRAGMENTED_POOL)
            XRVK_NAME(VK_ERROR_OUT_OF_POOL_MEMORY)
            XRVK_NAME(VK_ERROR_SURFACE_LOST_KHR)
            XRVK_NAME(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)
            XRVK_NAME(VK_ERROR_OUT_OF_DATE_KHR)
            XRVK_NAME(VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT)
#undef XRVK_NAME
        default:
            return "VkResult";
        }
    }

    const char *result_hint(VkResult r)
    {
        switch (r)
        {
        case VK_ERROR_DEVICE_LOST:
            return " -- the GPU driver reset the device (a GPU hang or timeout: an overclock, an unstable driver, "
                   "or a shader the driver could not finish); the driver's messages are in `journalctl -k`";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return " -- video memory is full: lower texture quality (texture_lod) or the resolution";
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return " -- system memory is full";
        case VK_ERROR_INCOMPATIBLE_DRIVER:
        case VK_ERROR_EXTENSION_NOT_PRESENT:
        case VK_ERROR_FEATURE_NOT_PRESENT:
            return " -- the GPU driver lacks what the renderer needs (Vulkan 1.3 with VK_EXT_shader_object): update it";
        default:
            return "";
        }
    }

    Core *core()
    {
        return g_core;
    }

    VkInstance create_instance()
    {
        if (g_instance)
            return g_instance;
        if (!SDL_Vulkan_LoadLibrary(nullptr))
            fail("SDL_Vulkan_LoadLibrary: %s", SDL_GetError());
        Uint32 n_sdl = 0;
        const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
        if (!sdl_ext)
            fail("SDL_Vulkan_GetInstanceExtensions: %s", SDL_GetError());
        std::vector<const char *> ext(sdl_ext, sdl_ext + n_sdl);
        {
            // NVIDIA NGX (DLSS) asks for it by its extension name, though Vulkan 1.1 has the functions
            uint32_t n = 0;
            vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> avail(n);
            vkEnumerateInstanceExtensionProperties(nullptr, &n, avail.data());
            for (const auto &e : avail)
                if (!strcmp(e.extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME))
                    ext.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        }

        const char *v = getenv("XR_VK_VALIDATION");
        // XR_VK_VALIDATION=1: the Khronos validation layer; =gpu adds GPU-assisted validation (out-of-bounds
        // descriptor, buffer and texel reads in shaders); =sync adds synchronization validation (hazards).
        g_validation = v && (*v == '1' || !strcmp(v, "gpu") || !strcmp(v, "sync"));
        std::vector<VkValidationFeatureEnableEXT> vfeatures;
        if (g_validation && !strcmp(v, "gpu"))
            vfeatures = {VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT, VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT};
        else if (g_validation && !strcmp(v, "sync"))
            vfeatures = {VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT};
        std::vector<const char *> layers;
        if (g_validation)
        {
            uint32_t n = 0;
            vkEnumerateInstanceLayerProperties(&n, nullptr);
            std::vector<VkLayerProperties> avail(n);
            vkEnumerateInstanceLayerProperties(&n, avail.data());
            bool found = false;
            for (const auto &l : avail)
                found |= !strcmp(l.layerName, "VK_LAYER_KHRONOS_validation");
            if (found)
            {
                layers.push_back("VK_LAYER_KHRONOS_validation");
                ext.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                if (!vfeatures.empty())
                    ext.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            }
            else
            {
                log("! vk: XR_VK_VALIDATION=1 but VK_LAYER_KHRONOS_validation is not installed");
                g_validation = false;
            }
        }

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "X-Ray Monolith";
        app.pEngineName = "xrRender_VK";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        ci.enabledExtensionCount = uint32_t(ext.size());
        ci.ppEnabledExtensionNames = ext.data();
        ci.enabledLayerCount = uint32_t(layers.size());
        ci.ppEnabledLayerNames = layers.data();
        VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
        if (g_validation && !vfeatures.empty())
        {
            vf.enabledValidationFeatureCount = uint32_t(vfeatures.size());
            vf.pEnabledValidationFeatures = vfeatures.data();
            ci.pNext = &vf;
            log("* vk: validation with %s", v);
        }
        XRVK_CHECK(vkCreateInstance(&ci, nullptr, &g_instance));

        if (g_validation)
        {
            auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(g_instance, "vkCreateDebugUtilsMessengerEXT"));
            VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            mi.pfnUserCallback = on_debug;
            if (create)
                XRVK_CHECK(create(g_instance, &mi, nullptr, &g_messenger));
        }

        uint32_t n = 0;
        XRVK_CHECK(vkEnumeratePhysicalDevices(g_instance, &n, nullptr));
        g_phys.resize(n);
        XRVK_CHECK(vkEnumeratePhysicalDevices(g_instance, &n, g_phys.data()));
        log("* vk: instance (API 1.3)%s, %u GPU(s)", g_validation ? " with validation" : "", n);
        return g_instance;
    }

    const std::vector<VkPhysicalDevice> &physical_devices()
    {
        create_instance();
        return g_phys;
    }

    VkPhysicalDevice preferred_physical_device()
    {
        const auto &list = physical_devices();
        if (list.empty())
            fail("no Vulkan GPU");
        if (const char *s = getenv("XR_VK_GPU"))
        {
            const unsigned i = unsigned(atoi(s));
            if (i < list.size())
                return list[i];
            log("! vk: XR_VK_GPU=%s out of range, ignored", s);
        }
        VkPhysicalDevice best = list[0];
        uint64_t best_score = 0;
        for (VkPhysicalDevice p : list)
        {
            VkPhysicalDeviceProperties pr;
            vkGetPhysicalDeviceProperties(p, &pr);
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(p, &mp);
            uint64_t local = 0;
            for (uint32_t h = 0; h < mp.memoryHeapCount; ++h)
                if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    local += mp.memoryHeaps[h].size;
            // discrete first (hybrid laptops: the NVIDIA GPU, not the integrated one), then memory
            const uint64_t score = (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? (1ull << 62) : 0) + local;
            if (score > best_score)
            {
                best_score = score;
                best = p;
            }
        }
        return best;
    }

    Core &create_device(VkPhysicalDevice phys)
    {
        if (g_core)
            return *g_core;
        create_instance();
        Core &c = *(g_core = new Core());
        c.instance = g_instance;
        c.messenger = g_messenger;
        c.validation = g_validation;
        c.phys = phys;
        vkGetPhysicalDeviceProperties(phys, &c.props);
        vkGetPhysicalDeviceMemoryProperties(phys, &c.mem_props);
        if (c.props.apiVersion < VK_API_VERSION_1_3)
            fail("%s supports Vulkan %u.%u; 1.3 is required", c.props.deviceName, VK_API_VERSION_MAJOR(c.props.apiVersion),
                 VK_API_VERSION_MINOR(c.props.apiVersion));

        // one graphics+compute queue (also used for transfers and present)
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qf(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf.data());
        c.queue_family = UINT32_MAX;
        for (uint32_t i = 0; i < nq; ++i)
            if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            {
                c.queue_family = i;
                c.timestamp_bits = qf[i].timestampValidBits;
                break;
            }
        if (c.queue_family == UINT32_MAX)
            fail("%s has no graphics+compute queue", c.props.deviceName);

        // extensions: ADR 0001 requires shader objects and fully dynamic state
        const auto avail = device_extensions(phys);
        const char *required[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SHADER_OBJECT_EXTENSION_NAME,
                                  VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
                                  VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
        std::vector<const char *> ext;
        for (const char *r : required)
        {
            if (!has_extension(avail, r))
                fail("%s lacks %s (required, see ADR 0001)", c.props.deviceName, r);
            ext.push_back(r);
        }
        c.memory_budget = has_extension(avail, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        const bool vrs_ext = has_extension(avail, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) && !getenv("XR_VK_NO_VRS");
        if (c.memory_budget)
            ext.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        // NVIDIA NGX (DLSS, Dlss/UpscalerBackendsVK.cpp) records its passes with these device extensions
        // (the list libnvsdk_ngx 310.4 asks for; push descriptors are required above) and buffer device
        // addresses. Only NVIDIA drivers have the NVX ones; XR_VK_NO_NGX=1 leaves them off.
        c.ngx = has_extension(avail, "VK_NVX_binary_import") && has_extension(avail, "VK_NVX_image_view_handle") &&
                !getenv("XR_VK_NO_NGX");

        // features: query what the GPU has, then enable the subset the renderer uses
        VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
                                                              vrs_ext ? &fsr : nullptr};
        VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT, &eds3};
        VkPhysicalDeviceShaderObjectFeaturesEXT so{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT, &vids};
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &so};
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
        VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
        vkGetPhysicalDeviceFeatures2(phys, &have);
        auto need = [&](VkBool32 v, const char *what)
        {
            if (!v)
                fail("%s lacks the %s feature (required)", c.props.deviceName, what);
        };
        need(f13.dynamicRendering, "dynamicRendering");
        need(f13.synchronization2, "synchronization2");
        need(f12.timelineSemaphore, "timelineSemaphore");
        need(so.shaderObject, "shaderObject");
        need(f12.hostQueryReset, "hostQueryReset");
        need(vids.vertexInputDynamicState, "vertexInputDynamicState");
        // keep the queried values for the optional extended-dynamic-state-3 bits, the 1.1/1.2/1.3 sets and
        // the base features the D3D11 feature level 11_0 implies; drop what is not used to save driver work
        VkPhysicalDeviceFeatures &b = have.features;
        VkPhysicalDeviceFeatures base{};
        base.geometryShader = b.geometryShader;
        base.tessellationShader = b.tessellationShader;
        base.samplerAnisotropy = b.samplerAnisotropy;
        base.textureCompressionBC = b.textureCompressionBC;
        base.depthClamp = b.depthClamp;
        base.depthBiasClamp = b.depthBiasClamp;
        base.fillModeNonSolid = b.fillModeNonSolid;
        base.independentBlend = b.independentBlend;
        base.dualSrcBlend = b.dualSrcBlend;
        base.imageCubeArray = b.imageCubeArray;
        base.shaderClipDistance = b.shaderClipDistance;
        base.shaderCullDistance = b.shaderCullDistance;
        base.occlusionQueryPrecise = b.occlusionQueryPrecise;
        base.fragmentStoresAndAtomics = b.fragmentStoresAndAtomics;
        base.shaderImageGatherExtended = b.shaderImageGatherExtended;
        base.shaderInt16 = b.shaderInt16;
        half_precision_shaders = b.shaderInt16 && f12.shaderFloat16;
        base.sampleRateShading = b.sampleRateShading;
        base.alphaToOne = b.alphaToOne;
        // UAVs are declared without a format (vkShader.cpp D3DCompile); Vulkan 1.3 allows that per format
        // (FORMAT_FEATURE_2_STORAGE_*_WITHOUT_FORMAT), the features cover the formats that do not say so
        base.shaderStorageImageReadWithoutFormat = b.shaderStorageImageReadWithoutFormat;
        base.shaderStorageImageWriteWithoutFormat = b.shaderStorageImageWriteWithoutFormat;
        need(base.textureCompressionBC, "textureCompressionBC");
        c.ngx = c.ngx && f12.bufferDeviceAddress; // the 1.2 set is passed on as queried (below)
        if (c.ngx)
        {
            ext.push_back("VK_NVX_binary_import");
            ext.push_back("VK_NVX_image_view_handle");
#ifdef XR_NGX
            // DLSS frame generation (Dlss/FrameGenerationVK.cpp) may ask for more: NGX names them for this GPU
            // before the device exists. Those the driver has are enabled; the list goes to the log.
            NVSDK_NGX_FeatureDiscoveryInfo discovery{};
            discovery.SDKVersion = NVSDK_NGX_Version_API;
            discovery.FeatureID = NVSDK_NGX_Feature_FrameGeneration;
            discovery.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
            discovery.Identifier.v.ProjectDesc = {"6f27fb13-3c63-4b18-8f66-503897a6aabe", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "xray-monolith"};
            discovery.ApplicationDataPath = L".";
            uint32_t count = 0;
            VkExtensionProperties *props = nullptr;
            const NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(c.instance, phys, &discovery, &count, &props);
            if (NVSDK_NGX_FAILED(r))
                log("* vk: DLSS frame generation extension query: NGX result 0x%08X", unsigned(r));
            for (uint32_t i = 0; i < count && props; ++i)
            {
                const char *name = props[i].extensionName;
                const bool listed = std::any_of(ext.begin(), ext.end(), [name](const char *e) { return !strcmp(e, name); });
                const auto it = std::find_if(avail.begin(), avail.end(), [name](const VkExtensionProperties &e) { return !strcmp(e.extensionName, name); });
                log("* vk: DLSS frame generation needs %s: %s", name, listed ? "enabled" : it != avail.end() ? "enabling" : "missing");
                if (!listed && it != avail.end())
                    ext.push_back(it->extensionName); // `avail` outlives device creation; NGX's array may not
            }
#endif
        }
        // only the per-draw rate is used: attachment and primitive rates stay off
        c.vrs = vrs_ext && fsr.pipelineFragmentShadingRate;
        if (c.vrs)
        {
            fsr.primitiveFragmentShadingRate = VK_FALSE;
            fsr.attachmentFragmentShadingRate = VK_FALSE;
            ext.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        }
        else
            eds3.pNext = nullptr;
        have.features = base;

        const float prio = 1.f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = c.queue_family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &have};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(ext.size());
        dci.ppEnabledExtensionNames = ext.data();
        XRVK_CHECK(vkCreateDevice(phys, &dci, nullptr, &c.device));
        vkGetDeviceQueue(c.device, c.queue_family, 0, &c.queue);
        auto load = [&c](auto &fn, const char *name)
        {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(vkGetDeviceProcAddr(c.device, name));
            if (!fn)
                fail("vkGetDeviceProcAddr(%s) failed", name);
        };
        load(c.ext.create_shaders, "vkCreateShadersEXT");
        load(c.ext.destroy_shader, "vkDestroyShaderEXT");
        load(c.ext.get_shader_binary, "vkGetShaderBinaryDataEXT");
        load(c.ext.bind_shaders, "vkCmdBindShadersEXT");
        load(c.ext.push_descriptor_set, "vkCmdPushDescriptorSetKHR");
        load(c.ext.set_vertex_input, "vkCmdSetVertexInputEXT");
        load(c.ext.set_polygon_mode, "vkCmdSetPolygonModeEXT");
        load(c.ext.set_rasterization_samples, "vkCmdSetRasterizationSamplesEXT");
        load(c.ext.set_sample_mask, "vkCmdSetSampleMaskEXT");
        load(c.ext.set_alpha_to_coverage, "vkCmdSetAlphaToCoverageEnableEXT");
        load(c.ext.set_alpha_to_one, "vkCmdSetAlphaToOneEnableEXT");
        load(c.ext.set_color_blend_enable, "vkCmdSetColorBlendEnableEXT");
        load(c.ext.set_color_blend_equation, "vkCmdSetColorBlendEquationEXT");
        load(c.ext.set_color_write_mask, "vkCmdSetColorWriteMaskEXT");
        load(c.ext.set_depth_clamp, "vkCmdSetDepthClampEnableEXT");
        load(c.ext.set_tess_domain_origin, "vkCmdSetTessellationDomainOriginEXT");
        load(c.ext.set_patch_control_points, "vkCmdSetPatchControlPointsEXT");
        if (c.vrs)
            load(c.ext.set_fragment_shading_rate, "vkCmdSetFragmentShadingRateKHR");
        c.features = have.features;
        VkPhysicalDevicePushDescriptorPropertiesKHR pdp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
        VkPhysicalDeviceShaderObjectPropertiesEXT sop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
        pdp.pNext = &sop;
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pdp};
        vkGetPhysicalDeviceProperties2(phys, &p2);
        c.max_push_descriptors = pdp.maxPushDescriptors;
        c.max_dynamic_uniform_buffers = p2.properties.limits.maxDescriptorSetUniformBuffersDynamic;
        memcpy(c.shader_binary_uuid, sop.shaderBinaryUUID, VK_UUID_SIZE);
        c.shader_binary_version = sop.shaderBinaryVersion;

        VmaAllocatorCreateInfo ai{};
        ai.physicalDevice = phys;
        ai.device = c.device;
        ai.instance = g_instance;
        ai.vulkanApiVersion = VK_API_VERSION_1_3;
        if (c.memory_budget)
            ai.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        // XR_VK_VRAM_LIMIT_MB=<n> (tests): the device-local heaps act as if they held n MB (VMA heap size
        // limit; the budget shrinks with it), so a large card shows what a small one runs into
        VkDeviceSize heap_limits[VK_MAX_MEMORY_HEAPS];
        if (const char *lim = getenv("XR_VK_VRAM_LIMIT_MB"))
        {
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(phys, &mp);
            const VkDeviceSize bytes = VkDeviceSize(strtoull(lim, nullptr, 10)) << 20;
            for (uint32_t h = 0; h < mp.memoryHeapCount; ++h)
                heap_limits[h] = (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && bytes && mp.memoryHeaps[h].size > (VkDeviceSize(512) << 20)
                                     ? bytes : VK_WHOLE_SIZE;
            ai.pHeapSizeLimit = heap_limits;
            log("* vk: device-local heaps limited to %s MB (XR_VK_VRAM_LIMIT_MB)", lim);
        }
        XRVK_CHECK(vmaCreateAllocator(&ai, &c.vma));
        c.heap = new HostHeap();
        c.heap->init(c.vma);

        VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
        XRVK_CHECK(vkCreateSemaphore(c.device, &sci, nullptr, &c.timeline));
        for (Frame &f : c.frames)
        {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            pci.queueFamilyIndex = c.queue_family;
            XRVK_CHECK(vkCreateCommandPool(c.device, &pci, nullptr, &f.pool));
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = 2 * Frame::kTimedParts;
            XRVK_CHECK(vkCreateQueryPool(c.device, &qi, nullptr, &f.timestamps));
            vkResetQueryPool(c.device, f.timestamps, 0, qi.queryCount);
        }
        {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pci.queueFamilyIndex = c.queue_family;
            XRVK_CHECK(vkCreateCommandPool(c.device, &pci, nullptr, &c.upload_pool));
        }
        // NVIDIA packs its driver version as 10.8.8.6 bits; others use the Vulkan encoding
        const uint32_t dv = c.props.driverVersion;
        const bool nv = c.props.vendorID == 0x10de;
        log("* vk: device %s (driver %u.%u.%u), %s", c.props.deviceName, nv ? dv >> 22 : VK_API_VERSION_MAJOR(dv),
            nv ? (dv >> 14) & 0xff : VK_API_VERSION_MINOR(dv), nv ? (dv >> 6) & 0xff : VK_API_VERSION_PATCH(dv),
            c.memory_budget ? "memory budget on" : "no memory budget extension");
        log("* vk: variable rate shading %s", c.vrs ? "available (r__vrs)" : "unavailable");
        c.descriptor_sets = c.props.vendorID == 0x8086 && c.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        if (const char *s = getenv("XR_VK_DESCRIPTOR_SETS"))
            c.descriptor_sets = atoi(s) != 0;
        log("* vk: program descriptors: %s", c.descriptor_sets ? "descriptor sets" : "push descriptors");
        return c;
    }

    VkCommandBuffer Core::cmd()
    {
        Frame &f = frames[frame];
        if (!recording)
        {
            if (f.used == f.cmds.size())
            {
                VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                cai.commandPool = f.pool;
                cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cai.commandBufferCount = 1;
                VkCommandBuffer cb;
                XRVK_CHECK(vkAllocateCommandBuffers(device, &cai, &cb));
                f.cmds.push_back(cb);
            }
            VkCommandBuffer cb = f.cmds[f.used++];
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            XRVK_CHECK(vkBeginCommandBuffer(cb, &bi));
            if (f.timed < Frame::kTimedParts)
                vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, f.timestamps, 2 * f.timed);
            recording = true;
            part_draws = 0;
            if (passes.on.load(std::memory_order_relaxed))
            {
                passes.dirty.store(false, std::memory_order_relaxed);
                pass_stamp(cb, uint16_t(passes.key.load(std::memory_order_acquire)));
            }
        }
        else if (passes.on.load(std::memory_order_relaxed) && passes.dirty.load(std::memory_order_relaxed) &&
                 passes.dirty.exchange(false, std::memory_order_acq_rel))
            pass_stamp(f.cmds[f.used - 1], uint16_t(passes.key.load(std::memory_order_acquire)));
        return f.cmds[f.used - 1];
    }

    VkCommandBuffer Core::upload_cmd()
    {
        if (!upload_open)
        {
            const uint64_t done = completed_value();
            while (!upload_pending.empty() && upload_pending.front().first <= done)
            {
                XRVK_CHECK(vkResetCommandBuffer(upload_pending.front().second, 0));
                upload_free.push_back(upload_pending.front().second);
                upload_pending.pop_front();
            }
            if (upload_free.empty())
            {
                VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                cai.commandPool = upload_pool;
                cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cai.commandBufferCount = 1;
                VkCommandBuffer cb;
                XRVK_CHECK(vkAllocateCommandBuffers(device, &cai, &cb));
                upload_free.push_back(cb);
            }
            upload_open = upload_free.back();
            upload_free.pop_back();
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            XRVK_CHECK(vkBeginCommandBuffer(upload_open, &bi));
        }
        return upload_open;
    }

    void Core::defer(std::function<void()> fn)
    {
        std::lock_guard<std::mutex> g(deferred_lock);
        deferred.emplace_back(recording_value(), std::move(fn));
    }

    uint64_t Core::completed_value()
    {
        uint64_t v = 0;
        XRVK_CHECK(vkGetSemaphoreCounterValue(device, timeline, &v));
        return v;
    }

    void Core::submit(VkSemaphore wait, VkPipelineStageFlags2 wait_stage, VkSemaphore signal)
    {
        VkCommandBuffer cb = cmd(); // an empty frame still submits, so the timeline keeps advancing
        if (before_submit)
            before_submit(cb);
        if (frames[frame].timed < Frame::kTimedParts)
        {
            vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, frames[frame].timestamps, 2 * frames[frame].timed + 1);
            ++frames[frame].timed;
        }
        if (frames[frame].pass_open)
            pass_stamp(cb, GpuPasses::kEnd); // closes the part's last pass interval
        XRVK_CHECK(vkEndCommandBuffer(cb));
        recording = false;
        Frame &f = frames[frame];
        VkCommandBufferSubmitInfo cbi[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
        uint32_t ncb = 0;
        {
            // The value advances while upload_lock is held: a loader thread tags its staging release with
            // recording_value() under this lock, and an upload recorded after the lock is released goes into a
            // new upload command buffer, i.e. with the next submission. Advancing the value after the unlock
            // tagged such an upload one submission early, so its staging slice could be reused before the copy ran.
            // Until vkQueueSubmit2 below returns, another thread may read a value not submitted yet. A release tagged
            // with it is held longer, which is safe. Waits use values pushed by this thread after the submit (vkDXGI).
            std::lock_guard<std::mutex> g(upload_lock);
            f.done_value = ++timeline_value; // this submission's value
            if (upload_open)
            {
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                d.memoryBarrierCount = 1;
                d.pMemoryBarriers = &mb;
                vkCmdPipelineBarrier2(upload_open, &d);
                XRVK_CHECK(vkEndCommandBuffer(upload_open));
                cbi[ncb++].commandBuffer = upload_open;
                upload_pending.emplace_back(f.done_value, upload_open);
                upload_open = VK_NULL_HANDLE;
            }
        }
        cbi[ncb++].commandBuffer = cb;
        ++submits;

        VkSemaphoreSubmitInfo waits{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        waits.semaphore = wait;
        waits.stageMask = wait_stage;
        VkSemaphoreSubmitInfo signals[2] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
        signals[0].semaphore = timeline;
        signals[0].value = f.done_value;
        signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        signals[1].semaphore = signal;
        signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = wait ? 1 : 0;
        si.pWaitSemaphoreInfos = &waits;
        si.commandBufferInfoCount = ncb;
        si.pCommandBufferInfos = cbi;
        si.signalSemaphoreInfoCount = signal ? 2 : 1;
        si.pSignalSemaphoreInfos = signals;
        {
            std::lock_guard<std::mutex> q(queue_lock);
            XRVK_CHECK(vkQueueSubmit2(queue, 1, &si, VK_NULL_HANDLE));
        }
    }

    void Core::next_frame()
    {
        frames[frame].pass_frame_end = !mid_frame;
        frame = (frame + 1) % kFramesInFlight;
        Frame &f = frames[frame];
        if (f.done_value)
        {
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &timeline;
            wi.pValues = &f.done_value;
            const auto t0 = std::chrono::steady_clock::now();
            XRVK_CHECK(vkWaitSemaphores(device, &wi, UINT64_MAX));
            const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            wait_ms += waited;
#if XR_OPT_STATS
            if (mid_frame)
                opt.fw_slot_ms += waited; // part of flush_and_wait's inclusive time and of wait_ms
#endif
        }
        double frame_ms = -1; // the GPU time of the slot's parts, for r__gpu_pass_stats
        const bool truncated = f.used > f.timed;
        if (truncated)
            ++gpu_incomplete; // the timed parts are only part of the slot: no sample for the GPU ms average
#if XR_OPT_STATS
        if (f.used)
        {
            ++opt.slots;
            opt.untimed_parts += f.used - f.timed;
            opt.peak_parts = std::max(opt.peak_parts, f.used);
        }
#endif
        if (f.timed)
        {
            uint64_t ts[2 * Frame::kTimedParts] = {};
            if (vkGetQueryPoolResults(device, f.timestamps, 0, 2 * f.timed, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            {
                frame_ms = 0;
                const uint64_t mask = timestamp_mask(); // a counter wrap inside a part stays a short interval
                for (uint32_t i = 0; i < f.timed; ++i)
                    frame_ms += double((ts[2 * i + 1] - ts[2 * i]) & mask) * props.limits.timestampPeriod * 1e-6;
                if (!truncated)
                {
                    gpu_ms += frame_ms;
                    ++gpu_samples;
                }
            }
#if XR_OPT_STATS
            else if (!truncated)
                ++opt.unanswered; // a truncated slot counts in gpu_incomplete only
#endif
            vkResetQueryPool(device, f.timestamps, 0, 2 * f.timed);
            f.timed = 0;
        }
        pass_collect(f, frame_ms, truncated);
        XRVK_CHECK(vkResetCommandPool(device, f.pool, 0));
        f.used = 0;
        collect_completed();
        pass_latch();
    }

    void Core::pass_stamp(VkCommandBuffer cb, uint16_t key)
    {
        Frame &f = frames[frame];
        if (f.pass_keys.size() >= GpuPasses::kMarks)
        {
            f.pass_overflow = true; // the open interval stays unclosed: pass_collect drops the frame
            f.pass_open = false;
            return;
        }
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, f.pass_ts, uint32_t(f.pass_keys.size()));
        f.pass_keys.push_back(key);
        f.pass_open = key != GpuPasses::kEnd;
    }

    uint64_t Core::timestamp_mask() const
    {
        return timestamp_bits == 0 || timestamp_bits >= 64 ? ~0ull : (1ull << timestamp_bits) - 1;
    }

    namespace
    {
        void pass_frame_clear(GpuPasses &p)
        {
            std::fill(std::begin(p.cur_ms), std::end(p.cur_ms), 0.0);
            p.cur_frame_ms = 0;
            p.cur_any = p.cur_not_ready = p.cur_overflow = p.cur_truncated = false;
        }
    } // namespace

    // A slot is a fragment of a presented frame: next_frame() reads the slots in the order they were used, so the
    // fragments of one frame arrive together and the last one has pass_frame_end. A frame counts only when every
    // fragment was read in full; otherwise it is skipped under its first reason.
    void Core::pass_collect(Frame &f, double frame_ms, bool truncated)
    {
        GpuPasses &p = passes;
        const uint32_t n = uint32_t(f.pass_keys.size());
        // a slot recorded before the stats were switched off is only reset; one recorded while they were off has
        // no timestamps and belongs to a frame that was off as a whole (the switch changes at frame ends only)
        if (p.on.load(std::memory_order_relaxed))
        {
            if (n || f.pass_overflow)
            {
                p.cur_any = true;
                VkResult r = VK_SUCCESS;
                if (f.pass_overflow || f.pass_keys.back() != GpuPasses::kEnd)
                    p.cur_overflow = true;
                else if (truncated)
                    p.cur_truncated = true; // frame_ms lacks the parts past Frame::kTimedParts: no matching total
                else if (frame_ms < 0 ||
                         (r = vkGetQueryPoolResults(device, f.pass_ts, 0, n, n * sizeof(uint64_t), p.results.data(),
                                                    sizeof(uint64_t), VK_QUERY_RESULT_64_BIT)) != VK_SUCCESS)
                {
                    // no wait: the slot's submissions are complete here, so this is a driver answering late
                    p.cur_not_ready = true;
                    if (r != VK_SUCCESS && r != VK_NOT_READY)
                        log("! r__gpu_pass_stats: vkGetQueryPoolResults: %s", result_name(r));
                }
                else
                {
                    const uint64_t *ts = p.results.data();
                    const uint64_t mask = timestamp_mask();
                    const double to_ms = double(props.limits.timestampPeriod) * 1e-6;
                    for (uint32_t i = 0; i + 1 < n; ++i)
                        if (f.pass_keys[i] != GpuPasses::kEnd)
                            p.cur_ms[f.pass_keys[i]] += double((ts[i + 1] - ts[i]) & mask) * to_ms;
                    p.cur_frame_ms += frame_ms;
                }
            }
            if (f.pass_frame_end)
            {
                if (p.cur_any)
                {
                    ++p.window;
                    if (p.cur_overflow)
                        ++p.overflow;
                    else if (p.cur_not_ready)
                        ++p.not_ready;
                    else if (p.cur_truncated)
                        ++p.truncated;
                    else
                    {
                        for (uint32_t k = 0; k < GpuPasses::kKeys; ++k)
                            p.ms[k] += p.cur_ms[k];
                        p.frame_ms += p.cur_frame_ms;
                        ++p.frames;
                    }
                    pass_frame_clear(p);
                }
                if (p.window >= GpuPasses::kWindow)
                    pass_log();
            }
        }
        if (n)
            vkResetQueryPool(device, f.pass_ts, 0, n);
        f.pass_keys.clear();
        f.pass_open = f.pass_overflow = false;
    }

    namespace
    {
        std::atomic<bool> g_pass_request{false}; // r__gpu_pass_stats
    }

    void gpu_pass_stats(bool on)
    {
        g_pass_request.store(on, std::memory_order_relaxed);
    }

    bool gpu_pass_stats()
    {
        return g_pass_request.load(std::memory_order_relaxed);
    }

    void Core::pass_latch()
    {
        GpuPasses &p = passes;
        const bool want = g_pass_request.load(std::memory_order_relaxed);
        if (mid_frame || want == p.on.load(std::memory_order_relaxed))
            return; // only between presented frames, so a frame is timed whole or not at all
        if (want && !timestamp_bits)
        {
            static bool told = false;
            if (!told)
                log("! r__gpu_pass_stats: the graphics queue has no timestamps; stats stay off");
            told = true;
            return;
        }
        if (want && !frames[0].pass_ts)
            for (Frame &f : frames)
            {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = GpuPasses::kMarks;
                XRVK_CHECK(vkCreateQueryPool(device, &qi, nullptr, &f.pass_ts));
                vkResetQueryPool(device, f.pass_ts, 0, qi.queryCount);
                f.pass_keys.reserve(GpuPasses::kMarks);
                p.results.resize(GpuPasses::kMarks);
            }
        // a new window on every switch
        pass_frame_clear(p);
        std::fill(std::begin(p.ms), std::end(p.ms), 0.0);
        p.frame_ms = 0;
        p.window = p.frames = p.not_ready = p.overflow = p.truncated = 0;
        p.on.store(want, std::memory_order_relaxed);
        log("* r__gpu_pass_stats %d", want ? 1 : 0);
    }

    void Core::pass_log()
    {
        GpuPasses &p = passes;
        const uint32_t count = p.count.load(std::memory_order_acquire);
        const double n = p.frames ? double(p.frames) : 1.0;
        // a parent is interned before its children, so walking the keys downwards adds each subtree up once
        double total[GpuPasses::kKeys];
        bool has_child[GpuPasses::kKeys] = {};
        // coverage counts named passes only (keys from 2): "(unmarked)" and "(other)" are reported beside it
        double named = 0;
        for (uint32_t k = 0; k < count; ++k)
        {
            total[k] = p.ms[k];
            if (k >= 2)
                named += p.ms[k];
        }
        for (uint32_t k = count; k-- > 2;)
            if (p.parent[k] >= 2)
            {
                total[p.parent[k]] += total[k];
                has_child[p.parent[k]] = true;
            }
        // what prints as 0.00 only lengthens the line
        auto listed = [&](const double *v, const bool *only, std::string &out) {
            uint32_t order[GpuPasses::kKeys];
            uint32_t used = 0;
            for (uint32_t k = 2; k < count; ++k) // named passes only
                if ((!only || only[k]) && v[k] / n >= 0.005)
                    order[used++] = k;
            std::sort(order, order + used, [&](uint32_t a, uint32_t b) { return v[a] > v[b]; });
            char buf[GpuPasses::kLabel + 32];
            for (uint32_t i = 0; i < used; ++i)
            {
                snprintf(buf, sizeof(buf), " %s %.2f", p.labels[order[i]], v[order[i]] / n);
                out += buf;
            }
        };
        std::string line = "* vk gpu passes:";
        listed(p.ms, nullptr, line);
        char buf[256];
        const double frame = p.frame_ms / n;
        // the exclusive times above are disjoint, so their sum is the named coverage; group totals are not added.
        // (unmarked): no pass open; (other): passes past the label table. Both are listed, never counted as named.
        snprintf(buf, sizeof(buf),
                 " | named passes %.2f ms of frame GPU %.2f ms (%.0f%%) | not named: (unmarked) %.2f (other) %.2f"
                 " | groups (with nested passes):",
                 named / n, frame, frame > 0 ? 100.0 * named / p.frame_ms : 0.0, count > 0 ? p.ms[0] / n : 0.0,
                 count > 1 ? p.ms[1] / n : 0.0);
        line += buf;
        listed(total, has_child, line);
        snprintf(buf, sizeof(buf), " | %u frames; skipped %u: %u not ready, %u over %u timestamps, %u over %u parts", p.frames,
                 p.window - p.frames, p.not_ready, p.overflow, GpuPasses::kMarks, p.truncated, Frame::kTimedParts);
        line += buf;
        // the engine log takes 4095 characters a line: a longer table goes on in continuation lines
        constexpr size_t kLine = 4000;
        const char *const cont = "* vk gpu passes (cont.):";
        size_t at = 0;
        while (line.size() - at > kLine)
        {
            size_t cut = line.rfind(' ', at + kLine);
            if (cut == std::string::npos || cut <= at)
                cut = at + kLine;
            g_log(line.substr(at, cut - at).c_str());
            line.insert(cut, cont);
            at = cut;
        }
        g_log(line.c_str() + at);
        std::fill(std::begin(p.ms), std::end(p.ms), 0.0);
        p.frame_ms = 0;
        p.window = p.frames = p.not_ready = p.overflow = p.truncated = 0;
    }

    namespace
    {
        // the key of `name` under the pass `parent` (0: none); the path is its label ("sun/smap")
        uint16_t pass_intern(GpuPasses &p, uint16_t parent, const char *name)
        {
            uint32_t count = p.count.load(std::memory_order_relaxed);
            if (!count) // labels 0 and 1 are fixed
            {
                snprintf(p.labels[0], GpuPasses::kLabel, "(unmarked)");
                snprintf(p.labels[1], GpuPasses::kLabel, "(other)");
                count = 2;
                p.count.store(count, std::memory_order_release);
            }
            for (uint32_t k = 2; k < count; ++k) // the same literal: the usual case
                if (p.names[k] == name && p.parent[k] == parent)
                    return uint16_t(k);
            for (uint32_t k = 2; k < count; ++k) // an equal string from another translation unit
                if (p.parent[k] == parent && !strcmp(p.names[k], name))
                    return uint16_t(k);
            if (count == GpuPasses::kKeys)
                return 1;
            p.names[count] = name;
            p.parent[count] = parent;
            if (parent)
                snprintf(p.labels[count], GpuPasses::kLabel, "%s/%s", p.labels[parent], name);
            else
                snprintf(p.labels[count], GpuPasses::kLabel, "%s", name);
            p.count.store(count + 1, std::memory_order_release);
            return uint16_t(count);
        }

        // the next command buffer request writes a timestamp starting the interval of the innermost open pass
        void pass_publish(GpuPasses &p)
        {
            p.key.store(p.stack[p.depth < GpuPasses::kDepth ? p.depth : GpuPasses::kDepth], std::memory_order_relaxed);
            p.dirty.store(true, std::memory_order_release);
        }
    } // namespace

    namespace gpu_pass_detail
    {
        bool active = false;

        void begin(const char *name)
        {
            Core *c = core();
            if (!c)
                return;
            GpuPasses &p = c->passes;
            if (p.depth < GpuPasses::kDepth)
                p.stack[p.depth + 1] = pass_intern(p, p.stack[p.depth], name);
            ++p.depth;
            pass_publish(p);
        }

        void end()
        {
            Core *c = core();
            if (!c || !c->passes.depth) // a pass begun before the switch was on (closed by gpu_pass_frame anyway)
                return;
            --c->passes.depth;
            pass_publish(c->passes);
        }
    } // namespace gpu_pass_detail

    void gpu_pass_frame()
    {
        gpu_pass_detail::active = g_pass_request.load(std::memory_order_relaxed);
        Core *c = core();
        if (c && c->passes.depth)
        {
            c->passes.depth = 0;
            pass_publish(c->passes);
        }
    }

    void Core::collect_completed(bool idle)
    {
        const uint64_t done = completed_value();
        heap->collect(done);
        if (idle)
        {
            // the queue is idle and nothing is recorded: releases tagged with the next submission are free too
            std::lock_guard<std::mutex> g(upload_lock);
            idle = !recording && upload_open == VK_NULL_HANDLE;
        }
        std::deque<std::function<void()>> run;
        {
            std::lock_guard<std::mutex> d(deferred_lock);
            while (!deferred.empty() && (idle || deferred.front().first <= done))
            {
                run.push_back(std::move(deferred.front().second));
                deferred.pop_front();
            }
        }
        for (auto &fn : run)
            fn();
    }

    void Core::track(int kind, VmaAllocation a, int sign)
    {
        if (!a)
            return;
        VmaAllocationInfo info{};
        vmaGetAllocationInfo(vma, a, &info);
        mem_bytes[kind] += sign * int64_t(info.size);
        mem_count[kind] += sign;
        VkMemoryPropertyFlags props = 0;
        vmaGetAllocationMemoryProperties(vma, a, &props);
        if (!(props & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            mem_bytes_sysmem[kind] += sign * int64_t(info.size);
    }

    void Core::flush()
    {
        if (recording)
        {
#if XR_OPT_STATS
            ++opt.flushes;
            if (part_draws >= OptStats::kAutoCutDraws)
                ++opt.flush_cuts;
#endif
            submit();
        }
    }

    void Core::wait_idle()
    {
#if XR_OPT_STATS
        const auto t0 = std::chrono::steady_clock::now();
#endif
        {
            std::lock_guard<std::mutex> q(queue_lock);
            vkDeviceWaitIdle(device);
        }
#if XR_OPT_STATS
        opt.idle_calls.fetch_add(1, std::memory_order_relaxed);
        opt.idle_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                              std::memory_order_relaxed);
#endif
    }

    void Core::flush_and_wait()
    {
#if XR_OPT_STATS
        using clock = std::chrono::steady_clock;
        const clock::time_point t0 = clock::now();
        ++opt.fw_calls;
#endif
        bool upload;
        {
            std::lock_guard<std::mutex> g(upload_lock);
            upload = upload_open != VK_NULL_HANDLE;
        }
        if (recording || upload)
        {
#if XR_OPT_STATS
            ++opt.fw_submits;
#endif
            submit();
            mid_frame = true; // the frame goes on in the next slot (r__gpu_pass_stats sums the slots of a frame)
            next_frame();     // its slot wait goes to wait_ms and opt.fw_slot_ms
            mid_frame = false;
        }
#if XR_OPT_STATS
        const clock::time_point t1 = clock::now();
#endif
        {
            std::lock_guard<std::mutex> q(queue_lock);
            XRVK_CHECK(vkQueueWaitIdle(queue));
        }
#if XR_OPT_STATS
        const clock::time_point t2 = clock::now();
        opt.fw_idle_ms += std::chrono::duration<double, std::milli>(t2 - t1).count(); // queue lock included
        opt.fw_ms += std::chrono::duration<double, std::milli>(t2 - t0).count();
#endif
    }

    void destroy_core()
    {
        if (g_core)
        {
            Core &c = *g_core;
            c.wait_idle();
            for (auto &d : c.deferred)
                d.second();
            c.deferred.clear();
            for (Frame &f : c.frames)
            {
                vkDestroyQueryPool(c.device, f.timestamps, nullptr);
                if (f.pass_ts)
                    vkDestroyQueryPool(c.device, f.pass_ts, nullptr);
                vkDestroyCommandPool(c.device, f.pool, nullptr);

            }
            vkDestroySemaphore(c.device, c.timeline, nullptr);
            vkDestroyCommandPool(c.device, c.upload_pool, nullptr);
            c.heap->destroy(c.vma);
            delete c.heap;
            vmaDestroyAllocator(c.vma);
            vkDestroyDevice(c.device, nullptr);
            delete g_core;
            g_core = nullptr;
        }
        if (g_instance)
        {
            if (g_messenger)
            {
                auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                    vkGetInstanceProcAddr(g_instance, "vkDestroyDebugUtilsMessengerEXT"));
                if (destroy)
                    destroy(g_instance, g_messenger, nullptr);
            }
            vkDestroyInstance(g_instance, nullptr);
            g_instance = VK_NULL_HANDLE;
            g_messenger = VK_NULL_HANDLE;
            g_phys.clear();
        }
    }
bool half_precision() { return half_precision_shaders; }
} // namespace xrvk
